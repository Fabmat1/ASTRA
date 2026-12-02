#pragma once

// Getting Gaia epoch astrometry into ASTRA: DataLink download and file import.
// Shared by the astrometry window and the agent tools. The network call is
// synchronous; run it on a worker thread.

#include "astrometry/EpochAstrometry.h"

#include <QString>

#include <atomic>
#include <map>
#include <optional>

class Star;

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

}  // namespace astra::astrometry
