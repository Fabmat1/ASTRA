#include "app/ui/ApplicationController.h"
#include "core/Project.h"
#include "core/Star.h"
#include "rv/RadialVelocity.h"
#include "db/DatabaseManager.h"
#include "db/StarLoaders.h"
#include "app/ui/ThemeManager.h"
#include "app/ui/BackgroundTaskManager.h"
#include "lightcurve/LightcurveFetchService.h"
#include "spectra/SpectrumFetchService.h"
#include "massfit/MassFitService.h"
#include "remote/RemoteBatchService.h"
#include "remote/RemoteFitService.h"
#include "remote/SshGridProvider.h"
#if ASTRA_WITH_SYNC
#include "app/DataChangeBus.h"
#include "sync/SyncService.h"
#endif
#include <algorithm>
#include <QApplication>
#include <QFile>
#include <QUuid>
#include <QDir>
#include <chrono>
#include "app/Logger.h"
#include "app/AppPaths.h"
#include "app/AppSettings.h"
#include "spectra/Spectrum.h"
#include "core/Instrument.h"

ApplicationController::ApplicationController(QObject *parent)
    : QObject(parent)
    , _currentProject(nullptr)
{
    auto startTime = std::chrono::high_resolution_clock::now();
    
    LOG_INFO("Controller", "Initializing ApplicationController");
    _databaseManager = std::make_unique<DatabaseManager>();
    _themeManager = std::make_unique<ThemeManager>(this);
    _backgroundTaskManager = std::make_unique<BackgroundTaskManager>(this);
    _settings = std::make_unique<AppSettings>(this);

    // Saving a periodogram applies the store limits; this catches limits
    // lowered in the settings and periodograms from before the store.
    _databaseManager->enforcePeriodogramStore(_settings->periodogramStoreMostViewed(),
                                              _settings->periodogramStoreMostRecent());

    // Grid base paths of the form ssh://<host>/<path> are served by this
    // provider from inside GAEL; local paths are untouched. Installed once
    // for the process, it dispatches per host itself.
    _gridProvider = astra::remote::SshGridProvider::install(*_settings);

    // Remote fitting needs the database (runs outlive dialogs and sessions)
    // and registers itself so any fit worker thread can reach it.
    _remoteFitService =
        std::make_unique<astra::remote::RemoteFitService>(_databaseManager.get(),
                                                          this);
    // Remote jobs do not stop when ASTRA does: pick up whatever an earlier
    // session left running, watch it to the end and store its result.
    _remoteFitService->reattachAll();
    // Batches of mass-fit work, the same way: watched from the start, their
    // results kept until the mass fit that asked for them is resumed.
    _remoteBatchService =
        std::make_unique<astra::remote::RemoteBatchService>(_databaseManager.get(),
                                                            this);
    _remoteBatchService->reattachAll();

    loadProjects();
    LOG_INFO("Controller", QString("Loaded %1 projects").arg(_projects.size()));

#if ASTRA_WITH_SYNC
    // Sync with the user's other machines. It does nothing to a database it
    // was not switched on for. Rows it changes behind the window's back are
    // reported, and the objects on screen are read again.
    if (_databaseManager->isOpen()) {
        _syncService = std::make_unique<astra::sync::SyncService>(
            AppPaths::root(), astra::sync::SyncService::defaultConfigDir(), this);
        connect(_syncService.get(), &astra::sync::SyncService::applied, this,
                &ApplicationController::onSyncApplied);
    }
#endif
    
    auto endTime = std::chrono::high_resolution_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(endTime - startTime);
    LOG_INFO("Controller", QString("ApplicationController initialized in %1 ms").arg(duration.count()));
}

ApplicationController::~ApplicationController()
{
    // The order matters. Remote work must be let go of before the mass
    // fitter tears down its workers: their cancel flag would otherwise read
    // as "stop these fits" and kill jobs meant to outlive this session. And
    // the mass fitter's workers must be gone before the remote services
    // they are blocked in are destroyed.
#if ASTRA_WITH_SYNC
    // First: it writes to the database on its own connection and reports to
    // objects that are about to go.
    _syncService.reset();
#endif
    if (_remoteBatchService) _remoteBatchService->shutdown();
    if (_remoteFitService)   _remoteFitService->beginShutdown();
    _massFitService.reset();
    _remoteBatchService.reset();
    _remoteFitService.reset();
}

LightcurveFetchService* ApplicationController::lightcurveFetchService()
{
    if (!_lightcurveFetchService)
        _lightcurveFetchService = std::make_unique<LightcurveFetchService>(this, this);
    return _lightcurveFetchService.get();
}

SpectrumFetchService* ApplicationController::spectrumFetchService()
{
    if (!_spectrumFetchService)
        _spectrumFetchService = std::make_unique<SpectrumFetchService>(this, this);
    return _spectrumFetchService.get();
}

MassFitService* ApplicationController::massFitService()
{
    if (!_massFitService)
        _massFitService = std::make_unique<MassFitService>(this, this);
    return _massFitService.get();
}

std::vector<std::shared_ptr<Project>> ApplicationController::getProjects() const
{
    return _projects;
}

std::shared_ptr<Project> ApplicationController::createProject(const QString& name, const QString& description, const QString& thumbnailPath)
{
    
    QString storedThumbnailPath;
    
    if (!thumbnailPath.isEmpty() && QFile::exists(thumbnailPath)) {
        QString mediaDir = AppPaths::media();
        QDir dir;
        if (!dir.exists(mediaDir)) {
            dir.mkpath(mediaDir);
        }
        
        QFileInfo originalFile(thumbnailPath);
        QString extension = originalFile.suffix();
        QString uniqueFileName = QUuid::createUuid().toString(QUuid::WithoutBraces);
        if (!extension.isEmpty()) {
            uniqueFileName += "." + extension;
        }
        
        storedThumbnailPath = QDir(mediaDir).filePath(uniqueFileName);
        
        if (!QFile::copy(thumbnailPath, storedThumbnailPath)) {
            qWarning() << "Failed to copy thumbnail from" << thumbnailPath << "to" << storedThumbnailPath;
            storedThumbnailPath.clear(); 
        }
    }

    LOG_INFO("Controller", QString("Creating project: %1").arg(name));
    auto project = std::make_shared<Project>(name, description, storedThumbnailPath);
    _projects.push_back(project);
    _databaseManager->saveProject(project);
    
    emit projectCreated(project->getId());
    LOG_INFO("Controller", QString("Project created with ID: %1").arg(project->getId()));
    return project;
}

std::shared_ptr<Project> ApplicationController::openProject(const QString& projectId)
{
    for (const auto& project : _projects) {
        if (project->getId() == projectId) {
            _currentProject = project;
            if (!project->starsLoaded()) {
                auto stars = _databaseManager->loadStars(projectId);
                
                attachStarLoaders(_databaseManager.get(), stars, projectId);
                project->setStars(std::move(stars), false);
            }
            emit projectOpened(projectId);
            return project;
        }
    }
    return nullptr;
}

void ApplicationController::updateProject(std::shared_ptr<Project> project)
{
    _databaseManager->updateProject(project);
}

void ApplicationController::closeProject()
{
    _currentProject = nullptr;
    emit projectClosed();
}

bool ApplicationController::deleteProject(const QString& projectId)
{
    LOG_INFO("Controller", QString("Deleting project: %1").arg(projectId));
    auto it = std::remove_if(_projects.begin(), _projects.end(),
        [&projectId](const std::shared_ptr<Project>& project) {
            return project->getId() == projectId;
        });
    if (it != _projects.end()) {
        _projects.erase(it, _projects.end());
        bool result = _databaseManager->deleteProject(projectId);
        emit projectDeleted(projectId);
        return true;
    }
    return false;
}

bool ApplicationController::saveStarsToProject(std::shared_ptr<Project> project, const std::vector<std::shared_ptr<Star>>& stars)
{
    if (!project) return false;
    LOG_INFO("Controller", QString("Saving %1 stars to project %2").arg(stars.size()).arg(project->getName()));

    // Stars new to the project were built in memory and carry none of the DB
    // hooks a loaded star has: no RV curve factory, so adding RV points to
    // them silently went nowhere until the project was reopened, and no
    // summary persist callback. Stars already in the project keep theirs.
    std::vector<std::shared_ptr<Star>> fresh;
    for (const auto& star : stars) {
        if (star && !project->findById(star->getId()))
            fresh.push_back(star);
        project->addStar(star);
    }

    // Save first: the RV curve factory writes a curve row that references the
    // star row.
    const bool ok = _databaseManager->saveStars(project->getId(), stars);
    if (!fresh.empty())
        attachStarLoaders(_databaseManager.get(), fresh, project->getId());
    return ok;
}

bool ApplicationController::deleteStarFromProject(std::shared_ptr<Project> project, std::shared_ptr<Star> star)
{
    if (!project || !star) return false;
    
    // Remove from database
    if (!_databaseManager->deleteStar(project->getId(), star->getId())) {
        return false;
    }
    
    // Remove from project
    project->removeStar(star);
    
    return true;
}

bool ApplicationController::deleteStarsFromProject(std::shared_ptr<Project> project, const std::vector<std::shared_ptr<Star>>& stars)
{
    if (!project || stars.empty()) return false;
    
    bool allSuccess = true;
    for (const auto& star : stars) {
        if (!deleteStarFromProject(project, star)) {
            allSuccess = false;
        }
    }
    
    return allSuccess;
}

void ApplicationController::loadProjects()
{
    _projects = _databaseManager->loadProjects();
}

bool ApplicationController::massFitActive() const
{
    return _massFitService && _massFitService->hasActiveRuns();
}

void ApplicationController::reloadStarsInPlace(const QString& projectId,
                                               const QStringList& starIds)
{
    const auto project = _currentProject;
    if (!project || project->getId() != projectId || !project->starsLoaded()) return;
    DataChangeBus& bus = DataChangeBus::instance();
    for (const QString& id : starIds) {
        auto star = project->findById(id);
        QString pid;
        if (star && _databaseManager->refreshStar(star, &pid) && pid == projectId)
            bus.postStarChanged(projectId, id);
    }
}

#if ASTRA_WITH_SYNC
void ApplicationController::onSyncApplied(const astra::sync::ApplyResult& result)
{
    DataChangeBus& bus = DataChangeBus::instance();

    if (result.instrumentsChanged || result.everything) _databaseManager->reloadInstruments();
    if (result.projectsChanged || result.everything) {
        loadProjects();
        bus.postProjectsChanged();
        emit projectsReloaded();
    }

    // The open project's stars are objects the views hold on to: each one
    // that changed is read again in place, so nothing on screen (and nothing
    // a later save writes) is older than the database.
    const auto project = _currentProject;
    if (!project || !project->starsLoaded()) return;

    QSet<QString> ids = result.stars;
    if (result.everything)
        for (const auto& star : project->getAllStars()) ids.insert(star->getId());

    QStringList added, removed;
    std::vector<std::shared_ptr<Star>> gone;
    for (const QString& id : ids) {
        if (auto star = project->findById(id)) {
            QString projectId;
            if (!_databaseManager->refreshStar(star, &projectId) || projectId != project->getId()) {
                gone.push_back(star);       // deleted, or moved to another project
                removed << id;
                continue;
            }
            bus.postStarChanged(project->getId(), id);
            bus.postStarDataChanged(project->getId(), id, QStringLiteral("sync"));
        } else {
            QString projectId;
            auto fresh = _databaseManager->loadStar(id, &projectId);
            if (!fresh || projectId != project->getId()) continue;
            attachStarLoaders(_databaseManager.get(), {fresh}, projectId);
            project->addStar(fresh);
            added << id;
        }
    }
    if (!gone.empty()) {
        project->removeStars(gone);
        bus.postStarsRemoved(project->getId(), removed);
    }
    if (!added.isEmpty()) bus.postStarsAdded(project->getId(), added);
}
#endif

bool ApplicationController::saveSpectrumToProject(const QString& projectId, const QString& starId, std::shared_ptr<Spectrum> spectrum)
{
    if (!spectrum) return false;
    LOG_DEBUG("Controller", QString("Saving spectrum for star %1 in project %2").arg(starId).arg(projectId));
    
    return _databaseManager->saveSpectrum(starId, spectrum);
}

bool ApplicationController::saveSpectraToProject(const QString& projectId, const QString& starId, const std::vector<std::shared_ptr<Spectrum>>& spectra)
{
    if (spectra.empty()) return true;
    
    LOG_INFO("Controller", QString("Saving %1 spectra for star %2").arg(spectra.size()).arg(starId));
    
    bool allSuccess = true;
    for (const auto& spectrum : spectra) {
        if (!saveSpectrumToProject(projectId, starId, spectrum)) {
            allSuccess = false;
        }
    }
    
    return allSuccess;
}