#include "app/ui/BackgroundTaskManager.h"
#include "importwizard/ImportStagingArea.h"
#include "importwizard/SpectralFitImportPage.h"
#include "catalog/CdsTapClient.h"
#include "catalog/GaiaRelease.h"
#include "app/Logger.h"
#include "spectra/SpectrumReader.h"
#include "app/ui/ApplicationController.h"
#include "db/DatabaseManager.h"
#include "db/InstrumentRepository.h"
#include "core/Project.h"
#include "rv/RadialVelocity.h"
#include "spectra/Spectrum.h"
#include "core/StableIds.h"
#include "core/Star.h"
#include "core/Time.h"
#include "spectra/matchSpectraToInstrument.h"
#include <algorithm>
#include <QDebug>
#include <QEventLoop>
#include <QFutureSynchronizer>
#include <QHBoxLayout>
#include <QHttpMultiPart>
#include <QLabel>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QSet>
#include <QStatusBar>
#include <QTextStream>
#include <QTimer>
#include <QUuid>
#include <QtConcurrent>
#include <cmath>
#include <limits>

// ============================================================================
// TaskStatusWidget Implementation
// ============================================================================

const QStringList TaskStatusWidget::_spinnerFrames = {"⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"};

TaskStatusWidget::TaskStatusWidget(QStatusBar* statusBar, QObject* parent)
    : QObject(parent)
    , _statusBar(statusBar)
    , _spinnerLabel(nullptr)
    , _messageLabel(nullptr)
    , _spinnerTimer(new QTimer(this))
    , _cycleTimer(new QTimer(this))
    , _currentTaskIndex(0)
    , _spinnerFrame(0)
    , _temporaryTimer(new QTimer(this))
{
    // Create widgets
    _spinnerLabel = new QLabel();
    _spinnerLabel->setFixedWidth(20);
    _spinnerLabel->setStyleSheet("QLabel { font-size: 14px; }");
    _spinnerLabel->hide();
    
    _messageLabel = new QLabel();
    _messageLabel->hide();
    
    // Add to status bar
    _statusBar->addPermanentWidget(_spinnerLabel);
    _statusBar->addPermanentWidget(_messageLabel, 1);
    
    // Setup timers
    connect(_spinnerTimer, &QTimer::timeout, this, &TaskStatusWidget::updateSpinner);
    connect(_cycleTimer, &QTimer::timeout, this, &TaskStatusWidget::cycleMessages);
    connect(_temporaryTimer, &QTimer::timeout, this, [this]() {
        _temporaryMessage.clear();
        updateDisplay();
    });
    
    _spinnerTimer->setInterval(80);  // Fast spinner
    _cycleTimer->setInterval(3000);  // Cycle messages every 3 seconds
    _temporaryTimer->setSingleShot(true);
}

TaskStatusWidget::~TaskStatusWidget()
{
    // Widgets are owned by status bar, don't delete them
}

void TaskStatusWidget::addTask(const QString& taskName)
{
    TaskInfo info;
    info.name = taskName;
    info.message = QString("%1: Starting...").arg(taskName);
    _activeTasks.append(info);
    
    if (_activeTasks.size() == 1) {
        _spinnerTimer->start();
        _cycleTimer->start();
        _spinnerLabel->show();
        _messageLabel->show();
    }
    
    updateDisplay();
}

void TaskStatusWidget::updateTaskMessage(const QString& taskName, const QString& message)
{
    for (int i = 0; i < _activeTasks.size(); ++i) {
        if (_activeTasks[i].name == taskName) {
            _activeTasks[i].message = message;
            if (i == _currentTaskIndex) {
                updateDisplay();
            }
            break;
        }
    }
}

void TaskStatusWidget::removeTask(const QString& taskName)
{
    for (int i = 0; i < _activeTasks.size(); ++i) {
        if (_activeTasks[i].name == taskName) {
            _activeTasks.removeAt(i);
            if (_currentTaskIndex >= _activeTasks.size()) {
                _currentTaskIndex = 0;
            }
            break;
        }
    }
    
    if (_activeTasks.isEmpty()) {
        _spinnerTimer->stop();
        _cycleTimer->stop();
        _spinnerLabel->hide();
        _messageLabel->hide();
        _statusBar->showMessage("Ready");
    } else {
        updateDisplay();
    }
}

void TaskStatusWidget::showTemporaryMessage(const QString& message, int timeout)
{
    _temporaryMessage = message;
    _temporaryTimer->start(timeout);
    updateDisplay();
}

void TaskStatusWidget::updateSpinner()
{
    _spinnerFrame = (_spinnerFrame + 1) % _spinnerFrames.size();
    _spinnerLabel->setText(_spinnerFrames[_spinnerFrame]);
}

void TaskStatusWidget::cycleMessages()
{
    if (_activeTasks.size() > 1) {
        _currentTaskIndex = (_currentTaskIndex + 1) % _activeTasks.size();
        updateDisplay();
    }
}

void TaskStatusWidget::updateDisplay()
{
    if (!_temporaryMessage.isEmpty()) {
        _messageLabel->setText(_temporaryMessage);
        return;
    }
    
    if (_activeTasks.isEmpty()) {
        return;
    }
    
    QString message = _activeTasks[_currentTaskIndex].message;
    
    if (_activeTasks.size() > 1) {
        message += QString("  [%1/%2 tasks]").arg(_currentTaskIndex + 1).arg(_activeTasks.size());
    }
    
    _messageLabel->setText(message);
}

// ============================================================================
// BackgroundTaskManager Implementation
// ============================================================================

BackgroundTaskManager::BackgroundTaskManager(QObject* parent)
    : QObject(parent)
    , _maxConcurrentTasks(2)
    , _statusWidget(nullptr)
{
}

BackgroundTaskManager::~BackgroundTaskManager()
{
    QMutexLocker locker(&_mutex);
    
    while (!_pendingTasks.isEmpty()) {
        delete _pendingTasks.dequeue();
    }
    
    for (auto& entry : _activeTasks) {
        if (entry.thread && entry.thread->isRunning()) {
            entry.thread->quit();
            entry.thread->wait(5000);
        }
        delete entry.task;
        delete entry.thread;
    }
    _activeTasks.clear();
}

void BackgroundTaskManager::setStatusBar(QStatusBar* statusBar)
{
    _statusWidget = std::make_unique<TaskStatusWidget>(statusBar, this);
}

void BackgroundTaskManager::queueTask(BackgroundTask* task)
{
    QMutexLocker locker(&_mutex);
    _pendingTasks.enqueue(task);
    locker.unlock();
    
    QMetaObject::invokeMethod(this, "processNextTask", Qt::QueuedConnection);
}

bool BackgroundTaskManager::hasActiveTasks() const
{
    QMutexLocker locker(&_mutex);
    return !_activeTasks.isEmpty() || !_pendingTasks.isEmpty();
}

void BackgroundTaskManager::processNextTask()
{
    QMutexLocker locker(&_mutex);
    
    if (_activeTasks.size() >= _maxConcurrentTasks || _pendingTasks.isEmpty()) {
        return;
    }
    
    BackgroundTask* task = _pendingTasks.dequeue();
    QThread* thread = new QThread;
    
    TaskEntry entry{task, thread};
    _activeTasks.append(entry);
    
    task->moveToThread(thread);
    
    connect(thread, &QThread::started, task, &BackgroundTask::execute);
    connect(task, &BackgroundTask::progress, this, &BackgroundTaskManager::onTaskProgress);
    connect(task, &BackgroundTask::finished, this, &BackgroundTaskManager::onTaskFinished);
    
    QString taskName = task->taskName();
    
    locker.unlock();
    
    emit taskStarted(taskName);
    
    if (_statusWidget) {
        _statusWidget->addTask(taskName);
    }
    
    thread->start();
}

void BackgroundTaskManager::onTaskProgress(const QString& message)
{
    BackgroundTask* task = qobject_cast<BackgroundTask*>(sender());
    if (!task) return;
    
    if (_statusWidget) {
        _statusWidget->updateTaskMessage(task->taskName(), message);
    }
}

void BackgroundTaskManager::onTaskFinished(bool success, const QString& message)
{
    BackgroundTask* task = qobject_cast<BackgroundTask*>(sender());
    if (!task) return;
    
    QString taskName = task->taskName();
    
    QMutexLocker locker(&_mutex);
    
    for (int i = 0; i < _activeTasks.size(); ++i) {
        if (_activeTasks[i].task == task) {
            QThread* thread = _activeTasks[i].thread;
            _activeTasks.removeAt(i);
            
            thread->quit();
            thread->wait();
            thread->deleteLater();
            task->deleteLater();
            break;
        }
    }
    
    bool hasPending = !_pendingTasks.isEmpty();
    bool hasActive = !_activeTasks.isEmpty();
    
    locker.unlock();
    
    if (_statusWidget) {
        _statusWidget->removeTask(taskName);
        _statusWidget->showTemporaryMessage(message, 5000);
    }
    
    emit taskFinished(taskName, success);
    
    if (!hasActive && !hasPending) {
        emit allTasksComplete();
    } else {
        QMetaObject::invokeMethod(this, "processNextTask", Qt::QueuedConnection);
    }
}

// ============================================================================
// GaiaQueryTask Implementation
// ============================================================================
GaiaQueryTask::GaiaQueryTask(ImportStagingArea* staging,
                             const QString& projectId,
                             ApplicationController* controller,
                             QObject* parent)
    : BackgroundTask(parent)
    , _stagingArea(staging)
    , _projectId(projectId)
    , _controller(controller)
{
    if (_stagingArea)
        _stars = _stagingArea->allStars();
}

GaiaQueryTask::GaiaQueryTask(std::vector<std::shared_ptr<Star>> stars,
                             const QString& projectId,
                             ApplicationController* controller,
                             QObject* parent)
    : BackgroundTask(parent)
    , _stars(std::move(stars))
    , _stagingArea(nullptr)
    , _projectId(projectId)
    , _controller(controller)
{
}

bool GaiaQueryTask::starNeedsGaiaData(const std::shared_ptr<Star> &star) const {
    // We can identify a star to Gaia either by source id, or by coordinates.
    const bool hasId = !star->getSourceId().trimmed().isEmpty();
    const bool hasPos =
        Star::isSet(star->getRa()) && Star::isSet(star->getDec());
    if (!hasId && !hasPos)
        return false;

    // Coordinate-only stars always want a query (to resolve a source id +
    // fill astrometry/photometry). ID stars only need it if something is
    // missing.
    if (!hasId)
        return true;

    return !Star::isSet(star->getPmra()) || !Star::isSet(star->getPmdec()) ||
           !Star::isSet(star->getPlx()) || !Star::isSet(star->getGmag()) ||
           !Star::isSet(star->getEGmag()) ||                             
           !Star::isSet(star->getBp()) || !Star::isSet(star->getEBp()) || 
           !Star::isSet(star->getRp()) || !Star::isSet(star->getERp()) || 
           !Star::isSet(star->getEPmra()) || !Star::isSet(star->getEPmdec()) ||
           !Star::isSet(star->getEPlx());
}

void GaiaQueryTask::execute() {
    LOG_SET_THREAD_NAME("GaiaQuery");
    LOG_INFO("Gaia", QString("Starting %1 query task").arg(Gaia::label()));

    _networkManager = new QNetworkAccessManager();

    emit progress("Gaia: Checking which stars need data...");

    std::vector<std::shared_ptr<Star>> idStars, posStars;
    for (const auto &star : _stars) {
        if (!starNeedsGaiaData(star))
            continue;
        if (!star->getSourceId().trimmed().isEmpty())
            idStars.push_back(star);
        else
            posStars.push_back(star); // guaranteed to have ra/dec
    }

    if (idStars.empty() && posStars.empty()) {
        emit finished(true,
                      "Gaia: All stars already have complete astrometry data");
        _networkManager->deleteLater();
        return;
    }

    std::vector<std::shared_ptr<Star>> modifiedStars;
    QString                            lastError;
    constexpr int                      kBatch = 5000;

    // ── Path 1: query by Gaia source id ───────────────────────────────
    // Imported ids may be DR3 or DR4 numbers; Gaia::resolveIds maps DR3 ids
    // that changed in DR4 and remembers the DR3 id beside the new one.
    for (int start = 0; start < static_cast<int>(idStars.size());
         start += kBatch) {
        int end = std::min(start + kBatch, static_cast<int>(idStars.size()));
        std::vector<std::shared_ptr<Star>> batch(idStars.begin() + start,
                                                 idStars.begin() + end);

        emit progress(QString("Gaia: Querying source IDs %1-%2 of %3...")
                          .arg(start + 1)
                          .arg(end)
                          .arg(idStars.size()));

        const QStringList sourceIds = sourceIdsOf(batch);
        if (sourceIds.isEmpty())
            continue;

        QString err;
        updateFromSourceIds(batch, sourceIds, modifiedStars, err);
        if (!err.isEmpty())
            lastError = err;
    }

    // ── Path 2: positional cross-match (TAP upload) ───────────────────
    for (int start = 0; start < static_cast<int>(posStars.size());
         start += kBatch) {
        int end = std::min(start + kBatch, static_cast<int>(posStars.size()));
        std::vector<std::shared_ptr<Star>> batch(posStars.begin() + start,
                                                 posStars.begin() + end);

        emit progress(QString("Gaia: Cross-matching coordinates %1-%2 of %3...")
                          .arg(start + 1)
                          .arg(end)
                          .arg(posStars.size()));

        QByteArray votbl = buildPositionVOTable(batch);

        QString err;
        QString response = sendUploadQuery(votbl, err);
        if (!err.isEmpty()) {
            lastError = err;
            continue;
        }

        const size_t before = modifiedStars.size();
        parsePositionalResponse(response, batch, modifiedStars);

        // The DR3 ids of the sources just matched, for SIMBAD and the other
        // DR3-keyed services. Best effort: the star is complete without.
        QStringList newIds;
        for (size_t i = before; i < modifiedStars.size(); ++i)
            newIds << Gaia::bareId(modifiedStars[i]->getSourceId());
        QHash<QString, Gaia::Resolved> resolved;
        if (!newIds.isEmpty()
            && Gaia::resolveIds(_networkManager, newIds, resolved,
                                CdsTap::Request(120000)).ok()) {
            for (size_t i = before; i < modifiedStars.size(); ++i) {
                const auto &star = modifiedStars[i];
                const QString dr3 =
                    resolved.value(Gaia::bareId(star->getSourceId())).dr3;
                if (!dr3.isEmpty())
                    star->setSourceIdDr3(dr3);
            }
        }
    }

    if (modifiedStars.empty() && !lastError.isEmpty()) {
        emit finished(false, QString("Gaia: %1").arg(lastError));
        _networkManager->deleteLater();
        return;
    }

    if (_stagingArea) {
        for (const auto &star : modifiedStars)
            _stagingArea->markStarDirty(star->getId());
        LOG_INFO("Gaia",
                 QString("Marked %1 stars dirty").arg(modifiedStars.size()));
        emit finished(true, QString("Gaia: Updated %1 stars (staged)")
                                .arg(modifiedStars.size()));
    } else {
        if (!modifiedStars.empty() && _controller) {
            emit progress(QString("Gaia: Saving %1 updated stars...")
                              .arg(modifiedStars.size()));
            QMetaObject::invokeMethod(
                _controller,
                [this, modifiedStars]() {
                    auto project = _controller->getCurrentProject();
                    if (project)
                        _controller->saveStarsToProject(project, modifiedStars);
                },
                Qt::QueuedConnection);
        }
        emit finished(
            true, QString("Gaia: Updated %1 stars").arg(modifiedStars.size()));
    }

    _networkManager->deleteLater();
}

int GaiaQueryTask::updateFromSourceIds(
    const std::vector<std::shared_ptr<Star>> &stars, const QStringList &sourceIds,
    std::vector<std::shared_ptr<Star>> &modified, QString &error) {
    CdsTap::Request req(300000);

    QHash<QString, Gaia::Resolved> resolved;
    CdsTap::Response r = Gaia::resolveIds(_networkManager, sourceIds, resolved, req);
    if (!r.ok()) {
        error = r.error;
        return 0;
    }
    QStringList dr4Ids;
    for (const auto &res : std::as_const(resolved))
        dr4Ids << res.dr4;

    QHash<QString, Gaia::Record> records;
    r = Gaia::fetchRecords(_networkManager, dr4Ids, records, req);
    if (!r.ok()) {
        error = r.error;
        return 0;
    }

    int updatedCount = 0;
    for (const auto &star : stars) {
        const QString id = Gaia::bareId(star->getSourceId());
        if (!resolved.contains(id))
            continue;
        const Gaia::Resolved res = resolved.value(id);
        if (!records.contains(res.dr4)) {
            LOG_DEBUG("Gaia", QString("No %1 source for id %2").arg(Gaia::label(), id));
            continue;
        }
        Gaia::Record rec = records.value(res.dr4);
        rec.dr3SourceId  = res.dr3;
        if (Gaia::applyRecord(*star, rec, /*overwrite=*/false)) {
            modified.push_back(star);
            ++updatedCount;
        }
    }
    LOG_INFO("Gaia", QString("Source-id path updated %1 stars").arg(updatedCount));
    return updatedCount;
}

QString GaiaQueryTask::sendUploadQuery(const QByteArray &votable, QString &error) {
    const QString adql = buildPositionalQueryForGaiaArchive();
    if (adql.isEmpty()) {
        error = QStringLiteral("no positional query for the Gaia archive");
        return QString();
    }
    // Rebuilt per attempt: a QHttpMultiPart is consumed by the reply that
    // sends it and cannot be replayed on a retry.
    auto makeBody = [&adql, &votable]() {
        QHttpMultiPart *multiPart =
            new QHttpMultiPart(QHttpMultiPart::FormDataType);
        auto addField = [multiPart](const QString &name, const QString &value) {
            QHttpPart part;
            part.setHeader(QNetworkRequest::ContentDispositionHeader,
                           QVariant(QString("form-data; name=\"%1\"").arg(name)));
            part.setBody(value.toUtf8());
            multiPart->append(part);
        };
        addField("REQUEST", "doQuery");
        addField("LANG", "ADQL");
        addField("FORMAT", "csv");
        addField("UPLOAD", "stars,param:upltable");
        addField("QUERY", adql);
        QHttpPart tablePart;
        tablePart.setHeader(QNetworkRequest::ContentTypeHeader,
                            QVariant("application/x-votable+xml"));
        tablePart.setHeader(
            QNetworkRequest::ContentDispositionHeader,
            QVariant("form-data; name=\"upltable\"; filename=\"upltable.xml\""));
        tablePart.setBody(votable);
        multiPart->append(tablePart);
        return multiPart;
    };
    // Gaia DR4 is on the ESA archive only (no VizieR table yet).
    const CdsTap::Response resp = CdsTap::postGaiaArchiveMultipart(
        _networkManager, makeBody, CdsTap::Request(300000));
    if (!resp.ok()) {
        error = QString("ESA Gaia archive: %1").arg(resp.error);
        return QString();
    }
    return QString::fromUtf8(resp.body);
}

QString GaiaQueryTask::buildPositionalQueryForGaiaArchive() const {
    QString select;
    if (!CdsTap::gaiaArchiveSelectList(
            {"Source", "RA_ICRS", "DE_ICRS", "pmRA", "pmDE", "e_pmRA", "e_pmDE",
             "Plx", "e_Plx", "Gmag", "e_Gmag", "BPmag", "e_BPmag", "RPmag",
             "e_RPmag", "pmRApmDEcor", "PlxpmRAcor", "PlxpmDEcor"},
            QStringLiteral("g"), select))
        return QString();
    return QStringLiteral("SELECT tup.idx AS idx, %1 "
                          "FROM %2 AS g, TAP_UPLOAD.stars AS tup "
                          "WHERE 1=CONTAINS(POINT('ICRS', g.ra, g.dec), "
                          "CIRCLE('ICRS', tup.ra, tup.dec, 0.000556))")
        .arg(select, Gaia::sourceTable());
}

QStringList GaiaQueryTask::sourceIdsOf(
    const std::vector<std::shared_ptr<Star>> &stars) const {
    QStringList sourceIds;
    for (const auto &star : stars) {
        const QString sourceId = Gaia::bareId(star->getSourceId());
        if (!sourceId.isEmpty())
            sourceIds << sourceId;
    }
    return sourceIds;
}

QByteArray GaiaQueryTask::buildPositionVOTable(
    const std::vector<std::shared_ptr<Star>> &stars) const {
    QString     xml;
    QTextStream ts(&xml);
    ts << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
       << "<VOTABLE version=\"1.3\" "
          "xmlns=\"http://www.ivoa.net/xml/VOTable/v1.3\">\n"
       << " <RESOURCE>\n  <TABLE>\n"
       << "   <FIELD name=\"idx\" datatype=\"int\"/>\n"
       << "   <FIELD name=\"ra\"  datatype=\"double\" unit=\"deg\"/>\n"
       << "   <FIELD name=\"dec\" datatype=\"double\" unit=\"deg\"/>\n"
       << "   <DATA>\n    <TABLEDATA>\n";

    for (int i = 0; i < static_cast<int>(stars.size()); ++i) {
        ts << "     <TR><TD>" << i << "</TD><TD>"
           << QString::number(stars[i]->getRa(), 'f', 8) << "</TD><TD>"
           << QString::number(stars[i]->getDec(), 'f', 8) << "</TD></TR>\n";
    }

    ts << "    </TABLEDATA>\n   </DATA>\n  </TABLE>\n "
          "</RESOURCE>\n</VOTABLE>\n";
    ts.flush();
    return xml.toUtf8();
}

bool GaiaQueryTask::applyGaiaRow(const std::shared_ptr<Star> &star,
                                 const QMap<QString, int>    &colIndex,
                                 const QStringList &values, bool setSourceId) {
    auto getValue = [&](const QString &col) -> double {
        int idx = colIndex.value(col.toLower(), -1);
        if (idx >= 0 && idx < values.size()) {
            QString valStr = values[idx].trimmed().remove('"');
            if (valStr.isEmpty())
                return std::numeric_limits<double>::quiet_NaN();
            bool   ok;
            double val = valStr.toDouble(&ok);
            return ok ? val : std::numeric_limits<double>::quiet_NaN();
        }
        return std::numeric_limits<double>::quiet_NaN();
    };

    bool updated = false;

    if (setSourceId && star->getSourceId().trimmed().isEmpty()) {
        int idx = colIndex.value("source", -1);
        if (idx >= 0 && idx < values.size()) {
            QString sid = values[idx].trimmed().remove('"');
            if (!sid.isEmpty()) {
                star->setSourceId(sid);
                star->setGaiaRelease(Gaia::release());
                updated = true;
            }
        }
    }

    auto setIfMissing = [&](bool missing, const QString &col,
                            void (Star::*setter)(double)) {
        if (!missing)
            return;
        double v = getValue(col);
        if (!std::isnan(v)) {
            (star.get()->*setter)(v);
            updated = true;
        }
    };

    setIfMissing(!Star::isSet(star->getRa()), "ra_icrs", &Star::setRa);
    setIfMissing(!Star::isSet(star->getDec()), "de_icrs", &Star::setDec);
    setIfMissing(!Star::isSet(star->getPmra()), "pmra", &Star::setPmra);
    setIfMissing(!Star::isSet(star->getPmdec()), "pmde", &Star::setPmdec);
    setIfMissing(!Star::isSet(star->getEPmra()), "e_pmra", &Star::setEPmra);
    setIfMissing(!Star::isSet(star->getEPmdec()), "e_pmde", &Star::setEPmdec);
    setIfMissing(!Star::isSet(star->getPlx()), "plx", &Star::setPlx);
    setIfMissing(!Star::isSet(star->getEPlx()), "e_plx", &Star::setEPlx);
    setIfMissing(!Star::isSet(star->getGmag()), "gmag", &Star::setGmag);
    setIfMissing(!Star::isSet(star->getEGmag()), "e_gmag", &Star::setEGmag); 
    setIfMissing(!Star::isSet(star->getBp()), "bpmag", &Star::setBp);
    setIfMissing(!Star::isSet(star->getEBp()), "e_bpmag", &Star::setEBp); 
    setIfMissing(!Star::isSet(star->getRp()), "rpmag", &Star::setRp);
    setIfMissing(!Star::isSet(star->getERp()), "e_rpmag", &Star::setERp); 
    setIfMissing(!Star::isSet(star->getPmraPmdecCorr()), "pmrapmdecor",
                 &Star::setPmraPmdecCorr);
    setIfMissing(!Star::isSet(star->getPlxPmraCorr()), "plxpmracor",
                 &Star::setPlxPmraCorr);
    setIfMissing(!Star::isSet(star->getPlxPmdecCorr()), "plxpmdecor",
                 &Star::setPlxPmdecCorr);

    if (!Star::isSet(star->getBpRp()) && Star::isSet(star->getBp()) &&
        Star::isSet(star->getRp())) {
        star->setBpRp(star->getBp() - star->getRp());
        updated = true;
    }

    return updated;
}

int GaiaQueryTask::parsePositionalResponse(
    const QString &response, const std::vector<std::shared_ptr<Star>> &posStars,
    std::vector<std::shared_ptr<Star>> &modified) {
    QStringList lines = response.split('\n', Qt::SkipEmptyParts);
    if (lines.size() < 2) {
        LOG_WARNING("Gaia", QString("No matching data found in %1 (positional query)")
                                .arg(Gaia::label()));
        return 0;
    }

    QStringList        headers = lines[0].split(',');
    QMap<QString, int> colIndex;
    for (int i = 0; i < headers.size(); ++i)
        colIndex[headers[i].trimmed().toLower().remove('"')] = i;

    const int idxCol = colIndex.value("idx", -1);
    const int raCol  = colIndex.value("ra_icrs", -1);
    const int deCol  = colIndex.value("de_icrs", -1);
    if (idxCol < 0) {
        LOG_WARNING("Gaia", "Positional response missing idx column");
        return 0;
    }

    // A given upload position can match several Gaia sources within the
    // radius - keep the nearest one per input star.
    struct Cand {
        QStringList values;
        double      dist;
    };
    QHash<int, Cand> best;

    for (int i = 1; i < lines.size(); ++i) {
        QStringList values = lines[i].split(',');
        if (idxCol >= values.size())
            continue;

        bool okIdx;
        int  starIdx = values[idxCol].trimmed().remove('"').toInt(&okIdx);
        if (!okIdx || starIdx < 0 ||
            starIdx >= static_cast<int>(posStars.size()))
            continue;

        double dist = std::numeric_limits<double>::max();
        if (raCol >= 0 && deCol >= 0 && raCol < values.size() &&
            deCol < values.size()) {
            bool   okr, okd;
            double gra = values[raCol].trimmed().remove('"').toDouble(&okr);
            double gde = values[deCol].trimmed().remove('"').toDouble(&okd);
            if (okr && okd) {
                const auto &star = posStars[starIdx];
                double      dRa  = (gra - star->getRa()) *
                                   std::cos(star->getDec() * M_PI / 180.0);
                double      dDe  = gde - star->getDec();
                dist             = std::sqrt(dRa * dRa + dDe * dDe);
            }
        }

        auto it = best.find(starIdx);
        if (it == best.end() || dist < it->dist)
            best[starIdx] = Cand{values, dist};
    }

    int updatedCount = 0;
    for (auto it = best.cbegin(); it != best.cend(); ++it) {
        const auto &star = posStars[it.key()];
        if (applyGaiaRow(star, colIndex, it->values, /*setSourceId=*/true)) {
            modified.push_back(star);
            updatedCount++;
        }
    }

    LOG_INFO("Gaia",
             QString("Positional path matched %1 stars").arg(updatedCount));
    return updatedCount;
}

// ============================================================================
// GaiaRefreshTask Implementation
// ============================================================================

GaiaRefreshTask::GaiaRefreshTask(ApplicationController* controller,
                                 const QString& projectId, bool pendingOnly,
                                 QObject* parent)
    : BackgroundTask(parent)
    , _controller(controller)
    , _projectId(projectId)
    , _pendingOnly(pendingOnly)
{
}

void GaiaRefreshTask::execute()
{
    LOG_SET_THREAD_NAME("GaiaRefresh");
    DatabaseManager* db = _controller ? _controller->databaseManager() : nullptr;
    if (!db) {
        emit finished(false, "Gaia: no database");
        return;
    }

    const auto rows = db->loadGaiaRows(_projectId, _pendingOnly);
    if (rows.empty()) {
        emit finished(true, QString("Gaia: all stars already use %1").arg(Gaia::label()));
        return;
    }
    LOG_INFO("Gaia", QString("Refreshing %1 star(s) from %2").arg(rows.size()).arg(Gaia::label()));

    QNetworkAccessManager nam;
    CdsTap::Request       req(300000);
    // The archive queues anonymous jobs; a whole refresh is worth waiting for.
    req.maxAttempts = 8;

    // Small enough that progress shows and a failure costs little.
    constexpr int kBatch = 2000;
    int nUpdated = 0, nNewId = 0, nNoCounterpart = 0;
    QString lastError;

    for (size_t start = 0; start < rows.size(); start += kBatch) {
        const size_t end = std::min(rows.size(), start + kBatch);
        emit progress(QString("Gaia: %1 refresh %2-%3 of %4...")
                          .arg(Gaia::label())
                          .arg(start + 1)
                          .arg(end)
                          .arg(rows.size()));

        // Stars written after the switch already hold a DR4 id (marked DR4,
        // or with their DR3 id beside it); only the others go through the
        // DR3 -> DR4 crossmatch.
        QStringList toResolve;
        QHash<QString, Gaia::Resolved> resolved;
        for (size_t i = start; i < end; ++i) {
            const auto& s = *rows[i].star;
            const QString id = Gaia::bareId(s.getSourceId());
            if (id.isEmpty()) continue;
            if (s.getGaiaRelease() == Gaia::release() || !s.getSourceIdDr3().isEmpty())
                resolved.insert(id, {id, Gaia::bareId(s.getSourceIdDr3())});
            else
                toResolve << id;
        }
        CdsTap::Response r = Gaia::resolveIds(&nam, toResolve, resolved, req);
        if (!r.ok()) {
            lastError = r.error;
            if (r.cancelled) break;
            continue;
        }
        QStringList dr4Ids;
        for (const auto& res : std::as_const(resolved)) dr4Ids << res.dr4;
        QHash<QString, Gaia::Record> records;
        r = Gaia::fetchRecords(&nam, dr4Ids, records, req);
        if (!r.ok()) {
            lastError = r.error;
            if (r.cancelled) break;
            continue;
        }

        std::vector<std::shared_ptr<Star>> changed;
        QHash<QString, QStringList> changedByProject;
        for (size_t i = start; i < end; ++i) {
            const auto& star = rows[i].star;
            const QString id = Gaia::bareId(star->getSourceId());
            if (!resolved.contains(id)) continue;
            const Gaia::Resolved res = resolved.value(id);
            bool touched = false;
            if (records.contains(res.dr4)) {
                Gaia::Record rec = records.value(res.dr4);
                rec.dr3SourceId = res.dr3;
                if (res.dr4 != id) ++nNewId;
                touched = Gaia::applyRecord(*star, rec, /*overwrite=*/true);
            } else if (star->getGaiaRelease().isEmpty()) {
                // No DR4 source: the row keeps its DR3 values, now labelled
                // as such, so the automatic refresh does not ask again.
                star->setGaiaRelease(Gaia::previousRelease());
                ++nNoCounterpart;
                touched = true;
            }
            if (touched) {
                changed.push_back(star);
                changedByProject[rows[i].projectId] << star->getId();
            }
        }
        if (changed.empty()) continue;
        if (!db->updateGaiaColumns(changed)) {
            lastError = QStringLiteral("database write failed");
            continue;
        }
        nUpdated += int(changed.size());

        QMetaObject::invokeMethod(
            _controller,
            [controller = _controller, changedByProject]() {
                for (auto it = changedByProject.cbegin(); it != changedByProject.cend(); ++it)
                    controller->reloadStarsInPlace(it.key(), it.value());
            },
            Qt::QueuedConnection);
    }

    QString msg = QString("Gaia: %1 star(s) updated from %2").arg(nUpdated).arg(Gaia::label());
    if (nNewId > 0) msg += QString(", %1 with a new source id").arg(nNewId);
    if (nNoCounterpart > 0)
        msg += QString(", %1 without a %2 counterpart").arg(nNoCounterpart).arg(Gaia::release());
    if (!lastError.isEmpty()) {
        LOG_WARNING("Gaia", QString("Refresh incomplete: %1").arg(lastError));
        msg += QString(" (incomplete: %1)").arg(lastError);
    }
    LOG_INFO("Gaia", msg);
    emit finished(lastError.isEmpty() || nUpdated > 0, msg);
}

// ============================================================================
// SimbadQueryTask Implementation
// ============================================================================

SimbadQueryTask::SimbadQueryTask(ImportStagingArea* staging,
                                 const QString& projectId,
                                 ApplicationController* controller,
                                 QObject* parent)
    : BackgroundTask(parent)
    , _stagingArea(staging)
    , _projectId(projectId)
    , _controller(controller)
{
    if (_stagingArea)
        _stars = _stagingArea->allStars();
}

SimbadQueryTask::SimbadQueryTask(std::vector<std::shared_ptr<Star>> stars,
                                 const QString& projectId,
                                 ApplicationController* controller,
                                 QObject* parent)
    : BackgroundTask(parent)
    , _stars(std::move(stars))
    , _stagingArea(nullptr)
    , _projectId(projectId)
    , _controller(controller)
{
}

QString SimbadQueryTask::generateSimbadScript()
{
    QString script = "format object f1 \"start %IDLIST(Gaia DR3)\\n\"+\n";
    script += "\"%BIBCODELIST\"\n";
    
    int validStars = 0;
    // SIMBAD names Gaia sources by their DR3 id (Gaia::simbadIdent); the
    // replies are matched back the same way.
    for (const auto& star : _stars) {
        const QString ident = Gaia::simbadIdent(*star);
        if (!ident.isEmpty()) {
            script += QString("query id %1\n").arg(ident);
            validStars++;
        } else if (!star->getAlias().isEmpty()) {
            script += QString("query id %1\n").arg(star->getAlias());
            validStars++;
        }
    }
    
    return validStars > 0 ? script : QString();
}

QMap<QString, QStringList> SimbadQueryTask::parseSimbadResponse(const QString& response)
{
    QMap<QString, QStringList> bibcodesMap;
    QStringList lines = response.split('\n');
    
    QString currentStar;
    QStringList currentBibcodes;
    
    for (const QString& line : lines) {
        QString trimmedLine = line.trimmed();
        
        if (trimmedLine.startsWith("start ")) {
            if (!currentStar.isEmpty() && !currentBibcodes.isEmpty()) {
                bibcodesMap[currentStar] = currentBibcodes;
            }
            
            QString starId = trimmedLine.mid(6).trimmed();
            
            QRegularExpression re("(\\d{10,})");
            QRegularExpressionMatch match = re.match(starId);
            if (match.hasMatch()) {
                currentStar = match.captured(1);
            } else {
                currentStar = starId;
            }
            
            currentBibcodes.clear();
        } else if (!trimmedLine.isEmpty() && 
                   !trimmedLine.startsWith("::") && 
                   !trimmedLine.startsWith("#") &&
                   trimmedLine.length() >= 15 &&
                   !currentStar.isEmpty()) {
            QString yearStr = trimmedLine.left(4);
            bool yearOk;
            int year = yearStr.toInt(&yearOk);
            if (yearOk && year >= 1800 && year <= 2100) {
                currentBibcodes.append(trimmedLine);
            }
        }
    }
    
    if (!currentStar.isEmpty() && !currentBibcodes.isEmpty()) {
        bibcodesMap[currentStar] = currentBibcodes;
    }
    
    return bibcodesMap;
}

void SimbadQueryTask::execute()
{
    LOG_SET_THREAD_NAME("SimbadQuery");
    LOG_INFO("SIMBAD", "Starting SIMBAD bibliography query task");
    
    _networkManager = new QNetworkAccessManager();
    
    emit progress("SIMBAD: Generating query script...");
    
    QString script = generateSimbadScript();
    if (script.isEmpty()) {
        LOG_INFO("SIMBAD", "No stars with valid IDs to query");
        emit finished(true, "SIMBAD: No stars with valid IDs to query");
        _networkManager->deleteLater();
        return;
    }
    
    LOG_DEBUG("SIMBAD", QString("Generated script for %1 stars").arg(_stars.size()));
    
    emit progress(QString("SIMBAD: Querying bibliography for %1 stars...").arg(_stars.size()));
    
    // CDS first, the CfA mirror when CDS is down.
    CdsTap::Request simbadReq(300000);
    simbadReq.maxAttempts = 3;
    const CdsTap::Response simbadResp =
        CdsTap::postSimbadScript(_networkManager, script, simbadReq);

    if (!simbadResp.ok()) {
        LOG_ERROR("SIMBAD", QString("No SIMBAD mirror answered: %1").arg(simbadResp.error));
        emit finished(false, QString("SIMBAD: %1").arg(simbadResp.error));
        _networkManager->deleteLater();
        return;
    }

    emit progress("SIMBAD: Parsing response...");

    QString response = QString::fromUtf8(simbadResp.body);
    LOG_INFO("SIMBAD", QString("Answered by %1").arg(simbadResp.url));
    
    LOG_DEBUG("SIMBAD", QString("Received response: %1 bytes").arg(response.size()));
    
    QMap<QString, QStringList> bibcodes = parseSimbadResponse(response);
    
    LOG_DEBUG("SIMBAD", QString("Parsed bibliography for %1 stars").arg(bibcodes.size()));
    
    int updatedCount = 0;
    std::vector<std::shared_ptr<Star>> starsToSave;
    
    for (auto& star : _stars) {
        const QString sourceId = Gaia::dr3IdOf(*star);
        if (!sourceId.isEmpty() && bibcodes.contains(sourceId)) {
            const QStringList& starBibcodes = bibcodes[sourceId];
            bool updated = false;
            for (const QString& bibcode : starBibcodes) {
                if (!star->getBibcodes().empty()) {
                    bool found = false;
                    for (const auto& existing : star->getBibcodes()) {
                        if (existing == bibcode) {
                            found = true;
                            break;
                        }
                    }
                    if (!found) {
                        star->addBibcode(bibcode);
                        updated = true;
                    }
                } else {
                    star->addBibcode(bibcode);
                    updated = true;
                }
            }
            if (updated) {
                updatedCount++;
                starsToSave.push_back(star);
            }
        }
    }
    
    if (_stagingArea) {
        for (const auto& star : starsToSave)
            _stagingArea->markStarDirty(star->getId());
        LOG_INFO("SIMBAD", QString("Marked %1 stars dirty").arg(starsToSave.size()));
    } else {
        // Legacy: save directly
        if (!starsToSave.empty() && _controller) {
            emit progress(QString("SIMBAD: Saving %1 updated stars...").arg(starsToSave.size()));
            QMetaObject::invokeMethod(_controller, [this, starsToSave]() {
                auto project = _controller->getCurrentProject();
                if (project)
                    _controller->saveStarsToProject(project, starsToSave);
            }, Qt::QueuedConnection);
        }
    }
    
    LOG_INFO("SIMBAD", QString("Task complete: Added bibcodes for %1 stars").arg(updatedCount));
    emit finished(true, QString("SIMBAD: Added bibliography codes for %1 stars").arg(updatedCount));
    _networkManager->deleteLater();
}

// ============================================================================
// SpectraImportTask Implementation
// ============================================================================

SpectraImportTask::SpectraImportTask(std::vector<SpectrumImportEntry> entries,
                                     const QString& projectId,
                                     ApplicationController* controller,
                                     QObject* parent)
    : BackgroundTask(parent)
    , _entries(std::move(entries))
    , _projectId(projectId)
    , _controller(controller)
{
}

void SpectraImportTask::setAutoDetectInstrument(
    bool enabled, std::vector<std::shared_ptr<Instrument>> instruments)
{
    _autoDetectInstrument = enabled;
    _instruments = std::move(instruments);
}

void SpectraImportTask::execute()
{
    LOG_SET_THREAD_NAME("SpectraImport");
    LOG_INFO("SpectraImport", QString("Starting spectra import task with %1 entries").arg(_entries.size()));

    const int total = static_cast<int>(_entries.size());
    std::atomic<int> imported{0};
    std::atomic<int> failed{0};

    auto& registry = SpectrumReaderRegistry::instance();

    // ── Phase 1: Parallel spectrum reading (I/O bound) ──────────
    // (unchanged from original)

    struct ReadSlot {
        std::shared_ptr<Spectrum> spectrum;
        int entryIndex;
    };

    std::vector<int> workIndices;
    workIndices.reserve(total);
    for (int i = 0; i < total; ++i) {
        const auto& entry = _entries[i];
        if (!entry.matchedStar || !QFile::exists(entry.spectrumFile)) {
            failed.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        workIndices.push_back(i);
    }

    const int workCount = static_cast<int>(workIndices.size());
    std::vector<std::shared_ptr<Spectrum>> readResults(total);

    emit progress(QString("Spectra Import: Reading %1 files...").arg(workCount));

    auto readFunc = [&](int idx) {
        const auto& entry = _entries[idx];

        auto reader = registry.getReaderForFile(entry.spectrumFile);
        if (!reader) {
            failed.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        std::shared_ptr<SpectrumReader> localReader = reader;
        if (auto asciiReader = std::dynamic_pointer_cast<AsciiSpectrumReader>(reader)) {
            auto threadLocalReader = std::make_shared<AsciiSpectrumReader>();
            SpectrumMetadata meta;
            meta.filepath = entry.spectrumFile;
            if (entry.mjd.has_value()) meta.mjd = entry.mjd.value();
            if (entry.bjd.has_value()) meta.bjd = entry.bjd.value();
            if (entry.exposureTime.has_value()) meta.exposureTime = entry.exposureTime.value();
            if (entry.instrument.has_value()) meta.instrument = entry.instrument.value();
            threadLocalReader->setExternalMetadata(meta);
            localReader = threadLocalReader;
        }

        SpectrumReadResult readResult = localReader->readSpectrum(entry.spectrumFile);
        if (!readResult.success) {
            failed.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        // The reader knows the frame of pipelines that correct it themselves
        // (HERMES); the import table can only add to that, not clear it.
        readResult.spectrum->setBarycentricallyCorrected(
            entry.isBarycentricallyCorrected ||
            readResult.spectrum->isBarycentricallyCorrected());

        Time t = readResult.spectrum->time();
        bool changed = false;
        if (entry.mjd.has_value() && t.mjdOr(0.0) == 0.0) {
            t.setMJD(entry.mjd.value());
            changed = true;
        }
        if (entry.bjd.has_value() && t.bjdOr(0.0) == 0.0) {
            t.setBJD(entry.bjd.value());
            changed = true;
        }
        if (entry.exposureTime.has_value() && !t.hasExposureTime()) {
            t.setExposureTime(entry.exposureTime.value());
            changed = true;
        }
        if (changed)
            readResult.spectrum->setTime(t);
        if (entry.instrument.has_value() && readResult.spectrum->getInstrument().isEmpty()) {
            readResult.spectrum->setInstrument(entry.instrument.value());
        }

        auto wl = readResult.spectrum->getWavelengths();
        if (wl.size() >= 2) {
            QString hint  = readResult.spectrum->getInstrument();
            auto    match = matchSpectrumToInstrument(
                _instruments, hint, wl);

            static constexpr double kMinConfidence = 0.25;
            if (match.instrument && match.confidence >= kMinConfidence) {
                readResult.spectrum->setInstrument(match.displayString);
                readResult.spectrum->setInstrumentId(match.instrument->getId());
                readResult.spectrum->setModeKey(match.modeKey);
            }
        }

        readResults[idx] = readResult.spectrum;
    };

    auto future = QtConcurrent::map(workIndices, readFunc);

    while (!future.isFinished()) {
        QThread::msleep(250);
        int readSoFar = 0;
        for (int idx : workIndices) {
            if (readResults[idx]) readSoFar++;
        }
        int pct = workCount > 0 ? (readSoFar * 100 / workCount) : 0;
        emit progress(QString("Spectra Import: Reading files %1%...").arg(pct));
    }
    future.waitForFinished();

    // ── Phase 2: In-memory linking + staging or DB save ─────────

    emit progress("Spectra Import: Processing results...");

    struct SaveEntry {
        std::shared_ptr<Star> star;
        std::shared_ptr<Spectrum> spectrum;
    };
    std::vector<SaveEntry> toSave;
    toSave.reserve(workCount);

    for (int idx : workIndices) {
        if (readResults[idx]) {
            const auto& entry = _entries[idx];
            // Always do in-memory linking
            entry.matchedStar->addSpectrum(readResults[idx]);
            toSave.push_back({entry.matchedStar, readResults[idx]});
        }
    }

    if (_stagingArea) {
        for (const auto& entry : toSave) {
            // Ensure spectrum has a UUID before tracking
            if (entry.spectrum->getId().isEmpty())
                entry.spectrum->setId(QUuid::createUuid().toString(QUuid::WithoutBraces));
            _stagingArea->markSpectrumNew(entry.spectrum->getId());
        }
    
        int totalImported = static_cast<int>(toSave.size());
        int totalFailed = total - totalImported;
    
        LOG_INFO("SpectraImport", QString("Staged %1 spectra (%2 failed)")
                 .arg(totalImported).arg(totalFailed));
    
        emit importComplete(totalImported, totalFailed);
        emit finished(true, QString("Spectra Import: %1 staged, %2 failed")
                      .arg(totalImported).arg(totalFailed));
    } else {
        // ── Legacy mode: direct DB writes (original behavior) ───
        emit progress("Spectra Import: Saving to database...");

        const int batchSize = 50;
        int saved = 0;

        for (size_t batchStart = 0; batchStart < toSave.size(); batchStart += batchSize) {
            size_t batchEnd = std::min(batchStart + batchSize, toSave.size());

            std::vector<SaveEntry> batch(toSave.begin() + batchStart,
                                          toSave.begin() + batchEnd);
            QString projectId = _projectId;

            QMetaObject::invokeMethod(_controller, [this, batch, projectId]() {
                for (const auto& entry : batch) {
                    _controller->saveSpectrumToProject(projectId, entry.star->getId(), entry.spectrum);
                }
            }, Qt::BlockingQueuedConnection);

            saved += static_cast<int>(batch.size());
            int pct = toSave.size() > 0 ? (saved * 100 / static_cast<int>(toSave.size())) : 100;
            emit progress(QString("Spectra Import: Saving %1/%2 (%3%)")
                         .arg(saved).arg(toSave.size()).arg(pct));
        }

        int totalImported = static_cast<int>(toSave.size());
        int totalFailed = total - totalImported;

        LOG_INFO("SpectraImport", QString("Import complete: %1 imported, %2 failed")
                 .arg(totalImported).arg(totalFailed));

        emit importComplete(totalImported, totalFailed);
        emit finished(true, QString("Spectra Import: %1 imported, %2 failed")
                      .arg(totalImported).arg(totalFailed));
    }
}




// ════════════════════════════════════════════════════════════════
// GaelFitImportTask
// ════════════════════════════════════════════════════════════════

GaelFitImportTask::GaelFitImportTask(
    std::vector<GaelFitImportEntry> entries,
    ApplicationController* controller,
    QObject* parent)
    : BackgroundTask(parent)
    , _entries(std::move(entries))
    , _controller(controller)
{}

void GaelFitImportTask::execute()
{
    LOG_SET_THREAD_NAME("GaelFitImport");

    const int total = static_cast<int>(_entries.size());
    if (total == 0) {
        emit importComplete(0, 0);
        emit finished(true, "GAEL Fit Import: nothing to do");
        return;
    }

    emit progress(QString("Loading plotdata for %1 fits...").arg(total));

    // ── Phase 1: PARALLEL plotdata loading ──────────────────────
    // Each entry has its own unique `fit` shared_ptr (created in
    // SpectralFitImportPage::importGaelFits), so writing into
    // entry.fit->modelWavelengths etc. from different threads is
    // race-free as long as no two entries share a fit.
    //
    // entry.spectrum may be shared between entries, but we never
    // touch it here - only in Phase 2 (sequential).

    std::atomic<int> loadedCount{0};
    std::atomic<int> loadFailed{0};

    auto loadFn = [&loadedCount, &loadFailed](GaelFitImportEntry& entry) {
        if (!entry.plotdataPath.isEmpty()) {
            std::vector<double>  wl, mf, rbf, rbs, spl;
            std::vector<uint8_t> ign;
            if (SpectralFitImportPage::loadPlotdata(
                    entry.plotdataPath, wl, mf, rbf, rbs, spl, ign))
            {
                entry.fit->modelWavelengths = std::move(wl);
                entry.fit->modelFluxes      = std::move(mf);
                entry.fit->rebinnedFluxes   = std::move(rbf);
                entry.fit->rebinnedSigmas   = std::move(rbs);
                entry.fit->modelSplines     = std::move(spl);
                entry.fit->modelIgnore      = std::move(ign);
            } else {
                loadFailed.fetch_add(1, std::memory_order_relaxed);
            }
        }
        loadedCount.fetch_add(1, std::memory_order_relaxed);
    };

    auto future = QtConcurrent::map(_entries, loadFn);

    while (!future.isFinished()) {
        QThread::msleep(250);
        const int done = loadedCount.load(std::memory_order_relaxed);
        const int pct  = total > 0 ? (done * 100 / total) : 100;
        emit progress(QString("Loading plotdata: %1/%2 (%3%)")
                      .arg(done).arg(total).arg(pct));
    }
    future.waitForFinished();

    // ── Phase 2: SEQUENTIAL linking + staging/DB ────────────────
    // Anything that mutates shared objects (Spectrum::addSpectralFit,
    // staging area, DB) stays single-threaded.

    emit progress(QString("Processing %1 fits...").arg(total));

    int imported = 0;
    int failed   = loadFailed.load(std::memory_order_relaxed);

    if (_stagingArea) {
        auto *dbManager = _controller->databaseManager();

        // Stars whose DB spectra we've already pulled into the working set
        // during THIS task run (avoid reloading / clobbering).
        QSet<QString> materialized;

        for (int i = 0; i < total; ++i) {
            auto &entry = _entries[i];

            if (entry.fit->getId().isEmpty())
                entry.fit->setId(
                    QUuid::createUuid().toString(QUuid::WithoutBraces));

            // 1) Authoritative working-set star (the object commitAll
            // iterates).
            auto star = _stagingArea->getStar(entry.starId);
            if (!star) {
                LOG_WARNING("GaelFitImport",
                            QString("Star %1 not in working set; skipping fit")
                                .arg(entry.starId));
                failed++;
                continue;
            }

            // 2) Make sure the working star actually holds its spectra, MERGING
            //    DB spectra with any already in memory (don't drop staged
            //    ones).
            if (!materialized.contains(entry.starId)) {
                QSet<QString> have;
                for (const auto &sp : star->getSpectra())
                    if (sp)
                        have.insert(sp->getId());

                const auto dbSpectra = dbManager->loadSpectra(
                    entry.starId); // metadata + fit shells
                for (const auto &sp : dbSpectra)
                    if (sp && !have.contains(sp->getId()))
                        star->addSpectrum(sp);

                materialized.insert(entry.starId);
            }

            // 3) Find the target spectrum INSIDE the working star.
            std::shared_ptr<Spectrum> target;
            for (const auto &sp : star->getSpectra()) {
                if (sp && sp->getId() == entry.spectrumId) {
                    target = sp;
                    break;
                }
            }
            if (!target) {
                LOG_WARNING(
                    "GaelFitImport",
                    QString("Spectrum %1 not found on star %2; skipping fit")
                        .arg(entry.spectrumId, entry.starId));
                failed++;
                continue;
            }

            // 4) Attach the populated fit to the WORKING spectrum + register
            // it.
            target->addSpectralFit(entry.fit);
            _stagingArea->markFitNew(entry.fit->getId());
            _stagingArea->markStarDirty(entry.starId);
            imported++;

            if ((i & 1023) == 0)
                emit progress(QString("Staged %1/%2 fits").arg(i).arg(total));
        }

        emit importComplete(imported, failed);
        emit finished(
            true,
            QString("Staged %1 fits (%2 failed)").arg(imported).arg(failed));
    } else {
        // Legacy mode: direct DB writes (unchanged behavior)
        emit progress(QString("Saving %1 fits to database...").arg(total));
        auto* dbManager = _controller->databaseManager();

        for (int i = 0; i < total; ++i) {
            auto& entry = _entries[i];
            entry.spectrum->addSpectralFit(entry.fit);

            if (dbManager->saveSpectralFit(entry.starId, entry.spectrumId, entry.fit))
                imported++;
            else
                failed++;

            if ((i & 511) == 0)
                emit progress(QString("Saved %1/%2 fits").arg(i).arg(total));
        }

        emit importComplete(imported, failed);
        emit finished(failed == 0,
                      QString("Imported %1 fits (%2 failed)").arg(imported).arg(failed));
    }
}

// ════════════════════════════════════════════════════════════════
// IsisFitImportTask
// ════════════════════════════════════════════════════════════════

IsisFitImportTask::IsisFitImportTask(std::vector<IsisFitImportEntry> entries,
                                     ApplicationController          *controller,
                                     QObject                        *parent)
    : BackgroundTask(parent), _entries(std::move(entries)),
      _controller(controller) {}

void IsisFitImportTask::execute() {
    LOG_SET_THREAD_NAME("IsisFitImport");

    const int total = static_cast<int>(_entries.size());
    if (total == 0) {
        emit importComplete(0, 0);
        emit finished(true, "ISIS Fit Import: nothing to do");
        return;
    }

    emit progress(QString("Loading model data for %1 fits...").arg(total));

    // ── Phase 1: PARALLEL model-data loading ────────────────────
    // Each entry owns a unique `fit` shared_ptr (created in
    // SpectralFitImportPage::importIsisFits), so writing into
    // entry.fit->modelWavelengths etc. from different threads is
    // race-free as long as no two entries share a fit.
    //
    // entry.spectrum may be shared between entries, but we never
    // touch it here - only in Phase 2 (sequential).

    std::atomic<int> loadedCount{0};
    std::atomic<int> loadFailed{0};

    auto loadFn = [&loadedCount, &loadFailed](IsisFitImportEntry &entry) {
        if (!entry.modelDataPath.isEmpty()) {
            std::vector<double>  wl, mf, rbf, rbs, spl;
            std::vector<uint8_t> ign;
            if (SpectralFitImportPage::loadIsisModelData(
                    entry.modelDataPath, wl, mf, rbf, rbs, spl, ign)) {
                entry.fit->modelWavelengths = std::move(wl);
                entry.fit->modelFluxes      = std::move(mf);
                entry.fit->rebinnedFluxes   = std::move(rbf);
                entry.fit->rebinnedSigmas   = std::move(rbs);
                entry.fit->modelSplines     = std::move(spl);
                entry.fit->modelIgnore      = std::move(ign);
            } else {
                loadFailed.fetch_add(1, std::memory_order_relaxed);
            }
        }
        loadedCount.fetch_add(1, std::memory_order_relaxed);
    };

    auto future = QtConcurrent::map(_entries, loadFn);

    while (!future.isFinished()) {
        QThread::msleep(250);
        const int done = loadedCount.load(std::memory_order_relaxed);
        const int pct  = total > 0 ? (done * 100 / total) : 100;
        emit      progress(QString("Loading model data: %1/%2 (%3%)")
                               .arg(done)
                               .arg(total)
                               .arg(pct));
    }
    future.waitForFinished();

    // ── Phase 2: SEQUENTIAL linking + staging/DB ────────────────
    // Anything that mutates shared objects (Spectrum::addSpectralFit,
    // staging area, DB) stays single-threaded.

    emit progress(QString("Processing %1 fits...").arg(total));

    int imported = 0;
    int failed   = loadFailed.load(std::memory_order_relaxed);

    if (_stagingArea) {
        for (int i = 0; i < total; ++i) {
            auto &entry = _entries[i];
            if (entry.fit->getId().isEmpty())
                entry.fit->setId(
                    QUuid::createUuid().toString(QUuid::WithoutBraces));
            entry.spectrum->addSpectralFit(entry.fit);
            _stagingArea->markFitNew(entry.fit->getId());
            _stagingArea->markStarDirty(
                entry.starId); // ← NEW: refresh summary + star row
            imported++;

            if ((i & 1023) == 0) // every 1024
                emit progress(QString("Staged %1/%2 fits").arg(i).arg(total));
        }

        emit importComplete(imported, failed);
        emit finished(
            true,
            QString("Staged %1 fits (%2 failed)").arg(imported).arg(failed));
    } else {
        // Legacy mode: direct DB writes
        emit  progress(QString("Saving %1 fits to database...").arg(total));
        auto *dbManager = _controller->databaseManager();

        for (int i = 0; i < total; ++i) {
            auto &entry = _entries[i];
            if (entry.fit->getId().isEmpty())
                entry.fit->setId(
                    QUuid::createUuid().toString(QUuid::WithoutBraces));
            entry.spectrum->addSpectralFit(entry.fit);

            if (dbManager->saveSpectralFit(entry.starId, entry.spectrumId,
                                           entry.fit))
                imported++;
            else
                failed++;

            if ((i & 511) == 0)
                emit progress(QString("Saved %1/%2 fits").arg(i).arg(total));
        }

        emit importComplete(imported, failed);
        emit finished(
            failed == 0,
            QString("Imported %1 fits (%2 failed)").arg(imported).arg(failed));
    }
}

// ============================================================================
// RVExtractionTask Implementation
// ============================================================================

namespace {

/// Turn one parsed number into a stored timestamp.
///
/// Fixed-offset scales (JD↔MJD, BTJD/BKJD/Gaia TCB→BJD) the Time constructor
/// handles on its own. HJD is the one that needs the sky: it is undone to UTC
/// here, from the matched star's coordinates, because the database has no
/// heliocentric column and an unconverted HJD would sit in the MJD column up to
/// 8.3 minutes from the truth. The site is unknown at this point in the import -
/// instruments are assigned later - so the geocentre stands in, which costs at
/// most 21 ms. The BJD is deliberately left for the resolver that runs once the
/// point has an instrument, exactly as it is for an MJD column.
///
/// Returns an invalid-for-storage Time (no MJD) when the star carries no
/// coordinates and the scale is HJD; callers drop those rows rather than write
/// a heliocentric number into an MJD column.
Time timestampFor(double value, TimeScale scale,
                  const std::shared_ptr<Star>& star)
{
    Time t(value, scale);

    if (scale == TimeScale::HJD && star) {
        const double ra = star->getRa(), dec = star->getDec();
        if (!std::isnan(ra) && !std::isnan(dec))
            t.computeMJD(nullptr, ra, dec);
    }
    return t;
}

/// Whether `t` came out of timestampFor() with nothing storable in it.
bool isUnconvertibleHjd(const Time& t, TimeScale scale)
{
    return scale == TimeScale::HJD && !t.mjd().has_value();
}

/// The tabulated value restored to a full Julian date, or NaN when it cannot
/// be one. A reduced column ("HJD-2450000") that arrives without its offset
/// would otherwise be converted as though the leading digits were simply
/// absent, which lands the epoch millennia away; refusing the row is the only
/// honest option, since nothing in the number says what was subtracted.
double restoredEpoch(double value, double offset, TimeScale scale)
{
    const double v = value + offset;
    return Time::isPlausibleFor(v, scale)
               ? v : std::numeric_limits<double>::quiet_NaN();
}

} // namespace

RVExtractionTask::RVExtractionTask(
    std::vector<std::shared_ptr<Star>> stars,
    const QString& projectId,
    ApplicationController* controller,
    Mode mode,
    QObject* parent)
    : BackgroundTask(parent)
    , _stars(std::move(stars))
    , _projectId(projectId)
    , _controller(controller)
    , _mode(mode)
{
    switch (mode) {
        case FromFits:    _taskName = "RV Extraction (Fits)";    break;
        case FromFolders: _taskName = "RV Extraction (Folders)"; break;
        case FromTable:   _taskName = "RV Extraction (Table)";   break;
    }
}

RVExtractionTask* RVExtractionTask::createFromFits(
    std::vector<std::shared_ptr<Star>> stars,
    const QString& projectId,
    ApplicationController* controller,
    bool bestFitOnly,
    bool skipZeroRV,
    QObject* parent)
{
    auto* task = new RVExtractionTask(
        std::move(stars), projectId, controller, FromFits, parent);
    task->_bestFitOnly = bestFitOnly;
    task->_skipZeroRV = skipZeroRV;
    return task;
}

RVExtractionTask* RVExtractionTask::createFromFolders(
    std::vector<std::shared_ptr<Star>> stars,
    const QString& projectId,
    ApplicationController* controller,
    const FolderConfig& config,
    QObject* parent)
{
    auto* task = new RVExtractionTask(
        std::move(stars), projectId, controller, FromFolders, parent);
    task->_folderConfig = config;
    return task;
}

RVExtractionTask* RVExtractionTask::createFromTable(
    std::vector<std::shared_ptr<Star>> stars,
    const QString& projectId,
    ApplicationController* controller,
    const TableConfig& config,
    QObject* parent)
{
    auto* task = new RVExtractionTask(
        std::move(stars), projectId, controller, FromTable, parent);
    task->_tableConfig = config;
    return task;
}

void RVExtractionTask::buildStarLookupIndex()
{
    _sourceIdIndex.clear();
    _aliasIndex.clear();
    _coordIndex.clear();

    for (const auto& star : _stars) {
        QString sid = star->getSourceId().trimmed();
        if (!sid.isEmpty()) {
            _sourceIdIndex[sid] = star;
            _sourceIdIndex[StarMatching::normalizeSourceId(sid)] = star;
        }
        QString alias = star->getAlias();
        if (!alias.isEmpty()) {
            _aliasIndex[alias.trimmed().toLower()] = star;
            _aliasIndex[StarMatching::normalizeAlias(alias)] = star;
        }
    }

    // Only table mode matches on coordinates; skip the sort otherwise.
    if (_mode == FromTable && _tableConfig.idType == "coord")
        _coordIndex.build(_stars);
}

std::shared_ptr<Star> RVExtractionTask::findStarByIdentifier(
    const QString& id, const QString& idType) const
{
    QString clean = id.trimmed();
    if (clean.isEmpty()) return nullptr;

    if (idType == "source_id" || idType == "Gaia Source ID") {
        auto it = _sourceIdIndex.find(clean);
        if (it != _sourceIdIndex.end()) return it.value();
        QRegularExpression numRe("(\\d{10,})");
        QRegularExpressionMatch m = numRe.match(clean);
        if (m.hasMatch()) {
            it = _sourceIdIndex.find(m.captured(1));
            if (it != _sourceIdIndex.end()) return it.value();
        }
    } else if (idType == "alias" || idType == "Alias/Name") {
        auto it = _aliasIndex.find(clean.toLower());
        if (it != _aliasIndex.end()) return it.value();
        it = _aliasIndex.find(StarMatching::normalizeAlias(clean));
        if (it != _aliasIndex.end()) return it.value();
    } else if (idType == "ra_dec" || idType.startsWith("RA")) {
        QRegularExpression coordRe("([\\d.]+)[_+\\-\\s]([+\\-]?[\\d.]+)");
        QRegularExpressionMatch m = coordRe.match(clean);
        if (m.hasMatch()) {
            bool okRa, okDec;
            double ra  = m.captured(1).toDouble(&okRa);
            double dec = m.captured(2).toDouble(&okDec);
            if (okRa && okDec) {
                double bestDist = 5.0 / 3600.0;
                std::shared_ptr<Star> best;
                for (const auto& star : _stars) {
                    double dRa = (ra - star->getRa())
                                 * std::cos(star->getDec() * M_PI / 180.0);
                    double dDec = dec - star->getDec();
                    double dist = std::sqrt(dRa * dRa + dDec * dDec);
                    if (dist < bestDist) {
                        bestDist = dist;
                        best = star;
                    }
                }
                return best;
            }
        }
    }
    return nullptr;
}

void RVExtractionTask::execute()
{
    LOG_SET_THREAD_NAME("RVExtract");
    LOG_INFO("RVExtract", QString("Starting %1").arg(_taskName));

    buildStarLookupIndex();

    switch (_mode) {
        case FromFits:    executeFromFits();    break;
        case FromFolders: executeFromFolders(); break;
        case FromTable:   executeFromTable();   break;
    }
}

void RVExtractionTask::executeFromFits()
{
    emit progress("RV Extraction: Processing spectra and fits...");

    int totalPoints = 0;
    int starsWithRV = 0;
    int starsProcessed = 0;
    int total = static_cast<int>(_stars.size());

    int starsWithSpectra = 0, totalSpectra = 0, totalFits = 0;
    int fitsWithZeroRV = 0, fitsWithNonZeroRV = 0;
    int bestFitNull = 0, bestFitFound = 0;

    DatabaseManager *dbm = _controller->databaseManager();

    for (const auto &star : _stars) {
        if (++starsProcessed % 200 == 0)
            emit progress(QString("RV Extraction: %1/%2 stars...")
                              .arg(starsProcessed)
                              .arg(total));

        // Start with whatever is in memory (e.g. spectra added this session).
        auto spectra = star->getSpectra();

        // Pull existing DB spectra if this star isn't fully loaded.
        // Skip the query entirely for stars known to have none (shell summary).
        if (dbm && !star->hasSpectraLoaded() && star->getNSpectra() > 0) {
            std::unordered_set<QString> have;
            have.reserve(spectra.size());
            for (const auto &sp : spectra)
                have.insert(sp->getId());

            for (const auto &sp : dbm->loadSpectra(star->getId()))
                if (have.insert(sp->getId()).second) // dedup by id
                    star->addSpectrum(sp);

            spectra = star->getSpectra();
        }

        if (spectra.empty())
            continue;

            starsWithSpectra++;
        totalSpectra += static_cast<int>(spectra.size());

        auto curve = std::make_shared<RadialVelocityCurve>();
        curve->setId(QUuid::createUuid().toString(QUuid::WithoutBraces));

        for (const auto& spectrum : spectra) {
            auto fits = spectrum->getSpectralFits();
            if (fits.empty() && dbm) {
                fits = dbm->loadSpectralFits(spectrum->getId());
                for (const auto &f : fits)
                    spectrum->addSpectralFit(f);
            }

            totalFits += static_cast<int>(fits.size());

            // Shared id + systematic-error assignment; the systematic depends
            // only on the spectrum's instrument band, so it applies to both
            // components alike.
            auto finalizeRVPoint =
                [&](const std::shared_ptr<RadialVelocityPoint>& rvPt) {
                rvPt->setId(QUuid::createUuid().toString(QUuid::WithoutBraces));
                if (_systematicConfig.enabled) {
                    double sys = determineSystematicForSpectrum(spectrum);
                    if (sys > 0) {
                        rvPt->setRVErrorFormal(rvPt->getRVError());
                        rvPt->setRVErrorSystematic(sys);
                    }
                }
                curve->addRVPoint(rvPt);
            };

            if (_bestFitOnly) {
                std::shared_ptr<SpectralFit> best = spectrum->getBestFit();

                if (!best && !fits.empty()) {
                    double lowestErr = std::numeric_limits<double>::max();
                    for (const auto& f : fits) {
                        if (f->radialVelocityError >= 0 &&
                            f->radialVelocityError < lowestErr) {
                            lowestErr = f->radialVelocityError;
                            best = f;
                        }
                    }
                    if (!best) best = fits.front();
                }

                if (!best) { bestFitNull++; continue; }
                bestFitFound++;

                if (_skipZeroRV && std::abs(best->radialVelocity) < 1e-10) {
                    fitsWithZeroRV++;
                    continue;
                }
                fitsWithNonZeroRV++;

                for (int component = 1; component <= 2; ++component) {
                    if (component >= 2) {
                        if (!best->hasSecondRV()) break;
                        if (_skipZeroRV &&
                            std::abs(best->radialVelocity2) < 1e-10) break;
                    }
                    auto rvPt = RadialVelocityPoint::createFromSpectralFit(
                        best, spectrum, nullptr, component);
                    if (rvPt) finalizeRVPoint(rvPt);
                }
            } else {
                for (const auto& fit : fits) {
                    if (std::abs(fit->radialVelocity) < 1e-10) {
                        fitsWithZeroRV++;
                        if (_skipZeroRV) continue;
                    }
                    fitsWithNonZeroRV++;

                    for (int component = 1; component <= 2; ++component) {
                        if (component >= 2) {
                            if (!fit->hasSecondRV()) break;
                            if (_skipZeroRV &&
                                std::abs(fit->radialVelocity2) < 1e-10) break;
                        }
                        auto rvPt = RadialVelocityPoint::createFromSpectralFit(
                            fit, spectrum, nullptr, component);
                        if (rvPt) finalizeRVPoint(rvPt);
                    }
                }
            }
        }

        if (curve->getNumPoints() > 0) {
            RVExtractionResult result;
            result.starId = star->getId();
            result.curve = curve;
            _results.push_back(result);
            totalPoints += static_cast<int>(curve->getNumPoints());
            starsWithRV++;
        }
    }

    LOG_INFO("RVExtract", QString("Diagnostics: %1 stars with spectra, "
        "%2 total spectra, %3 total fits")
        .arg(starsWithSpectra).arg(totalSpectra).arg(totalFits));
    LOG_INFO("RVExtract", QString("Fits: %1 zero RV, %2 non-zero RV, "
        "bestFitFound=%3, bestFitNull=%4")
        .arg(fitsWithZeroRV).arg(fitsWithNonZeroRV)
        .arg(bestFitFound).arg(bestFitNull));

    emit progress(QString("RV Extraction: Linking %1 curves...")
        .arg(_results.size()));

    saveResultsToDatabase();

    LOG_INFO("RVExtract", QString("Complete: %1 RV points for %2 stars")
        .arg(totalPoints).arg(starsWithRV));

    emit extractionComplete(starsWithRV, totalPoints);
    emit finished(true, QString("RV Extraction: %1 points for %2 stars")
        .arg(totalPoints).arg(starsWithRV));
}

void RVExtractionTask::executeFromFolders()
{
    const auto& cfg = _folderConfig;

    QDir root(cfg.rootPath);
    QStringList subDirs = root.entryList(QDir::Dirs | QDir::NoDotAndDotDot);

    if (subDirs.isEmpty()) {
        emit finished(true, "RV Extraction: No subdirectories found.");
        return;
    }

    int matched = 0, unmatched = 0, totalPoints = 0;
    int total = subDirs.size();

    for (int i = 0; i < total; ++i) {
        if (i % 50 == 0) {
            emit progress(QString("RV Extraction: Scanning folder %1/%2...")
                .arg(i).arg(total));
        }

        QString dirName = subDirs[i];
        QDir sd(root.filePath(dirName));

        auto star = findStarByIdentifier(dirName, cfg.namingType);
        if (!star) { unmatched++; continue; }

        QStringList files = sd.entryList(
            {"*.csv", "*.txt", "*.dat", "*.tsv"}, QDir::Files);
        if (files.isEmpty()) { unmatched++; continue; }

        auto curve = std::make_shared<RadialVelocityCurve>();
        curve->setId(QUuid::createUuid().toString(QUuid::WithoutBraces));

        for (const QString& fileName : files) {
            QFile file(sd.filePath(fileName));
            if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
                continue;

            QTextStream in(&file);
            QStringList lines;
            while (!in.atEnd()) {
                QString line = in.readLine().trimmed();
                if (line.isEmpty() || line.startsWith('#')) continue;
                lines << line;
            }
            file.close();
            if (lines.isEmpty()) continue;

            QChar fileDelim = cfg.delimiter;
            if (fileDelim == '\0') {
                // Inline auto-detect
                int commas = lines.first().count(',');
                int tabs   = lines.first().count('\t');
                int semis  = lines.first().count(';');
                fileDelim = ',';
                if (tabs > commas)  fileDelim = '\t';
                if (semis > commas && semis > tabs) fileDelim = ';';
            }

            int startRow = cfg.hasHeader ? 1 : 0;

            for (int r = startRow; r < lines.size(); ++r) {
                QStringList fields;
                if (fileDelim == ' ')
                    fields = lines[r].split(QRegularExpression("\\s+"), Qt::SkipEmptyParts);
                else
                    fields = lines[r].split(fileDelim);

                if (cfg.timeCol >= fields.size() || cfg.rvCol >= fields.size())
                    continue;

                bool okTime = false, okRV = false;
                double time = StarMatching::parseNumber(fields[cfg.timeCol], &okTime);
                double rv   = StarMatching::parseNumber(fields[cfg.rvCol],   &okRV);
                if (!okTime || !okRV) continue;

                // Optional columns default rather than dropping the row.
                auto optional = [&fields](int col, double fallback) -> double {
                    if (col < 0 || col >= fields.size()) return fallback;
                    bool         ok = false;
                    const double v  = StarMatching::parseNumber(fields[col], &ok);
                    return (ok && v > 0.0) ? v : fallback;
                };
                const double rvErr  = optional(cfg.rvErrCol,  0.0);
                const double sysErr = optional(cfg.sysErrCol, 0.0);

                const double epoch =
                    restoredEpoch(time, cfg.epochOffset, cfg.timeScale);
                if (std::isnan(epoch)) {
                    LOG_WARNING("RVExtract",
                        QString("%1: %2 is not a %3 - the column is a reduced "
                                "Julian date and the epoch offset is unset; "
                                "row skipped")
                            .arg(fileName)
                            .arg(time, 0, 'f', 4)
                            .arg(Time::scaleToString(cfg.timeScale)));
                    continue;
                }

                const Time stamp = timestampFor(epoch, cfg.timeScale, star);
                if (isUnconvertibleHjd(stamp, cfg.timeScale)) {
                    LOG_WARNING("RVExtract",
                        QString("%1: HJD timestamps need the star's "
                                "coordinates, and %2 has none - row skipped")
                            .arg(fileName, dirName));
                    continue;
                }

                auto rvPt = std::make_shared<RadialVelocityPoint>();
                rvPt->setId(QUuid::createUuid().toString(QUuid::WithoutBraces));

                rvPt->setTime(stamp);
                rvPt->setRV(rv);
                rvPt->setRVErrorFormal(rvErr);
                rvPt->setRVErrorSystematic(sysErr);
                rvPt->setSource(fileName);

                curve->addRVPoint(rvPt);
            }
        }

        if (curve->getNumPoints() > 0) {
            RVExtractionResult result;
            result.starId = star->getId();
            result.curve = curve;
            _results.push_back(result);
            totalPoints += static_cast<int>(curve->getNumPoints());
            matched++;
        } else {
            unmatched++;
        }
    }

    emit progress(QString("RV Extraction: Saving %1 curves...").arg(matched));
    saveResultsToDatabase();

    LOG_INFO("RVExtract", QString("Folders: %1 matched (%2 pts), %3 unmatched")
        .arg(matched).arg(totalPoints).arg(unmatched));

    emit extractionComplete(matched, totalPoints);
    emit finished(true, QString("RV Extraction: %1 stars (%2 points), %3 unmatched")
        .arg(matched).arg(totalPoints).arg(unmatched));
}

void RVExtractionTask::executeFromTable()
{
    const auto& cfg = _tableConfig;
    const bool  byCoord = (cfg.idType == "coord");
    const int   nRows   = static_cast<int>(cfg.rows.size());

    DatabaseManager* dbm = _controller ? _controller->databaseManager() : nullptr;

    // ── Pass 1: resolve every row to a star ─────────────────────
    // Resolve first and group by star afterwards: one table can label the same
    // object several ways (an observing log with both "Alf Lac" and "unknown"
    // rows), and a star must end up with exactly one curve.
    QHash<QString, std::vector<int>>      rowsByStar;
    QHash<QString, std::shared_ptr<Star>> starById;
    QHash<QString, std::shared_ptr<Star>> resolveCache;  // row key → star (null = known miss)

    int           matchedRows = 0;
    int           unmatchedRows = 0;
    QStringList   unmatchedExamples;
    QSet<QString> unmatchedSeen;

    auto recordUnmatched = [&](const QString& label) {
        unmatchedRows++;
        if (label.isEmpty() || unmatchedSeen.contains(label)) return;
        unmatchedSeen.insert(label);
        if (unmatchedExamples.size() < 10)
            unmatchedExamples << label;
    };

    for (int i = 0; i < nRows; ++i) {
        if ((i + 1) % 500 == 0) {
            emit progress(QString("RV Extraction: matching row %1/%2...")
                .arg(i + 1).arg(nRows));
        }

        const QStringList& row = cfg.rows[i];
        QString            label;
        double             ra = 0.0, dec = 0.0;

        if (byCoord) {
            if (cfg.idCol < 0 || cfg.idCol >= row.size() ||
                cfg.decCol < 0 || cfg.decCol >= row.size()) {
                unmatchedRows++;
                continue;
            }
            bool okRa = false, okDec = false;
            ra  = StarMatching::parseNumber(row[cfg.idCol],  &okRa);
            dec = StarMatching::parseNumber(row[cfg.decCol], &okDec);
            if (!okRa || !okDec) {
                recordUnmatched(QString("%1 / %2")
                    .arg(row[cfg.idCol].trimmed(), row[cfg.decCol].trimmed()));
                continue;
            }
            label = QString("%1 %2").arg(ra, 0, 'f', 6).arg(dec, 0, 'f', 6);
        } else {
            if (cfg.idCol < 0 || cfg.idCol >= row.size()) {
                unmatchedRows++;
                continue;
            }
            label = row[cfg.idCol].trimmed();
            if (label.isEmpty()) {
                unmatchedRows++;
                continue;
            }
        }

        std::shared_ptr<Star> star;
        auto cached = resolveCache.constFind(label);
        if (cached != resolveCache.constEnd()) {
            star = cached.value();
        } else {
            star = byCoord
                 ? _coordIndex.nearest(ra, dec, cfg.matchToleranceArcsec)
                 : findStarByIdentifier(label, cfg.idType);
            resolveCache.insert(label, star);
        }

        if (!star) {
            recordUnmatched(label);
            continue;
        }

        matchedRows++;
        rowsByStar[star->getId()].push_back(i);
        starById[star->getId()] = star;
    }

    // ── Pass 2: build (or extend) one curve per star ────────────
    // An epoch already present with the same source and component is a
    // re-import of the same measurement, not a new one. Without the component
    // in the key an SB2 epoch (two rows, one per component) would collapse.
    auto epochKey = [](const QString& source, double time, int component) {
        return QString("%1@%2#%3")
            .arg(source).arg(qRound64(time * 1e6)).arg(component);
    };

    int matched = 0, totalPoints = 0, duplicateRows = 0;
    int processed = 0;
    const int totalStars = rowsByStar.size();

    // Why a matched row produced no point. Every one of these used to be a
    // silent `continue`, so an import that dropped every row looked identical
    // to one that had nothing to do.
    int         shortRows = 0, badTime = 0, badRV = 0, listMismatch = 0;
    QStringList skipExamples;
    auto recordSkip = [&](int rowIndex, const QString& why) {
        if (skipExamples.size() < 10)
            skipExamples << QString("data row %1: %2").arg(rowIndex + 1).arg(why);
    };

    for (auto it = rowsByStar.cbegin(); it != rowsByStar.cend(); ++it) {
        if (++processed % 200 == 0) {
            emit progress(QString("RV Extraction: %1/%2 stars...")
                .arg(processed).arg(totalStars));
        }

        const auto& star = starById[it.key()];
        if (!star) continue;

        // Existing curve: whatever is already in memory (staged earlier in
        // this wizard run), otherwise a single load for the stars the DB says
        // actually have points. Stars without RV data cost no query at all.
        auto curve = star->rvCurveIfLoaded();
        if (!curve && star->getRVNPoints() > 0) {
            curve = star->getRVCurve();
            if (!curve && dbm)
                curve = dbm->loadRadialVelocityCurve(star->getId());
        }

        const bool isNewCurve = !curve;
        if (isNewCurve) {
            curve = std::make_shared<RadialVelocityCurve>();
            curve->setId(astra::ids::rvCurveIdFor(star->getId()));
        }

        // Incoming timestamps are compared on whichever scale they end up
        // stored as, so a re-import of the same table finds its own rows: a
        // barycentric column keys on BJD, everything else - HJD included, since
        // it is converted below - keys on MJD.
        const bool keyOnBjd = Time::isBarycentric(cfg.timeScale);

        QSet<QString> existingEpochs;
        for (const auto& pt : curve->getRVPoints()) {
            if (!pt) continue;
            existingEpochs.insert(epochKey(
                pt->getSource(), keyOnBjd ? pt->getBJD() : pt->getMJD(),
                pt->getComponent()));
        }

        int added = 0;
        for (int ri : it.value()) {
            const QStringList& row = cfg.rows[ri];

            // Only the timestamp and the RV are mandatory. Everything else is
            // read if it is there and defaulted if it is not, so a table
            // without error or component columns still imports.
            auto cell = [&row](int col) -> QString {
                return (col >= 0 && col < row.size()) ? row[col] : QString();
            };

            if (cfg.timeCol >= row.size() || cfg.rvCol >= row.size()) {
                shortRows++;
                recordSkip(ri, QString("only %1 field(s), need at least %2")
                    .arg(row.size())
                    .arg(std::max(cfg.timeCol, cfg.rvCol) + 1));
                continue;
            }

            // A row is not necessarily one epoch: tables written per star hold
            // the whole series in each cell ("[2460922.48, 2460927.34]").
            const QStringList times = StarMatching::splitCellValues(row[cfg.timeCol]);
            const QStringList rvs   = StarMatching::splitCellValues(row[cfg.rvCol]);
            const QStringList errs  = StarMatching::splitCellValues(cell(cfg.rvErrCol));
            const QStringList syss  = StarMatching::splitCellValues(cell(cfg.sysErrCol));
            const QStringList comps = StarMatching::splitCellValues(cell(cfg.compCol));

            const int nEpochs = static_cast<int>(std::max(times.size(), rvs.size()));
            if (nEpochs == 0) {
                badTime++;
                recordSkip(ri, "timestamp and RV cells are empty");
                continue;
            }
            // Series must line up; a single value applies to every epoch.
            if ((times.size() != nEpochs && times.size() != 1) ||
                (rvs.size()   != nEpochs && rvs.size()   != 1)) {
                listMismatch++;
                recordSkip(ri, QString("%1 timestamp(s) but %2 RV value(s)")
                    .arg(times.size()).arg(rvs.size()));
                continue;
            }

            // Broadcast a one-element column across the series, and treat a
            // column that ran short as absent for the remaining epochs.
            auto elem = [](const QStringList& values, int k) -> QString {
                if (values.isEmpty()) return QString();
                if (values.size() == 1) return values.first();
                return (k < values.size()) ? values[k] : QString();
            };
            auto optional = [&](const QStringList& values, int k,
                                double fallback) -> double {
                bool         ok = false;
                const double v  = StarMatching::parseNumber(elem(values, k), &ok);
                return (ok && v > 0.0) ? v : fallback;
            };
            auto where = [&](int k) {
                return nEpochs > 1 ? QString("epoch %1: ").arg(k + 1) : QString();
            };

            for (int k = 0; k < nEpochs; ++k) {
                bool okTime = false, okRV = false;
                const double time = StarMatching::parseNumber(elem(times, k), &okTime);
                const double rv   = StarMatching::parseNumber(elem(rvs, k),   &okRV);
                if (!okTime) {
                    badTime++;
                    recordSkip(ri, where(k) + QString("timestamp '%1' is not a number")
                        .arg(elem(times, k).trimmed()));
                    continue;
                }
                if (!okRV) {
                    badRV++;
                    recordSkip(ri, where(k) + QString("RV '%1' is not a number")
                        .arg(elem(rvs, k).trimmed()));
                    continue;
                }

                // Unset or unreadable component: the epoch is the primary.
                int component = 1;
                {
                    bool         okComp = false;
                    const double c = StarMatching::parseNumber(elem(comps, k), &okComp);
                    if (okComp && qRound(c) == 2) component = 2;
                }

                const double epoch =
                    restoredEpoch(time, cfg.epochOffset, cfg.timeScale);
                if (std::isnan(epoch)) {
                    badTime++;
                    recordSkip(ri, where(k) + QString(
                        "'%1' is not a %2 - the column is a reduced Julian "
                        "date; set the epoch offset (usually 2450000)")
                            .arg(time, 0, 'f', 4)
                            .arg(Time::scaleToString(cfg.timeScale)));
                    continue;
                }

                const Time stamp = timestampFor(epoch, cfg.timeScale, star);
                if (isUnconvertibleHjd(stamp, cfg.timeScale)) {
                    badTime++;
                    recordSkip(ri, where(k) + "HJD timestamp needs the star's "
                                              "coordinates, which are missing");
                    continue;
                }

                const QString source = "table_import";
                const QString key    = epochKey(
                    source, keyOnBjd ? stamp.bjdOr(0.0) : stamp.mjdOr(0.0),
                    component);
                if (existingEpochs.contains(key)) {
                    duplicateRows++;
                    recordSkip(ri, where(k) + QString("epoch %1 already present "
                        "for this star").arg(time, 0, 'f', 6));
                    continue;
                }
                existingEpochs.insert(key);

                // Unset or unreadable error columns: 0, not a dropped epoch.
                const double rvErr  = optional(errs, k, 0.0);
                const double sysErr = optional(syss, k, 0.0);

                auto rvPt = std::make_shared<RadialVelocityPoint>();
                rvPt->setId(QUuid::createUuid().toString(QUuid::WithoutBraces));

                rvPt->setTime(stamp);
                rvPt->setRV(rv);
                rvPt->setRVErrorFormal(rvErr);
                rvPt->setRVErrorSystematic(sysErr);
                rvPt->setSource(source);
                rvPt->setComponent(component);

                curve->addRVPoint(rvPt);
                added++;
            }
        }

        if (added == 0)
            continue;   // nothing new for this star - leave its curve untouched

        RVExtractionResult result;
        result.starId = star->getId();
        result.curve  = curve;
        _results.push_back(result);
        totalPoints += added;
        matched++;
    }

    emit progress(QString("RV Extraction: Saving %1 curves...").arg(matched));
    saveResultsToDatabase();

    LOG_INFO("RVExtract",
        QString("Table import: %1 rows matched, %2 unmatched, %3 stars updated "
                "(%4 new points); skipped %5 short rows, %6 bad timestamps, "
                "%7 bad RVs, %8 duplicate epochs, %9 series length mismatches")
            .arg(matchedRows).arg(unmatchedRows).arg(matched).arg(totalPoints)
            .arg(shortRows).arg(badTime).arg(badRV).arg(duplicateRows)
            .arg(listMismatch));
    for (const QString& ex : skipExamples)
        LOG_INFO("RVExtract", QString("Table import skipped %1").arg(ex));

    emit matchReport(matchedRows, unmatchedRows, unmatchedExamples);
    emit rowSkipReport(shortRows, badTime, badRV, duplicateRows, listMismatch,
                       skipExamples);
    emit extractionComplete(matched, totalPoints);
    emit finished(true, QString("RV Extraction: %1 stars (%2 points), "
                                "%3 rows unmatched, %4 duplicate epochs skipped")
        .arg(matched).arg(totalPoints).arg(unmatchedRows).arg(duplicateRows));
}


void RVExtractionTask::saveResultsToDatabase()
{
    if (_results.empty()) return;

    if (_stagingArea) {
        QHash<QString, std::shared_ptr<Star>> canonicalStars;
        for (const auto& star : _stars)
            canonicalStars[star->getId()] = star;
    
        for (auto& result : _results) {
            auto canonical = canonicalStars.value(result.starId);
            if (!canonical) continue;
    
            auto& curve = result.curve;
            curve->setStarId(canonical->getId());
            curve->setLogP(curve->computeLogP());
    
            if (result.fit) {
                result.fit->setCurveId(curve->getId());
                result.fit->setBestFit(true);
                curve->addRVFit(result.fit);
            }
    
            canonical->setRVCurve(curve);
            canonical->updateRVMetricsFromCurve();
    
            _stagingArea->markRVCurveNew(curve->getId());
            _stagingArea->markStarDirty(canonical->getId());
        }
    
        LOG_INFO("RVExtract", QString("Staged %1 RV curves").arg(_results.size()));
        return;
    }


    // ── Legacy mode: direct DB writes (original behavior) ───────
    const int batchSize = 20;
    int totalResults = static_cast<int>(_results.size());

    for (int batchStart = 0; batchStart < totalResults; batchStart += batchSize) {
        int batchEnd = std::min(batchStart + batchSize, totalResults);
        int start = batchStart;
        int end = batchEnd;

        emit progress(QString("RV Extraction: Saving %1/%2...")
            .arg(batchEnd).arg(totalResults));

        QMetaObject::invokeMethod(_controller, [this, start, end]() {
            DatabaseManager* dbm = _controller->databaseManager();
            if (!dbm) return;

            auto project = _controller->getCurrentProject();
            if (!project) return;

            QHash<QString, std::shared_ptr<Star>> canonicalStars;
            for (const auto& star : project->getAllStars())
                canonicalStars[star->getId()] = star;

            for (int i = start; i < end; ++i) {
                auto& result = _results[i];

                auto canonical = canonicalStars.value(result.starId);
                if (!canonical) continue;

                auto& curve = result.curve;
                curve->setStarId(canonical->getId());

                if (!dbm->saveRadialVelocityCurve(curve, canonical->getId()))
                    continue;

                for (const auto& pt : curve->getRVPoints()) {
                    pt->setCurveId(curve->getId());
                    dbm->saveRadialVelocityPoint(pt, curve->getId());
                }

                if (result.fit) {
                    result.fit->setCurveId(curve->getId());
                    result.fit->setBestFit(true);
                    curve->addRVFit(result.fit);
                    dbm->saveRVFit(result.fit, curve->getId());
                }

                curve->setLogP(curve->computeLogP());
                canonical->setRVCurve(curve);
                canonical->updateRVMetricsFromCurve();
                // Curve, points and fit are saved above; the star's row takes
                // the new RV metrics. saveStar() would rewrite every spectrum
                // and lightcurve of the star, here on the GUI thread.
                dbm->updateStarRow(_projectId, canonical);
            }
        }, Qt::BlockingQueuedConnection);
    }

    LOG_INFO("RVExtract",
        QString("Saved %1 curves to database").arg(totalResults));
}

void RVExtractionTask::setSystematicConfig(
    const RVSystematicConfig& config,
    std::vector<std::shared_ptr<Instrument>> instruments)
{
    _systematicConfig = config;
    _instruments = std::move(instruments);
}

double RVExtractionTask::resolveResolutionForSpectrum(
    const std::shared_ptr<Spectrum>& spectrum) const
{
    QString instStr = spectrum->getInstrument();

    // Try instrument database lookup (expects "InstrumentName/ModeKey" format)
    if (!_instruments.empty() && !instStr.isEmpty() && instStr.contains('/')) {
        QString instName = instStr.section('/', 0, 0);
        QString modeKey  = instStr.section('/', 1);
        for (const auto& inst : _instruments) {
            if (inst->getName().compare(instName, Qt::CaseInsensitive) != 0)
                continue;
            const InstrumentMode* mode = inst->mode(modeKey);
            if (mode && mode->hasSpectralProperties()) {
                const auto& sp = mode->spectral();
                double centralWl = (sp.wavelengthMin + sp.wavelengthMax) / 2.0;
                double R = sp.resolution.at(centralWl);
                if (R > 0) return R;
            }
            break;
        }
    }

    // Fallback: estimate Nyquist resolution from spectral sampling
    if (spectrum->hasData()) {
        auto wl = spectrum->getWavelengths();
        if (wl.size() >= 2) {
            double wlMin = std::min(wl.front(), wl.back());
            double wlMax = std::max(wl.front(), wl.back());
            double central = (wlMin + wlMax) / 2.0;
            double dLambda = (wlMax - wlMin) / (static_cast<double>(wl.size()) - 1.0);
            if (dLambda > 0)
                return central / (2.0 * dLambda);
        }
    }

    return 0.0;
}

double RVExtractionTask::determineSystematicForSpectrum(
    const std::shared_ptr<Spectrum>& spectrum) const
{
    if (!_systematicConfig.enabled) return 0.0;

    // Check per-instrument/mode override first
    QString instStr = spectrum->getInstrument();
    if (!instStr.isEmpty()) {
        auto it = _systematicConfig.instrumentModeOverrides.find(instStr);
        if (it != _systematicConfig.instrumentModeOverrides.end())
            return it.value();
    }

    // Resolution-based lookup
    double R = resolveResolutionForSpectrum(spectrum);
    if (R > 0)
        return _systematicConfig.systematicForResolution(R);

    // Unknown resolution: conservative fallback to middle band
    if (_systematicConfig.resolutionBands.size() >= 2)
        return _systematicConfig.resolutionBands[1].systematicKmS;

    return 0.0;
}