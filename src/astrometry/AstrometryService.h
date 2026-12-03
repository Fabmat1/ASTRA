#pragma once

// Getting Gaia epoch astrometry into ASTRA: DataLink download and file import.
// Shared by the astrometry window and the agent tools. The network call is
// synchronous; run it on a worker thread.

#include "astrometry/EpochAstrometry.h"
#include "astrometry/JointRvFit.h"

#include <QString>

#include <QStringList>

#include <atomic>
#include <map>
#include <memory>
#include <optional>
#include <vector>

class Star;
class RVFit;

class DatabaseManager;

namespace astra::astrometry {

struct FetchResult {
    std::optional<EpochAstrometry> data;
    QString error;
    bool unavailable = false;   ///< the archive was busy or down; worth retrying later
    bool noData = false;        ///< the archive answered, but has no epoch astrometry for the id
};

/// The numeric Gaia source id in `text` ("Gaia DR4 123", "123", ...), or empty.
QString gaiaSourceDigits(const QString& text);

/// The Gaia DR4 source id to ask the archive for, or empty when the star has
/// no Gaia id. `warning` is set when the stored id may still be a DR3 id
/// (gaia_release "DR3", or "" without a known DR3 counterpart): DataLink
/// knows DR4 ids only.
QString dr4SourceIdFor(const Star& star, QString* warning = nullptr);

/// Download one source's DR4 epoch astrometry from the ESA archive (DataLink).
FetchResult fetchFromGaiaArchive(const QString& sourceId, const std::atomic<bool>* cancel = nullptr,
                                 int timeoutMs = 120000);

/// Read epoch astrometry from a VOTable file (DataLink download or the DR4
/// pre-release file, which holds several sources).
std::map<QString, EpochAstrometry> importEpochAstrometryFile(const QString& path, QString* error);

/// Carry the user's transit exclusions over from `previous` to `fresh` (by transit id).
void keepExclusions(const EpochAstrometry& previous, EpochAstrometry& fresh);

/// Give `star` its astrom_* summary as the database now holds it (the repository
/// keeps the star row current on every change) and tell open views. Call after
/// changing a star's epoch astrometry or astrometric fits.
void syncStarSummary(DatabaseManager& db, Star& star);

/// What a joint RV + astrometry fit needs from the star: its unflagged RVs
/// (component 1 and, for an SB2, 2), its best RV orbit as a starting point if
/// it has one (start.period 0 otherwise), and the SED primary mass for M₂ (NaN
/// if none). `error` is set when it cannot run.
struct RvInputs {
    RvData data;
    RvStart start;
    QString rvFitId;
    double m1 = std::numeric_limits<double>::quiet_NaN();
    double m1Err = 0.0;
    QString error;
};
RvInputs rvInputsFor(Star& star);

/// The RV orbit of a joint RV + astrometry solution as an eccentric RV fit
/// (method "rv_astrometry#<rank>"): P, e, K₁, K₂ (SB2), γ, ω and periastron
/// phase of the representative orbit (the curve the astrometry window draws),
/// with the 15.9/84.1 % ranges as errors, the phase counted from
/// `referenceBjd` (the curve's first point, as RVFit expects). Not yet added to
/// a curve. nullptr for a record that is not joint.
std::shared_ptr<RVFit> rvFitFromJointRecord(const AstrometryFitRecord& rec, double referenceBjd);

/// One RV fit per joint solution, added to the star's RV curve and saved, so
/// the joint orbits show with the RV points like any other RV fit. Each record's
/// results.rv_joint.created_rv_fit_id names its fit: call this before saving the
/// records. With makeBest the first record's fit becomes the best RV fit when
/// the curve has none. Updates the star row and tells open views. Returns the
/// ids of the new fits.
QStringList addJointRvFits(DatabaseManager& db, const QString& projectId, const std::shared_ptr<Star>& star,
                           std::vector<AstrometryFitRecord>& recs, bool makeBest);

/// Delete the RV fits that these joint records created (see addJointRvFits).
/// Returns how many were deleted.
int deleteJointRvFits(DatabaseManager& db, const QString& projectId, const std::shared_ptr<Star>& star,
                      const std::vector<AstrometryFitRecord>& recs);

}  // namespace astra::astrometry
