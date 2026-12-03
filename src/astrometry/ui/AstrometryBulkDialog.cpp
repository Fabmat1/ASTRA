#include "astrometry/ui/AstrometryBulkDialog.h"

#include "app/DataChangeBus.h"
#include "app/ui/UiIcons.h"
#include "astrometry/AstrometryService.h"
#include "catalog/GaiaRelease.h"
#include "core/Star.h"
#include "db/AstrometryRepository.h"
#include "db/DatabaseManager.h"

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDateTime>
#include <QElapsedTimer>
#include <QFutureWatcher>
#include <QHBoxLayout>
#include <QLabel>
#include <QPointer>
#include <QProgressBar>
#include <QPushButton>
#include <QStandardItemModel>
#include <QTextBrowser>
#include <QVBoxLayout>
#include <QtConcurrent>

#include <cmath>

namespace astra::astrometry::ui {

namespace {

QString starLabel(const Star& s)
{
    if (!s.getAlias().isEmpty()) return s.getAlias();
    if (!s.getSourceId().isEmpty()) return Gaia::designation(s);
    return s.getJName();
}

// Report groups, in display order.
const QStringList& groupOrder()
{
    static const QStringList g = {
        QObject::tr("Orbit adopted (ΔBIC > 10)"),
        QObject::tr("Significant orbit, not adopted (ΔBIC > 10)"),
        QObject::tr("Weak orbit (0 < ΔBIC ≤ 10)"),
        QObject::tr("Single star preferred (ΔBIC ≤ 0)"),
        QObject::tr("No DR4 epoch astrometry"),
        QObject::tr("Too few transits"),
        QObject::tr("No Gaia id"),
        QObject::tr("Download failed"),
        QObject::tr("Search failed"),
        QObject::tr("Not saved"),
        QObject::tr("Cancelled"),
    };
    return g;
}

}  // namespace

AstrometryBulkDialog::AstrometryBulkDialog(DatabaseManager* dbm, QString projectId,
                                           std::vector<std::shared_ptr<Star>> all,
                                           std::vector<std::shared_ptr<Star>> filtered,
                                           std::vector<std::shared_ptr<Star>> selected, QWidget* parent)
    : QDialog(parent)
    , _dbm(dbm)
    , _projectId(std::move(projectId))
    , _all(std::move(all))
    , _filtered(std::move(filtered))
    , _selected(std::move(selected))
{
    setWindowTitle(tr("Calculate Astrometric Solutions"));
    for (const auto& s : _all)
        if (s) _byId.insert(s->getId(), s);

    auto* lay = new QVBoxLayout(this);
    auto* top = new QHBoxLayout;
    top->addWidget(new QLabel(tr("Stars:")));
    _scope = new QComboBox;
    _scope->addItem(tr("All project stars (%1)").arg(_all.size()), int(Scope::All));
    _scope->addItem(tr("Filtered stars (%1)").arg(_filtered.size()), int(Scope::Filtered));
    _scope->addItem(tr("Selected stars (%1)").arg(_selected.size()), int(Scope::Selected));
    if (auto* m = qobject_cast<QStandardItemModel*>(_scope->model())) {
        if (_filtered.empty()) m->item(1)->setEnabled(false);
        if (_selected.empty()) m->item(2)->setEnabled(false);
    }
    _scope->setCurrentIndex(!_selected.empty() ? 2 : !_filtered.empty() ? 1 : 0);
    top->addWidget(_scope, 1);
    top->addSpacing(12);
    top->addWidget(new QLabel(tr("Effort:")));
    _effort = new QComboBox;
    _effort->addItem(tr("Quick"), QStringLiteral("quick"));
    _effort->addItem(tr("Standard"), QStringLiteral("standard"));
    _effort->addItem(tr("Thorough"), QStringLiteral("thorough"));
    top->addWidget(_effort);
    lay->addLayout(top);

    _skipSearched = new QCheckBox(tr("Skip stars already searched"));
    _skipSearched->setChecked(true);
    _refetch = new QCheckBox(tr("Download stored epoch astrometry again"));
    _adopt = new QCheckBox(tr("Adopt significant orbits (ΔBIC > 10)"));
    _adopt->setChecked(true);
    _adopt->setToolTip(tr("Only for stars without an adopted orbit"));
    lay->addWidget(_skipSearched);
    lay->addWidget(_refetch);
    lay->addWidget(_adopt);

    _count = new QLabel;
    _count->setWordWrap(true);
    lay->addWidget(_count);

    auto* runRow = new QHBoxLayout;
    _progress = new QProgressBar;
    _progress->setTextVisible(true);
    _progress->hide();
    _runButton = new QPushButton(tr("Run"));
    _runButton->setDefault(true);
    UiIcons::apply(_runButton, UiIcons::Role::Run);
    _cancelButton = new QPushButton(tr("Cancel"));
    _cancelButton->setAutoDefault(false);
    UiIcons::apply(_cancelButton, UiIcons::Role::Stop);
    _cancelButton->hide();
    _closeButton = new QPushButton(tr("Close"));
    _closeButton->setAutoDefault(false);
    UiIcons::apply(_closeButton, UiIcons::Role::Dismiss);
    runRow->addWidget(_progress, 1);
    runRow->addWidget(_runButton);
    runRow->addWidget(_cancelButton);
    runRow->addWidget(_closeButton);
    lay->addLayout(runRow);
    _status = new QLabel;
    _status->setWordWrap(true);
    lay->addWidget(_status);

    _report = new QTextBrowser;
    _report->setOpenLinks(false);
    _report->setMinimumHeight(160);
    _report->hide();
    lay->addWidget(_report, 1);

    connect(_scope, &QComboBox::currentIndexChanged, this, &AstrometryBulkDialog::updateCount);
    connect(_skipSearched, &QCheckBox::toggled, this, &AstrometryBulkDialog::updateCount);
    connect(_refetch, &QCheckBox::toggled, this, &AstrometryBulkDialog::updateCount);
    connect(_runButton, &QPushButton::clicked, this, &AstrometryBulkDialog::run);
    connect(_cancelButton, &QPushButton::clicked, this, [this] {
        if (_cancel) _cancel->store(true);
        _status->setText(tr("Cancelling"));
    });
    connect(_closeButton, &QPushButton::clicked, this, &QDialog::reject);
    updateCount();
    resize(620, 560);
}

AstrometryBulkDialog::~AstrometryBulkDialog()
{
    if (_cancel) _cancel->store(true);
}

void AstrometryBulkDialog::reject()
{
    if (_running) {
        if (_cancel) _cancel->store(true);
        _status->setText(tr("Cancelling"));
        _closeWhenDone = true;
        return;   // closes once the run has stopped
    }
    QDialog::reject();
}

const std::vector<std::shared_ptr<Star>>& AstrometryBulkDialog::sample() const
{
    switch (Scope(_scope->currentData().toInt())) {
    case Scope::Filtered: return _filtered;
    case Scope::Selected: return _selected;
    default: return _all;
    }
}

void AstrometryBulkDialog::updateCount()
{
    if (_running) return;
    int search = 0, download = 0, searched = 0, noId = 0;
    for (const auto& s : sample()) {
        if (!s) continue;
        const StarAstrometrySummary& a = s->getAstrometrySummary();
        if (_skipSearched->isChecked() && std::isfinite(a.bestDeltaBic)) {
            ++searched;
            continue;
        }
        const bool stored = a.hasData();
        if (!stored && dr4SourceIdFor(*s).isEmpty()) {
            ++noId;
            continue;
        }
        ++search;
        if (!stored || _refetch->isChecked()) ++download;
    }
    QStringList parts{tr("%n star(s) to search", "", search), tr("%n to download", "", download)};
    if (searched > 0) parts << tr("%1 already searched").arg(searched);
    if (noId > 0) parts << tr("%1 without Gaia id").arg(noId);
    _count->setText(parts.join(QStringLiteral(", ")));
    _runButton->setEnabled(search > 0);
}

void AstrometryBulkDialog::setRunning(bool on)
{
    _running = on;
    _runButton->setVisible(!on);
    _cancelButton->setVisible(on);
    _closeButton->setEnabled(!on);
    _progress->setVisible(on);
    for (QWidget* w : std::initializer_list<QWidget*>{_scope, _effort, _skipSearched, _refetch, _adopt})
        w->setEnabled(!on);
}

void AstrometryBulkDialog::run()
{
    if (_running || !_dbm) return;
    _report->hide();
    _groups.clear();
    _stored = 0;
    setRunning(true);
    _status->setText(tr("Reading stars"));
    QApplication::processEvents();

    // Inputs are read here, on the thread that owns the stars and the database.
    std::vector<BulkInput> inputs;
    const auto& stars = sample();
    int k = 0;
    for (const auto& s : stars) {
        if (!s) continue;
        if (++k % 200 == 0) {
            _progress->setMaximum(int(stars.size()));
            _progress->setValue(k);
            QApplication::processEvents();
        }
        const StarAstrometrySummary& a = s->getAstrometrySummary();
        if (_skipSearched->isChecked() && std::isfinite(a.bestDeltaBic)) continue;
        BulkInput in;
        in.starId = s->getId();
        in.label = starLabel(*s);
        in.sourceId = dr4SourceIdFor(*s);
        if (a.hasData()) in.stored = _dbm->astrometry().epochsForStar(in.starId);
        in.fetch = !in.stored || _refetch->isChecked();
        if (in.fetch && in.sourceId.isEmpty()) {
            if (!in.stored) {
                _groups[groupOrder().at(6)] << in.label;
                continue;
            }
            in.fetch = false;
        }
        inputs.push_back(std::move(in));
    }
    if (inputs.empty()) {
        setRunning(false);
        onFinished();
        return;
    }

    BulkConfig cfg;
    cfg.mcmc = effortConfig(_effort->currentData().toString());
    cfg.mcmc.seed = static_cast<quint64>(QDateTime::currentMSecsSinceEpoch());
    cfg.batchSize = 5;
    cfg.parallelFetches = 4;

    _cancel = std::make_shared<std::atomic<bool>>(false);
    auto cancel = _cancel;
    QPointer<AstrometryBulkDialog> self(this);
    auto onStar = [self](BulkStarResult r) {
        QMetaObject::invokeMethod(
            qApp, [self, r] { if (self) self->onStarDone(r); }, Qt::QueuedConnection);
    };
    auto onProg = [self](const BulkProgress& p) {
        QMetaObject::invokeMethod(
            qApp, [self, p] { if (self) self->onProgress(p); }, Qt::QueuedConnection);
    };
    _status->setText(tr("Starting"));
    auto* watcher = new QFutureWatcher<void>(this);
    connect(watcher, &QFutureWatcher<void>::finished, this, [this, watcher] {
        watcher->deleteLater();
        // Results still queued behind this signal are stored first.
        QMetaObject::invokeMethod(this, [this] {
            setRunning(false);
            onFinished();
        }, Qt::QueuedConnection);
    });
    watcher->setFuture(QtConcurrent::run([inputs = std::move(inputs), cfg, onStar, onProg, cancel]() mutable {
        runBulkAstrometry(std::move(inputs), cfg, onStar, onProg, cancel.get());
    }));
}

QString AstrometryBulkDialog::verdict(const BulkStarResult& r, const BulkStoreOutcome& stored)
{
    using Status = BulkStarResult::Status;
    const QStringList& g = groupOrder();
    if (!stored.ok) return g.at(9);
    switch (r.status) {
    case Status::Fitted:
        if (!std::isfinite(stored.bestDeltaBic)) return g.at(8);
        if (!stored.adoptedFitId.isEmpty()) return g.at(0);
        if (stored.bestDeltaBic > 10.0) return g.at(1);
        if (stored.bestDeltaBic > 0.0) return g.at(2);
        return g.at(3);
    case Status::NoData: return g.at(4);
    case Status::TooFewTransits: return g.at(5);
    case Status::FetchFailed: return g.at(7);
    case Status::FitFailed: return g.at(8);
    case Status::Cancelled: break;
    }
    return g.at(10);
}

void AstrometryBulkDialog::onStarDone(const BulkStarResult& r)
{
    auto star = _byId.value(r.starId);
    BulkStoreOutcome out;
    if (star) {
        out = storeBulkResult(*_dbm, star.get(), r, _adopt->isChecked());
        if (r.fetched || r.status == BulkStarResult::Status::Fitted) {
            ++_stored;
            DataChangeBus::instance().postStarDataChanged(_projectId, r.starId, QStringLiteral("astrometry"));
        }
    } else {
        out.ok = false;   // deleted while the run went on
    }
    _groups[verdict(r, out)] << r.label;
}

void AstrometryBulkDialog::onProgress(const BulkProgress& p)
{
    const int total = p.toFetch + p.toFit;
    _progress->setMaximum(std::max(1, total));
    _progress->setValue(p.fetched + p.fitted);
    QStringList parts;
    if (p.toFetch > 0) parts << tr("downloaded %1 of %2").arg(p.fetched).arg(p.toFetch);
    parts << tr("searched %1 of %2").arg(p.fitted).arg(p.toFit);
    _status->setText(parts.join(QStringLiteral(", ")));
}

void AstrometryBulkDialog::onFinished()
{
    const bool cancelled = _cancel && _cancel->load();
    _cancel.reset();
    QString head = cancelled ? tr("Cancelled. ") : QString();
    head += tr("%n star(s) stored.", "", _stored);
    _status->setText(head);
    if (_stored > 0) emit solutionsStored();
    if (_closeWhenDone) {
        QDialog::reject();
        return;
    }
    showReport();
    updateCount();
}

void AstrometryBulkDialog::showReport()
{
    if (_groups.isEmpty()) {
        _report->hide();
        return;
    }
    QString html = QStringLiteral("<ul>");
    for (const QString& key : groupOrder()) {
        if (!_groups.contains(key)) continue;
        QStringList names = _groups.value(key);
        const int n = names.size();
        if (n > 25) {
            names = names.mid(0, 25);
            names << tr("and %1 more").arg(n - 25);
        }
        html += QStringLiteral("<li><b>%1</b> (%2): %3</li>")
                    .arg(key.toHtmlEscaped())
                    .arg(n)
                    .arg(names.join(QStringLiteral(", ")).toHtmlEscaped());
    }
    html += QStringLiteral("</ul>");
    _report->setHtml(html);
    _report->show();
}

}  // namespace astra::astrometry::ui
