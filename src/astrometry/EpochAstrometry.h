#pragma once

// Gaia DR4 epoch astrometry of one source, reduced to one along-scan (AL)
// measurement per field-of-view transit.
//
// Gaia measures only one coordinate per transit: the abscissa w along the scan
// direction, in a local tangent plane at (ra0, dec0). The archive table
// epoch_astrometry carries it per CCD (sky mapper + AF1..AF9); a transit is the
// error-weighted mean of the CCDs that AGIS used (used_by_agis_al). The CCD
// abscissae of one transit share the attitude and calibration errors, so the
// per-CCD errors are not independent; averaging them and fitting an extra
// per-transit jitter (see AstrometryMCMC) is the safe way to use them.
//
// Model convention (Gaia DR4 documentation, gaiasupdate, Holl et al. 2023):
//   w = (Δα* + μα* t) sinθ + (Δδ + μδ t) cosθ + ϖ f_AL + Δν c_AL + orbit
// with θ the scan position angle, f_AL the AL parallax factor, c_AL the colour
// factor and t the barycentric TCB time in Julian years since J2017.5.

#include <QByteArray>
#include <QDateTime>
#include <QJsonObject>
#include <QString>

#include <map>
#include <vector>

namespace astra::astrometry {

/// JD of J2010.0 (TCB), the origin of obs_time_tcb.
constexpr double kJdJ2010 = 2455197.5;
/// JD of J2017.5 (TCB), the Gaia DR4 reference epoch.
constexpr double kJdJ2017_5 = kJdJ2010 + 7.5 * 365.25;
constexpr double kDaysPerJulianYear = 365.25;

/// One field-of-view transit.
struct Transit {
    qint64 transitId = 0;
    double jdTcb = 0.0;          ///< barycentric TCB, JD (CCD-weighted mean)
    double w = 0.0;              ///< AL abscissa [mas]
    double wErr = 0.0;           ///< formal error of the transit mean [mas]
    double scanAngleDeg = 0.0;   ///< scan position angle θ [deg]
    double parallaxFactor = 0.0; ///< f_AL
    double colourFactor = 0.0;   ///< c_AL [mas µm]
    int nCcd = 0;                ///< CCDs averaged
    double ccdScatter = 0.0;     ///< RMS of the CCD abscissae about the mean [mas] (NaN for 1 CCD)
    bool multipeak = false;
    bool blended = false;
    bool active = true;          ///< used in fits (users can exclude outliers)

    /// Time since J2017.5 in Julian years / days.
    double tYear() const { return (jdTcb - kJdJ2017_5) / kDaysPerJulianYear; }
    double tDay() const { return jdTcb - kJdJ2017_5; }
};

/// Epoch astrometry of one source.
struct EpochAstrometry {
    QString sourceId;           ///< Gaia DR4 source_id
    QString release;            ///< e.g. "Gaia DR4"
    QString origin;             ///< "datalink" or the imported file name
    qint64 solutionId = 0;
    double ra0 = 0.0;           ///< tangent point [deg]
    double dec0 = 0.0;
    double excessNoise = 0.0;   ///< unscaled AGIS source excess noise [mas]
    double nuEff = 0.0;         ///< ν_eff used in astrometry [µm⁻¹]
    int nTransitsRaw = 0;       ///< transits in the archive record, before filtering
    int nCcdUsed = 0;           ///< CCD measurements that went into `transits`
    QDateTime fetchedAt;
    std::vector<Transit> transits;   ///< sorted by time

    bool isEmpty() const { return transits.empty(); }
    int activeCount() const;
    /// Time span of the active transits [days].
    double baselineDays() const;

    QJsonObject toJson() const;
    static EpochAstrometry fromJson(const QJsonObject& o);
};

/// Read an epoch_astrometry VOTable (DataLink EPOCH_ASTROMETRY, DATAMODEL_GAIA,
/// BINARY2 or TABLEDATA serialisation; also the DR4 pre-release file). Returns
/// one record per source_id. CCDs not used by AGIS, without finite abscissa or
/// error, are dropped; transits left without CCDs are dropped.
std::map<QString, EpochAstrometry> parseEpochAstrometryVoTable(const QByteArray& xml,
                                                               QString* error = nullptr);

/// The DataLink URL for one source's epoch astrometry.
QString dataLinkUrl(const QString& sourceId, const QString& release = QStringLiteral("Gaia DR4"));

}  // namespace astra::astrometry
