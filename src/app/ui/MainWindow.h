// In src/views/MainWindow.h - replace entire file

#ifndef MAINWINDOW_H
#define MAINWINDOW_H

#include <QMainWindow>
#include <memory>

QT_BEGIN_NAMESPACE
class QStackedWidget;
class QMenuBar;
class QToolBar;
class QStatusBar;
class QActionGroup;
class QToolButton;
class QProgressBar;
QT_END_NAMESPACE

class ApplicationController;
namespace astra::sync { class SyncService; }
namespace astra::sync::ui { class SyncWindowGlue; }
class ProjectSelectionView;
class InstrumentConfigView;
class ProjectView;
class LightcurveFetchSessionsDialog;
class SpectrumFetchSessionsDialog;
class MassFitManagerDialog;
class UpdateManager;
struct UpdateInfo;
struct ThemeInfo;
namespace astra::ai::ui { class AiController; class AiFab; }

class MainWindow : public QMainWindow
{
    Q_OBJECT

public:
    explicit MainWindow(ApplicationController* controller, QWidget *parent = nullptr);
    ~MainWindow();

    void updateMenuBarForProjectView(bool projectOpen);
    void importStarPackage(const QString &path);

    ProjectView* projectView() const { return _projectView; }
    /// Which page the central area shows: the project picker or a project.
    bool isShowingProject() const;

public slots:
    /// Opens Settings, on `page` when given (e.g. "AI").
    void showSettings(const QString& page = QString());
    /// The sync service, or null in a build without sync.
    astra::sync::SyncService* syncServiceOrNull() const;
    void showProjectSelection();
    void showProject(const QString& projectId);
    void openProjectDialog();
    void removeProjectDialog();

private slots:
    void onThemeActionTriggered(QAction* action);
    void onThemeChanged(const QString& themeId);
    void onShowInstrumentConfig();
    void onShowLcFetchSessions();
    void onShowSpectrumFetchSessions();
    void onShowMassFitManager();
    void onShowRemoteFits();

private:
    void setupUi();
    void setupMenus();
    void createActions();
    void setupThemeMenu();
    void updateOpenProjectAction();
    void updateThemeMenuSelection(const QString& themeId);

    // Update manager
    void startupUpdateCheck();
    void onUpdateAvailable(const UpdateInfo& info);
    void promptInstallUpdate(const UpdateInfo& info);
    UpdateManager* _updater = nullptr;

    // AI integration (see ai/ui/AiController.h); null in builds without AI.
    void setupAi();
    astra::ai::ui::AiController* _ai = nullptr;
    astra::ai::ui::AiFab*        _aiFab = nullptr;
    QAction*                     _aiChatAction = nullptr;

    ApplicationController* _controller;
    QStackedWidget* _centralStack;
    ProjectSelectionView* _projectSelectionView;
    ProjectView* _projectView;

    // Menus
    QMenu* _fileMenu;
    QMenu* _viewMenu;
    QMenu* _themeMenu;
    QMenu* _starsMenu;
    QMenu* _dataMenu = nullptr;
    QMenu* _analysisMenu;
    QMenu* _helpMenu;

    // Actions
    QAction* _newProjectAction;
    QAction* _openProjectAction;
    QAction* _closeProjectAction;
    QAction* _removeProjectAction;
    QAction* _exitAction;
    QAction* _configureColumnsAction;
    QAction* _aboutAction;
    QAction* _checkUpdatesAction = nullptr;
    QAction* _whatsNewAction = nullptr;

    // Settings actions
    QMenu* _toolsMenu = nullptr;
    QAction* _settingsAction = nullptr;

    // Theme actions
    QActionGroup* _themeActionGroup;

    // Stars menu actions
    QAction *_addStarAction;
    QAction *_importStarsAction;
    QAction *_exportTableAction = nullptr;
    QAction *_removeStarAction;
    QAction *_detailWindowAction;
    QAction *_shareStarsAction   = nullptr;
    QAction *_receiveStarsAction = nullptr;

    QString _pendingImportPath;
    // Analysis menu actions
    QAction* _createPlotAction;
    QAction* _computeKinematicsAction = nullptr;
    QAction* _fitTracksAction = nullptr;
    QAction* _rvDetectabilityAction = nullptr;
    QAction* _astrometrySolutionsAction = nullptr;
    QAction* _massFitAction = nullptr;
    QAction* _remoteFitsAction = nullptr;

    // Data menu actions
    QAction* _fetchLightcurvesAction = nullptr;
    QAction* _fetchSpectraAction = nullptr;
    QAction* _refreshGaiaAction = nullptr;

    QAction* _instrumentConfigAction = nullptr;
    InstrumentConfigView* _instrumentConfigView = nullptr;

    // Lightcurve fetch status-bar widget
    void setupLcFetchStatusWidget();
    QWidget*      _lcFetchWidget   = nullptr;
    QToolButton*  _lcFetchBtn      = nullptr;
    QProgressBar* _lcFetchProgress = nullptr;
    LightcurveFetchSessionsDialog* _lcSessionsDialog = nullptr;

    // Spectrum fetch status-bar widget
    void setupSpecFetchStatusWidget();
    QWidget*      _specFetchWidget   = nullptr;
    astra::sync::ui::SyncWindowGlue* _syncGlue = nullptr;
    QToolButton*  _specFetchBtn      = nullptr;
    QProgressBar* _specFetchProgress = nullptr;
    // True while the status widget is showing the archive-search phase, so a
    // download update does not fight it for the same widget.
    bool          _specFetchDiscovering = false;
    SpectrumFetchSessionsDialog* _specSessionsDialog = nullptr;

    // Mass spectrum fitting status-bar widget
    void setupMassFitStatusWidget();
    QWidget*      _massFitWidget   = nullptr;
    QToolButton*  _massFitBtn      = nullptr;
    QProgressBar* _massFitProgress = nullptr;
    MassFitManagerDialog* _massFitDialog = nullptr;

protected:
    // A campaign runs for hours on a pool this window owns the lifetime of, so
    // quitting mid-run is confirmed rather than silently killing it.
    void closeEvent(QCloseEvent* event) override;
};

#endif // MAINWINDOW_H