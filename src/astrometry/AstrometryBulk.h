#pragma once

// Astrometric orbit searches for many stars at once (Analysis > Calculate
// Astrometric Solutions).
//
// Downloads and fitting overlap. The Gaia archive's DataLink takes several
// source ids per request (ID=a,b,c) and answers with one combined table, so
// ids go out in batches, a few batches at a time; a batch that times out is
// split and retried, down to single ids. As soon as a star's transits are in,
// a fit worker runs the orbit search on it. Each search runs on one thread and
// as many searches run side by side as there are cores: for many stars that
// beats one search at a time on all cores, which spends much of its time
// waiting at thread joins.
//
// The run never touches the database. Results are handed to `onStarDone` on a
// worker thread; storeBulkResult() saves one on the thread that owns the
// database.

#include "astrometry/AstrometryMCMC.h"
#include "astrometry/EpochAstrometry.h"

#include <QString>
#include <QStringList>

#include <atomic>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <vector>

class DatabaseManager;
class Star;

namespace astra::astrometry {

/// One star of a bulk run.
struct BulkInput {
    QString starId;
    QString label;
    QString sourceId;                        ///< Gaia DR4 source id (digits)
    std::optional<EpochAstrometry> stored;   ///< epoch astrometry already in the database
    bool fetch = true;                       ///< download (again) before fitting
};

struct BulkConfig {
    McmcConfig mcmc;             ///< maxThreads is ignored: each search runs on one thread
    int batchSize = 8;           ///< ids per DataLink request
    int parallelFetches = 3;     ///< DataLink requests in flight
    int fitWorkers = 0;          ///< searches side by side; 0 = cores - 1
    int timeoutBaseMs = 90000;   ///< per request: base + perId × ids
    int timeoutPerIdMs = 60000;
};

struct BulkStarResult {
    enum class Status { Fitted, NoData, TooFewTransits, FetchFailed, FitFailed, Cancelled };
    QString starId;
    QString label;
    Status status = Status::Cancelled;
    QString error;
    /// Freshly downloaded transits (exclusions of the stored data carried over);
    /// empty when the stored data were used.
    std::optional<EpochAstrometry> fetched;
    std::shared_ptr<McmcResult> fit;
};

struct BulkProgress {
    int toFetch = 0, fetched = 0;   ///< stars to download / answered (data or not)
    int toFit = 0, fitted = 0;      ///< stars to search / done
};

using BulkStarFn = std::function<void(BulkStarResult)>;
using BulkProgressFn = std::function<void(const BulkProgress&)>;

/// The Quick / Standard / Thorough sampler settings (as run_astrometry_mcmc).
McmcConfig effortConfig(const QString& effort);

/// Split `ids` into batches of at most `size`, in order.
std::vector<QStringList> makeBatches(const QStringList& ids, int size);

/// Download and parse one DataLink request for several sources. `missing` gets
/// the ids the archive answered without data for. On failure returns false
/// with `error` set and `unavailable` telling whether the service (not the
/// request) was at fault.
bool fetchEpochBatch(const QStringList& ids, int timeoutMs, const std::atomic<bool>* cancel,
                     std::map<QString, EpochAstrometry>& data, QStringList& missing, QString& error,
                     bool& unavailable);

/// Run the whole sample. Blocks until every star is done or `cancel` is set;
/// call it from a worker thread. `fetchBatch` replaces the network (tests).
using FetchBatchFn = std::function<bool(const QStringList& ids, int timeoutMs, const std::atomic<bool>* cancel,
                                        std::map<QString, EpochAstrometry>& data, QStringList& missing,
                                        QString& error, bool& unavailable)>;
void runBulkAstrometry(std::vector<BulkInput> inputs, const BulkConfig& cfg, const BulkStarFn& onStarDone,
                       const BulkProgressFn& onProgress, const std::atomic<bool>* cancel,
                       FetchBatchFn fetchBatch = {});

/// What storing one result did.
struct BulkStoreOutcome {
    bool ok = true;
    QString error;
    QString adoptedFitId;
    double bestDeltaBic = std::numeric_limits<double>::quiet_NaN();   ///< NaN: no search stored
};

/// Save a result: the downloaded transits, the run's solutions (each period
/// mode), and with `adoptSignificant` the most probable solution when its
/// ΔBIC exceeds 10 and the star has no adopted orbit yet (the rule of
/// run_astrometry_mcmc). Updates `star`'s summary. Call on the database's thread.
BulkStoreOutcome storeBulkResult(DatabaseManager& db, Star* star, const BulkStarResult& r, bool adoptSignificant);

}  // namespace astra::astrometry
