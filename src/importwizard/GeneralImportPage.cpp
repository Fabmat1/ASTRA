// src/utils/GeneralImportPage.cpp

#include "importwizard/GeneralImportPage.h"
#include "importwizard/StarImportWizard.h"
#include "catalog/CatalogQueryWorkers.h"
#include "app/ui/ApplicationController.h"
#include "core/Project.h"
#include "core/Star.h"
#include "app/ui/BackgroundTaskManager.h"
#include "db/DatabaseManager.h"
#include <QUuid>
#include "app/Logger.h"
#include "catalog/StarMatching.h"

#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QGridLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QCheckBox>
#include <QComboBox>
#include <QTableWidget>
#include <QHeaderView>
#include <QFileDialog>
#include <QMessageBox>
#include <QProgressDialog>
#include <QTextStream>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QDebug>
#include <QGroupBox>
#include <QDialogButtonBox>
#include <QSplitter>
#include <QThread>
#include <QApplication>
#include <QEventLoop>
#include <QSet>
#include <QDoubleSpinBox>

#include <algorithm>
#include <limits>
#include <cmath>

#ifdef HAVE_CCFITS
#include <CCfits/CCfits>
#include <CCfits/Column.h>
#include <CCfits/Table.h>
#endif

// ============================================================================
// GeneralImportPage Implementation
// ============================================================================

GeneralImportPage::GeneralImportPage(QWidget* parent)
    : QWizardPage(parent)
    , _simbadThread(nullptr)
    , _simbadWorker(nullptr)
    , _gaiaThread(nullptr)
    , _gaiaWorker(nullptr)
    , _fitsWatcher(nullptr)
{
    setTitle("Import Stars - General Information");
    setSubTitle("Import stellar data from FITS or CSV/ASCII files");
    
    setupColumnAliases();
    
    QVBoxLayout* layout = new QVBoxLayout(this);
    
    // File selection
    QLabel* fileLabel = new QLabel("Data File:");
    layout->addWidget(fileLabel);
    
    QHBoxLayout* fileLayout = new QHBoxLayout;
    _filePathEdit = new QLineEdit;
    connect(_filePathEdit, &QLineEdit::textChanged, this, &GeneralImportPage::onFilePathChanged);
    fileLayout->addWidget(_filePathEdit);
    
    QPushButton* browseButton = new QPushButton("Browse...");
    connect(browseButton, &QPushButton::clicked, this, &GeneralImportPage::onBrowseFile);
    fileLayout->addWidget(browseButton);
    layout->addLayout(fileLayout);
    
    // File parsing options
    QGroupBox* parseOptionsGroup = new QGroupBox("Parsing Options");
    QGridLayout* parseLayout = new QGridLayout;
    
    // Delimiter selection
    QLabel* delimLabel = new QLabel("Column Delimiter:");
    _delimiterCombo = new QComboBox;
    _delimiterCombo->addItems({"Auto-detect", "Comma (,)", "Tab", "Space", "Semicolon (;)", "Pipe (|)", "Custom"});
    connect(_delimiterCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), 
            this, &GeneralImportPage::onDelimiterChanged);
    parseLayout->addWidget(delimLabel, 0, 0);
    parseLayout->addWidget(_delimiterCombo, 0, 1);
    
    _customDelimiterEdit = new QLineEdit;
    _customDelimiterEdit->setMaxLength(1);
    _customDelimiterEdit->setEnabled(false);
    _customDelimiterEdit->setPlaceholderText("Enter custom delimiter");
    connect(_customDelimiterEdit, &QLineEdit::textChanged, 
            [this]() { if (!_filePathEdit->text().isEmpty()) onFilePathChanged(_filePathEdit->text()); });
    parseLayout->addWidget(_customDelimiterEdit, 0, 2);
    
    // Comment character
    QLabel* commentLabel = new QLabel("Comment Character:");
    _commentCharEdit = new QLineEdit("#");
    _commentCharEdit->setMaxLength(1);
    connect(_commentCharEdit, &QLineEdit::textChanged, this, &GeneralImportPage::onCommentCharChanged);
    parseLayout->addWidget(commentLabel, 1, 0);
    parseLayout->addWidget(_commentCharEdit, 1, 1);
    
    // Header checkbox
    _hasHeaderCheckBox = new QCheckBox("First row contains column names");
    _hasHeaderCheckBox->setChecked(true);
    connect(_hasHeaderCheckBox, &QCheckBox::toggled, 
            [this]() { if (!_filePathEdit->text().isEmpty()) onFilePathChanged(_filePathEdit->text()); });
    parseLayout->addWidget(_hasHeaderCheckBox, 2, 0, 1, 2);

    // Positional matching radius against stars already in the project. Tables
    // that store coordinates rounded to whole seconds of time can sit ~2
    // arcsec away from the Gaia position of the same star.
    QLabel* tolLabel = new QLabel("Match existing stars within:");
    _matchToleranceSpin = new QDoubleSpinBox;
    _matchToleranceSpin->setRange(0.1, 3600.0);
    _matchToleranceSpin->setDecimals(1);
    _matchToleranceSpin->setSingleStep(0.5);
    _matchToleranceSpin->setValue(3.0);
    _matchToleranceSpin->setSuffix(" arcsec");
    _matchToleranceSpin->setToolTip(
        "Radius used when a row has no matching identifier and has to be "
        "matched to an existing star by position.");
    parseLayout->addWidget(tolLabel, 3, 0);
    parseLayout->addWidget(_matchToleranceSpin, 3, 1);
    
    parseOptionsGroup->setLayout(parseLayout);
    layout->addWidget(parseOptionsGroup);
    
    // Query options
    QGroupBox* queryOptionsGroup = new QGroupBox("Additional Queries");
    QVBoxLayout* queryLayout = new QVBoxLayout;
    
    _gaiaCheckBox = new QCheckBox("Query Gaia DR4 for missing astrometry data");
    queryLayout->addWidget(_gaiaCheckBox);
    
    _simbadCheckBox = new QCheckBox("Query SIMBAD for bibliography codes");
    queryLayout->addWidget(_simbadCheckBox);
    
    _simbadWarningLabel = new QLabel();
    _simbadWarningLabel->setWordWrap(true);
    _simbadWarningLabel->setStyleSheet("QLabel { color: #666666; font-size: 10pt; }");
    _simbadWarningLabel->hide();
    queryLayout->addWidget(_simbadWarningLabel);
    
    connect(_filePathEdit, &QLineEdit::textChanged, this, [this]() {
        updateSimbadWarning();
    });

    connect(_simbadCheckBox, &QCheckBox::toggled, this, [this]() {
        updateSimbadWarning();
    });

    queryOptionsGroup->setLayout(queryLayout);
    layout->addWidget(queryOptionsGroup);
    
    _deduplicationLabel = new QLabel;
    _deduplicationLabel->setWordWrap(true);
    _deduplicationLabel->setStyleSheet("QLabel { color: #555; font-style: italic; }");
    _deduplicationLabel->hide();
    layout->addWidget(_deduplicationLabel);

    // Preview table
    QLabel* previewLabel = new QLabel("Data Preview (first 10 rows):");
    layout->addWidget(previewLabel);
    
    _previewTable = new QTableWidget(10, 0);
    _previewTable->setAlternatingRowColors(true);
    _previewTable->horizontalHeader()->setStretchLastSection(true);
    layout->addWidget(_previewTable);
    
    registerField("filePath*", _filePathEdit);
    registerField("queryGaia", _gaiaCheckBox);
    registerField("querySimbad", _simbadCheckBox);
}

void GeneralImportPage::updateSimbadWarning()
{
    if (_simbadCheckBox->isChecked() && _dataRows.size() > 100) {
        _simbadWarningLabel->setText(QString("⚠ Querying SIMBAD for %1 stars may take several minutes.")
                                    .arg(_dataRows.size()));
        _simbadWarningLabel->show();
    } else {
        _simbadWarningLabel->hide();
    }
}

void GeneralImportPage::setupColumnAliases()
{
    // Define common aliases for each field (case-insensitive)
    // DR3 or DR4 ids alike: the Gaia query resolves DR3 ids to DR4.
    _columnAliases["source_id"] = {"source_id", "gaia_id", "gaia_source_id", "id", "gaia dr4", "gaia dr3", "gaiaid", "gaia", "designation", "gaia_designation", "dr4_source_id", "dr3_source_id", "dr4name", "dr3name"}; //, "gaiaedr3"};
    _columnAliases["alias"] = {"alias", "name", "star_name", "identifier", "star", "object", "main_id", "simbad_id", "simbad", "target", "obj_name", "objname"};
    _columnAliases["tic"] = {"tic", "tic_id", "tess_id", "tessid"};
    _columnAliases["jname"] = {"jname", "2mass", "2mass_id", "j2000_name", "2massid", "twomass"};
    _columnAliases["ra"] = {"ra", "raj2000", "ra_j2000", "right_ascension", "alpha", "_ra"};
    _columnAliases["dec"] = {"dec", "decj2000", "dec_j2000", "declination", "delta", "de", "_dec"};
    _columnAliases["pmra"] = {"pmra", "pm_ra", "proper_motion_ra", "mu_alpha", "mura"};
    _columnAliases["pmdec"] = {"pmdec", "pm_dec", "proper_motion_dec", "mu_delta", "mudec", "pmde"};
    _columnAliases["e_pmra"] = {"e_pmra", "pmra_error", "pmra_err", "u_pmra", "err_pmra", "epmra", "pmra_e"};
    _columnAliases["e_pmdec"] = {"e_pmdec", "pmdec_error", "pmdec_err", "u_pmdec", "err_pmdec", "epmdec", "pmde_e", "pmdec_e"};
    _columnAliases["plx"] = {"plx", "parallax", "par", "parx"};
    _columnAliases["e_plx"] = {"e_plx", "parallax_error", "plx_err", "u_plx", "err_plx", "eplx", "plx_e", "parallax_e"};
    _columnAliases["gmag"] = {"gmag", "phot_g_mean_mag", "g_mag", "gaia_g", "g", "mag_g"};
    _columnAliases["e_gmag"] = {"e_gmag", "phot_g_mean_mag_error", "gmag_err", "u_gmag", "egmag", "gmag_e"};
    _columnAliases["bp"] = {"bp", "bp_mag", "phot_bp_mean_mag", "gaia_bp", "bpmag", "mag_bp"};
    _columnAliases["e_bp"] = {"e_bp", "bp_error", "phot_bp_mean_mag_error", "u_bp", "ebp", "bp_e"};
    _columnAliases["rp"] = {"rp", "rp_mag", "phot_rp_mean_mag", "gaia_rp", "rpmag", "mag_rp"};
    _columnAliases["e_rp"] = {"e_rp", "rp_error", "phot_rp_mean_mag_error", "u_rp", "erp", "rp_e"};
    _columnAliases["bp_rp"] = {"bp_rp", "bp-rp", "color", "bprp", "bp_rp_color"};
    _columnAliases["teff"] = {"teff", "t_eff", "temperature", "effective_temperature", "temp", "teff_gspphot", "teff_gspspec", "teff_val"};
    _columnAliases["e_teff"] = {"e_teff", "teff_error", "teff_err", "u_teff", "eteff", "teff_e"};
    _columnAliases["logg"] = {"logg", "log_g", "surface_gravity", "grav"};
    _columnAliases["e_logg"] = {"e_logg", "logg_error", "logg_err", "u_logg", "elogg", "logg_e"};
    _columnAliases["he"] = {"he", "helium", "he_abundance", "[he/h]", "he_h"};
    _columnAliases["e_he"] = {"e_he", "he_error", "he_err", "u_he", "ehe", "he_e"};
    _columnAliases["rv_med"] = {"rv_med", "medrv", "median_rv", "rv_median", "rvmed"};
    _columnAliases["e_rv_med"] = {"e_rv_med", "medrv_err", "rv_med_err", "u_rv_med", "ervmed", "rvmed_e"};
    _columnAliases["rv_avg"] = {"rv_avg", "rv_mean", "mean_rv", "avgvr", "rvavg", "rv", "radial_velocity", "radvel", "vrad"};
    _columnAliases["e_rv_avg"] = {"e_rv_avg", "rv_avg_err", "rv_mean_err", "u_rv_avg", "ervavg", "rv_e", "erv", "radial_velocity_error", "radvel_err", "vrad_err"};
    _columnAliases["deltaRV"] = {"deltarv", "delta_rv", "rv_amplitude", "rv_amp", "dRV"};
    _columnAliases["e_deltaRV"] = {"e_deltarv", "deltarv_err", "delta_rv_err", "u_deltarv", "edeltarv"};
    _columnAliases["logp"] = {"logp", "log_p", "log_pvalue", "logpval"};
    _columnAliases["spec_class"] = {"spec_class", "spectral_type", "sp_type", "spectral_class", "sptype", "spectype"};
    _columnAliases["pmra_pmdec_corr"] = {"pmra_pmdec_corr", "pmra_pmdec_correlation", "corr_pmra_pmdec"};
    _columnAliases["plx_pmdec_corr"] = {"plx_pmdec_corr", "parallax_pmdec_corr", "corr_plx_pmdec"};
    _columnAliases["plx_pmra_corr"] = {"plx_pmra_corr", "parallax_pmra_corr", "corr_plx_pmra"};
    _columnAliases["gal_u"] = {"gal_u", "u_vel", "u_lsr", "uvel"};
    _columnAliases["gal_e_u"] = {"gal_e_u", "e_u", "u_err", "eu"};
    _columnAliases["gal_v"] = {"gal_v", "v_vel", "v_lsr", "vvel"};
    _columnAliases["gal_e_v"] = {"gal_e_v", "e_v", "v_err", "ev"};
    _columnAliases["gal_w"] = {"gal_w", "w_vel", "w_lsr", "wvel"};
    _columnAliases["gal_e_w"] = {"gal_e_w", "e_w", "w_err", "ew"};
    _columnAliases["gal_x"] = {"gal_x", "x_gal", "xgal"};
    _columnAliases["gal_e_x"] = {"gal_e_x", "e_x", "x_err"};
    _columnAliases["gal_y"] = {"gal_y", "y_gal", "ygal"};
    _columnAliases["gal_e_y"] = {"gal_e_y", "e_y", "y_err"};
    _columnAliases["gal_z"] = {"gal_z", "z_gal", "zgal"};
    _columnAliases["gal_e_z"] = {"gal_e_z", "e_z", "z_err"};
    _columnAliases["gal_p_thin"] = {"gal_p_thin", "p_thin", "prob_thin", "p_thin_disk"};
    _columnAliases["gal_e_p_thin"] = {"gal_e_p_thin", "e_p_thin"};
    _columnAliases["gal_p_thick"] = {"gal_p_thick", "p_thick", "prob_thick", "p_thick_disk"};
    _columnAliases["gal_e_p_thick"] = {"gal_e_p_thick", "e_p_thick"};
    _columnAliases["gal_p_halo"] = {"gal_p_halo", "p_halo", "prob_halo"};
    _columnAliases["gal_e_p_halo"] = {"gal_e_p_halo", "e_p_halo"};
}

QString GeneralImportPage::normalizeValue(const QVariant& value) const
{
    if (value.isNull()) {
        return QString();
    }
    
    QString str = value.toString().trimmed();
    
    static const QSet<QString> emptyValues = {
        "", "-", "--", "---", ".", "..", "...",
        "none", "null", "nan", "na", "n/a", 
        "undefined", "unknown", "missing",
        " ", "  ", "   "
    };
    
    if (emptyValues.contains(str.toLower())) {
        return QString();
    }
    
    if (value.typeId() == QMetaType::Double) {
        double d = value.toDouble();
        if (std::isnan(d) || std::isinf(d)) {
            return QString();
        }
        return QString::number(d, 'g', 12);
    }
    
    return str;
}

void GeneralImportPage::rebuildColumnLookups()
{
    _columnIndex.clear();
    _columnIndex.reserve(_columnNames.size());
    for (int i = 0; i < static_cast<int>(_columnNames.size()); ++i)
        _columnIndex[_columnNames[i]] = i;

    _mappedColumns.clear();
    _fieldColumn.clear();
    _mappedColumns.reserve(_columnMappings.size());
    for (const auto& [column, field] : _columnMappings) {
        auto it = _columnIndex.find(column);
        if (it == _columnIndex.end())
            continue;                      // mapping for a column that is gone
        _mappedColumns.push_back({it->second, field});
        _fieldColumn[field] = it->second;
    }
    // Stable order so merged rows and identity keys do not depend on the
    // iteration order of the mapping hash.
    std::sort(_mappedColumns.begin(), _mappedColumns.end(),
              [](const MappedColumn& a, const MappedColumn& b) {
                  return a.column < b.column;
              });
}

int GeneralImportPage::columnIndexOf(const QString& name) const
{
    auto it = _columnIndex.find(name);
    return it != _columnIndex.end() ? it->second : -1;
}

QString GeneralImportPage::generateRowKey(const DataRow& row) const
{
    QStringList keyParts;

    for (const auto& mc : _mappedColumns) {
        QString normalizedValue;
        if (const QVariant* v = row.at(mc.column))
            normalizedValue = normalizeValue(*v);
        keyParts << QString("%1=%2").arg(mc.field, normalizedValue);
    }

    keyParts.sort();
    return keyParts.join("|");
}

// src/utils/GeneralImportPage.cpp  - replace/add the deduplication methods

QString GeneralImportPage::fieldForColumn(const QString& columnName) const
{
    auto it = _columnMappings.find(columnName);
    if (it != _columnMappings.end()) {
        return it->second;
    }
    return QString();
}

double GeneralImportPage::toleranceForField(const QString& fieldName) const
{
    // Relative and absolute tolerances tuned per physical quantity.
    // These catch rounding differences but reject genuinely different stars.
    if (fieldName == "ra")       return 1.0e-4;   // ~0.36 arcsec
    if (fieldName == "dec")      return 1.0e-4;
    if (fieldName == "pmra")     return 0.05;      // mas/yr
    if (fieldName == "pmdec")    return 0.05;
    if (fieldName == "e_pmra")   return 0.05;
    if (fieldName == "e_pmdec")  return 0.05;
    if (fieldName == "plx")      return 0.02;      // mas
    if (fieldName == "e_plx")    return 0.02;
    if (fieldName == "gmag")     return 0.01;      // mag
    if (fieldName == "e_gmag")   return 0.01;
    if (fieldName == "bp")       return 0.01;
    if (fieldName == "e_bp")     return 0.01;
    if (fieldName == "rp")       return 0.01;
    if (fieldName == "e_rp")     return 0.01;
    if (fieldName == "bp_rp")    return 0.02;
    if (fieldName == "teff")     return 1.0;       // K
    if (fieldName == "e_teff")   return 1.0;
    if (fieldName == "logg")     return 0.01;      // dex
    if (fieldName == "e_logg")   return 0.01;
    if (fieldName == "he")       return 0.01;
    if (fieldName == "e_he")     return 0.01;
    if (fieldName == "rv_avg")   return 0.1;       // km/s
    if (fieldName == "e_rv_avg") return 0.1;
    if (fieldName == "rv_med")   return 0.1;
    if (fieldName == "e_rv_med") return 0.1;
    if (fieldName == "deltaRV")  return 0.1;
    if (fieldName == "e_deltaRV")return 0.1;
    if (fieldName == "logp")     return 0.01;

    // Galactic kinematics
    if (fieldName == "gal_u" || fieldName == "gal_v" || fieldName == "gal_w" ||
        fieldName == "gal_e_u" || fieldName == "gal_e_v" || fieldName == "gal_e_w")
        return 0.1;                                   // km/s
    if (fieldName == "gal_x" || fieldName == "gal_y" || fieldName == "gal_z" ||
        fieldName == "gal_e_x" || fieldName == "gal_e_y" || fieldName == "gal_e_z")
        return 0.001;                                 // kpc
    if (fieldName.startsWith("gal_p_") || fieldName.startsWith("gal_e_p_"))
        return 0.001;                                 // probabilities

    // Correlation coefficients
    if (fieldName.contains("corr")) return 0.001;

    return 1.0e-6;  // fallback: very tight
}

int GeneralImportPage::numericPrecision(const QVariant& value) const
{
    if (!value.isValid() || value.isNull()) return -1;

    // Count significant digits / decimal places from the string form
    QString str = value.toString().trimmed();

    // Remove sign
    if (str.startsWith('-') || str.startsWith('+'))
        str = str.mid(1);

    // Handle scientific notation: count digits in mantissa
    int ePos = str.indexOf('e', 0, Qt::CaseInsensitive);
    if (ePos >= 0) {
        str = str.left(ePos);
    }

    int dotPos = str.indexOf('.');
    if (dotPos < 0) {
        // Integer - count trailing non-zero significance
        // e.g. "5778" -> 4 significant digits
        return str.length();
    }

    // Count digits after decimal point as proxy for precision
    QString decimals = str.mid(dotPos + 1);
    // Total significant digits
    QString allDigits = str;
    allDigits.remove('.');
    allDigits.remove(QRegularExpression("^0+"));  // leading zeros
    return allDigits.length();
}

bool GeneralImportPage::areNumericValuesCompatible(double a, double b,
                                                    const QString& fieldName) const
{
    if (std::isnan(a) && std::isnan(b)) return true;
    if (std::isnan(a) || std::isnan(b)) return true;  // one missing - compatible

    double tol = toleranceForField(fieldName);
    return std::fabs(a - b) <= tol;
}

QString GeneralImportPage::generateIdentityKey(const DataRow& row) const
{
    // Build a canonical identity from the best available identifier.
    // Priority: source_id > tic > jname > alias > (ra,dec)

    // _fieldColumn resolves the field in one lookup. This used to scan every
    // mapping for each of the five fields below, which on a 128-column table
    // meant ~640 string comparisons per row.
    auto valueFor = [&](const QString& field) -> QString {
        auto it = _fieldColumn.find(field);
        if (it == _fieldColumn.end()) return QString();
        if (const QVariant* v = row.at(it->second))
            return normalizeValue(*v);
        return QString();
    };

    QString srcId = valueFor("source_id");
    if (!srcId.isEmpty()) return "srcid:" + srcId;

    QString tic = valueFor("tic");
    if (!tic.isEmpty()) return "tic:" + tic;

    QString jname = valueFor("jname");
    if (!jname.isEmpty()) return "jname:" + jname.toLower();

    QString alias = valueFor("alias");
    if (!alias.isEmpty()) return "alias:" + alias.toLower().trimmed();

    // Fall back to coordinate bin (coarse grid so rounding lands in the same cell)
    QString raStr = valueFor("ra");
    QString decStr = valueFor("dec");
    if (!raStr.isEmpty() && !decStr.isEmpty()) {
        bool okRa, okDec;
        double ra  = raStr.toDouble(&okRa);
        double dec = decStr.toDouble(&okDec);
        if (okRa && okDec) {
            // Bin to ~0.36 arcsec (1e-4 deg)
            long raBin  = std::lround(ra  * 1.0e4);
            long decBin = std::lround(dec * 1.0e4);
            return QString("coord:%1:%2").arg(raBin).arg(decBin);
        }
    }

    return QString();  // truly unidentifiable
}

bool GeneralImportPage::areRowsCompatible(const DataRow& a, const DataRow& b) const
{
    // Check that every mapped numeric field present in both rows
    // agrees within the rounding tolerance.
    // Skip identifier / string fields - already matched by identity key
    static const QSet<QString> stringFields = {
        "source_id", "alias", "tic", "jname", "spec_class"
    };

    for (const auto& mc : _mappedColumns) {
        if (stringFields.contains(mc.field)) continue;

        const QVariant* va = a.at(mc.column);
        const QVariant* vb = b.at(mc.column);
        if (!va || !vb) continue;          // one side missing - no conflict

        const QString na = normalizeValue(*va);
        const QString nb = normalizeValue(*vb);
        if (na.isEmpty() || nb.isEmpty()) continue;

        bool okA, okB;
        const double dA = va->toDouble(&okA);
        const double dB = vb->toDouble(&okB);

        if (okA && okB) {
            if (!areNumericValuesCompatible(dA, dB, mc.field))
                return false;              // genuinely different
        } else if (na != nb) {
            // Both are strings - must match exactly
            return false;
        }
    }
    return true;
}

DataRow GeneralImportPage::mergeRows(const DataRow& existing, const DataRow& incoming) const
{
    DataRow merged = existing;

    for (const auto& mc : _mappedColumns) {
        const QVariant* ve = existing.at(mc.column);
        const QVariant* vi = incoming.at(mc.column);

        const bool hasE = ve && !normalizeValue(*ve).isEmpty();
        const bool hasI = vi && !normalizeValue(*vi).isEmpty();

        if (!hasI) continue;           // incoming has nothing to offer
        if (!hasE) {                   // existing is missing - take incoming
            merged.set(mc.column, *vi);
            continue;
        }

        // Both present - keep the one with higher precision
        if (numericPrecision(*vi) > numericPrecision(*ve))
            merged.set(mc.column, *vi);
        // else keep existing (same or better precision)
    }

    // Also carry over any unmapped columns that existing lacks. "Lacks" means
    // the reader never wrote a cell there - a cell that was written but did
    // not parse still counts as present, which is what the name-keyed map did.
    for (int c = 0; c < static_cast<int>(incoming.values.size()); ++c) {
        if (merged.wasRecorded(c)) continue;
        if (const QVariant* v = incoming.at(c))
            merged.set(c, *v);
    }

    return merged;
}

void GeneralImportPage::removeDuplicateRows()
{
    if (_dataRows.empty() || _columnMappings.empty()) return;

    // Phase 1: group rows by identity key
    // Each group may contain rows that are duplicates (rounding variants)
    // or genuinely different (e.g. two stars that hash to the same coord bin).

    struct Group {
        std::vector<size_t> indices;   // indices into _dataRows
    };

    std::unordered_map<QString, Group> groups;
    std::vector<size_t> unkeyed;       // rows with no usable identity

    for (size_t i = 0; i < _dataRows.size(); ++i) {
        // Skip entirely empty rows
        bool hasAnyValue = false;
        for (const auto& mc : _mappedColumns) {
            const QVariant* v = _dataRows[i].at(mc.column);
            if (v && !normalizeValue(*v).isEmpty()) {
                hasAnyValue = true;
                break;
            }
        }
        if (!hasAnyValue) continue;

        QString key = generateIdentityKey(_dataRows[i]);
        if (key.isEmpty()) {
            unkeyed.push_back(i);
        } else {
            groups[key].indices.push_back(i);
        }
    }

    // Phase 2: within each group, merge compatible rows and keep distinct ones
    std::vector<DataRow> uniqueRows;
    uniqueRows.reserve(_dataRows.size());

    for (auto& [key, group] : groups) {
        // Build a list of merged representative rows for this group
        std::vector<DataRow> representatives;

        for (size_t idx : group.indices) {
            DataRow& row = _dataRows[idx];
            bool mergedInto = false;

            for (DataRow& rep : representatives) {
                if (areRowsCompatible(rep, row)) {
                    rep = mergeRows(rep, row);
                    mergedInto = true;
                    break;
                }
            }

            // _dataRows is rebuilt from uniqueRows at the end of this function,
            // so the source row is dead either way - move rather than copy it.
            if (!mergedInto) {
                representatives.push_back(std::move(row));
            }
        }

        for (auto& rep : representatives) {
            uniqueRows.push_back(std::move(rep));
        }
    }

    // Unkeyed rows: use O(n²) pairwise check (typically very few)
    {
        std::vector<DataRow> unkeyedReps;
        for (size_t idx : unkeyed) {
            DataRow& row = _dataRows[idx];
            bool mergedInto = false;

            for (DataRow& rep : unkeyedReps) {
                if (areRowsCompatible(rep, row)) {
                    rep = mergeRows(rep, row);
                    mergedInto = true;
                    break;
                }
            }
            if (!mergedInto) {
                unkeyedReps.push_back(std::move(row));
            }
        }
        for (auto& rep : unkeyedReps) {
            uniqueRows.push_back(std::move(rep));
        }
    }

    int removed = static_cast<int>(_dataRows.size()) - static_cast<int>(uniqueRows.size());
    if (removed > 0) {
        qDebug() << "Deduplication: merged" << removed
                 << "duplicate/empty rows, kept" << uniqueRows.size()
                 << "(from" << _dataRows.size() << ")";
    }

    _dataRows = std::move(uniqueRows);
}

void GeneralImportPage::onBrowseFile()
{
    QString filter = "All Supported (*.csv *.txt *.dat *.fits *.fit);;CSV/ASCII Files (*.csv *.txt *.dat);;FITS Files (*.fits *.fit)";
    QString filePath = QFileDialog::getOpenFileName(this, "Select Data File", "", filter);
    
    if (!filePath.isEmpty()) {
        _filePathEdit->setText(filePath);
    }
}

void GeneralImportPage::onFilePathChanged(const QString& path)
{
    if (!path.isEmpty() && QFile::exists(path)) {
        readFile(path);
    }
}

void GeneralImportPage::onDelimiterChanged()
{
    _customDelimiterEdit->setEnabled(_delimiterCombo->currentText() == "Custom");
    if (!_filePathEdit->text().isEmpty()) {
        onFilePathChanged(_filePathEdit->text());
    }
}

void GeneralImportPage::onCommentCharChanged(const QString& text)
{
    Q_UNUSED(text)
    if (!_filePathEdit->text().isEmpty()) {
        onFilePathChanged(_filePathEdit->text());
    }
}

bool GeneralImportPage::readFile(const QString& filePath)
{
    _dataRows.clear();
    _columnNames.clear();
    _columnMappings.clear();
    _unmappedColumns.clear();
    
    bool success = false;
    if (filePath.endsWith(".fits", Qt::CaseInsensitive) || 
        filePath.endsWith(".fit", Qt::CaseInsensitive)) {
        success = readFITS(filePath);
    } else {
        success = readCSV(filePath);
    }
    
    if (success) {
        mapColumns();
        
        size_t originalCount = _dataRows.size();
        removeDuplicateRows();
        size_t finalCount = _dataRows.size();
        
        if (originalCount != finalCount) {
            _deduplicationLabel->setText(
                QString("%1 duplicate rows were merged into %2 unique stars. "
                        "Rows representing the same star (matching identifiers, "
                        "parameters within rounding tolerance) have been unified, "
                        "keeping the most precise values.")
                    .arg(originalCount - finalCount)
                    .arg(finalCount));
            _deduplicationLabel->show();
        } else {
            _deduplicationLabel->hide();
        }
        
        updatePreview();
        updateSimbadWarning();
    }
    
    return success;
}

QChar GeneralImportPage::detectDelimiter(const QString& line) const
{
    QMap<QChar, int> counts;
    counts[','] = line.count(',');
    counts['\t'] = line.count('\t');
    counts[';'] = line.count(';');
    counts['|'] = line.count('|');
    
    QStringList spaceSplit = line.split(' ', Qt::SkipEmptyParts);
    if (spaceSplit.size() > 1) {
        counts[' '] = spaceSplit.size() - 1;
    }
    
    QChar bestDelim = ',';
    int maxCount = 0;
    for (auto it = counts.begin(); it != counts.end(); ++it) {
        if (it.value() > maxCount) {
            maxCount = it.value();
            bestDelim = it.key();
        }
    }
    
    return bestDelim;
}

QStringList GeneralImportPage::parseCSVLine(const QString& line, QChar delimiter) const
{
    QStringList result;
    QString current;
    bool inQuotes = false;
    bool wasQuote = false;
    
    for (int i = 0; i < line.length(); ++i) {
        QChar ch = line[i];
        
        if (wasQuote) {
            wasQuote = false;
            if (ch == '"') {
                current += '"';
                continue;
            } else {
                inQuotes = false;
            }
        }
        
        if (ch == '"') {
            if (inQuotes) {
                wasQuote = true;
            } else {
                inQuotes = true;
            }
        } else if (ch == delimiter && !inQuotes) {
            result.append(current.trimmed());
            current.clear();
        } else {
            current += ch;
        }
    }
    
    result.append(current.trimmed());
    return result;
}

QVariant GeneralImportPage::convertValue(const QString& value) const
{
    // compare() does not allocate; value.toLower() built a throwaway copy of
    // every cell in the file, twice.
    if (value.isEmpty()
        || value.compare(QLatin1String("nan"), Qt::CaseInsensitive) == 0
        || value.compare(QLatin1String("null"), Qt::CaseInsensitive) == 0
        || value == "--") {
        return QVariant();
    }
    
    bool ok;
    double doubleVal = value.toDouble(&ok);
    if (ok) {
        if (!value.contains('.') && !value.contains('e', Qt::CaseInsensitive)) {
            qlonglong intVal = value.toLongLong(&ok);
            if (ok && (intVal > 9007199254740991LL || intVal < -9007199254740991LL)) {
                return value;
            }
        }
        return doubleVal;
    }
    
    return value;
}

bool GeneralImportPage::readCSV(const QString& filePath)
{
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        QMessageBox::warning(this, "Error", "Could not open file: " + filePath);
        return false;
    }
    
    QTextStream stream(&file);
    QString commentChar = _commentCharEdit->text();
    
    QChar delimiter = ',';
    if (_delimiterCombo->currentText() == "Comma (,)") delimiter = ',';
    else if (_delimiterCombo->currentText() == "Tab") delimiter = '\t';
    else if (_delimiterCombo->currentText() == "Space") delimiter = ' ';
    else if (_delimiterCombo->currentText() == "Semicolon (;)") delimiter = ';';
    else if (_delimiterCombo->currentText() == "Pipe (|)") delimiter = '|';
    else if (_delimiterCombo->currentText() == "Custom" && !_customDelimiterEdit->text().isEmpty()) {
        delimiter = _customDelimiterEdit->text()[0];
    }
    else if (_delimiterCombo->currentText() == "Auto-detect") {
        QString firstLine;
        while (!stream.atEnd()) {
            QString line = stream.readLine();
            if (!commentChar.isEmpty() && line.startsWith(commentChar)) {
                continue;
            }
            firstLine = line;
            break;
        }
        if (!firstLine.isEmpty()) {
            delimiter = detectDelimiter(firstLine);
        }
        stream.seek(0);
    }
    
    QStringList lines;
    while (!stream.atEnd()) {
        QString line = stream.readLine();
        if (!commentChar.isEmpty() && line.startsWith(commentChar)) {
            continue;
        }
        if (line.trimmed().isEmpty()) {
            continue;
        }
        lines.append(line);
    }
    
    file.close();
    
    if (lines.isEmpty()) {
        QMessageBox::warning(this, "Error", "File is empty or contains only comments");
        return false;
    }
    
    // Headers that were blank in the file (usually trailing separators). They
    // are dropped again below unless they actually carry data.
    QSet<QString> unnamedColumns;

    int startRow = 0;
    if (_hasHeaderCheckBox->isChecked()) {
        _columnNames.clear();
        QStringList headers = parseCSVLine(lines[0], delimiter);
        // Trailing separators and repeated headers are common in exported
        // tables; every column needs a unique, non-empty key because rows are
        // stored keyed by column name.
        QSet<QString> seen;
        for (int i = 0; i < headers.size(); ++i) {
            QString name = headers[i].trimmed();
            if (name.isEmpty()) {
                name = QString("Column_%1").arg(i + 1);
                unnamedColumns.insert(name);
            }
            QString unique = name;
            int suffix = 2;
            while (seen.contains(unique))
                unique = QString("%1_%2").arg(name).arg(suffix++);
            seen.insert(unique);
            _columnNames.push_back(unique);
        }
        startRow = 1;
    } else {
        QStringList firstRow = parseCSVLine(lines[0], delimiter);
        _columnNames.clear();
        for (int i = 0; i < firstRow.size(); ++i) {
            _columnNames.push_back(QString("Column_%1").arg(i + 1));
        }
    }
    
    _dataRows.clear();
    for (int i = startRow; i < lines.size(); ++i) {
        QStringList values = parseCSVLine(lines[i], delimiter);
        
        DataRow row;
        const int n = std::min(static_cast<int>(values.size()),
                               static_cast<int>(_columnNames.size()));
        row.values.resize(n);
        row.recordedCells = n;      // old code inserted a key for each of these
        for (int j = 0; j < n; ++j)
            row.values[j] = convertValue(values[j]);
        _dataRows.push_back(std::move(row));
    }

    // A blank header whose column is empty in every row is an artefact of a
    // trailing separator, not data - drop it so it does not show up as an
    // unmapped column.
    if (!unnamedColumns.isEmpty()) {
        // Collect the positions to drop first, then compact every row once.
        // Removing them one at a time would reshuffle each row per column.
        std::vector<bool> drop(_columnNames.size(), false);
        int dropCount = 0;
        for (int c = 0; c < static_cast<int>(_columnNames.size()); ++c) {
            if (!unnamedColumns.contains(_columnNames[c])) continue;

            bool hasData = false;
            for (const DataRow& row : _dataRows) {
                const QVariant* v = row.at(c);
                if (v && !normalizeValue(*v).isEmpty()) { hasData = true; break; }
            }
            if (!hasData) { drop[c] = true; ++dropCount; }
        }

        if (dropCount > 0) {
            std::vector<QString> keptNames;
            keptNames.reserve(_columnNames.size() - dropCount);
            for (int c = 0; c < static_cast<int>(_columnNames.size()); ++c)
                if (!drop[c]) keptNames.push_back(_columnNames[c]);

            for (DataRow& row : _dataRows) {
                std::vector<QVariant> kept;
                kept.reserve(keptNames.size());
                int recorded = 0;
                for (int c = 0; c < static_cast<int>(row.values.size()); ++c) {
                    if (c < static_cast<int>(drop.size()) && drop[c]) continue;
                    if (c < row.recordedCells) ++recorded;
                    kept.push_back(std::move(row.values[c]));
                }
                row.values = std::move(kept);
                row.recordedCells = recorded;
            }
            _columnNames = std::move(keptNames);
        }
    }

    rebuildColumnLookups();
    return true;
}

// Largest magnitude a double represents exactly; convertValue() keeps integers
// beyond it as text rather than losing digits.
static constexpr long long kExactDoubleLimit = 9007199254740991LL;

bool GeneralImportPage::readFITS(const QString& filePath)
{
#ifdef HAVE_CCFITS
    QProgressDialog progress("Reading FITS file...", "Cancel", 0, 100, this);
    progress.setWindowModality(Qt::WindowModal);
    progress.setMinimumDuration(0);
    progress.show();
    
    _dataRows.clear();
    _columnNames.clear();
    
    try {
        // readDataFlag stays false: with it on, CCfits slurps every HDU's data
        // into memory during construction, and the chunked column->read() calls
        // below then fetch it all over again. On an 88 k x 128 table that
        // eager pass alone cost 3.5 s of the 3.8 s this function took.
        std::unique_ptr<CCfits::FITS> pInfile(
            new CCfits::FITS(filePath.toStdString(), CCfits::Read, false));
        
        const CCfits::ExtMap& extMap = pInfile->extension();
        if (extMap.empty()) {
            return false;
        }
        
        CCfits::ExtHDU* table = nullptr;
        for (const auto& ext : extMap) {
            if (dynamic_cast<CCfits::Table*>(ext.second) != nullptr) {
                table = ext.second;
                break;
            }
        }
        
        if (!table) {
            return false;
        }
        
        long nrows = table->rows();
        if (nrows == 0) {
            return false;
        }
        
        long maxRows = std::min(nrows, 100000L);
        
        const CCfits::ColMap& columns = table->column();
        struct ColumnInfo {
            CCfits::Column* ptr;
            QString name;
            int type;
        };
        std::vector<ColumnInfo> columnInfos;
        
        for (const auto& col : columns) {
            _columnNames.push_back(QString::fromStdString(col.first));
            ColumnInfo info;
            info.ptr = col.second;
            info.name = QString::fromStdString(col.first);
            info.type = col.second->type();
            columnInfos.push_back(info);
        }
        
        rebuildColumnLookups();
        _dataRows.reserve(maxRows);
        
        struct ColumnData {
            std::vector<double> doubleData;
            std::vector<float> floatData;
            std::vector<long> longData;
            std::vector<std::string> stringData;
        };
        std::vector<ColumnData> columnBuffers(columnInfos.size());
        
        const long chunkSize = std::min(10000L, maxRows);
        
        for (long startRow = 1; startRow <= maxRows; startRow += chunkSize) {
            if (progress.wasCanceled()) {
                _dataRows.clear();
                _columnNames.clear();
                return false;
            }
            
            long endRow = std::min(startRow + chunkSize - 1, maxRows);
            long rowsInChunk = endRow - startRow + 1;
            
            int progressValue = static_cast<int>((startRow * 100) / maxRows);
            progress.setValue(progressValue);
            progress.setLabelText(QString("Reading FITS file... %1/%2 rows").arg(startRow).arg(maxRows));
            QApplication::processEvents();
            
            for (size_t colIdx = 0; colIdx < columnInfos.size(); ++colIdx) {
                const auto& colInfo = columnInfos[colIdx];
                auto& buffer = columnBuffers[colIdx];
                
                try {
                    if (colInfo.type == CCfits::Tdouble) {
                        buffer.doubleData.clear();
                        colInfo.ptr->read(buffer.doubleData, startRow, endRow);
                    } else if (colInfo.type == CCfits::Tfloat) {
                        buffer.floatData.clear();
                        colInfo.ptr->read(buffer.floatData, startRow, endRow);
                    } else if (colInfo.type == CCfits::Tint || 
                            colInfo.type == CCfits::Tlong || 
                            colInfo.type == CCfits::Tlonglong) {
                        buffer.longData.clear();
                        colInfo.ptr->read(buffer.longData, startRow, endRow);
                        if (colInfo.type == CCfits::Tlonglong) {
                            buffer.stringData.clear();
                            colInfo.ptr->read(buffer.stringData, startRow, endRow);
                        }
                    } else if (colInfo.type == CCfits::Tstring) {
                        buffer.stringData.clear();
                        colInfo.ptr->read(buffer.stringData, startRow, endRow);
                    }
                } catch (...) {
                    continue;
                }
            }
            
            for (long i = 0; i < rowsInChunk; ++i) {
                DataRow dataRow;
                dataRow.values.resize(columnInfos.size());
                
                for (size_t colIdx = 0; colIdx < columnInfos.size(); ++colIdx) {
                    const auto& colInfo = columnInfos[colIdx];
                    const auto& buffer = columnBuffers[colIdx];
                    
                    try {
                        if (colInfo.type == CCfits::Tdouble) {
                            if (i < static_cast<long>(buffer.doubleData.size()) && !std::isnan(buffer.doubleData[i])) {
                                dataRow.values[colIdx] = buffer.doubleData[i];
                            }
                        } else if (colInfo.type == CCfits::Tfloat) {
                            if (i < static_cast<long>(buffer.floatData.size()) && !std::isnan(buffer.floatData[i])) {
                                dataRow.values[colIdx] = static_cast<double>(buffer.floatData[i]);
                            }
                        } else if (colInfo.type == CCfits::Tint || 
                                colInfo.type == CCfits::Tlong || 
                                colInfo.type == CCfits::Tlonglong) {
                            if (i < static_cast<long>(buffer.longData.size())) {
                                long val = buffer.longData[i];
                                if (val == std::numeric_limits<int>::min() || 
                                    val == std::numeric_limits<long>::min()) {
                                    continue;
                                }
                                // The value is already an integer, so go
                                // straight to the QVariant convertValue() would
                                // have produced. Formatting it and parsing the
                                // text back cost about five allocations per
                                // cell, on every integer cell in the table.
                                if (colInfo.type == CCfits::Tlonglong && i < static_cast<long>(buffer.stringData.size())) {
                                    QVariant converted = convertValue(QString::fromStdString(buffer.stringData[i]));
                                    if (!converted.isNull()) {
                                        dataRow.values[colIdx] = converted;
                                    }
                                } else if (val > kExactDoubleLimit || val < -kExactDoubleLimit) {
                                    // Beyond 2^53 a double would lose digits;
                                    // convertValue() keeps these as text.
                                    dataRow.values[colIdx] = QString::number(val);
                                } else {
                                    dataRow.values[colIdx] = static_cast<double>(val);
                                }
                            }
                        } else if (colInfo.type == CCfits::Tstring) {
                            if (i < static_cast<long>(buffer.stringData.size())) {
                                dataRow.values[colIdx] = QString::fromStdString(buffer.stringData[i]).trimmed();
                            }
                        }
                    } catch (...) {
                        continue;
                    }
                }
                
                _dataRows.push_back(std::move(dataRow));
            }
        }
        
        progress.setValue(100);
        updateSimbadWarning();
        return true;
        
    } catch (const std::exception& e) {
        QMessageBox::warning(this, "FITS Error", 
                           QString("Failed to read FITS file: %1").arg(e.what()));
        return false;
    }
#else
    Q_UNUSED(filePath)
    QMessageBox::warning(this, "Error", "FITS support not compiled in. Please install CCfits library.");
    return false;
#endif
}

void GeneralImportPage::mapColumns()
{
    _columnMappings.clear();
    _unmappedColumns.clear();

    // Best candidate per field. A table can offer several columns for one
    // field (Gaia's "radial_velocity" next to a measured "radvel"); the alias
    // listed first wins and the runner-up is left unmapped so the user can
    // decide in the mapping dialog instead of getting an arbitrary winner.
    struct Candidate { QString column; int aliasRank; };
    std::unordered_map<QString, Candidate> bestPerField;

    for (const QString& columnName : _columnNames) {
        QString lowerCol = columnName.toLower();
        lowerCol.remove(QRegularExpression("^_+|_+$"));

        QString matchedField;
        int matchedRank = -1;

        for (const auto& [field, aliases] : _columnAliases) {
            for (int i = 0; i < static_cast<int>(aliases.size()); ++i) {
                if (lowerCol == aliases[i].toLower()) {
                    matchedField = field;
                    matchedRank = i;
                    break;
                }
            }
            if (matchedRank >= 0) break;
        }

        if (matchedRank < 0)
            continue;   // unmapped columns are collected below, in column order

        auto it = bestPerField.find(matchedField);
        if (it == bestPerField.end() || matchedRank < it->second.aliasRank)
            bestPerField[matchedField] = {columnName, matchedRank};
    }

    for (const auto& [field, candidate] : bestPerField)
        _columnMappings[candidate.column] = field;

    for (const QString& columnName : _columnNames) {
        if (_columnMappings.find(columnName) == _columnMappings.end())
            _unmappedColumns.push_back(columnName);
    }

    rebuildColumnLookups();
}

void GeneralImportPage::updatePreview()
{
    _previewTable->clear();
    _previewTable->setColumnCount(_columnNames.size());
    
    QStringList headers;
    for (const QString& colName : _columnNames) {
        if (_columnMappings.find(colName) != _columnMappings.end()) {
            headers << QString("%1\n→ %2").arg(colName).arg(_columnMappings[colName]);
        } else {
            headers << QString("%1\n(unmapped)").arg(colName);
        }
    }
    _previewTable->setHorizontalHeaderLabels(headers);
    
    int rowsToShow = std::min(10, static_cast<int>(_dataRows.size()));
    _previewTable->setRowCount(rowsToShow);
    
    for (int i = 0; i < rowsToShow; ++i) {
        const DataRow& row = _dataRows[i];
        for (int j = 0; j < static_cast<int>(_columnNames.size()); ++j) {
            const QString& colName = _columnNames[j];
            QString displayText;

            if (const QVariant* value = row.at(j)) {
                if (value->typeId() == QMetaType::Double) {
                    displayText = QString::number(value->toDouble(), 'g', 6);
                } else {
                    displayText = value->toString();
                }
            }
            
            QTableWidgetItem* item = new QTableWidgetItem(displayText);
            
            if (_columnMappings.find(colName) != _columnMappings.end()) {
                item->setBackground(QColor(200, 255, 200));
            } else {
                item->setBackground(QColor(255, 200, 200));
            }
            
            _previewTable->setItem(i, j, item);
        }
    }
    
    _previewTable->resizeColumnsToContents();
}

void GeneralImportPage::applyValueToStar(std::shared_ptr<Star> star, const QString& field, const QVariant& value)
{
    if (!value.isValid() || value.isNull()) {
        return;
    }
    
    // String fields
    if (field == "alias") star->setAlias(value.toString());
    // Gaia ids arrive both as "Gaia DR4 385485619900166400" and bare; store the
    // bare number so table imports and catalogue queries agree.
    else if (field == "source_id") star->setSourceId(StarMatching::normalizeSourceId(value.toString()));
    else if (field == "tic") star->setTic(value.toString());
    else if (field == "jname") star->setJName(value.toString());
    else if (field == "spec_class") star->setSpecClass(value.toString());
    
    // Numeric fields
    else if (field == "ra") star->setRa(value.toDouble());
    else if (field == "dec") star->setDec(value.toDouble());
    else if (field == "pmra") star->setPmra(value.toDouble());
    else if (field == "pmdec") star->setPmdec(value.toDouble());
    else if (field == "e_pmra") star->setEPmra(value.toDouble());
    else if (field == "e_pmdec") star->setEPmdec(value.toDouble());
    else if (field == "plx") star->setPlx(value.toDouble());
    else if (field == "e_plx") star->setEPlx(value.toDouble());
    else if (field == "pmra_pmdec_corr") star->setPmraPmdecCorr(value.toDouble());
    else if (field == "plx_pmdec_corr") star->setPlxPmdecCorr(value.toDouble());
    else if (field == "plx_pmra_corr") star->setPlxPmraCorr(value.toDouble());
    else if (field == "gmag") star->setGmag(value.toDouble());
    else if (field == "e_gmag") star->setEGmag(value.toDouble());
    else if (field == "bp") star->setBp(value.toDouble());
    else if (field == "e_bp") star->setEBp(value.toDouble());
    else if (field == "rp") star->setRp(value.toDouble());
    else if (field == "e_rp") star->setERp(value.toDouble());
    else if (field == "bp_rp") star->setBpRp(value.toDouble());
    else if (field == "teff") star->setTeff(value.toDouble());
    else if (field == "e_teff") star->setETeff(value.toDouble());
    else if (field == "logg") star->setLogg(value.toDouble());
    else if (field == "e_logg") star->setELogg(value.toDouble());
    else if (field == "he") star->setHe(value.toDouble());
    else if (field == "e_he") star->setEHe(value.toDouble());
    else if (field == "logp") star->setLogP(value.toDouble());
    else if (field == "deltaRV") star->setDeltaRV(value.toDouble());
    else if (field == "e_deltaRV") star->setEDeltaRV(value.toDouble());
    else if (field == "rv_avg") star->setRVAvg(value.toDouble());
    else if (field == "e_rv_avg") star->setERVAvg(value.toDouble());
    else if (field == "rv_med") star->setRVMed(value.toDouble());
    else if (field == "e_rv_med") star->setERVMed(value.toDouble());
    else if (field == "gal_u") star->setGalU(value.toDouble());
    else if (field == "gal_e_u") star->setGalEU(value.toDouble());
    else if (field == "gal_v") star->setGalV(value.toDouble());
    else if (field == "gal_e_v") star->setGalEV(value.toDouble());
    else if (field == "gal_w") star->setGalW(value.toDouble());
    else if (field == "gal_e_w") star->setGalEW(value.toDouble());
    else if (field == "gal_x") star->setGalX(value.toDouble());
    else if (field == "gal_e_x") star->setGalEX(value.toDouble());
    else if (field == "gal_y") star->setGalY(value.toDouble());
    else if (field == "gal_e_y") star->setGalEY(value.toDouble());
    else if (field == "gal_z") star->setGalZ(value.toDouble());
    else if (field == "gal_e_z") star->setGalEZ(value.toDouble());
    else if (field == "gal_p_thin") star->setGalPThin(value.toDouble());
    else if (field == "gal_e_p_thin") star->setGalEPThin(value.toDouble());
    else if (field == "gal_p_thick") star->setGalPThick(value.toDouble());
    else if (field == "gal_e_p_thick") star->setGalEPThick(value.toDouble());
    else if (field == "gal_p_halo") star->setGalPHalo(value.toDouble());
    else if (field == "gal_e_p_halo") star->setGalEPHalo(value.toDouble());
}

std::vector<std::shared_ptr<Star>> GeneralImportPage::createStarsFromData()
{
    std::vector<std::shared_ptr<Star>> stars;
    
    stars.reserve(_dataRows.size());
    for (const DataRow& row : _dataRows) {
        auto star = std::make_shared<Star>();

        for (const auto& mc : _mappedColumns) {
            if (const QVariant* v = row.at(mc.column))
                applyValueToStar(star, mc.field, *v);
        }

        stars.push_back(std::move(star));
    }
    
    return stars;
}

bool GeneralImportPage::isComplete() const
{
    // Allow proceeding if file is loaded with data
    if (!_filePathEdit->text().isEmpty() && 
        QFile::exists(_filePathEdit->text()) && 
        !_dataRows.empty()) {
        return true;
    }
    
    // Also allow proceeding if there are already stars in the project
    StarImportWizard* importWizard = qobject_cast<StarImportWizard*>(wizard());
    if (importWizard) {
        auto controller = importWizard->controller();
        auto project = importWizard->project();
        if (controller && project && project->getStarCount() > 0) {
            return true;
        }
    }
    
    return false;
}

bool GeneralImportPage::validatePage()
{
    if (_dataRows.empty()) {
        StarImportWizard* importWizard = qobject_cast<StarImportWizard*>(wizard());
        if (importWizard) {
            auto controller = importWizard->controller();
            auto project = importWizard->project();
            if (controller && project && project->getStarCount() > 0)
                return true;
        }
        QMessageBox::warning(this, "No Data", "No data was loaded from the file.");
        return false;
    }
    // removeDuplicateRows() - already done in readFile(), don't repeat

    if (!_unmappedColumns.empty()) {
        QMessageBox::StandardButton reply = QMessageBox::question(this, "Unmapped Columns",
            QString("There are %1 unmapped columns that were not automatically recognized.\n\n"
                    "Unmapped columns: %2\n\n"
                    "Would you like to map them manually?")
                .arg(_unmappedColumns.size())
                .arg(QStringList(_unmappedColumns.begin(), _unmappedColumns.end()).join(", ")),
            QMessageBox::Yes | QMessageBox::No);
        
        if (reply == QMessageBox::Yes) {
            std::vector<QString> availableFields = {
                "alias", "source_id", "tic", "jname", "ra", "dec", 
                "pmra", "pmdec", "e_pmra", "e_pmdec", "plx", "e_plx",
                "gmag", "e_gmag", "bp", "e_bp", "rp", "e_rp", "bp_rp",
                "teff", "e_teff", "logg", "e_logg", "he", "e_he",
                "rv_med", "e_rv_med", "rv_avg", "e_rv_avg", "deltaRV", 
                "e_deltaRV", "logp", "spec_class",
                "pmra_pmdec_corr", "plx_pmdec_corr", "plx_pmra_corr",
                "gal_u", "gal_e_u", "gal_v", "gal_e_v", "gal_w", "gal_e_w",
                "gal_x", "gal_e_x", "gal_y", "gal_e_y", "gal_z", "gal_e_z",
                "gal_p_thin", "gal_e_p_thin", "gal_p_thick", "gal_e_p_thick",
                "gal_p_halo", "gal_e_p_halo"
            };
            
            std::vector<DataRow> sampleData;
            for (size_t i = 0; i < std::min(size_t(5), _dataRows.size()); ++i) {
                sampleData.push_back(_dataRows[i]);
            }
            
            ColumnMappingDialog dialog(_unmappedColumns, _columnMappings,
                                       availableFields, _columnNames, sampleData,
                                       this);
            if (dialog.exec() == QDialog::Accepted) {
                _columnMappings = dialog.getMappings();
                rebuildColumnLookups();
                
                // Re-deduplicate with new mappings - new mapped columns
                // may reveal additional duplicates
                size_t beforeRededup = _dataRows.size();
                removeDuplicateRows();
                if (_dataRows.size() != beforeRededup) {
                    _deduplicationLabel->setText(
                        QString("After remapping: %1 additional duplicates merged, "
                                "%2 unique stars remain.")
                            .arg(beforeRededup - _dataRows.size())
                            .arg(_dataRows.size()));
                    _deduplicationLabel->show();
                }
                
                updatePreview();
            }
        }
    }
    
    std::vector<std::shared_ptr<Star>> parsedStars = createStarsFromData();

    if (parsedStars.empty()) {
        QMessageBox::warning(this, "No Data", "No stars could be created from the data.");
        return false;
    }

    StarImportWizard* importWizard = qobject_cast<StarImportWizard*>(wizard());
    if (!importWizard) {
        QMessageBox::critical(this, "Error", "Internal error: Could not access wizard");
        return false;
    }

    auto controller = importWizard->controller();
    auto project = importWizard->project();
    ImportStagingArea* staging = importWizard->stagingArea();
    DatabaseManager* dbm = controller->databaseManager();
    const QString projectId = project->getId();

    // Clear working set on re-entry (user went back and re-imported)
    staging->clear();

    // Match each parsed star against the DB, or create new
    int matchedCount = 0;
    int newCount = 0;

    const double matchTolerance = _matchToleranceSpin->value();
    // An empty project has nothing to match against: skip the per-star lookups.
    const bool projectHasStars = (dbm->getStarCountForProject(projectId) > 0);

    for (const auto& star : parsedStars) {
        QString existingId;
        if (projectHasStars) {
            existingId = dbm->findMatchingStarId(
                projectId,
                star->getSourceId(),
                star->getAlias(),
                star->getTic(),
                star->getJName(),
                star->getRa(),
                star->getDec(),
                matchTolerance);
        }

        if (!existingId.isEmpty()) {
            if (!staging->hasStar(existingId)) {
                staging->pullStarsFromDB(dbm, projectId, {existingId});
            }
            auto existing = staging->getStar(existingId);
            updateStarFromParsed(existing, star);
            staging->markStarDirty(existingId);
            matchedCount++;
        } else {
            star->setId(QUuid::createUuid().toString(QUuid::WithoutBraces));
            staging->addStar(star, /*isNew=*/true);
            newCount++;
        }
    }

    LOG_INFO("GeneralImport", QString("Staged %1 new stars, matched %2 existing stars")
             .arg(newCount).arg(matchedCount));

    // Fire background tasks - they work on staging->allStars()
    BackgroundTaskManager *taskManager = controller->backgroundTaskManager();

    const bool wantGaia   = _gaiaCheckBox->isChecked();
    const bool wantSimbad = _simbadCheckBox->isChecked();

    auto queueSimbad = [taskManager, staging, projectId, controller]() {
        auto *simbadTask = new SimbadQueryTask(staging, projectId, controller);
        taskManager->queueTask(simbadTask);
    };

    if (wantGaia) {
        auto *gaiaTask = new GaiaQueryTask(staging, projectId, controller);

        if (wantSimbad) {
            QObject::connect(
                gaiaTask, &BackgroundTask::finished, taskManager,
                [queueSimbad](bool /*ok*/, const QString & /*msg*/) {
                    queueSimbad();
                });
        }

        taskManager->queueTask(gaiaTask);
    } else if (wantSimbad) {
        queueSimbad();
    }

    return true;
}


void GeneralImportPage::updateStarFromParsed(std::shared_ptr<Star> existing,
                                              std::shared_ptr<Star> parsed)
{
    if (!parsed->getAlias().isEmpty())     existing->setAlias(parsed->getAlias());
    if (!parsed->getSourceId().isEmpty())  existing->setSourceId(parsed->getSourceId());
    if (!parsed->getTic().isEmpty())       existing->setTic(parsed->getTic());
    if (!parsed->getJName().isEmpty())     existing->setJName(parsed->getJName());
    if (!parsed->getSpecClass().isEmpty()) existing->setSpecClass(parsed->getSpecClass());

    auto applyIfSet = [](double src, std::shared_ptr<Star> target, void (Star::*setter)(double)) {
        if (Star::isSet(src)) (target.get()->*setter)(src);
    };

    applyIfSet(parsed->getRa(),    existing, &Star::setRa);
    applyIfSet(parsed->getDec(),   existing, &Star::setDec);
    applyIfSet(parsed->getPmra(),  existing, &Star::setPmra);
    applyIfSet(parsed->getPmdec(), existing, &Star::setPmdec);
    applyIfSet(parsed->getEPmra(), existing, &Star::setEPmra);
    applyIfSet(parsed->getEPmdec(),existing, &Star::setEPmdec);
    applyIfSet(parsed->getPlx(),   existing, &Star::setPlx);
    applyIfSet(parsed->getEPlx(),  existing, &Star::setEPlx);
    applyIfSet(parsed->getGmag(),  existing, &Star::setGmag);
    applyIfSet(parsed->getEGmag(), existing, &Star::setEGmag);
    applyIfSet(parsed->getBp(),    existing, &Star::setBp);
    applyIfSet(parsed->getEBp(),   existing, &Star::setEBp);
    applyIfSet(parsed->getRp(),    existing, &Star::setRp);
    applyIfSet(parsed->getERp(),   existing, &Star::setERp);
    applyIfSet(parsed->getBpRp(),  existing, &Star::setBpRp);
    applyIfSet(parsed->getTeff(),  existing, &Star::setTeff);
    applyIfSet(parsed->getETeff(), existing, &Star::setETeff);
    applyIfSet(parsed->getLogg(),  existing, &Star::setLogg);
    applyIfSet(parsed->getELogg(), existing, &Star::setELogg);
    applyIfSet(parsed->getHe(),    existing, &Star::setHe);
    applyIfSet(parsed->getEHe(),   existing, &Star::setEHe);
    applyIfSet(parsed->getLogP(),  existing, &Star::setLogP);
    applyIfSet(parsed->getDeltaRV(),  existing, &Star::setDeltaRV);
    applyIfSet(parsed->getEDeltaRV(), existing, &Star::setEDeltaRV);
    applyIfSet(parsed->getRVAvg(),    existing, &Star::setRVAvg);
    applyIfSet(parsed->getERVAvg(),   existing, &Star::setERVAvg);
    applyIfSet(parsed->getRVMed(),    existing, &Star::setRVMed);
    applyIfSet(parsed->getERVMed(),   existing, &Star::setERVMed);
    applyIfSet(parsed->getPmraPmdecCorr(), existing, &Star::setPmraPmdecCorr);
    applyIfSet(parsed->getPlxPmdecCorr(),  existing, &Star::setPlxPmdecCorr);
    applyIfSet(parsed->getPlxPmraCorr(),   existing, &Star::setPlxPmraCorr);

    // Metadata: merge bibcodes (append without duplicates)
    for (const auto& bib : parsed->getBibcodes()) {
        const auto& existing_bibs = existing->getBibcodes();
        if (std::find(existing_bibs.begin(), existing_bibs.end(), bib) == existing_bibs.end())
            existing->addBibcode(bib);
    }
}
int GeneralImportPage::nextId() const
{
    return StarImportWizard::Page_Spectra;
}

// ============================================================================
// ColumnMappingDialog Implementation
// ============================================================================

ColumnMappingDialog::ColumnMappingDialog(const std::vector<QString>& unmappedColumns,
                                       const std::unordered_map<QString, QString>& currentMappings,
                                       const std::vector<QString>& availableFields,
                                       const std::vector<QString>& columnNames,
                                       const std::vector<DataRow>& sampleData,
                                       QWidget* parent)
    : QDialog(parent)
    , _mappings(currentMappings)
    , _sampleData(sampleData)
    , _unmappedColumns(unmappedColumns)
{
    // Rows are positional, so the dialog needs the column list to look a
    // column's samples up by name.
    for (int i = 0; i < static_cast<int>(columnNames.size()); ++i)
        _sampleColumnIndex[columnNames[i]] = i;

    setWindowTitle("Map Columns to Star Fields");
    setModal(true);
    resize(800, 600);
    
    QVBoxLayout* layout = new QVBoxLayout(this);
    
    QLabel* label = new QLabel("Map unmapped columns to star fields. You can see sample data below.");
    layout->addWidget(label);
    
    QSplitter* splitter = new QSplitter(Qt::Vertical);
    
    _mappingTable = new QTableWidget(unmappedColumns.size(), 3);
    _mappingTable->setHorizontalHeaderLabels({"Column Name", "Sample Values", "Maps To"});
    _mappingTable->horizontalHeader()->setStretchLastSection(true);
    
    for (size_t i = 0; i < unmappedColumns.size(); ++i) {
        QString colName = unmappedColumns[i];
        
        _mappingTable->setItem(i, 0, new QTableWidgetItem(colName));
        
        QStringList samples;
        const auto idxIt = _sampleColumnIndex.find(colName);
        const int colIdx = idxIt != _sampleColumnIndex.end() ? idxIt->second : -1;
        for (const auto& row : _sampleData) {
            if (const QVariant* v = row.at(colIdx)) {
                const QVariant& val = *v;
                if (!val.isNull()) {
                    if (val.typeId() == QMetaType::Double) {
                        samples << QString::number(val.toDouble(), 'g', 4);
                    } else {
                        samples << val.toString();
                    }
                    if (samples.size() >= 3) break;
                }
            }
        }
        _mappingTable->setItem(i, 1, new QTableWidgetItem(samples.join(", ")));
        
        QComboBox* combo = new QComboBox;
        combo->addItem("<Skip>");
        for (const QString& field : availableFields) {
            combo->addItem(field);
        }
        
        if (_mappings.find(colName) != _mappings.end()) {
            combo->setCurrentText(_mappings.at(colName));
        }
        
        _mappingTable->setCellWidget(i, 2, combo);
    }
    
    _mappingTable->resizeColumnsToContents();
    splitter->addWidget(_mappingTable);
    
    QLabel* previewLabel = new QLabel("Data Preview:");
    layout->addWidget(previewLabel);
    
    _previewTable = new QTableWidget();
    _previewTable->setAlternatingRowColors(true);
    updatePreview();
    splitter->addWidget(_previewTable);
    
    layout->addWidget(splitter);
    
    QDialogButtonBox* buttons = new QDialogButtonBox(
        QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);
}

void ColumnMappingDialog::updatePreview()
{
    if (_sampleData.empty()) return;
    
    _previewTable->setRowCount(_sampleData.size());
    _previewTable->setColumnCount(_unmappedColumns.size());
    _previewTable->setHorizontalHeaderLabels(QStringList(_unmappedColumns.begin(), _unmappedColumns.end()));
    
    for (size_t row = 0; row < _sampleData.size(); ++row) {
        for (size_t col = 0; col < _unmappedColumns.size(); ++col) {
            const QString& colName = _unmappedColumns[col];
            QString displayText;

            const auto idxIt = _sampleColumnIndex.find(colName);
            const int colIdx = idxIt != _sampleColumnIndex.end() ? idxIt->second : -1;
            if (const QVariant* value = _sampleData[row].at(colIdx)) {
                if (value->typeId() == QMetaType::Double) {
                    displayText = QString::number(value->toDouble(), 'g', 6);
                } else {
                    displayText = value->toString();
                }
            }
            
            _previewTable->setItem(row, col, new QTableWidgetItem(displayText));
        }
    }
    
    _previewTable->resizeColumnsToContents();
}

std::unordered_map<QString, QString> ColumnMappingDialog::getMappings() const
{
    auto mappings = _mappings;
    
    for (int i = 0; i < _mappingTable->rowCount(); ++i) {
        QString column = _mappingTable->item(i, 0)->text();
        QComboBox* combo = qobject_cast<QComboBox*>(_mappingTable->cellWidget(i, 2));
        if (combo && combo->currentText() != "<Skip>") {
            mappings[column] = combo->currentText();
        } else {
            mappings.erase(column);
        }
    }
    
    return mappings;
}