#pragma once

// Gaia epoch astrometry and astrometric orbit solutions of one star.
//
// Left: where the data came from (DR4 DataLink fetch or VOTable import), the
// MCMC settings and Run, the possible solutions of the stored runs (adopt /
// delete) and the parameters of the selected one.
// Right: the sky-plane orbit of the photocentre with every Gaia transit drawn
// as its along-scan constraint (a bar along the scan direction, coloured by
// time), the 2-D visit positions with their error ellipses, and tabs with the
// along-scan residuals, the period search, the radial velocities of a joint
// RV + astrometry fit and the tables of visits and transits.

#include "astrometry/AstrometryFit.h"
#include "astrometry/EpochAstrometry.h"

#include <QDialog>

#include <atomic>
#include <memory>
#include <optional>
#include <vector>

class DatabaseManager;
class QCheckBox;
class QComboBox;
class QCPColorScale;
class QCPTextElement;
class QCustomPlot;
class QDoubleSpinBox;
class QLabel;
class QProgressBar;
class QPushButton;
class QSpinBox;
class QTableWidget;
class QTabWidget;
class QTimer;
class Star;

namespace astra::astrometry::ui {

class AstrometryDialog : public QDialog {
    Q_OBJECT
public:
    AstrometryDialog(std::shared_ptr<Star> star, DatabaseManager* dbm, const QString& projectId,
                     QWidget* parent = nullptr);
    ~AstrometryDialog() override;

signals:
    /// Epochs or fits were stored, adopted or deleted.
    void astrometryChanged();

protected:
    void closeEvent(QCloseEvent* e) override;
    void changeEvent(QEvent* e) override;
    bool eventFilter(QObject* watched, QEvent* e) override;

private:
    void setupUi();
    QWidget* buildLeft();
    QWidget* buildRight();

    void reload();
    void updateDataInfo();
    void fetchFromGaia();
    void importFile();
    void storeEpochs(EpochAstrometry ea);

    void runMcmc();
    void runJointRv();
    void cancelRun();
    void setBusy(bool busy, const QString& what = {});

    void fillSolutions();
    void onSolutionSelected();
    void adoptSelected();
    void updateAdoptButton();
    void deleteSelectedRun();
    const AstrometryFitRecord* selectedFit() const;

    void redraw();
    void drawSky();
    void drawResiduals();
    void drawPeriodogram();
    void drawRv();
    void fillParameters();
    void fillVisits();
    void fillTransits();
    void onTransitToggled(int row, bool active);
    void enforceEqualAspect();
    double visitWindow(const KeplerShape* orbit) const;
    void notifyChanged();

    std::shared_ptr<Star> _star;
    DatabaseManager* _dbm = nullptr;
    QString _projectId;

    std::optional<EpochAstrometry> _epochs;
    std::vector<AstrometryFitRecord> _fits;

    // Left
    QLabel* _dataInfo = nullptr;
    QPushButton* _fetchButton = nullptr;
    QPushButton* _importButton = nullptr;
    QDoubleSpinBox* _pMin = nullptr;
    QDoubleSpinBox* _pMax = nullptr;
    QDoubleSpinBox* _eMax = nullptr;
    QCheckBox* _fitJitter = nullptr;
    QComboBox* _effort = nullptr;
    QSpinBox* _maxSolutions = nullptr;
    QDoubleSpinBox* _rvWeight = nullptr;
    QDoubleSpinBox* _kMaxFactor = nullptr;
    QPushButton* _runButton = nullptr;
    QPushButton* _rvButton = nullptr;
    QPushButton* _cancelButton = nullptr;
    QProgressBar* _progress = nullptr;
    QLabel* _status = nullptr;
    QTableWidget* _solutions = nullptr;
    QPushButton* _adoptButton = nullptr;
    QPushButton* _deleteButton = nullptr;
    QTableWidget* _params = nullptr;
    QDoubleSpinBox* _m1 = nullptr;

    // Right
    QCustomPlot* _sky = nullptr;
    QCPColorScale* _skyScale = nullptr;
    QCPTextElement* _skyTitle = nullptr;
    QCheckBox* _showTransits = nullptr;
    QCheckBox* _showVisits = nullptr;
    QCheckBox* _showDraws = nullptr;
    QDoubleSpinBox* _visitWindow = nullptr;
    QTabWidget* _tabs = nullptr;
    QCustomPlot* _resid = nullptr;
    QComboBox* _residMode = nullptr;
    QCustomPlot* _pgram = nullptr;
    QCustomPlot* _rvPlot = nullptr;
    QTableWidget* _visits = nullptr;
    QTableWidget* _transits = nullptr;

    QTimer* _poll = nullptr;
    std::shared_ptr<std::atomic<bool>> _cancel;
    std::shared_ptr<void> _progressState;   // McmcProgress, kept alive for the poll
    bool _busy = false;
    bool _fillingTransits = false;
};

}  // namespace astra::astrometry::ui
