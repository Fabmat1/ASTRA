#include "astrometry/ui/AstrometryDialog.h"

#include "app/DataChangeBus.h"
#include "app/ui/panels/PanelUtils.h"
#include "astrometry/AstrometryService.h"
#include "core/Star.h"
#include "db/AstrometryRepository.h"
#include "db/DatabaseManager.h"
#include "plotting/qcustomplot.h"

#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QFormLayout>
#include <QFutureWatcher>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QJsonArray>
#include <QLabel>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollArea>
#include <QSpinBox>
#include <QSplitter>
#include <QTabWidget>
#include <QTableWidget>
#include <QTimer>
#include <QVBoxLayout>
#include <QtConcurrent>

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>

namespace astra::astrometry::ui {

namespace {

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
constexpr double kDeg = M_PI / 180.0;

QCPColorGradient viridis()
{
    QCPColorGradient g;
    g.clearColorStops();
    g.setColorInterpolation(QCPColorGradient::ciRGB);
    const struct { double pos; const char* hex; } stops[] = {
        {0.000, "#440154"}, {0.125, "#472d7b"}, {0.250, "#3b528b"}, {0.375, "#2c728e"}, {0.500, "#21918c"},
        {0.625, "#28ae80"}, {0.750, "#5ec962"}, {0.875, "#addc30"}, {1.000, "#fde725"},
    };
    for (const auto& s : stops) g.setColorStopAt(s.pos, QColor(s.hex));
    return g;
}

QColor timeColor(double tYear, double lo, double hi)
{
    static QCPColorGradient g = viridis();
    const double f = hi > lo ? (tYear - lo) / (hi - lo) : 0.5;
    return QColor::fromRgb(g.color(std::clamp(f, 0.0, 1.0), QCPRange(0, 1)));
}

double epochYear(double tDay) { return 2017.5 + tDay / kDaysPerJulianYear; }

/// A value with its error, at the error's precision.
QString fmtVal(double v, double err = kNaN)
{
    if (!std::isfinite(v)) return QStringLiteral("—");
    int dec = 4;
    if (std::isfinite(err) && err > 0) dec = std::clamp(1 - static_cast<int>(std::floor(std::log10(err))), 0, 8);
    else if (std::abs(v) >= 1000) dec = 1;
    else if (std::abs(v) < 0.01 && v != 0) return QString::number(v, 'g', 4);
    return QString::number(v, 'f', dec);
}

QTableWidgetItem* item(const QString& text, bool right = true)
{
    auto* it = new QTableWidgetItem(text);
    it->setFlags(it->flags() & ~Qt::ItemIsEditable);
    if (right) it->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
    return it;
}

/// Sky-plane offset of an orbit at eccentric anomaly E.
void orbitAtE(double A, double B, double F, double G, double e, double E, double& ra, double& dec)
{
    const double X = std::cos(E) - e, Y = std::sqrt(std::max(0.0, 1 - e * e)) * std::sin(E);
    ra = B * X + G * Y;
    dec = A * X + F * Y;
}

/// ... and at true anomaly ν.
void orbitAtNu(double A, double B, double F, double G, double e, double nu, double& ra, double& dec)
{
    const double rho = (1 - e * e) / (1 + e * std::cos(nu));
    const double X = rho * std::cos(nu), Y = rho * std::sin(nu);
    ra = B * X + G * Y;
    dec = A * X + F * Y;
}

QCPCurve* addCurve(QCustomPlot* p, const QVector<double>& x, const QVector<double>& y, const QPen& pen)
{
    auto* c = new QCPCurve(p->xAxis, p->yAxis);
    QVector<double> t(x.size());
    std::iota(t.begin(), t.end(), 0.0);
    c->setData(t, x, y);
    c->setPen(pen);
    c->setLineStyle(QCPCurve::lsLine);
    c->setScatterStyle(QCPScatterStyle::ssNone);
    return c;
}

void addSegment(QCustomPlot* p, double x0, double y0, double x1, double y1, const QPen& pen)
{
    auto* l = new QCPItemLine(p);
    l->start->setCoords(x0, y0);
    l->end->setCoords(x1, y1);
    l->setPen(pen);
    l->setClipToAxisRect(true);
}

struct Effort {
    const char* name;
    int samples, walkers, burn, steps;
};
const Effort kEfforts[] = {
    {"Quick", 1 << 16, 32, 800, 800},
    {"Standard", 1 << 18, 48, 1500, 1500},
    {"Thorough", 1 << 20, 64, 3000, 3000},
};

}  // namespace

AstrometryDialog::AstrometryDialog(std::shared_ptr<Star> star, DatabaseManager* dbm, const QString& projectId,
                                   QWidget* parent)
    : QDialog(parent), _star(std::move(star)), _dbm(dbm), _projectId(projectId)
{
    setupUi();
    if (const double m1 = _star->getSedMass1(); std::isfinite(m1) && m1 > 0) _m1->setValue(m1);
    reload();
}

AstrometryDialog::~AstrometryDialog()
{
    if (_cancel) _cancel->store(true);
    if (auto p = std::static_pointer_cast<McmcProgress>(_progressState)) p->cancel = true;
}

void AstrometryDialog::closeEvent(QCloseEvent* e)
{
    if (_busy) {
        if (QMessageBox::question(this, tr("Astrometric orbit"),
                                  tr("A job is still running. Cancel it and close?"))
            != QMessageBox::Yes) {
            e->ignore();
            return;
        }
        cancelRun();
    }
    QDialog::closeEvent(e);
}

void AstrometryDialog::changeEvent(QEvent* e)
{
    QDialog::changeEvent(e);
    if (e->type() == QEvent::PaletteChange || e->type() == QEvent::StyleChange) redraw();
}

bool AstrometryDialog::eventFilter(QObject* watched, QEvent* e)
{
    if (watched == _sky && e->type() == QEvent::Resize) QTimer::singleShot(0, this, [this] {
            enforceEqualAspect();
            _sky->replot();
        });
    return QDialog::eventFilter(watched, e);
}

// ── Layout ───────────────────────────────────────────────────────────────────

void AstrometryDialog::setupUi()
{
    const QString name = _star->getAlias().isEmpty() ? _star->getSourceId() : _star->getAlias();
    setWindowTitle(tr("Astrometric orbit - %1").arg(name));
    setProperty("astra.kind", QStringLiteral("astrometry"));
    setProperty("astra.starId", _star->getId());
    resize(1500, 950);

    auto* split = new QSplitter(Qt::Horizontal, this);
    split->addWidget(buildLeft());
    split->addWidget(buildRight());
    split->setStretchFactor(0, 0);
    split->setStretchFactor(1, 1);
    split->setSizes({480, 1020});
    auto* lay = new QVBoxLayout(this);
    lay->setContentsMargins(6, 6, 6, 6);
    lay->addWidget(split);

    _poll = new QTimer(this);
    _poll->setInterval(150);
    connect(_poll, &QTimer::timeout, this, [this] {
        auto p = std::static_pointer_cast<McmcProgress>(_progressState);
        if (!p) return;
        static const char* stages[] = {"", "Period search", "Mapping the posterior", "MCMC per solution",
                                       "Summarising"};
        const int s = std::clamp(p->stage.load(), 0, 4);
        const long long tot = std::max<long long>(1, p->total.load());
        _progress->setRange(0, 1000);
        _progress->setValue(static_cast<int>(1000.0 * p->done.load() / tot));
        _progress->setFormat(QStringLiteral("%1 (%2/4)  %p%").arg(QLatin1String(stages[s])).arg(s));
    });
}

QWidget* AstrometryDialog::buildLeft()
{
    auto* w = new QWidget;
    auto* v = new QVBoxLayout(w);
    v->setContentsMargins(0, 0, 0, 0);

    auto* dataBox = new QGroupBox(tr("Gaia DR4 epoch astrometry"));
    auto* dv = new QVBoxLayout(dataBox);
    _dataInfo = new QLabel;
    _dataInfo->setWordWrap(true);
    _dataInfo->setTextInteractionFlags(Qt::TextSelectableByMouse);
    dv->addWidget(_dataInfo);
    auto* db = new QHBoxLayout;
    _fetchButton = new QPushButton(tr("Fetch from Gaia archive"));
    _fetchButton->setToolTip(tr("Download this source's epoch astrometry from the ESA Gaia archive (DataLink)"));
    _importButton = new QPushButton(tr("Import VOTable…"));
    _importButton->setToolTip(tr("Read an epoch_astrometry VOTable (DataLink download or DR4 pre-release file)"));
    db->addWidget(_fetchButton);
    db->addWidget(_importButton);
    dv->addLayout(db);
    connect(_fetchButton, &QPushButton::clicked, this, &AstrometryDialog::fetchFromGaia);
    connect(_importButton, &QPushButton::clicked, this, &AstrometryDialog::importFile);
    v->addWidget(dataBox);

    auto* fitBox = new QGroupBox(tr("Orbit search (MCMC)"));
    auto* form = new QFormLayout(fitBox);
    _pMin = new QDoubleSpinBox;
    _pMin->setRange(0.1, 1e6);
    _pMin->setDecimals(2);
    _pMin->setValue(2.0);
    _pMin->setSuffix(QStringLiteral(" d"));
    _pMax = new QDoubleSpinBox;
    _pMax->setRange(1.0, 1e6);
    _pMax->setDecimals(0);
    _pMax->setValue(8000);
    _pMax->setSuffix(QStringLiteral(" d"));
    _pMax->setToolTip(tr("Periods well beyond the ~2000 d baseline are allowed but poorly constrained"));
    auto* pRow = new QHBoxLayout;
    pRow->addWidget(_pMin);
    pRow->addWidget(new QLabel(QStringLiteral("–")));
    pRow->addWidget(_pMax);
    form->addRow(tr("Period range"), pRow);
    _eMax = new QDoubleSpinBox;
    _eMax->setRange(0.0, 0.99);
    _eMax->setSingleStep(0.05);
    _eMax->setValue(0.95);
    form->addRow(tr("Max. eccentricity"), _eMax);
    _fitJitter = new QCheckBox(tr("Fit per-transit jitter"));
    _fitJitter->setChecked(true);
    _fitJitter->setToolTip(tr("An extra error added in quadrature to every transit: absorbs the attitude and "
                              "calibration noise the CCDs of one transit share"));
    form->addRow(QString(), _fitJitter);
    _effort = new QComboBox;
    for (const Effort& e : kEfforts) _effort->addItem(QLatin1String(e.name));
    _effort->setCurrentIndex(1);
    form->addRow(tr("Effort"), _effort);
    _maxSolutions = new QSpinBox;
    _maxSolutions->setRange(1, 20);
    _maxSolutions->setValue(5);
    form->addRow(tr("Max. solutions"), _maxSolutions);
    _rvWeight = new QDoubleSpinBox;
    _rvWeight->setRange(0.01, 100.0);
    _rvWeight->setDecimals(2);
    _rvWeight->setValue(1.0);
    _rvWeight->setToolTip(tr("Weight w of the radial velocities in a joint fit: ln L = ln L_astrometry + "
                             "w ln L_RV. 1 is the plain joint likelihood; each data set fits its own "
                             "jitter, which already balances the two."));
    form->addRow(tr("RV weight"), _rvWeight);
    _kMaxFactor = new QDoubleSpinBox;
    _kMaxFactor->setRange(0.5, 100.0);
    _kMaxFactor->setDecimals(1);
    _kMaxFactor->setSingleStep(0.5);
    _kMaxFactor->setValue(1.5);
    _kMaxFactor->setPrefix(tr("K ≤ "));
    _kMaxFactor->setSuffix(tr(" × RV span"));
    _kMaxFactor->setToolTip(tr("Bound on the RV semi-amplitudes in a joint fit, as in the RV χ² landscape: "
                               "K₁ and K₂ at most this many times the span of the measured velocities, γ "
                               "within that amplitude of them. Keeps sparse RVs from being fitted with a "
                               "spike of huge amplitude between the points. Each solution's bound is "
                               "never below twice the K its astrometric orbit implies for a dark "
                               "companion. Raise it when the RVs cover only a small part of the orbit "
                               "near a velocity extreme."));
    form->addRow(tr("RV amplitude"), _kMaxFactor);
    auto* runRow = new QHBoxLayout;
    _runButton = new QPushButton(tr("Find orbits"));
    _cancelButton = new QPushButton(tr("Cancel"));
    _cancelButton->setEnabled(false);
    _rvButton = new QPushButton(tr("Fit with RVs"));
    _rvButton->setToolTip(tr("Search the epoch astrometry and the star's radial velocities together (SB1, "
                             "or SB2 with companion points): shared P, e, T_p; K and ω from the RVs; "
                             "inclination, node and photocentre size from the astrometry. No RV orbit is "
                             "needed; the best RV fit, if any, is tried as a candidate. Gives the true "
                             "companion mass (SB2: both dynamical masses)."));
    runRow->addWidget(_runButton);
    runRow->addWidget(_rvButton);
    runRow->addWidget(_cancelButton);
    form->addRow(runRow);
    _progress = new QProgressBar;
    _progress->setVisible(false);
    form->addRow(_progress);
    _status = new QLabel;
    _status->setWordWrap(true);
    form->addRow(_status);
    connect(_runButton, &QPushButton::clicked, this, &AstrometryDialog::runMcmc);
    connect(_rvButton, &QPushButton::clicked, this, &AstrometryDialog::runJointRv);
    connect(_cancelButton, &QPushButton::clicked, this, &AstrometryDialog::cancelRun);
    v->addWidget(fitBox);

    auto* solBox = new QGroupBox(tr("Possible solutions"));
    auto* sv = new QVBoxLayout(solBox);
    _solutions = new QTableWidget(0, 10);
    _solutions->setHorizontalHeaderLabels({tr("Run"), tr("#"), tr("P [d]"), tr("e"), tr("a₀ [mas]"),
                                           tr("i [°]"), tr("Prob."), tr("ΔBIC"), tr("f(M) [M☉]"),
                                           tr("Adopted")});
    _solutions->setSelectionBehavior(QAbstractItemView::SelectRows);
    _solutions->setSelectionMode(QAbstractItemView::SingleSelection);
    _solutions->verticalHeader()->setVisible(false);
    _solutions->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    _solutions->setToolTip(tr("Each row is one period mode of a run. Prob. is its share of the run's "
                              "posterior; ΔBIC > 10 means strong evidence for the orbit over a single star."));
    sv->addWidget(_solutions);
    auto* sb = new QHBoxLayout;
    _adoptButton = new QPushButton(tr("Adopt"));
    _deleteButton = new QPushButton(tr("Delete run"));
    sb->addWidget(_adoptButton);
    sb->addWidget(_deleteButton);
    sb->addStretch();
    sv->addLayout(sb);
    connect(_solutions, &QTableWidget::itemSelectionChanged, this, &AstrometryDialog::onSolutionSelected);
    connect(_adoptButton, &QPushButton::clicked, this, &AstrometryDialog::adoptSelected);
    connect(_deleteButton, &QPushButton::clicked, this, &AstrometryDialog::deleteSelectedRun);
    v->addWidget(solBox, 2);

    auto* parBox = new QGroupBox(tr("Parameters of the selected solution"));
    auto* pv = new QVBoxLayout(parBox);
    auto* m1Row = new QHBoxLayout;
    m1Row->addWidget(new QLabel(tr("Primary mass M₁")));
    _m1 = new QDoubleSpinBox;
    _m1->setRange(0.01, 300);
    _m1->setDecimals(2);
    _m1->setValue(1.0);
    _m1->setSuffix(QStringLiteral(" M☉"));
    _m1->setToolTip(tr("For the mass of a dark companion from the mass function"));
    m1Row->addWidget(_m1);
    m1Row->addStretch();
    pv->addLayout(m1Row);
    connect(_m1, &QDoubleSpinBox::valueChanged, this, &AstrometryDialog::fillParameters);
    _params = new QTableWidget(0, 5);
    _params->setHorizontalHeaderLabels({tr("Parameter"), tr("Median"), tr("+1σ"), tr("−1σ"), tr("Orbit shown")});
    _params->horizontalHeaderItem(4)->setToolTip(
        tr("The representative orbit: the posterior draw closest to the medians. The plots draw it."));
    _params->verticalHeader()->setVisible(false);
    _params->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    _params->horizontalHeader()->setStretchLastSection(true);
    pv->addWidget(_params);
    v->addWidget(parBox, 3);
    return w;
}

QWidget* AstrometryDialog::buildRight()
{
    auto* split = new QSplitter(Qt::Vertical);

    auto* skyBox = new QWidget;
    auto* skyLay = new QVBoxLayout(skyBox);
    skyLay->setContentsMargins(0, 0, 0, 0);
    auto* toggles = new QHBoxLayout;
    _showTransits = new QCheckBox(tr("Transits"));
    _showTransits->setChecked(true);
    _showTransits->setToolTip(tr("Every transit constrains only the along-scan direction: drawn as a bar "
                                 "(±1σ) along the scan, placed at the model position moved by the residual"));
    _showVisits = new QCheckBox(tr("2-D positions"));
    _showVisits->setChecked(false);
    _showVisits->setToolTip(tr("Transits of one visit combined into a 2-D position with its covariance "
                               "ellipse (1σ). Visits scanned from a single direction stay 1-D."));
    _showDraws = new QCheckBox(tr("Posterior"));
    _showDraws->setToolTip(tr("40 orbits drawn from the posterior of the selected solution"));
    _showDraws->setChecked(true);
    _visitWindow = new QDoubleSpinBox;
    _visitWindow->setRange(0.0, 500.0);
    _visitWindow->setDecimals(0);
    _visitWindow->setSuffix(QStringLiteral(" d"));
    _visitWindow->setSpecialValueText(tr("auto"));
    _visitWindow->setValue(0.0);
    _visitWindow->setToolTip(tr("Time window combined into one 2-D position. One visit (a few days) is "
                                "scanned from a single direction and stays 1-D; a wider window adds "
                                "visits with other scan angles, with the fitted orbital motion inside the "
                                "window taken out. auto: P/10 (4-120 d) with an orbit, else 4 d."));
    toggles->addWidget(_showTransits);
    toggles->addWidget(_showVisits);
    toggles->addWidget(new QLabel(tr("window")));
    toggles->addWidget(_visitWindow);
    toggles->addWidget(_showDraws);
    connect(_visitWindow, &QDoubleSpinBox::valueChanged, this, [this] {
        drawSky();
        fillVisits();
    });
    toggles->addStretch();
    for (auto* c : {_showTransits, _showVisits, _showDraws})
        connect(c, &QCheckBox::toggled, this, [this] { drawSky(); });
    skyLay->addLayout(toggles);
    _sky = new QCustomPlot;
    _sky->setInteractions(QCP::iRangeDrag | QCP::iRangeZoom);
    _sky->installEventFilter(this);
    _sky->setProperty("astra.plot", QStringLiteral("astrometry_sky"));
    // Layout built once: title on top, the colour scale of the epoch on the right.
    _sky->plotLayout()->insertRow(0);
    _skyTitle = new QCPTextElement(_sky, QString(), QFont(font().family(), font().pointSize() + 1, QFont::Bold));
    _sky->plotLayout()->addElement(0, 0, _skyTitle);
    _skyScale = new QCPColorScale(_sky);
    _sky->plotLayout()->addElement(1, 1, _skyScale);
    _skyScale->setGradient(viridis());
    _skyScale->setBarWidth(10);
    _skyScale->axis()->setLabel(tr("Epoch [yr]"));
    auto* group = new QCPMarginGroup(_sky);
    _sky->axisRect()->setMarginGroup(QCP::msBottom | QCP::msTop, group);
    _skyScale->setMarginGroup(QCP::msBottom | QCP::msTop, group);
    skyLay->addWidget(_sky, 1);
    split->addWidget(skyBox);

    _tabs = new QTabWidget;
    auto* residW = new QWidget;
    auto* rl = new QVBoxLayout(residW);
    rl->setContentsMargins(0, 0, 0, 0);
    _residMode = new QComboBox;
    _residMode->addItems({tr("Residuals (O−C) vs time"), tr("Orbital signal vs time"),
                          tr("Orbital signal vs phase")});
    connect(_residMode, &QComboBox::currentIndexChanged, this, [this] { drawResiduals(); });
    auto* rTop = new QHBoxLayout;
    rTop->addWidget(_residMode);
    rTop->addStretch();
    rl->addLayout(rTop);
    _resid = new QCustomPlot;
    _resid->setInteractions(QCP::iRangeDrag | QCP::iRangeZoom);
    _resid->setProperty("astra.plot", QStringLiteral("astrometry_residuals"));
    rl->addWidget(_resid, 1);
    _tabs->addTab(residW, tr("Along-scan"));

    _pgram = new QCustomPlot;
    _pgram->setInteractions(QCP::iRangeDrag | QCP::iRangeZoom);
    _pgram->axisRect()->setRangeZoom(Qt::Horizontal);
    _pgram->axisRect()->setRangeDrag(Qt::Horizontal);
    _pgram->setProperty("astra.plot", QStringLiteral("astrometry_period_search"));
    _tabs->addTab(_pgram, tr("Period search"));

    _rvPlot = new QCustomPlot;
    _rvPlot->setInteractions(QCP::iRangeDrag | QCP::iRangeZoom);
    _rvPlot->setProperty("astra.plot", QStringLiteral("astrometry_rv"));
    _tabs->addTab(_rvPlot, tr("Radial velocity"));

    _visits = new QTableWidget(0, 10);
    _visits->setHorizontalHeaderLabels({tr("Epoch [yr]"), tr("Transits"), tr("Δα* [mas]"), tr("σ(Δα*)"),
                                        tr("Δδ [mas]"), tr("σ(Δδ)"), tr("ρ"), tr("Scan spread [°]"),
                                        tr("Dimension"), tr("Error ellipse (a, b, PA)")});
    _visits->verticalHeader()->setVisible(false);
    _visits->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    _visits->setToolTip(tr("Orbital photocentre offset per visit relative to the barycentre (model "
                           "parallax and proper motion removed), with the full covariance"));
    _tabs->addTab(_visits, tr("Visits (RA/Dec)"));

    _transits = new QTableWidget(0, 10);
    _transits->setHorizontalHeaderLabels({tr("Use"), tr("BJD (TCB)"), tr("Epoch [yr]"), tr("w [mas]"),
                                          tr("σ_w [mas]"), tr("Scan angle [°]"), tr("f_AL"), tr("CCDs"),
                                          tr("CCD scatter [mas]"), tr("O−C [mas]")});
    _transits->verticalHeader()->setVisible(false);
    _transits->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    connect(_transits, &QTableWidget::itemChanged, this, [this](QTableWidgetItem* it) {
        if (_fillingTransits || it->column() != 0) return;
        onTransitToggled(it->data(Qt::UserRole).toInt(), it->checkState() == Qt::Checked);
    });
    _tabs->addTab(_transits, tr("Transits"));

    split->addWidget(_tabs);
    split->setStretchFactor(0, 3);
    split->setStretchFactor(1, 2);
    return split;
}

// ── Data ─────────────────────────────────────────────────────────────────────

void AstrometryDialog::reload()
{
    _epochs = _dbm->astrometry().epochsForStar(_star->getId());
    _fits = _dbm->astrometry().fitsForStar(_star->getId());
    updateDataInfo();
    fillSolutions();
    if (_epochs) {
        const double T = _epochs->baselineDays();
        if (T > 0 && _pMax->value() == 8000) _pMax->setValue(std::max(2000.0, std::round(4 * T)));
    }
    redraw();
}

void AstrometryDialog::updateDataInfo()
{
    QString warn;
    const QString sid = dr4SourceIdFor(*_star, &warn);
    if (!_epochs) {
        _dataInfo->setText(sid.isEmpty() ? tr("No epoch astrometry. The star has no Gaia source id; import a "
                                              "VOTable instead.")
                                         : tr("No epoch astrometry yet for Gaia DR4 %1.").arg(sid)
                                               + (warn.isEmpty() ? QString() : QStringLiteral("<br><i>%1</i>").arg(warn.toHtmlEscaped())));
    } else {
        const EpochAstrometry& e = *_epochs;
        _dataInfo->setText(
            tr("<b>%1 %2</b><br>%3 transits (%4 used, %5 CCD measurements), baseline %6 d<br>"
               "Tangent point α₀ = %7°, δ₀ = %8°; AGIS excess noise %9 mas<br>"
               "<span style='color:gray'>From %10, %11</span>")
                .arg(e.release.toHtmlEscaped(), e.sourceId)
                .arg(e.transits.size())
                .arg(e.activeCount())
                .arg(e.nCcdUsed)
                .arg(e.baselineDays(), 0, 'f', 0)
                .arg(e.ra0, 0, 'f', 6)
                .arg(e.dec0, 0, 'f', 6)
                .arg(e.excessNoise, 0, 'f', 3)
                .arg(e.origin.toHtmlEscaped(), e.fetchedAt.toLocalTime().toString(QStringLiteral("yyyy-MM-dd HH:mm"))));
    }
    _fetchButton->setEnabled(!_busy && !sid.isEmpty());
    _runButton->setEnabled(!_busy && _epochs && _epochs->activeCount() > kNumLin + 3);
    _rvButton->setEnabled(_runButton->isEnabled());
}

void AstrometryDialog::fetchFromGaia()
{
    QString warn;
    const QString sid = dr4SourceIdFor(*_star, &warn);
    if (sid.isEmpty()) return;
    if (!warn.isEmpty()
        && QMessageBox::question(this, tr("Gaia archive"), warn + tr("\n\nFetch anyway?")) != QMessageBox::Yes)
        return;
    _cancel = std::make_shared<std::atomic<bool>>(false);
    setBusy(true, tr("Downloading epoch astrometry of Gaia DR4 %1 …").arg(sid));
    auto cancel = _cancel;
    auto* watcher = new QFutureWatcher<FetchResult>(this);
    connect(watcher, &QFutureWatcher<FetchResult>::finished, this, [this, watcher] {
        watcher->deleteLater();
        const FetchResult r = watcher->result();
        setBusy(false);
        if (!r.data) {
            _status->setText(r.error);
            if (!r.error.contains(QLatin1String("Cancelled")))
                QMessageBox::warning(this, tr("Gaia archive"),
                                     r.error + (r.unavailable ? tr("\n\nThe archive is busy; try again later.")
                                                              : QString()));
            return;
        }
        EpochAstrometry ea = *r.data;
        if (_epochs) keepExclusions(*_epochs, ea);
        storeEpochs(std::move(ea));
        _status->setText(tr("Downloaded %1 transits.").arg(_epochs ? _epochs->transits.size() : 0));
    });
    watcher->setFuture(QtConcurrent::run([sid, cancel] { return fetchFromGaiaArchive(sid, cancel.get()); }));
}

void AstrometryDialog::importFile()
{
    const QString path = QFileDialog::getOpenFileName(this, tr("Import Gaia epoch astrometry"), QString(),
                                                      tr("VOTable (*.xml *.vot *.votable);;All files (*)"));
    if (path.isEmpty()) return;
    QString err;
    auto all = importEpochAstrometryFile(path, &err);
    if (all.empty()) {
        QMessageBox::warning(this, tr("Import"), err.isEmpty() ? tr("No epoch astrometry in the file") : err);
        return;
    }
    QString pick;
    const QString sid = dr4SourceIdFor(*_star);
    if (all.count(sid)) {
        pick = sid;
    } else if (all.size() == 1) {
        pick = all.begin()->first;
    } else {
        QStringList ids;
        for (const auto& [id, ea] : all) ids << id;
        bool ok = false;
        pick = QInputDialog::getItem(this, tr("Import"),
                                     tr("The file holds several sources and none is this star's (%1). "
                                        "Which one belongs to it?").arg(sid.isEmpty() ? tr("no id") : sid),
                                     ids, 0, false, &ok);
        if (!ok) return;
    }
    if (!sid.isEmpty() && pick != sid
        && QMessageBox::question(this, tr("Import"),
                                 tr("The data are for source %1, but the star's id is %2. Import anyway?")
                                     .arg(pick, sid))
               != QMessageBox::Yes)
        return;
    EpochAstrometry ea = all.at(pick);
    if (_epochs) keepExclusions(*_epochs, ea);
    storeEpochs(std::move(ea));
}

void AstrometryDialog::storeEpochs(EpochAstrometry ea)
{
    if (!_dbm->astrometry().saveEpochs(_star->getId(), ea)) {
        QMessageBox::warning(this, tr("Astrometry"), tr("Saving the epoch astrometry failed; see the log."));
        return;
    }
    notifyChanged();
    reload();
}

void AstrometryDialog::onTransitToggled(int index, bool active)
{
    if (!_epochs || index < 0 || index >= static_cast<int>(_epochs->transits.size())) return;
    _epochs->transits[index].active = active;
    _dbm->astrometry().saveEpochs(_star->getId(), *_epochs);
    updateDataInfo();
    _status->setText(tr("Transit selection changed; run the orbit search again to use it."));
    drawSky();
    drawResiduals();
    fillVisits();
    notifyChanged();
}

void AstrometryDialog::notifyChanged()
{
    syncStarSummary(*_dbm, *_star);
    DataChangeBus::instance().postStarDataChanged(_projectId, _star->getId(), QStringLiteral("astrometry"));
    emit astrometryChanged();
}

// ── MCMC ─────────────────────────────────────────────────────────────────────

void AstrometryDialog::setBusy(bool busy, const QString& what)
{
    _busy = busy;
    _cancelButton->setEnabled(busy);
    _importButton->setEnabled(!busy);
    _progress->setVisible(busy);
    if (busy) {
        _progress->setRange(0, 0);
        _status->setText(what);
    } else {
        _poll->stop();
    }
    updateDataInfo();
}

void AstrometryDialog::cancelRun()
{
    if (_cancel) _cancel->store(true);
    if (auto p = std::static_pointer_cast<McmcProgress>(_progressState)) p->cancel = true;
}

void AstrometryDialog::runMcmc()
{
    if (!_epochs || _busy) return;
    McmcConfig cfg;
    cfg.periodMin = _pMin->value();
    cfg.periodMax = _pMax->value();
    cfg.eccMax = _eMax->value();
    cfg.fitJitter = _fitJitter->isChecked();
    const Effort& eff = kEfforts[std::clamp(_effort->currentIndex(), 0, 2)];
    cfg.nPriorSamples = eff.samples;
    cfg.nWalkers = eff.walkers;
    cfg.nBurn = eff.burn;
    cfg.nSteps = eff.steps;
    cfg.maxSolutions = _maxSolutions->value();
    cfg.seed = static_cast<quint64>(QDateTime::currentMSecsSinceEpoch());
    if (cfg.periodMax <= cfg.periodMin) {
        QMessageBox::warning(this, tr("Orbit search"), tr("The period range is empty."));
        return;
    }
    const ModelData data = ModelData::from(*_epochs);
    auto progress = std::make_shared<McmcProgress>();
    _progressState = progress;
    _cancel.reset();
    setBusy(true, tr("Searching %1 transits for orbits …").arg(data.size()));
    _poll->start();
    const QString starId = _star->getId();
    auto* watcher = new QFutureWatcher<McmcResult>(this);
    connect(watcher, &QFutureWatcher<McmcResult>::finished, this, [this, watcher, starId] {
        watcher->deleteLater();
        const McmcResult r = watcher->result();
        _progressState.reset();
        setBusy(false);
        if (r.cancelled) {
            _status->setText(tr("Cancelled."));
            return;
        }
        if (!r.ok) {
            _status->setText(r.error);
            QMessageBox::warning(this, tr("Orbit search"), r.error);
            return;
        }
        auto recs = recordsFromResult(r, starId);
        const bool hasAdopted = std::any_of(_fits.begin(), _fits.end(), [](const auto& f) { return f.isBest; });
        if (!_dbm->astrometry().saveFits(recs)) {
            QMessageBox::warning(this, tr("Orbit search"), tr("Saving the solutions failed; see the log."));
            return;
        }
        // The first significant solution is adopted when the star has none yet.
        if (!hasAdopted && !recs.empty() && recs.front().deltaBic > 10.0)
            _dbm->astrometry().setBest(starId, recs.front().id);
        const AstrometryFitRecord& top = recs.front();
        _status->setText(tr("%1 solution(s). Most probable: P = %2 d (%3 %), %4.")
                             .arg(recs.size())
                             .arg(fmtVal(top.value("period"), top.q.at("period").errUp()))
                             .arg(100.0 * top.probability, 0, 'f', 1)
                             .arg(significanceText(top)));
        notifyChanged();
        reload();
        // Select the new run's best solution.
        for (int row = 0; row < _solutions->rowCount(); ++row)
            if (_solutions->item(row, 0)->data(Qt::UserRole).toString() == top.id) {
                _solutions->selectRow(row);
                break;
            }
    });
    watcher->setFuture(QtConcurrent::run([data, cfg, progress] { return runAstrometryMcmc(data, cfg, progress.get()); }));
}

void AstrometryDialog::runJointRv()
{
    if (!_epochs || _busy) return;
    const RvInputs rv = rvInputsFor(*_star);
    if (!rv.error.isEmpty()) {
        QMessageBox::information(this, tr("Fit with RVs"), rv.error);
        return;
    }
    JointConfig cfg;
    cfg.search = true;
    cfg.periodMin = _pMin->value();
    cfg.periodMax = _pMax->value();
    cfg.maxSolutions = _maxSolutions->value();
    cfg.rvWeight = _rvWeight->value();
    cfg.kMaxFactor = _kMaxFactor->value();
    cfg.eccMax = _eMax->value();
    cfg.fitJitter = _fitJitter->isChecked();
    const Effort& eff = kEfforts[std::clamp(_effort->currentIndex(), 0, 2)];
    cfg.nWalkers = eff.walkers;
    cfg.nBurn = eff.burn + eff.burn / 3;
    cfg.nSteps = eff.steps + eff.steps / 3;
    cfg.m1 = _m1->value();
    cfg.m1Err = std::abs(_m1->value() - rv.m1) < 1e-9 ? rv.m1Err : 0.0;
    cfg.seed = static_cast<quint64>(QDateTime::currentMSecsSinceEpoch());
    const ModelData data = ModelData::from(*_epochs);
    auto progress = std::make_shared<McmcProgress>();
    _progressState = progress;
    _cancel.reset();
    if (cfg.periodMax <= cfg.periodMin) {
        QMessageBox::warning(this, tr("Fit with RVs"), tr("The period range is empty."));
        return;
    }
    const QString what = rv.data.nSecondary() > 0
                             ? tr("Searching %1 transits and %2 radial velocities (SB2, %3 of the companion) …")
                                   .arg(data.size()).arg(rv.data.size()).arg(rv.data.nSecondary())
                             : tr("Searching %1 transits and %2 radial velocities …").arg(data.size()).arg(rv.data.size());
    setBusy(true, what);
    _poll->start();
    const QString starId = _star->getId();
    const QString rvFitId = rv.rvFitId;
    auto* watcher = new QFutureWatcher<JointResult>(this);
    connect(watcher, &QFutureWatcher<JointResult>::finished, this, [this, watcher, starId, rvFitId] {
        watcher->deleteLater();
        const JointResult r = watcher->result();
        _progressState.reset();
        setBusy(false);
        if (r.cancelled) {
            _status->setText(tr("Cancelled."));
            return;
        }
        if (!r.ok) {
            _status->setText(r.error);
            QMessageBox::warning(this, tr("Fit with RVs"), r.error);
            return;
        }
        auto recs = recordsFromJointResult(r, starId, rvFitId);
        const AstrometryFitRecord& rec = recs.front();
        // Adopt a significant joint fit unless a different orbit is adopted.
        bool blocked = false;
        for (const auto& f : _fits)
            if (f.isBest) {
                const double p = f.value("period");
                blocked = !std::isfinite(p) || std::abs(p - rec.bestShape().period) > 0.05 * p;
            }
        const bool adopt = !blocked && rec.deltaBic > 10.0;
        // Each solution's RV orbit also becomes an RV fit on the RV curve; the
        // adopted one is the best RV fit if the star has none yet.
        const QStringList rvFits = addJointRvFits(*_dbm, _projectId, _star, recs, adopt);
        if (!_dbm->astrometry().saveFits(recs)) {
            QMessageBox::warning(this, tr("Fit with RVs"), tr("Saving the solutions failed; see the log."));
            return;
        }
        if (adopt) _dbm->astrometry().setBest(starId, rec.id);
        const auto jq = jointQuantitiesOf(rec);
        _status->setText(tr("%1 solution(s). Most probable: P = %2 d (%3 %), i = %4°, %5 (p = %6), "
                            "ω_ast − ω_RV = %7°.")
                             .arg(recs.size())
                             .arg(fmtVal(rec.value("period"), rec.q.at("period").errUp()))
                             .arg(100.0 * rec.probability, 0, 'f', 1)
                             .arg(fmtVal(rec.value("inc"), rec.q.at("inc").errUp()))
                             .arg(significanceText(rec))
                             .arg(r.modes.front().astroPValue, 0, 'g', 2)
                             .arg(fmtVal(jq.at("delta_omega").median, jq.at("delta_omega").errUp())) +
                         (rvFits.isEmpty() ? QString()
                                           : tr(" %n RV fit(s) added to the RV curve.", nullptr, rvFits.size())));
        notifyChanged();
        reload();
        for (int row = 0; row < _solutions->rowCount(); ++row)
            if (_solutions->item(row, 0)->data(Qt::UserRole).toString() == rec.id) {
                _solutions->selectRow(row);
                break;
            }
        _tabs->setCurrentWidget(_rvPlot);
    });
    watcher->setFuture(QtConcurrent::run([data, rv, cfg, progress] {
        return runJointRvAstrometry(data, rv.data, rv.start, cfg, progress.get());
    }));
}

// ── Solutions ────────────────────────────────────────────────────────────────

void AstrometryDialog::fillSolutions()
{
    const QSignalBlocker block(_solutions);
    QString keep;
    if (const auto* f = selectedFit()) keep = f->id;
    _solutions->setRowCount(0);
    int selectRow = -1;
    for (const AstrometryFitRecord& f : _fits) {
        const int row = _solutions->rowCount();
        _solutions->insertRow(row);
        const bool joint = isJointRecord(f);
        auto* first = item(f.createdAt.toLocalTime().toString(QStringLiteral("MM-dd HH:mm"))
                               + (joint ? tr(" RV+astrom.") : QString()),
                           false);
        first->setData(Qt::UserRole, f.id);
        if (joint) first->setToolTip(tr("Joint fit of the astrometry and the radial velocities"));
        _solutions->setItem(row, 0, first);
        _solutions->setItem(row, 1, item(QString::number(f.rank)));
        auto e = [&](const char* q) { return f.q.count(q) ? f.q.at(q) : Estimate{kNaN, kNaN, kNaN, kNaN}; };
        const Estimate P = e("period");
        _solutions->setItem(row, 2, item(fmtVal(P.median, 0.5 * (P.hi - P.lo))));
        _solutions->setItem(row, 3, item(fmtVal(e("ecc").median, 0.5 * (e("ecc").hi - e("ecc").lo))));
        _solutions->setItem(row, 4, item(fmtVal(e("a0").median, 0.5 * (e("a0").hi - e("a0").lo))));
        _solutions->setItem(row, 5, item(fmtVal(e("inc").median, 0.5 * (e("inc").hi - e("inc").lo))));
        _solutions->setItem(row, 6, item(joint ? tr("joint")
                                               : QString::number(100.0 * f.probability, 'f', 1) + QStringLiteral(" %")));
        auto* bic = item(QString::number(f.deltaBic, 'f', 1));
        bic->setToolTip(significanceText(f));
        if (f.deltaBic < 10) bic->setForeground(QColor(f.deltaBic < 0 ? "#c0392b" : "#d68910"));
        _solutions->setItem(row, 7, bic);
        _solutions->setItem(row, 8, item(fmtVal(e("mass_function").median,
                                                0.5 * (e("mass_function").hi - e("mass_function").lo))));
        _solutions->setItem(row, 9, item(f.isBest ? QStringLiteral("✓") : QString(), false));
        if (f.periodExceedsBaseline)
            for (int c = 2; c <= 5; ++c)
                _solutions->item(row, c)->setToolTip(tr("Period longer than the data baseline: poorly constrained"));
        if (f.id == keep || (keep.isEmpty() && selectRow < 0 && f.isBest)) selectRow = row;
    }
    if (selectRow < 0 && _solutions->rowCount() > 0) selectRow = 0;
    if (selectRow >= 0) _solutions->selectRow(selectRow);
    _adoptButton->setEnabled(selectRow >= 0);
    _deleteButton->setEnabled(selectRow >= 0);
    updateAdoptButton();
}

void AstrometryDialog::updateAdoptButton()
{
    const AstrometryFitRecord* f = selectedFit();
    _adoptButton->setText(f && f->isBest ? tr("Un-adopt") : tr("Adopt"));
}

const AstrometryFitRecord* AstrometryDialog::selectedFit() const
{
    const auto rows = _solutions->selectionModel() ? _solutions->selectionModel()->selectedRows() : QModelIndexList{};
    if (rows.isEmpty()) return nullptr;
    const QString id = _solutions->item(rows.first().row(), 0)->data(Qt::UserRole).toString();
    for (const auto& f : _fits)
        if (f.id == id) return &f;
    return nullptr;
}

void AstrometryDialog::onSolutionSelected()
{
    _adoptButton->setEnabled(selectedFit() != nullptr);
    _deleteButton->setEnabled(selectedFit() != nullptr);
    updateAdoptButton();
    redraw();
}

void AstrometryDialog::adoptSelected()
{
    const AstrometryFitRecord* f = selectedFit();
    if (!f) return;
    const QString id = f->isBest ? QString() : f->id;   // toggles
    _dbm->astrometry().setBest(_star->getId(), id);
    notifyChanged();
    reload();
}

void AstrometryDialog::deleteSelectedRun()
{
    const AstrometryFitRecord* f = selectedFit();
    if (!f) return;
    const QString runId = f->runId;
    int n = 0;
    for (const auto& g : _fits) n += g.runId == runId;
    std::vector<AstrometryFitRecord> run;
    int nRv = 0;
    for (const auto& g : _fits)
        if (g.runId == runId) {
            run.push_back(g);
            nRv += !g.results.value("rv_joint").toObject().value("created_rv_fit_id").toString().isEmpty();
        }
    const QString question = nRv > 0 ? tr("Delete this run, its %1 solution(s) and the %2 RV fit(s) it added?")
                                           .arg(n).arg(nRv)
                                     : tr("Delete this run and its %n solution(s)?", nullptr, n);
    if (QMessageBox::question(this, tr("Delete run"), question) != QMessageBox::Yes) return;
    for (const auto& g : run) _dbm->astrometry().deleteFit(g.id);
    deleteJointRvFits(*_dbm, _projectId, _star, run);
    notifyChanged();
    reload();
}

// ── Drawing ──────────────────────────────────────────────────────────────────

void AstrometryDialog::redraw()
{
    drawSky();
    drawResiduals();
    drawPeriodogram();
    drawRv();
    fillParameters();
    fillVisits();
    fillTransits();
}

double AstrometryDialog::visitWindow(const KeplerShape* orbit) const
{
    return _visitWindow->value() > 0 ? _visitWindow->value() : defaultVisitWindow(orbit);
}

void AstrometryDialog::enforceEqualAspect()
{
    // Same mas per pixel on both axes, showing at least the data box.
    const QVariant box = _sky->property("astra.dataBox");
    if (!box.isValid()) return;
    const QRectF r = box.toRectF();
    const double W = std::max(1, _sky->axisRect()->width());
    const double H = std::max(1, _sky->axisRect()->height());
    const double s = std::max(r.width() / W, r.height() / H);
    const QPointF c = r.center();
    _sky->xAxis->setRange(c.x() - s * W / 2, c.x() + s * W / 2);
    _sky->yAxis->setRange(c.y() - s * H / 2, c.y() + s * H / 2);
}

void AstrometryDialog::drawSky()
{
    QCustomPlot* p = _sky;
    p->clearPlottables();
    p->clearItems();
    PanelUtils::stylePlot(p);
    p->xAxis->setLabel(QStringLiteral("Δα cos δ [mas]"));
    p->yAxis->setLabel(QStringLiteral("Δδ [mas]"));
    p->xAxis->setRangeReversed(true);   // east to the left, as on the sky
    const QColor fg = PanelUtils::plotTextColor();
    const QColor muted = PanelUtils::plotAnnotationColor();

    if (!_epochs || _epochs->activeCount() == 0) {
        auto* t = new QCPItemText(p);
        t->position->setType(QCPItemPosition::ptAxisRectRatio);
        t->position->setCoords(0.5, 0.5);
        t->setText(tr("No epoch astrometry: fetch it from the Gaia archive or import a VOTable."));
        t->setColor(muted);
        _skyTitle->setText(QString());
        _skyScale->setVisible(false);
        p->setProperty("astra.dataBox", QVariant());
        p->replot();
        return;
    }

    const ModelData d = ModelData::from(*_epochs);
    const AstrometryFitRecord* fit = selectedFit();
    KeplerShape shape;
    std::array<double, kNumLin> x{};
    double jit = 0.0;
    if (fit) {
        shape = fit->bestShape();
        x = fit->bestX();
        jit = fit->bestJitter();
    } else {
        x = solveLinear(d, nullptr, 0.0).x;
    }
    const KeplerShape* orbit = fit ? &shape : nullptr;
    const double y0 = epochYear(d.tDay.front()), y1 = epochYear(d.tDay.back());
    double xmin = 0, xmax = 0, ymin = 0, ymax = 0;
    auto grow = [&](double a, double b) {
        if (!std::isfinite(a) || !std::isfinite(b)) return;
        xmin = std::min(xmin, a);
        xmax = std::max(xmax, a);
        ymin = std::min(ymin, b);
        ymax = std::max(ymax, b);
    };

    if (fit) {
        const double A = x[kA], B = x[kB], F = x[kF], G = x[kG], e = shape.ecc;
        // Posterior orbits, faint.
        if (_showDraws->isChecked()) {
            const auto draws = fit->draws();
            QColor dc = muted;
            dc.setAlpha(45);
            const int nd = std::min<int>(40, static_cast<int>(draws.size()));
            for (int i = 0; i < nd; ++i) {
                const auto& dr = draws[i * draws.size() / nd];
                QVector<double> xs, ys;
                for (int k = 0; k <= 200; ++k) {
                    double ra, de;
                    orbitAtE(dr[dA], dr[dB], dr[dF], dr[dG], dr[dE], 2 * M_PI * k / 200, ra, de);
                    xs << ra;
                    ys << de;
                }
                addCurve(p, xs, ys, QPen(dc, 1));
            }
        }
        // Best orbit.
        QVector<double> xs, ys;
        for (int k = 0; k <= 400; ++k) {
            double ra, de;
            orbitAtE(A, B, F, G, e, 2 * M_PI * k / 400, ra, de);
            xs << ra;
            ys << de;
            grow(ra, de);
        }
        addCurve(p, xs, ys, QPen(fg, 1.6));
        // Line of nodes (solid) and line of apsides (dotted) through the barycentre.
        const Campbell c = campbellFromThieleInnes(A, B, F, G);
        double n1x, n1y, n2x, n2y, px, py, ax, ay;
        orbitAtNu(A, B, F, G, e, -c.omega * kDeg, n1x, n1y);
        orbitAtNu(A, B, F, G, e, M_PI - c.omega * kDeg, n2x, n2y);
        orbitAtNu(A, B, F, G, e, 0.0, px, py);
        orbitAtNu(A, B, F, G, e, M_PI, ax, ay);
        addSegment(p, n1x, n1y, n2x, n2y, QPen(muted, 1.0));
        addSegment(p, px, py, ax, ay, QPen(muted, 1.0, Qt::DotLine));
        auto* peri = new QCPItemText(p);
        peri->position->setCoords(px, py);
        peri->setText(QStringLiteral("periastron"));
        peri->setColor(muted);
        peri->setPositionAlignment(Qt::AlignLeft | Qt::AlignBottom);
        // Barycentre.
        auto* bary = new QCPGraph(p->xAxis, p->yAxis);
        bary->setData(QVector<double>{0.0}, QVector<double>{0.0});
        bary->setLineStyle(QCPGraph::lsNone);
        bary->setScatterStyle(QCPScatterStyle(QCPScatterStyle::ssCross, QPen(muted, 1.2), Qt::NoBrush, 10));
        // Direction of motion: an arrow along the orbit.
        double s0x, s0y, s1x, s1y;
        orbitAtE(A, B, F, G, e, 0.5 * M_PI, s0x, s0y);
        orbitAtE(A, B, F, G, e, 0.5 * M_PI + 0.25, s1x, s1y);
        auto* arrow = new QCPItemLine(p);
        arrow->start->setCoords(s0x, s0y);
        arrow->end->setCoords(s1x, s1y);
        arrow->setPen(QPen(fg, 1.6));
        arrow->setHead(QCPLineEnding(QCPLineEnding::esSpikeArrow, 12, 14));
    }

    // Transits: bar along the scan direction (±σ), from the model position moved
    // by the residual; a thin line ties it to the model position.
    if (_showTransits->isChecked()) {
        for (int k = 0; k < d.size(); ++k) {
            double mx = 0, my = 0;
            if (orbit) orbitOffset(x, shape, d.tDay[k], mx, my);
            const double r = d.w[k] - modelW(d, k, x, orbit);
            const double s = d.sinT[k], c = d.cosT[k];
            const double sig = std::sqrt(d.err[k] * d.err[k] + jit * jit);
            const double ox = mx + r * s, oy = my + r * c;
            const QColor col = timeColor(epochYear(d.tDay[k]), y0, y1);
            if (orbit) addSegment(p, mx, my, ox, oy, QPen(PanelUtils::mix(fg, col, 0.3), 0.6));
            addSegment(p, ox - sig * s, oy - sig * c, ox + sig * s, oy + sig * c, QPen(col, 2.2));
            // The constraint is a line across the scan: draw a short stub of it.
            const double stub = std::max(sig, 0.04 * std::max(xmax - xmin, ymax - ymin));
            addSegment(p, ox - stub * c, oy + stub * s, ox + stub * c, oy - stub * s, QPen(col, 0.8));
            grow(ox, oy);
        }
    }

    // Visits: 2-D positions with their covariance ellipses.
    if (_showVisits->isChecked()) {
        const auto np = normalPoints(d, x, orbit, jit, visitWindow(orbit));
        for (const NormalPoint& v : np) {
            const QColor col = timeColor(epochYear(v.tDay), y0, y1);
            double a, b, pa;
            v.ellipse(a, b, pa);
            if (v.twoDimensional) {
                QVector<double> xs, ys;
                const double ca = std::cos(pa * kDeg), sa = std::sin(pa * kDeg);
                for (int k = 0; k <= 60; ++k) {
                    const double t = 2 * M_PI * k / 60;
                    const double u = a * std::cos(t), w = b * std::sin(t);
                    // Major axis along PA (from +Δδ towards +Δα*).
                    xs << v.ra + u * sa + w * ca;
                    ys << v.dec + u * ca - w * sa;
                }
                auto* curve = addCurve(p, xs, ys, QPen(col, 1.4));
                QColor fill = col;
                fill.setAlpha(50);
                curve->setBrush(fill);
            } else {
                addSegment(p, v.ra - a * std::sin(pa * kDeg), v.dec - a * std::cos(pa * kDeg),
                           v.ra + a * std::sin(pa * kDeg), v.dec + a * std::cos(pa * kDeg), QPen(col, 3.0));
            }
            auto* dot = new QCPGraph(p->xAxis, p->yAxis);
            dot->setData(QVector<double>{v.ra}, QVector<double>{v.dec});
            dot->setLineStyle(QCPGraph::lsNone);
            dot->setScatterStyle(QCPScatterStyle(QCPScatterStyle::ssCircle, col, col, 5));
            grow(v.ra, v.dec);
        }
    }

    // Colour scale for the epoch.
    _skyScale->setVisible(true);
    _skyScale->setDataRange(QCPRange(y0, y1));
    _skyScale->axis()->setLabelColor(fg);
    _skyScale->axis()->setTickLabelColor(fg);
    _skyScale->axis()->setBasePen(QPen(PanelUtils::plotAxisColor()));
    _skyScale->axis()->setTickPen(QPen(PanelUtils::plotAxisColor()));

    // Title.
    QString title = fit ? tr("P = %1 d, e = %2, a₀ = %3 mas, i = %4°")
                              .arg(fmtVal(shape.period, fit->q.at("period").errUp()))
                              .arg(shape.ecc, 0, 'f', 3)
                              .arg(fmtVal(fit->q.at("a0").best, fit->q.at("a0").errUp()))
                              .arg(fit->q.at("inc").best, 0, 'f', 1)
                        : tr("Single-star residuals (no orbit)");
    _skyTitle->setText(title);
    _skyTitle->setTextColor(fg);

    const double pad = 0.08 * std::max({xmax - xmin, ymax - ymin, 0.1});
    p->setProperty("astra.dataBox", QRectF(QPointF(xmin - pad, ymin - pad), QPointF(xmax + pad, ymax + pad)));
    p->replot();   // lay out first, so the axis rect has its final size
    enforceEqualAspect();
    p->replot();
}

void AstrometryDialog::drawResiduals()
{
    QCustomPlot* p = _resid;
    p->clearPlottables();
    p->clearItems();
    PanelUtils::stylePlot(p);
    if (!_epochs || _epochs->activeCount() == 0) {
        p->replot();
        return;
    }
    const ModelData d = ModelData::from(*_epochs);
    const AstrometryFitRecord* fit = selectedFit();
    KeplerShape shape;
    std::array<double, kNumLin> x{};
    double jit = 0.0;
    if (fit) {
        shape = fit->bestShape();
        x = fit->bestX();
        jit = fit->bestJitter();
    } else {
        x = solveLinear(d, nullptr, 0.0).x;
    }
    const KeplerShape* orbit = fit ? &shape : nullptr;
    const int mode = fit ? _residMode->currentIndex() : 0;
    std::array<double, kNumLin> single = x;
    for (int i = kA; i < kNumLin; ++i) single[i] = 0.0;
    const double y0 = epochYear(d.tDay.front()), y1 = epochYear(d.tDay.back());

    auto* data = new QCPGraph(p->xAxis, p->yAxis);
    data->setLineStyle(QCPGraph::lsNone);
    data->setScatterStyle(QCPScatterStyle(QCPScatterStyle::ssNone));
    auto* model = new QCPGraph(p->xAxis, p->yAxis);
    model->setLineStyle(QCPGraph::lsNone);
    model->setScatterStyle(QCPScatterStyle(QCPScatterStyle::ssCross, PanelUtils::fitCurveColor(), 6));
    model->setVisible(mode > 0);
    double lo = 1e300, hi = -1e300;
    for (int k = 0; k < d.size(); ++k) {
        const double sig = std::sqrt(d.err[k] * d.err[k] + jit * jit);
        double xv = epochYear(d.tDay[k]);
        if (mode == 2) {
            xv = std::fmod((d.tDay[k] - shape.tPeri) / shape.period, 1.0);
            if (xv < 0) xv += 1.0;
        }
        double yv, ym = kNaN;
        if (mode == 0) {
            yv = d.w[k] - modelW(d, k, x, orbit);
        } else {
            yv = d.w[k] - modelW(d, k, single, nullptr);
            ym = orbitW(d, k, x, shape);
        }
        const QColor col = timeColor(epochYear(d.tDay[k]), y0, y1);
        addSegment(p, xv, yv - sig, xv, yv + sig, QPen(col, 1.2));
        auto* dot = new QCPGraph(p->xAxis, p->yAxis);
        dot->setData(QVector<double>{xv}, QVector<double>{yv});
        dot->setLineStyle(QCPGraph::lsNone);
        dot->setScatterStyle(QCPScatterStyle(QCPScatterStyle::ssCircle, col, col, 5));
        if (mode > 0) model->addData(xv, ym);
        lo = std::min({lo, yv - sig, std::isfinite(ym) ? ym : lo});
        hi = std::max({hi, yv + sig, std::isfinite(ym) ? ym : hi});
        lo = std::min(lo, yv - sig);
    }
    p->xAxis->setLabel(mode == 2 ? tr("Orbital phase (from periastron)") : tr("Epoch [yr]"));
    p->yAxis->setLabel(mode == 0 ? tr("O − C along scan [mas]")
                                 : tr("Along-scan orbital signal [mas] (× = model)"));
    p->rescaleAxes();
    const double pad = 0.08 * std::max(hi - lo, 1e-3);
    p->yAxis->setRange(lo - pad, hi + pad);
    if (mode == 2) p->xAxis->setRange(-0.02, 1.02);
    else p->xAxis->setRange(y0 - 0.1, y1 + 0.1);
    auto* zero = new QCPItemStraightLine(p);
    zero->point1->setCoords(0, 0);
    zero->point2->setCoords(1, 0);
    zero->setPen(QPen(PanelUtils::plotAnnotationColor(), 0.8, Qt::DashLine));
    if (mode == 0) {
        double ss = 0;
        for (int k = 0; k < d.size(); ++k) {
            const double r = d.w[k] - modelW(d, k, x, orbit);
            ss += r * r;
        }
        auto* t = new QCPItemText(p);
        t->position->setType(QCPItemPosition::ptAxisRectRatio);
        t->position->setCoords(0.01, 0.02);
        t->setPositionAlignment(Qt::AlignLeft | Qt::AlignTop);
        t->setText(tr("RMS %1 mas, %2 transits%3").arg(std::sqrt(ss / d.size()), 0, 'f', 3).arg(d.size())
                       .arg(fit ? tr(", jitter %1 mas").arg(jit, 0, 'f', 3) : tr(", single-star model")));
        t->setColor(PanelUtils::plotTextColor());
    }
    p->replot();
}

void AstrometryDialog::drawPeriodogram()
{
    QCustomPlot* p = _pgram;
    p->clearPlottables();
    p->clearItems();
    PanelUtils::stylePlot(p);
    const AstrometryFitRecord* fit = selectedFit();
    if (!fit) {
        auto* t = new QCPItemText(p);
        t->position->setType(QCPItemPosition::ptAxisRectRatio);
        t->position->setCoords(0.5, 0.5);
        t->setText(tr("Run the orbit search to see the period landscape"));
        t->setColor(PanelUtils::plotAnnotationColor());
        p->replot();
        return;
    }
    const QJsonObject pg = fit->results.value("periodogram").toObject();
    const QJsonArray P = pg.value("period").toArray(), C = pg.value("delta_chi2").toArray();
    if (P.isEmpty()) {
        auto* t = new QCPItemText(p);
        t->position->setType(QCPItemPosition::ptAxisRectRatio);
        t->position->setCoords(0.5, 0.5);
        t->setText(isJointRecord(*fit) ? tr("A joint RV fit starts from the RV period: no period search")
                                       : tr("No period search stored for this solution"));
        t->setColor(PanelUtils::plotAnnotationColor());
        p->replot();
        return;
    }
    QVector<double> xs, ys;
    for (int i = 0; i < P.size() && i < C.size(); ++i) {
        xs << P.at(i).toDouble();
        ys << C.at(i).toDouble();
    }
    auto* g = new QCPGraph(p->xAxis, p->yAxis);
    g->setData(xs, ys, true);
    g->setPen(QPen(PanelUtils::lcColor(0), 1.2));
    p->xAxis->setScaleType(QCPAxis::stLogarithmic);
    p->xAxis->setTicker(QSharedPointer<QCPAxisTickerLog>(new QCPAxisTickerLog));
    p->xAxis->setLabel(tr("Period [d]"));
    p->yAxis->setLabel(tr("Δχ² (circular orbit vs single star)"));
    p->rescaleAxes();
    // The run's solutions.
    for (const auto& f : _fits) {
        if (f.runId != fit->runId) continue;
        const double per = f.value("period");
        auto* l = new QCPItemStraightLine(p);
        l->point1->setCoords(per, 0);
        l->point2->setCoords(per, 1);
        const bool sel = f.id == fit->id;
        l->setPen(QPen(sel ? PanelUtils::fitCurveColor() : PanelUtils::plotAnnotationColor(), sel ? 1.6 : 1.0,
                       Qt::DashLine));
        auto* t = new QCPItemText(p);
        t->position->setTypeX(QCPItemPosition::ptPlotCoords);
        t->position->setTypeY(QCPItemPosition::ptAxisRectRatio);
        t->position->setCoords(per, 0.03 + 0.06 * (f.rank - 1));
        t->setPositionAlignment(Qt::AlignLeft | Qt::AlignTop);
        t->setText(QStringLiteral(" #%1: %2 d (%3 %)").arg(f.rank).arg(fmtVal(per)).arg(100 * f.probability, 0, 'f', 1));
        t->setColor(sel ? PanelUtils::fitCurveColor() : PanelUtils::plotTextColor());
    }
    p->replot();
}

void AstrometryDialog::drawRv()
{
    QCustomPlot* p = _rvPlot;
    p->clearPlottables();
    p->clearItems();
    PanelUtils::stylePlot(p);
    auto message = [&](const QString& text) {
        auto* t = new QCPItemText(p);
        t->position->setType(QCPItemPosition::ptAxisRectRatio);
        t->position->setCoords(0.5, 0.5);
        t->setText(text);
        t->setColor(PanelUtils::plotAnnotationColor());
        p->replot();
    };
    const AstrometryFitRecord* fit = selectedFit();
    if (!fit || !isJointRecord(*fit)) {
        message(tr("Select a joint RV + astrometry solution (Fit with RV orbit) to see its RV curve"));
        return;
    }
    const RvInputs rv = rvInputsFor(*_star);
    const auto rb = jointRvBest(*fit);
    const KeplerShape s = fit->bestShape();
    if (rv.data.size() == 0 || !(s.period > 0) || !std::isfinite(rb[rvK])) {
        message(tr("The star's radial velocities are not available"));
        return;
    }
    auto phaseOf = [&](double t) {
        const double ph = (t - s.tPeri) / s.period;
        return ph - std::floor(ph);
    };
    const double w = rb[rvOmega] * M_PI / 180.0;
    const bool sb2 = std::isfinite(rb[rvK2]) && rv.data.nSecondary() > 0;
    // Unit orbit cos(ν+ω) + e cos ω; the companion moves with −K₂.
    auto unit = [&](double ph) {
        const double E = eccentricAnomaly(2 * M_PI * ph, s.ecc);
        const double nu = 2 * std::atan2(std::sqrt(1 + s.ecc) * std::sin(E / 2), std::sqrt(1 - s.ecc) * std::cos(E / 2));
        return std::cos(nu + w) + s.ecc * std::cos(w);
    };
    const double jit = std::isfinite(rb[rvJit]) ? rb[rvJit] : 0.0;
    for (int comp = 1; comp <= (sb2 ? 2 : 1); ++comp) {
        // Points twice (phase and phase + 1) so the curve reads across periastron.
        QVector<double> x, y, e;
        for (int k = 0; k < rv.data.size(); ++k) {
            if ((rv.data.comp[k] >= 2) != (comp == 2)) continue;
            for (int c = 0; c < 2; ++c) {
                x << phaseOf(rv.data.tDay[k]) + c;
                y << rv.data.v[k];
                e << std::hypot(rv.data.err[k], jit);
            }
        }
        const QColor col = PanelUtils::lcColor(comp - 1);
        auto* g = new QCPGraph(p->xAxis, p->yAxis);
        g->setData(x, y);
        g->setLineStyle(QCPGraph::lsNone);
        g->setScatterStyle(QCPScatterStyle(comp == 1 ? QCPScatterStyle::ssCircle : QCPScatterStyle::ssSquare, col, 5));
        auto* bars = new QCPErrorBars(p->xAxis, p->yAxis);
        bars->setDataPlottable(g);
        bars->setData(e);
        bars->setPen(QPen(col, 1.0));
        // The representative orbit.
        const double amp = comp == 1 ? rb[rvK] : -rb[rvK2];
        QVector<double> mx, my;
        for (int i = 0; i <= 800; ++i) {
            const double ph = 2.0 * i / 800;
            mx << ph;
            my << rb[rvGamma] + amp * unit(ph - std::floor(ph));
        }
        auto* m = new QCPGraph(p->xAxis, p->yAxis);
        m->setData(mx, my, true);
        m->setPen(QPen(comp == 1 ? PanelUtils::fitCurveColor() : col.darker(130), 1.6,
                       comp == 1 ? Qt::SolidLine : Qt::DashLine));
    }
    p->xAxis->setLabel(tr("Orbital phase (0 = periastron)"));
    p->yAxis->setLabel(tr("Radial velocity [km/s]"));
    p->xAxis->setRange(0, 2);
    p->yAxis->rescale();
    const QCPRange yr = p->yAxis->range();
    p->yAxis->setRange(yr.lower - 0.08 * yr.size(), yr.upper + 0.08 * yr.size());
    auto* t = new QCPItemText(p);
    t->position->setType(QCPItemPosition::ptAxisRectRatio);
    t->position->setCoords(0.01, 0.02);
    t->setPositionAlignment(Qt::AlignLeft | Qt::AlignTop);
    QString label = tr("P = %1 d, e = %2\nK₁ = %3 km/s, ω = %4°, γ = %5 km/s")
                        .arg(fmtVal(s.period))
                        .arg(s.ecc, 0, 'f', 3)
                        .arg(rb[rvK], 0, 'f', 2)
                        .arg(rb[rvOmega], 0, 'f', 1)
                        .arg(rb[rvGamma], 0, 'f', 2);
    if (sb2) label += tr(", K₂ = %1 km/s (dashed)").arg(rb[rvK2], 0, 'f', 2);
    t->setText(label);
    t->setColor(PanelUtils::plotTextColor());
    p->replot();
}

void AstrometryDialog::fillParameters()
{
    _params->setRowCount(0);
    const AstrometryFitRecord* fit = selectedFit();
    if (!fit) return;
    auto add = [&](const QString& label, double med, double up, double down, double best) {
        const int row = _params->rowCount();
        _params->insertRow(row);
        _params->setItem(row, 0, item(label, false));
        const double err = std::isfinite(up) && std::isfinite(down) ? std::min(up, down) : kNaN;
        _params->setItem(row, 1, item(fmtVal(med, err)));
        _params->setItem(row, 2, item(std::isfinite(up) ? QStringLiteral("+") + fmtVal(up, err) : QString()));
        _params->setItem(row, 3, item(std::isfinite(down) ? QStringLiteral("−") + fmtVal(down, err) : QString()));
        _params->setItem(row, 4, item(fmtVal(best, err)));
    };
    for (const QString& q : solutionQuantities()) {
        const auto it = fit->q.find(q);
        if (it == fit->q.end()) continue;
        const Estimate& e = it->second;
        const QString unit = quantityUnit(q);
        add(quantityLabel(q) + (unit.isEmpty() ? QString() : QStringLiteral(" [%1]").arg(unit)), e.median,
            e.errUp(), e.errDown(), e.best);
    }
    // Dark companion mass from the posterior draws.
    const double m1 = _m1->value();
    std::vector<double> m2;
    for (const auto& dr : fit->draws()) {
        const auto dq = derivedQuantities(dr);
        m2.push_back(darkCompanionMass(dq.at("mass_function"), m1));
    }
    m2.erase(std::remove_if(m2.begin(), m2.end(), [](double v) { return !std::isfinite(v); }), m2.end());
    if (!m2.empty()) {
        std::sort(m2.begin(), m2.end());
        auto pct = [&](double q) { return m2[static_cast<size_t>(q * (m2.size() - 1))]; };
        const double best = darkCompanionMass(fit->q.at("mass_function").best, m1);
        add(tr("M₂ if dark [M☉]"), pct(0.5), pct(0.8413) - pct(0.5), pct(0.5) - pct(0.1587), best);
    }
    if (isJointRecord(*fit)) {
        const auto jq = jointQuantitiesOf(*fit);
        for (const QString& q : jointQuantities()) {
            const auto it = jq.find(q);
            if (it == jq.end() || !std::isfinite(it->second.median)) continue;
            if (q == QLatin1String("m2")) continue;   // recomputed below with the M₁ shown
            const Estimate& e = it->second;
            const QString unit = jointQuantityUnit(q);
            add(jointQuantityLabel(q) + (unit.isEmpty() ? QString() : QStringLiteral(" [%1]").arg(unit)),
                e.median, e.errUp(), e.errDown(), e.best);
        }
        // SB1: M₂ from the RV mass function and the astrometric inclination
        // (an SB2 has both dynamical masses above).
        const bool isSb2 = jq.count("k2") && std::isfinite(jq.at("k2").median);
        const QJsonArray rvd = fit->results.value("rv_joint").toObject().value("rv_draws").toArray();
        const auto dr = fit->draws();
        std::vector<double> mt;
        for (size_t i = 0; !isSb2 && i < dr.size() && i < static_cast<size_t>(rvd.size()); ++i) {
            const double K = rvd.at(static_cast<int>(i)).toArray().at(rvK).toDouble();
            mt.push_back(companionMassFromRv(K, dr[i][dP], dr[i][dE], derivedQuantities(dr[i]).at("inc"), m1));
        }
        mt.erase(std::remove_if(mt.begin(), mt.end(), [](double v) { return !std::isfinite(v); }), mt.end());
        if (!mt.empty()) {
            std::sort(mt.begin(), mt.end());
            auto pct = [&](double q) { return mt[static_cast<size_t>(q * (mt.size() - 1))]; };
            const auto rb = jointRvBest(*fit);
            const double best = companionMassFromRv(rb[rvK], fit->bestShape().period, fit->bestShape().ecc,
                                                    fit->q.at("inc").best, m1);
            add(tr("M₂ (RV + astrometric i) [M☉]"), pct(0.5), pct(0.8413) - pct(0.5), pct(0.5) - pct(0.1587),
                best);
        }
    }
    const int row = _params->rowCount();
    _params->insertRow(row);
    _params->setItem(row, 0, item(tr("Verdict"), false));
    QString verdict = QStringLiteral("%1 (ΔBIC %2, χ² %3 / %4 transits)")
                          .arg(significanceText(*fit))
                          .arg(fit->deltaBic, 0, 'f', 1)
                          .arg(fit->chi2, 0, 'f', 1)
                          .arg(fit->nUsed);
    if (isJointRecord(*fit)) {
        const QJsonObject j = fit->results.value("rv_joint").toObject();
        verdict += tr("; astrometric orbit at the RV orbit: p = %1; %2 RVs, rms %3 km/s")
                       .arg(j.value("astro_p_value").toDouble(), 0, 'g', 2)
                       .arg(j.value("n_rv").toInt())
                       .arg(j.value("rv_rms").toDouble(), 0, 'f', 2);
        const auto jq = jointQuantitiesOf(*fit);
        if (jq.count("delta_omega")) {
            const Estimate& dw = jq.at("delta_omega");
            const double sig = std::max(0.5 * (dw.hi - dw.lo), 1e-9);
            if (std::abs(dw.median) > 3 * sig + 5)
                verdict += tr("; ω of the astrometric and RV orbits disagree: not the same orbit?");
        }
        if (j.value("k_at_bound").toBool())
            verdict += tr("; K runs into its bound (%1 km/s): the RVs do not constrain the amplitude")
                           .arg(j.value("k_max").toDouble(), 0, 'f', 1);
    }
    auto* v = item(verdict, false);
    v->setToolTip(verdict);
    _params->setItem(row, 1, v);
    _params->setSpan(row, 1, 1, 4);
}

void AstrometryDialog::fillVisits()
{
    _visits->setRowCount(0);
    if (!_epochs || _epochs->activeCount() == 0) return;
    const ModelData d = ModelData::from(*_epochs);
    const AstrometryFitRecord* fit = selectedFit();
    KeplerShape shape;
    std::array<double, kNumLin> x{};
    double jit = 0.0;
    if (fit) {
        shape = fit->bestShape();
        x = fit->bestX();
        jit = fit->bestJitter();
    } else {
        x = solveLinear(d, nullptr, 0.0).x;
    }
    for (const NormalPoint& v : normalPoints(d, x, fit ? &shape : nullptr, jit, visitWindow(fit ? &shape : nullptr))) {
        const int row = _visits->rowCount();
        _visits->insertRow(row);
        double a, b, pa;
        v.ellipse(a, b, pa);
        _visits->setItem(row, 0, item(QString::number(epochYear(v.tDay), 'f', 4)));
        _visits->setItem(row, 1, item(QString::number(v.nTransits)));
        if (v.twoDimensional) {
            _visits->setItem(row, 2, item(fmtVal(v.ra, std::sqrt(v.varRa))));
            _visits->setItem(row, 3, item(fmtVal(std::sqrt(v.varRa), std::sqrt(v.varRa))));
            _visits->setItem(row, 4, item(fmtVal(v.dec, std::sqrt(v.varDec))));
            _visits->setItem(row, 5, item(fmtVal(std::sqrt(v.varDec), std::sqrt(v.varDec))));
            _visits->setItem(row, 6, item(QString::number(v.corr(), 'f', 3)));
            _visits->setItem(row, 9, item(QStringLiteral("%1, %2 mas, %3°").arg(fmtVal(a, b)).arg(fmtVal(b, b))
                                              .arg(std::fmod(pa + 360.0, 180.0), 0, 'f', 1)));
        } else {
            for (int c = 2; c <= 6; ++c) _visits->setItem(row, c, item(QStringLiteral("—")));
            _visits->setItem(row, 9, item(tr("±%1 mas along PA %2°").arg(fmtVal(a, a))
                                              .arg(std::fmod(pa + 360.0, 180.0), 0, 'f', 1)));
        }
        _visits->setItem(row, 7, item(QString::number(v.scanSpreadDeg, 'f', 1)));
        _visits->setItem(row, 8, item(v.twoDimensional ? tr("2-D") : tr("1-D (along scan)"), false));
    }
}

void AstrometryDialog::fillTransits()
{
    _fillingTransits = true;
    _transits->setRowCount(0);
    if (_epochs) {
        const AstrometryFitRecord* fit = selectedFit();
        const ModelData all = ModelData::from(*_epochs, false);
        KeplerShape shape;
        std::array<double, kNumLin> x{};
        if (fit) {
            shape = fit->bestShape();
            x = fit->bestX();
        } else {
            x = solveLinear(ModelData::from(*_epochs), nullptr, 0.0).x;
        }
        for (int k = 0; k < all.size(); ++k) {
            const Transit& t = _epochs->transits[all.index[k]];
            const int row = _transits->rowCount();
            _transits->insertRow(row);
            auto* use = new QTableWidgetItem;
            use->setFlags(Qt::ItemIsUserCheckable | Qt::ItemIsEnabled | Qt::ItemIsSelectable);
            use->setCheckState(t.active ? Qt::Checked : Qt::Unchecked);
            use->setData(Qt::UserRole, all.index[k]);
            if (t.multipeak || t.blended)
                use->setToolTip(tr("Flagged by Gaia: %1").arg(t.multipeak && t.blended ? tr("multi-peak, blended")
                                                              : t.multipeak ? tr("multi-peak") : tr("blended")));
            _transits->setItem(row, 0, use);
            _transits->setItem(row, 1, item(QString::number(t.jdTcb, 'f', 5)));
            _transits->setItem(row, 2, item(QString::number(epochYear(t.tDay()), 'f', 4)));
            _transits->setItem(row, 3, item(QString::number(t.w, 'f', 4)));
            _transits->setItem(row, 4, item(QString::number(t.wErr, 'f', 4)));
            _transits->setItem(row, 5, item(QString::number(t.scanAngleDeg, 'f', 2)));
            _transits->setItem(row, 6, item(QString::number(t.parallaxFactor, 'f', 4)));
            _transits->setItem(row, 7, item(QString::number(t.nCcd)));
            _transits->setItem(row, 8, item(std::isfinite(t.ccdScatter) ? QString::number(t.ccdScatter, 'f', 4)
                                                                        : QStringLiteral("—")));
            const double oc = t.w - modelW(all, k, x, fit ? &shape : nullptr);
            _transits->setItem(row, 9, item(QString::number(oc, 'f', 4)));
            if (!t.active)
                for (int c = 1; c < 10; ++c) _transits->item(row, c)->setForeground(PanelUtils::plotAnnotationColor());
        }
    }
    _fillingTransits = false;
}

}  // namespace astra::astrometry::ui
