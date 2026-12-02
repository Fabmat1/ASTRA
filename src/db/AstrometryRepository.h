#pragma once

// Persistence of Gaia epoch astrometry (table astrometry_epochs, one row per
// star) and astrometric orbit solutions (table astrometry_fits). The adoption
// flag is is_best_fit, the name the sync's best-fit repair looks for.

#include "astrometry/AstrometryFit.h"
#include "astrometry/EpochAstrometry.h"

#include <QHash>
#include <QString>
#include <QStringList>

#include <optional>
#include <vector>

class DBAccess;

class AstrometryRepository {
public:
    explicit AstrometryRepository(DBAccess& db);

    static QStringList createTableSql();
    static QStringList indexSql();

    /// Replace the star's epoch astrometry (row id = StableIds::astrometryIdFor(starId)).
    bool saveEpochs(const QString& starId, const astra::astrometry::EpochAstrometry& ea);
    std::optional<astra::astrometry::EpochAstrometry> epochsForStar(const QString& starId);
    bool deleteEpochs(const QString& starId);
    /// Number of transits per star of a project (stars without data are absent).
    QHash<QString, int> transitCounts(const QString& projectId);

    bool saveFit(const astra::astrometry::AstrometryFitRecord& f);
    bool saveFits(const std::vector<astra::astrometry::AstrometryFitRecord>& fits);
    /// Newest run first, then by rank.
    std::vector<astra::astrometry::AstrometryFitRecord> fitsForStar(const QString& starId);
    std::optional<astra::astrometry::AstrometryFitRecord> fitById(const QString& id);
    bool deleteFit(const QString& id);
    bool deleteFitsForStar(const QString& starId);
    /// Make `fitId` the star's adopted solution (none if empty).
    bool setBest(const QString& starId, const QString& fitId);

private:
    DBAccess& _db;
};
