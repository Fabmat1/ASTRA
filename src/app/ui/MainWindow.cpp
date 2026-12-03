// In src/views/MainWindow.cpp - replace entire file

#include "app/ui/MainWindow.h"
#include "astra_version.h"
#include "app/ui/InstrumentConfigView.h"
#include "app/ui/ProjectSelectionView.h"
#include "app/ui/ProjectView.h"
#include "app/ui/ApplicationController.h"
#include "app/ui/FirstRunDialog.h"
#include "app/ui/SettingsDialog.h"
#if ASTRA_WITH_SYNC
#include "sync/ui/SyncWindowGlue.h"
#endif
#include "ui/widgets/QuantityLabel.h"
#include "app/ui/WhatsNewDialog.h"
#include "io/ui/StarShare.h"
#include "core/Project.h"
#include "app/AppSettings.h"
#include "app/ui/BackgroundTaskManager.h"
#include "catalog/GaiaRelease.h"
#include "lightcurve/LightcurveFetchService.h"
#include "massfit/MassFitService.h"
#include "spectra/SpectrumFetchService.h"
#include "app/ui/ThemeManager.h"
#include "app/ui/UpdateManager.h"
#include "lightcurve/ui/LightcurveFetchSessionsDialog.h"
#include "massfit/ui/MassFitManagerDialog.h"
#include "remote/ui/RemoteFitsDialog.h"
#include "remote/RemoteFitService.h"
#include "spectra/ui/SpectrumFetchSessionsDialog.h"
#if ASTRA_WITH_AI
#include "ai/AiSettings.h"
#include "ai/ui/AiController.h"
#include "ai/ui/AiFab.h"
#endif
#include <QAction>
#include <QActionGroup>
#include <QCloseEvent>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QDesktopServices>
#include <QProgressBar>
#include <QProgressDialog>
#include <QPushButton>
#include <QStackedWidget>
#include <QUrl>
#include <QStatusBar>
#include <QTimer>
#include <QToolButton>

MainWindow::MainWindow(ApplicationController* controller, QWidget *parent)
    : QMainWindow(parent)
    , _controller(controller)
    , _starsMenu(nullptr)
    , _analysisMenu(nullptr)
    , _configureColumnsAction(nullptr)
    , _themeActionGroup(nullptr)
{
    setupUi();
    setupMenus();
    createActions();
    setupAi();

    // Let every QuantityLabel offer a shortcut to the copy-format settings
    // from its context menu without threading the controller through panels.
    QuantityLabel::setSettingsInvoker([this](QWidget* origin) {
        SettingsDialog dlg(_controller->settings(),
                           origin ? origin->window() : this,
                           "Numbers & Copying", syncServiceOrNull());
        dlg.exec();
    });
    setupThemeMenu();
    updateOpenProjectAction();
    showProjectSelection();
    
    // Connect theme change signal
    connect(_controller->themeManager(), &ThemeManager::themeChanged,
            this, &MainWindow::onThemeChanged);

    // Startup dialogs, deferred so the main window is shown first and run in
    // sequence so they never overlap:
    //   1. First-launch onboarding (optional ADS / ATLAS tokens). The dialog
    //      marks itself as seen, so it only ever appears once.
    //   2. "What's New", on the first launch after the running version changed.
    //      On a fresh install nothing pops up: we only record the version, so
    //      the *next* update is what triggers it.
    QTimer::singleShot(0, this, [this] {
        if (FirstRunDialog::shouldShow()) {
            FirstRunDialog dlg(_controller->settings(), this);
            dlg.exec();
        }

        if (WhatsNewDialog::shouldShowOnStartup()) {
            WhatsNewDialog dlg(this);
            dlg.exec();
        } else {
            WhatsNewDialog::markVersionSeen();
        }

#if ASTRA_WITH_AI
        // 3. Once: whether AI agents on this computer may use ASTRA.
        if (_ai) _ai->askAboutAgentsOnce();
#endif
    });

    // Silent check for a newer release on GitHub (deferred so the window is up).
    QTimer::singleShot(0, this, [this] { startupUpdateCheck(); });

    // Stars still holding Gaia DR3 values move to DR4 in the background, from
    // Gaia::autoRefreshFrom() on. Stars it cannot reach (archive busy) stay
    // pending and are tried again on the next start.
    QTimer::singleShot(60000, this, [this] {
        if (QDate::currentDate() < Gaia::autoRefreshFrom()) return;
        if (auto* mgr = _controller->backgroundTaskManager())
            mgr->queueTask(new GaiaRefreshTask(_controller, QString(),
                                               /*pendingOnly=*/true));
    });
}

MainWindow::~MainWindow()
{
}

void MainWindow::setupUi()
{
    setWindowTitle("ASTRA - Stellar Astrophysics Data Manager");
    resize(1400, 900);

    _centralStack = new QStackedWidget(this);
    setCentralWidget(_centralStack);

    _projectSelectionView = new ProjectSelectionView(_controller, this);
    _projectView = new ProjectView(_controller, this);

    _centralStack->addWidget(_projectSelectionView);
    _centralStack->addWidget(_projectView);

    connect(_projectSelectionView, &ProjectSelectionView::projectSelected,
            this, &MainWindow::showProject);
    
    connect(_controller, &ApplicationController::projectCreated, [this]() {
        updateOpenProjectAction();
    });

    connect(_controller, &ApplicationController::projectDeleted, [this](const QString& projectId) {
        auto currentProject = _controller->getCurrentProject();
        if (currentProject && currentProject->getId() == projectId) {
            _controller->closeProject();
            showProjectSelection();
        }
        updateOpenProjectAction();
        _projectSelectionView->refreshProjects();
    });
    // Connect background task manager to status bar
    _controller->backgroundTaskManager()->setStatusBar(statusBar());
    
    connect(_controller->backgroundTaskManager(), &BackgroundTaskManager::allTasksComplete,
            this, [this]() {
        // Refresh current view when background tasks complete
        if (_centralStack->currentWidget() == _projectView) {
            _projectView->refreshTable();
        }
    });

    setupLcFetchStatusWidget();
    setupSpecFetchStatusWidget();
    setupMassFitStatusWidget();
#if ASTRA_WITH_SYNC
    // Sync's place in the status bar, its questions, and the report of which
    // windows are open (what holds incoming changes back).
    _syncGlue = new astra::sync::ui::SyncWindowGlue(
        this, _controller, [this](const QString& page) { showSettings(page); });
    connect(_controller, &ApplicationController::projectsReloaded, this, [this] {
        if (_centralStack->currentWidget() == _projectSelectionView)
            _projectSelectionView->refreshProjects();
    });
#endif

    statusBar()->showMessage("Ready");
}

void MainWindow::setupSpecFetchStatusWidget()
{
    auto* service = _controller->spectrumFetchService();

    _specFetchWidget = new QWidget(this);
    auto* lay = new QHBoxLayout(_specFetchWidget);
    lay->setContentsMargins(0, 0, 0, 0);
    lay->setSpacing(4);

    _specFetchBtn = new QToolButton;
    _specFetchBtn->setAutoRaise(true);
    _specFetchBtn->setToolTip(tr("Open the spectrum fetch sessions overview "
                                 "(logs, progress, cancel)"));
    _specFetchProgress = new QProgressBar;
    _specFetchProgress->setMaximumWidth(140);
    _specFetchProgress->setMaximumHeight(14);
    _specFetchProgress->setTextVisible(false);

    lay->addWidget(_specFetchBtn);
    lay->addWidget(_specFetchProgress);
    statusBar()->addPermanentWidget(_specFetchWidget);
    _specFetchWidget->setVisible(false);

    connect(_specFetchBtn, &QToolButton::clicked,
            this, &MainWindow::onShowSpectrumFetchSessions);

    // Discovery has no download counters yet, so without this the status bar
    // stays hidden for the whole archive-search phase.
    connect(service, &SpectrumFetchService::discoveryProgressChanged,
            this, [this](int done, int total) {
        if (total <= 0) {
            if (_specFetchDiscovering) {
                _specFetchDiscovering = false;
                _specFetchWidget->setVisible(false);
            }
            return;
        }
        _specFetchDiscovering = true;
        _specFetchWidget->setVisible(true);
        _specFetchProgress->setVisible(true);
        _specFetchProgress->setRange(0, total);
        _specFetchProgress->setValue(done);
        _specFetchBtn->setText(tr("Searching archives %1/%2").arg(done).arg(total));
    });

    connect(service, &SpectrumFetchService::progressChanged,
            this, [this](int done, int total, int running) {
        if (total <= 0) {
            if (!_specFetchDiscovering) _specFetchWidget->setVisible(false);
            return;
        }
        _specFetchDiscovering = false;
        _specFetchWidget->setVisible(true);
        _specFetchProgress->setRange(0, total);
        _specFetchProgress->setValue(done);
        const bool active = done < total;
        _specFetchProgress->setVisible(active);
        _specFetchBtn->setText(active
            ? tr("Fetching spectra %1/%2 (%3 running)")
                  .arg(done).arg(total).arg(running)
            : tr("Spectrum fetch done (%1/%2)").arg(done).arg(total));
    });

    connect(service, &SpectrumFetchService::allFinished,
            this, [this](int done, int total) {
        Q_UNUSED(done);
        statusBar()->showMessage(
            tr("Spectrum fetching finished (%1 file%2)")
                .arg(total).arg(total == 1 ? "" : "s"), 8000);
    });
}

void MainWindow::onShowSpectrumFetchSessions()
{
    if (!_specSessionsDialog) {
        _specSessionsDialog = new SpectrumFetchSessionsDialog(
            _controller->spectrumFetchService(), this);
        _specSessionsDialog->setAttribute(Qt::WA_DeleteOnClose);
        connect(_specSessionsDialog, &QObject::destroyed, this,
                [this] { _specSessionsDialog = nullptr; });
        // "New Fetch…" in the sessions overview launches the batch-fetch
        // setup with the project view's current scope lists.
        connect(_specSessionsDialog,
                &SpectrumFetchSessionsDialog::newFetchRequested,
                this, [this] {
            if (!_projectView) return;
            const QString sessionId = _projectView->onFetchSpectra();
            if (!sessionId.isEmpty() && _specSessionsDialog)
                _specSessionsDialog->watchSession(sessionId);
        });
    }
    _specSessionsDialog->show();
    _specSessionsDialog->raise();
    _specSessionsDialog->activateWindow();
}

void MainWindow::setupMassFitStatusWidget()
{
    auto* service = _controller->massFitService();

    _massFitWidget = new QWidget(this);
    auto* lay = new QHBoxLayout(_massFitWidget);
    lay->setContentsMargins(0, 0, 0, 0);
    lay->setSpacing(4);

    _massFitBtn = new QToolButton;
    _massFitBtn->setAutoRaise(true);
    _massFitBtn->setToolTip(tr("Open the mass spectrum fitting manager "
                               "(progress, log, results)"));
    _massFitProgress = new QProgressBar;
    _massFitProgress->setMaximumWidth(140);
    _massFitProgress->setMaximumHeight(14);
    _massFitProgress->setTextVisible(false);

    lay->addWidget(_massFitBtn);
    lay->addWidget(_massFitProgress);
    statusBar()->addPermanentWidget(_massFitWidget);
    _massFitWidget->setVisible(false);

    connect(_massFitBtn, &QToolButton::clicked, this, [this] {
        onShowMassFitManager();
        if (_massFitDialog) _massFitDialog->showRunsTab();
    });

    connect(service, &MassFitService::progressChanged,
            this, [this](int done, int total, int running) {
        // The service reports zero total once every run has reached a terminal
        // state, which is exactly when the widget has nothing left to say.
        if (total <= 0) {
            _massFitWidget->setVisible(false);
            return;
        }
        _massFitWidget->setVisible(true);
        _massFitProgress->setRange(0, total);
        _massFitProgress->setValue(done);
        const bool active = done < total;
        _massFitProgress->setVisible(active);
        _massFitBtn->setText(active
            ? tr("Fitting stars %1/%2 (%3 running)")
                  .arg(done).arg(total).arg(running)
            : tr("Mass fitting done (%1/%2)").arg(done).arg(total));
    });

    connect(service, &MassFitService::allFinished,
            this, [this](int done, int total) {
        Q_UNUSED(done);
        statusBar()->showMessage(
            tr("Mass spectrum fitting finished (%1 star%2)")
                .arg(total).arg(total == 1 ? "" : "s"), 8000);
    });

    // Adopting a fit rewrites the star's atmospheric parameters, so the
    // project table is stale until it reloads. A campaign finishes hundreds of
    // stars, so the refreshes are coalesced instead of one per star.
    auto* tableRefresh = new QTimer(this);
    tableRefresh->setSingleShot(true);
    tableRefresh->setInterval(750);
    connect(tableRefresh, &QTimer::timeout, this, [this] {
        if (_projectView) _projectView->refreshTable();
    });
    connect(service, &MassFitService::starParametersChanged, this,
            [tableRefresh](const QString&) { tableRefresh->start(); });
}

void MainWindow::onShowRemoteFits()
{
    // Modeless and not cached: the dialog reads everything from the service,
    // which is where the runs actually live.
    auto* dlg = new astra::remote::RemoteFitsDialog(
        astra::remote::RemoteFitService::instance(), this);
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    dlg->show();
}

void MainWindow::onShowMassFitManager()
{
    if (!_projectView) return;
    auto project = _controller->getCurrentProject();
    if (!project) {
        QMessageBox::information(this, tr("Mass Spectrum Fitting"),
                                 tr("No project is open."));
        return;
    }

    // The samples come from the project view every time, not once at
    // construction: the manager window is cached, so a run started days later
    // must still be scoped to the table's current filter and selection.
    auto allStars      = project->getAllStars();
    auto filteredStars = _projectView->getFilteredStars();
    auto selectedStars = _projectView->getSelectedStars();

    if (!_massFitDialog) {
        _massFitDialog = new MassFitManagerDialog(
            _controller->massFitService(), _controller->databaseManager(),
            project->getId(), std::move(allStars), std::move(filteredStars),
            std::move(selectedStars), this);
        _massFitDialog->setAttribute(Qt::WA_DeleteOnClose);
        connect(_massFitDialog, &QObject::destroyed, this,
                [this] { _massFitDialog = nullptr; });
        // Drill-down reuses the project view's own way of opening a star's
        // spectra and fits, so the manager never has to know about the
        // project or the controller.
        connect(_massFitDialog,
                &MassFitManagerDialog::starDrillDownRequested, this,
                [this](const QString& starId) {
            if (_projectView) _projectView->showStarSpectraFits(starId);
        });
    } else {
        _massFitDialog->setStarSamples(std::move(allStars),
                                       std::move(filteredStars),
                                       std::move(selectedStars));
    }
    _massFitDialog->show();
    _massFitDialog->raise();
    _massFitDialog->activateWindow();
}

void MainWindow::setupLcFetchStatusWidget()
{
    auto* service = _controller->lightcurveFetchService();

    _lcFetchWidget = new QWidget(this);
    auto* lay = new QHBoxLayout(_lcFetchWidget);
    lay->setContentsMargins(0, 0, 0, 0);
    lay->setSpacing(4);

    _lcFetchBtn = new QToolButton;
    _lcFetchBtn->setAutoRaise(true);
    _lcFetchBtn->setToolTip(tr("Open the lightcurve fetch sessions overview "
                               "(terminals, progress, cancel)"));
    _lcFetchProgress = new QProgressBar;
    _lcFetchProgress->setMaximumWidth(140);
    _lcFetchProgress->setMaximumHeight(14);
    _lcFetchProgress->setTextVisible(false);

    lay->addWidget(_lcFetchBtn);
    lay->addWidget(_lcFetchProgress);
    statusBar()->addPermanentWidget(_lcFetchWidget);
    _lcFetchWidget->setVisible(false);

    connect(_lcFetchBtn, &QToolButton::clicked,
            this, &MainWindow::onShowLcFetchSessions);

    connect(service, &LightcurveFetchService::progressChanged,
            this, [this](int done, int total, int running) {
        if (total <= 0) {
            _lcFetchWidget->setVisible(false);
            return;
        }
        _lcFetchWidget->setVisible(true);
        _lcFetchProgress->setRange(0, total);
        _lcFetchProgress->setValue(done);
        const bool active = done < total;
        _lcFetchProgress->setVisible(active);
        _lcFetchBtn->setText(active
            ? tr("Fetching lightcurves %1/%2 (%3 running)")
                  .arg(done).arg(total).arg(running)
            : tr("Lightcurve fetch done (%1/%2)").arg(done).arg(total));
    });

    connect(service, &LightcurveFetchService::allFinished,
            this, [this](int done, int total) {
        Q_UNUSED(done);
        statusBar()->showMessage(
            tr("Lightcurve fetching finished (%1 session%2)")
                .arg(total).arg(total == 1 ? "" : "s"), 8000);
    });
}

void MainWindow::onShowLcFetchSessions()
{
    if (!_lcSessionsDialog) {
        _lcSessionsDialog =
            new LightcurveFetchSessionsDialog(_controller->lightcurveFetchService(), this);
        _lcSessionsDialog->setAttribute(Qt::WA_DeleteOnClose);
        connect(_lcSessionsDialog, &QObject::destroyed, this,
                [this] { _lcSessionsDialog = nullptr; });
        // "New Fetch…" in the sessions overview launches the batch-fetch setup
        // for the stars selected in the project table.
        connect(_lcSessionsDialog,
                &LightcurveFetchSessionsDialog::newFetchRequested,
                this, [this] {
            if (_projectView) _projectView->onFetchLightcurves();
        });
    }
    _lcSessionsDialog->show();
    _lcSessionsDialog->raise();
    _lcSessionsDialog->activateWindow();
}

void MainWindow::setupMenus()
{
    QMenuBar* menuBar = this->menuBar();

    // File menu - always visible
    _fileMenu = menuBar->addMenu("&File");
    _newProjectAction    = _fileMenu->addAction("&New Project...");
    _openProjectAction   = _fileMenu->addAction("&Open Project...");
    _closeProjectAction  = _fileMenu->addAction("&Close Project");
    _removeProjectAction = _fileMenu->addAction("&Remove Project...");
    _fileMenu->addSeparator();
    _settingsAction = _fileMenu->addAction("&Preferences…");
    _settingsAction->setShortcut(QKeySequence::Preferences);
    _fileMenu->addSeparator();
    _exitAction = _fileMenu->addAction("E&xit");
    // View menu - always visible
    _viewMenu = menuBar->addMenu("&View");
    
    // Theme submenu
    _themeMenu = _viewMenu->addMenu("&Theme");

    // Help menu - always visible  
    _helpMenu = menuBar->addMenu("&Help");
    _whatsNewAction = _helpMenu->addAction("What's &New...");
    _whatsNewAction->setStatusTip(
        tr("Show ASTRA's version history and news"));
    _checkUpdatesAction = _helpMenu->addAction("Check for &Updates...");
    _aboutAction = _helpMenu->addAction("&About ASTRA...");

    _closeProjectAction->setEnabled(false);
}

void MainWindow::setupThemeMenu()
{
    // Create action group for exclusive selection
    _themeActionGroup = new QActionGroup(this);
    _themeActionGroup->setExclusive(true);
    
    // Get available themes from ThemeManager
    ThemeManager* themeManager = _controller->themeManager();
    QVector<ThemeInfo> themes = themeManager->getAvailableThemes();
    
    // Group themes by light/dark
    QList<ThemeInfo> lightThemes;
    QList<ThemeInfo> darkThemes;
    
    for (const auto& theme : themes) {
        if (theme.isDark) {
            darkThemes.append(theme);
        } else {
            lightThemes.append(theme);
        }
    }
    
    // Add light themes
    if (!lightThemes.isEmpty()) {
        _themeMenu->addSection("Light Themes");
        for (const auto& theme : lightThemes) {
            QAction* action = _themeMenu->addAction(theme.name);
            action->setCheckable(true);
            action->setData(theme.id);
            _themeActionGroup->addAction(action);
        }
    }
    
    // Add dark themes
    if (!darkThemes.isEmpty()) {
        _themeMenu->addSection("Dark Themes");
        for (const auto& theme : darkThemes) {
            QAction* action = _themeMenu->addAction(theme.name);
            action->setCheckable(true);
            action->setData(theme.id);
            _themeActionGroup->addAction(action);
        }
    }
    
    // Connect action group signal
    connect(_themeActionGroup, &QActionGroup::triggered,
            this, &MainWindow::onThemeActionTriggered);
    
    // Set current theme as checked
    updateThemeMenuSelection(themeManager->getCurrentThemeId());
}

void MainWindow::onThemeActionTriggered(QAction* action)
{
    QString themeId = action->data().toString();
    _controller->themeManager()->applyTheme(themeId);
}

void MainWindow::onThemeChanged(const QString& themeId)
{
    updateThemeMenuSelection(themeId);
    statusBar()->showMessage(QString("Theme changed to: %1")
                             .arg(_controller->themeManager()->getCurrentTheme().name), 3000);
}

void MainWindow::updateThemeMenuSelection(const QString& themeId)
{
    if (!_themeActionGroup)
        return;
    
    for (QAction* action : _themeActionGroup->actions()) {
        if (action->data().toString() == themeId) {
            action->setChecked(true);
            break;
        }
    }
}

void MainWindow::createActions()
{
    // File actions
    connect(_newProjectAction, &QAction::triggered, [this]() {
        _projectSelectionView->createNewProject();
    });

    connect(_openProjectAction, &QAction::triggered, 
            this, &MainWindow::openProjectDialog);

    connect(_closeProjectAction, &QAction::triggered, [this]() {
        _controller->closeProject();
        showProjectSelection();
    });

    connect(_removeProjectAction, &QAction::triggered,
            this, &MainWindow::removeProjectDialog);

    connect(_exitAction, &QAction::triggered, this, &QWidget::close);

    // Help actions
    connect(_whatsNewAction, &QAction::triggered, this, [this] {
        WhatsNewDialog dlg(this);
        dlg.exec();
    });

    connect(_aboutAction, &QAction::triggered, [this]() {
        QMessageBox::about(this, "About ASTRA",
            "ASTRA - Advanced STellar astrophysics Research and Analysis tool\n\n"
            "Version " ASTRA_VERSION_STRING
#ifdef ASTRA_BUILD_ISA
            " (" ASTRA_BUILD_ISA ")"
#endif
            "\n\n"
            "A modern Qt6 application for managing and analyzing stellar astrophysics data.\n"
            "All your data in one place! :)");
    });

    connect(_settingsAction, &QAction::triggered, this, [this] { showSettings(); });

    // Manual "Check for Updates" - always reports the outcome, even when the
    // app is already current or a previously-skipped version is available.
    connect(_checkUpdatesAction, &QAction::triggered, this, [this] {
        if (!_updater) {
            _updater = new UpdateManager(this);
            connect(_updater, &UpdateManager::updateAvailable,
                    this, &MainWindow::onUpdateAvailable);
        }
        _checkUpdatesAction->setEnabled(false);

        auto reenable = [this] { _checkUpdatesAction->setEnabled(true); };
        auto* c = new QObject(this);  // owns the one-shot connections
        connect(_updater, &UpdateManager::upToDate, c, [this, c, reenable] {
            reenable();
            const UpdateInfo& latest = _updater->latestInfo();
            if (!UpdateManager::isReleaseBuild() && !latest.tagName.isEmpty())
                QMessageBox::information(this, "Check for Updates",
                    QString("You are running development build %1.\n"
                            "The latest release is %2.")
                        .arg(UpdateManager::currentVersion(), latest.tagName));
            else
                QMessageBox::information(this, "Check for Updates",
                    "You are running the latest version of ASTRA ("
                    + UpdateManager::currentVersion() + ").");
            c->deleteLater();
        });
        connect(_updater, &UpdateManager::checkFailed, c,
                [this, c, reenable](const QString& err) {
            reenable();
            QMessageBox::warning(this, "Check for Updates",
                "Could not check for updates:\n" + err);
            c->deleteLater();
        });
        connect(_updater, &UpdateManager::updateAvailable, c,
                [c, reenable](const UpdateInfo&) { reenable(); c->deleteLater(); });

        _updater->checkForUpdates(/*respectSkip=*/false);
    });
}

void MainWindow::showProjectSelection()
{
    _centralStack->setCurrentWidget(_projectSelectionView);
    _projectSelectionView->refreshProjects();
    updateMenuBarForProjectView(false);
    _closeProjectAction->setEnabled(false);
}

void MainWindow::showSettings(const QString& page)
{
    SettingsDialog dlg(_controller->settings(), this, page, syncServiceOrNull());
    dlg.exec();
}

astra::sync::SyncService* MainWindow::syncServiceOrNull() const
{
#if ASTRA_WITH_SYNC
    return _controller ? _controller->syncService() : nullptr;
#else
    return nullptr;
#endif
}

void MainWindow::setupAi()
{
#if ASTRA_WITH_AI
    if (!astra::ai::AiSettings::availableOnThisMachine()) return;
    _ai = new astra::ai::ui::AiController(_controller, this);

    // The round button floats over the star table's bottom-right corner.
    _aiFab = new astra::ai::ui::AiFab(_projectView->starTable());
    connect(_aiFab, &QAbstractButton::clicked, _ai, &astra::ai::ui::AiController::toggleChat);

    _aiChatAction = _viewMenu->addAction(tr("AI &Assistant"));
    _aiChatAction->setShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+A")));
    _aiChatAction->setObjectName(QStringLiteral("actionAiAssistant"));
    connect(_aiChatAction, &QAction::triggered, _ai, &astra::ai::ui::AiController::toggleChat);

    auto apply = [this](bool available) {
        _aiFab->setVisible(available);
        _aiChatAction->setVisible(available);
        _aiChatAction->setEnabled(available);
    };
    connect(_ai, &astra::ai::ui::AiController::chatAvailabilityChanged, this, apply);
    apply(_ai->settings()->chatActive());
#endif
}

bool MainWindow::isShowingProject() const
{
    return _centralStack && _centralStack->currentWidget() == _projectView;
}

void MainWindow::showProject(const QString& projectId)
{
    _projectView->loadProject(projectId);
    _centralStack->setCurrentWidget(_projectView);
    updateMenuBarForProjectView(true);
    _closeProjectAction->setEnabled(true);
    if (!_pendingImportPath.isEmpty()) {
        const QString p = _pendingImportPath;
        _pendingImportPath.clear();
        _projectView->receivePackageFile(p);
    }
}

void MainWindow::onShowInstrumentConfig()
{
    if (!_instrumentConfigView) {
        _instrumentConfigView = new InstrumentConfigView(_controller->databaseManager(), this);
        _instrumentConfigView->setAttribute(Qt::WA_DeleteOnClose);
        connect(_instrumentConfigView, &QObject::destroyed, this, [this]() {
            _instrumentConfigView = nullptr;
        });
    }
    _instrumentConfigView->show();
    _instrumentConfigView->raise();
    _instrumentConfigView->activateWindow();
}

void MainWindow::updateMenuBarForProjectView(bool projectOpen)
{
    QMenuBar* menuBar = this->menuBar();
    
    if (projectOpen) {
        // Add Stars menu if not exists
        if (!_starsMenu) {
            _starsMenu = new QMenu("&Stars", this);
            _addStarAction = _starsMenu->addAction("&Add Star...");
            _importStarsAction = _starsMenu->addAction("&Import Stars...");
            _starsMenu->addSeparator();
            _shareStarsAction  = new QAction(tr("Share Stars…"), this);
            _shareStarsAction->setStatusTip(
                tr("Export selected stars to a shareable .astra file"));
            _starsMenu->addAction(_shareStarsAction);
            _receiveStarsAction = new QAction(tr("Receive Stars…"), this);
            _receiveStarsAction->setStatusTip(tr("Import stars from a shared .astra file"));
            _starsMenu->addAction(_receiveStarsAction);
            _starsMenu->addSeparator();

            // Copy / Move selected stars (with all attached data) to another
            // project. Both submenus are repopulated each time they open.
            QMenu* copyToProjectMenu = _starsMenu->addMenu(tr("Copy to Project"));
            copyToProjectMenu->setStatusTip(
                tr("Copy the selected stars and all their data into another project"));
            connect(copyToProjectMenu, &QMenu::aboutToShow, this,
                    [this, copyToProjectMenu] {
                        _projectView->populateCopyToProjectMenu(copyToProjectMenu);
                    });

            QMenu* moveToProjectMenu = _starsMenu->addMenu(tr("Move to Project"));
            moveToProjectMenu->setStatusTip(
                tr("Move the selected stars and all their data into another project"));
            connect(moveToProjectMenu, &QMenu::aboutToShow, this,
                    [this, moveToProjectMenu] {
                        _projectView->populateMoveToProjectMenu(moveToProjectMenu);
                    });

            _starsMenu->addSeparator();
            _removeStarAction = _starsMenu->addAction("&Remove Selected");
            _starsMenu->addSeparator();
            _detailWindowAction = _starsMenu->addAction("View &Detail Window");
            
            // Connect to ProjectView slots
            connect(_addStarAction, &QAction::triggered, _projectView, &ProjectView::onAddStar);
            connect(_importStarsAction, &QAction::triggered, _projectView, &ProjectView::onImportStars);
            connect(_removeStarAction, &QAction::triggered, _projectView, &ProjectView::onRemoveStar);
            connect(_detailWindowAction, &QAction::triggered, _projectView, &ProjectView::onShowDetailWindow);
            connect(_shareStarsAction, &QAction::triggered, _projectView, &ProjectView::onShareStars);
            connect(_receiveStarsAction, &QAction::triggered, _projectView, &ProjectView::onReceiveStars);
            QAction* helpAction = _helpMenu->menuAction();
            menuBar->insertMenu(helpAction, _starsMenu);
        }
        
        // Add Data menu if not exists (fetching from online archives and
        // instrument definitions)
        if (!_dataMenu) {
            _dataMenu = new QMenu("&Data", this);
            _fetchLightcurvesAction = _dataMenu->addAction("Fetch &Lightcurves...");
            _fetchLightcurvesAction->setStatusTip(
                tr("Start and monitor background lightcurve fetches for the "
                   "selected stars"));
            _fetchSpectraAction = _dataMenu->addAction("Fetch &Spectra...");
            _fetchSpectraAction->setStatusTip(
                tr("Search online archives (ESO, LAMOST, SDSS, ...) for "
                   "spectra of the project's stars and import them"));
            _refreshGaiaAction = _dataMenu->addAction(
                tr("Refresh from %1").arg(Gaia::label()));
            _refreshGaiaAction->setStatusTip(
                tr("Replace the project's Gaia ids, astrometry and photometry "
                   "with %1").arg(Gaia::label()));
            _dataMenu->addSeparator();
            _exportTableAction = _dataMenu->addAction("&Export Table...");
            _exportTableAction->setStatusTip(
                tr("Export the star table to FITS, CSV or the clipboard"));
            _dataMenu->addSeparator();
            _instrumentConfigAction = _dataMenu->addAction("&Instruments...");

            // A single entry point each: opens the sessions overview, which
            // carries a "New Fetch…" button to launch a batch fetch.
            connect(_fetchLightcurvesAction, &QAction::triggered,
                    this, &MainWindow::onShowLcFetchSessions);
            connect(_fetchSpectraAction, &QAction::triggered,
                    this, &MainWindow::onShowSpectrumFetchSessions);
            connect(_exportTableAction, &QAction::triggered, _projectView,
                    &ProjectView::onExportTable);
            connect(_refreshGaiaAction, &QAction::triggered, _projectView,
                    &ProjectView::onRefreshGaia);
            connect(_instrumentConfigAction, &QAction::triggered, this, &MainWindow::onShowInstrumentConfig);

            QAction* helpAction = _helpMenu->menuAction();
            menuBar->insertMenu(helpAction, _dataMenu);
        }

        // Add Analysis menu if not exists
        if (!_analysisMenu) {
            _analysisMenu = new QMenu("&Analysis", this);
            _createPlotAction = _analysisMenu->addAction("Create &Plot...");
            _computeKinematicsAction =
                _analysisMenu->addAction("Compute Galactic &Kinematics");
            _computeKinematicsAction->setStatusTip(
                tr("Calculate UVW space velocities and galactocentric XYZ "
                   "positions (with Monte-Carlo errors) for the selected "
                   "stars"));
            _fitTracksAction =
                _analysisMenu->addAction("Fit &Evolutionary Tracks...");
            _fitTracksAction->setStatusTip(
                tr("Fit evolutionary tracks to the stars' Teff and luminosity "
                   "(or log g): masses and ages"));
            _astrometrySolutionsAction =
                _analysisMenu->addAction("Calculate &Astrometric Solutions...");
            _astrometrySolutionsAction->setStatusTip(
                tr("Download Gaia DR4 epoch astrometry and search the stars "
                   "for astrometric orbits"));
            _rvDetectabilityAction =
                _analysisMenu->addAction("RV &Detectability...");
            _rvDetectabilityAction->setStatusTip(
                tr("Monte-Carlo the SB1 detection probability against orbital "
                   "period, using the stars' real RV epochs and uncertainties"));

            _massFitAction =
                _analysisMenu->addAction("Mass Spectrum &Fitting...");
            _massFitAction->setStatusTip(
                tr("Fit the spectra of many stars unattended: configure the "
                   "fit regions and grids once, then run a whole sample "
                   "through a decision tree"));

            _remoteFitsAction = _analysisMenu->addAction("&Remote Fits...");
            _remoteFitsAction->setStatusTip(
                tr("Fits running on other machines: watch their progress, and "
                   "stop them without losing what they already produced"));

            connect(_createPlotAction, &QAction::triggered, _projectView, &ProjectView::onCreatePlot);
            connect(_computeKinematicsAction, &QAction::triggered, _projectView,
                    &ProjectView::onComputeGalacticKinematics);
            connect(_fitTracksAction, &QAction::triggered, _projectView,
                    &ProjectView::onFitEvolutionaryTracks);
            connect(_astrometrySolutionsAction, &QAction::triggered, _projectView,
                    &ProjectView::onCalculateAstrometricSolutions);
            connect(_rvDetectabilityAction, &QAction::triggered, _projectView,
                    &ProjectView::onRVDetectability);
            connect(_massFitAction, &QAction::triggered, this,
                    &MainWindow::onShowMassFitManager);
            connect(_remoteFitsAction, &QAction::triggered, this,
                    &MainWindow::onShowRemoteFits);

            QAction* helpAction = _helpMenu->menuAction();
            menuBar->insertMenu(helpAction, _analysisMenu);
        }
        
        // Add Configure Columns to View menu
        if (!_configureColumnsAction) {
            _viewMenu->addSeparator();
            _configureColumnsAction = _viewMenu->addAction("Configure Columns...");
            _configureColumnsAction->setShortcut(QKeySequence("Ctrl+Shift+C"));
            connect(_configureColumnsAction, &QAction::triggered,
                    _projectView, &ProjectView::onConfigureColumns);
        }
    } else {
        // Remove project-specific menus
        if (_starsMenu) {
            menuBar->removeAction(_starsMenu->menuAction());
            delete _starsMenu;
            _starsMenu = nullptr;
        }
        
        if (_dataMenu) {
            menuBar->removeAction(_dataMenu->menuAction());
            delete _dataMenu;
            _dataMenu = nullptr;
            _fetchLightcurvesAction = nullptr;
            _fetchSpectraAction = nullptr;
            _refreshGaiaAction = nullptr;
            _exportTableAction = nullptr;
            _instrumentConfigAction = nullptr;
        }

        if (_analysisMenu) {
            menuBar->removeAction(_analysisMenu->menuAction());
            delete _analysisMenu;
            _analysisMenu = nullptr;
            _computeKinematicsAction = nullptr;
            _fitTracksAction = nullptr;
            _rvDetectabilityAction = nullptr;
            _astrometrySolutionsAction = nullptr;
            // Deleting the menu deletes its actions, so this pointer would
            // dangle for as long as the window lives without it.
            _massFitAction = nullptr;
            _remoteFitsAction = nullptr;
        }

        // The manager is scoped to one project: its plans, runs and star
        // samples all belong to the one being closed.
        if (_massFitDialog) _massFitDialog->close();
        
        // Remove Configure Columns from View menu
        if (_configureColumnsAction) {
            _viewMenu->removeAction(_configureColumnsAction);
            delete _configureColumnsAction;
            _configureColumnsAction = nullptr;
        }
    }
}

void MainWindow::openProjectDialog()
{
    auto projects = _controller->getProjects();
    if (projects.empty()) {
        return; // Button should be disabled
    }
    
    QStringList projectNames;
    for (const auto& project : projects) {
        projectNames << project->getName();
    }
    
    bool ok;
    QString selected = QInputDialog::getItem(this, "Open Project",
                                            "Select a project to open:",
                                            projectNames, 0, false, &ok);
    if (ok && !selected.isEmpty()) {
        for (const auto& project : projects) {
            if (project->getName() == selected) {
                showProject(project->getId());
                break;
            }
        }
    }
}

void MainWindow::removeProjectDialog()
{
    auto projects = _controller->getProjects();
    if (projects.empty()) {
        QMessageBox::information(this, "Remove Project", "No projects to remove.");
        return;
    }
    
    QStringList projectNames;
    for (const auto& project : projects) {
        projectNames << project->getName();
    }
    
    bool ok;
    QString selected = QInputDialog::getItem(this, "Remove Project",
                                            "Select a project to remove:",
                                            projectNames, 0, false, &ok);
    if (ok && !selected.isEmpty()) {
        for (const auto& project : projects) {
            if (project->getName() == selected) {
                // Confirmation dialog
                QMessageBox msgBox(this);
                msgBox.setWindowTitle("Confirm Delete");
                msgBox.setText(QString("You are about to delete \"%1\" containing %2 stars.")
                              .arg(project->getName())
                              .arg(project->getStarCount()));
                msgBox.setInformativeText("Are you sure?");
                msgBox.setStandardButtons(QMessageBox::Cancel);
                
                QPushButton* deleteButton = msgBox.addButton("Delete", QMessageBox::DestructiveRole);
                deleteButton->setStyleSheet("QPushButton { background-color: #dc3545; color: white; }");
                
                msgBox.setDefaultButton(QMessageBox::Cancel);
                
                if (msgBox.exec() == QMessageBox::Cancel) {
                    return;
                }
                
                if (msgBox.clickedButton() == deleteButton) {
                    _controller->deleteProject(project->getId());
                    updateOpenProjectAction();
                    _projectSelectionView->refreshProjects();
                }
                break;
            }
        }
    }
}

void MainWindow::updateOpenProjectAction()
{
    bool hasProjects = !_controller->getProjects().empty();
    _openProjectAction->setEnabled(hasProjects);
}

void MainWindow::importStarPackage(const QString &path) {
    if (path.isEmpty())
        return;

    if (!_controller->getCurrentProject()) {
        _pendingImportPath = path;
        QMessageBox::information(this, "Receive Stars",
                                 "Open or create a project - the stars will "
                                 "then be imported into it.");
        showProjectSelection();
        return;
    }
    _projectView->receivePackageFile(path);
}

// ── Update manager ────────────────────────────────────────────────────────

void MainWindow::startupUpdateCheck()
{
    if (!_controller->settings()->checkUpdatesOnStartup())
        return;
    // Don't nag development builds (the check still runs from Help / Settings).
    if (!UpdateManager::isReleaseBuild())
        return;

    if (!_updater) {
        _updater = new UpdateManager(this);
        connect(_updater, &UpdateManager::updateAvailable,
                this, &MainWindow::onUpdateAvailable);
    }
    _updater->checkForUpdates(/*respectSkip=*/true);
}

void MainWindow::onUpdateAvailable(const UpdateInfo& info)
{
    QMessageBox box(this);
    box.setIcon(QMessageBox::Information);
    box.setWindowTitle("Update available");
    if (UpdateManager::isReleaseBuild()) {
        box.setText(QString("A new version of ASTRA is available: <b>%1</b><br>"
                            "(you have %2)")
                        .arg(info.version.toHtmlEscaped(),
                             UpdateManager::currentVersion().toHtmlEscaped()));
    } else {
        // Development build: we can't tell whether it predates the release, so
        // offer the switch rather than claiming it is newer.
        box.setText(QString("You are running development build <b>%1</b>.<br>"
                            "The latest ASTRA release is <b>%2</b>.")
                        .arg(UpdateManager::currentVersion().toHtmlEscaped(),
                             info.version.toHtmlEscaped()));
    }
    if (!info.releaseNotes.trimmed().isEmpty()) {
        QString notes = info.releaseNotes.trimmed();
        if (notes.size() > 1500)
            notes = notes.left(1500) + "…";
        box.setDetailedText(notes);
    }

    const bool canInstall = UpdateManager::canSelfInstall() && info.hasPackage();

    QPushButton* installBtn = nullptr;
    if (canInstall)
        installBtn = box.addButton(
            UpdateManager::isReleaseBuild() ? "Download && Install"
                                            : "Install Release",
            QMessageBox::AcceptRole);
    QPushButton* notesBtn = box.addButton("Release Notes", QMessageBox::ActionRole);
    QPushButton* skipBtn  = box.addButton("Skip This Version", QMessageBox::DestructiveRole);
    QPushButton* laterBtn = box.addButton("Later", QMessageBox::RejectRole);
    box.setDefaultButton(canInstall ? installBtn : notesBtn);

    box.exec();
    QAbstractButton* clicked = box.clickedButton();

    if (clicked == notesBtn) {
        if (!info.htmlUrl.isEmpty())
            QDesktopServices::openUrl(QUrl(info.htmlUrl));
    } else if (clicked == skipBtn) {
        _controller->settings()->setSkippedUpdateVersion(info.version);
    } else if (canInstall && clicked == installBtn) {
        promptInstallUpdate(info);
    }
    // "Later": do nothing - we'll prompt again next launch.
}

void MainWindow::promptInstallUpdate(const UpdateInfo& info)
{
    auto* progress = new QProgressDialog(
        QString("Downloading ASTRA %1…").arg(info.version),
        "Cancel", 0, 100, this);
    progress->setWindowModality(Qt::WindowModal);
    progress->setMinimumDuration(0);
    progress->setAutoClose(false);
    progress->setAutoReset(false);
    progress->setValue(0);

    connect(_updater, &UpdateManager::downloadProgress, progress,
            [progress](qint64 received, qint64 total) {
        if (total > 0) {
            progress->setMaximum(100);
            progress->setValue(int(received * 100 / total));
        } else {
            progress->setMaximum(0);  // indeterminate
        }
    });
    connect(progress, &QProgressDialog::canceled, _updater,
            &UpdateManager::cancelDownload);

    // Once the install starts the download can no longer be cancelled - the
    // package is being unpacked over the running installation.
    connect(_updater, &UpdateManager::installStarted, progress,
            [progress, info] {
        progress->setCancelButton(nullptr);
        progress->setLabelText(QString("Installing ASTRA %1…").arg(info.version));
        progress->setMaximum(0);   // indeterminate
    });

    connect(_updater, &UpdateManager::installFailed, progress,
            [this, progress](const QString& err) {
        progress->close();
        progress->deleteLater();
        QMessageBox::warning(this, "Update failed", err);
    });
    connect(_updater, &UpdateManager::manualInstallRequired, progress,
            [this, progress, info](const QString& path, const QString& reason) {
        progress->close();
        progress->deleteLater();
        QMessageBox::information(this, "Finish the update manually",
            QString("ASTRA %1 was downloaded and verified, but it could not be "
                    "installed automatically:\n%2\n\n%3\n\n%4")
                .arg(info.version, reason,
                     UpdateManager::manualInstallHint(), path));
    });
    connect(_updater, &UpdateManager::installFinished, progress,
            [this, progress, info](const QString&) {
        progress->close();
        progress->deleteLater();
        // On Windows this is "ready to install", not "installed": relaunch()
        // is what hands the package to the installer. See installRunsAfterExit().
        const auto prompt = UpdateManager::installFinishedPrompt(info.version);
        const auto btn = QMessageBox::information(
            this, prompt.title, prompt.text,
            QMessageBox::Yes | QMessageBox::No, QMessageBox::Yes);
        if (btn == QMessageBox::Yes)
            UpdateManager::relaunch();
    });

    _updater->downloadAndInstall(info);
}

void MainWindow::closeEvent(QCloseEvent* event)
{
    // A mass fitting run owns a thread pool whose destructor waits for the
    // fits in flight, so quitting mid-campaign would either hang or throw the
    // remaining stars away. Ask first; the run itself is resumable either way.
    auto* massFit = _controller ? _controller->massFitService() : nullptr;
    if (massFit && massFit->hasActiveRuns()) {
        const auto answer = QMessageBox::question(
            this, tr("Mass Spectrum Fitting"),
            tr("A mass fitting run is still active.\n\n"
               "Quitting stops it. Everything already fitted is kept, and the "
               "run can be resumed from the manager next time. Quit now?"),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
        if (answer != QMessageBox::Yes) {
            event->ignore();
            return;
        }
    }
#if ASTRA_WITH_SYNC
    if (_syncGlue && !_syncGlue->confirmClose()) {
        event->ignore();
        return;
    }
#endif
    QMainWindow::closeEvent(event);
}
