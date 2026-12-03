#include "astrometry/AstrometryBulk.h"

#include "astrometry/AstrometricModel.h"
#include "astrometry/AstrometryFit.h"
#include "astrometry/AstrometryService.h"
#include "catalog/CdsTapClient.h"
#include "core/Star.h"
#include "db/AstrometryRepository.h"
#include "db/DatabaseManager.h"

#include <QHash>
#include <QNetworkAccessManager>
#include <QThread>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace astra::astrometry {

McmcConfig effortConfig(const QString& effort)
{
    McmcConfig cfg;
    if (effort == QLatin1String("quick")) {
        cfg.nPriorSamples = 1 << 16;
        cfg.nWalkers = 32;
        cfg.nBurn = 800;
        cfg.nSteps = 800;
    } else if (effort == QLatin1String("thorough")) {
        cfg.nPriorSamples = 1 << 20;
        cfg.nWalkers = 64;
        cfg.nBurn = 3000;
        cfg.nSteps = 3000;
    }
    return cfg;
}

std::vector<QStringList> makeBatches(const QStringList& ids, int size)
{
    size = std::max(1, size);
    std::vector<QStringList> out;
    for (int i = 0; i < ids.size(); i += size) out.push_back(ids.mid(i, size));
    return out;
}

bool fetchEpochBatch(const QStringList& ids, int timeoutMs, const std::atomic<bool>* cancel,
                     std::map<QString, EpochAstrometry>& data, QStringList& missing, QString& error,
                     bool& unavailable)
{
    data.clear();
    missing.clear();
    error.clear();
    unavailable = false;
    if (ids.isEmpty()) return true;
    QNetworkAccessManager nam;
    CdsTap::Request req(timeoutMs);
    req.maxAttempts = 2;
    req.cancel = cancel;
    const CdsTap::Response resp = CdsTap::get(&nam, dataLinkUrl(ids.join(QLatin1Char(','))), req);
    if (resp.cancelled) {
        error = QStringLiteral("Cancelled");
        return false;
    }
    if (!resp.ok()) {
        error = QStringLiteral("Gaia archive: %1").arg(resp.error);
        unavailable = resp.unavailable;
        return false;
    }
    // An empty 200 means none of the ids has DR4 epoch astrometry.
    if (!resp.body.trimmed().isEmpty()) {
        QString err;
        data = parseEpochAstrometryVoTable(resp.body, &err);
        if (data.empty() && !err.isEmpty()) {
            error = err;
            return false;
        }
    }
    const QDateTime now = QDateTime::currentDateTimeUtc();
    for (auto& [id, ea] : data) {
        ea.origin = QStringLiteral("datalink");
        ea.fetchedAt = now;
    }
    for (const QString& id : ids)
        if (data.find(id) == data.end()) missing << id;
    return true;
}

namespace {

quint64 seedFor(const QString& sourceId, quint64 base)
{
    return base ^ (static_cast<quint64>(qHash(sourceId, 0x5eed)) * 0x9E3779B97F4A7C15ULL);
}

}  // namespace

void runBulkAstrometry(std::vector<BulkInput> inputs, const BulkConfig& cfg, const BulkStarFn& onStarDone,
                       const BulkProgressFn& onProgress, const std::atomic<bool>* cancel,
                       FetchBatchFn fetchBatch)
{
    using Status = BulkStarResult::Status;
    if (!fetchBatch) fetchBatch = fetchEpochBatch;
    const int n = static_cast<int>(inputs.size());
    auto cancelled = [cancel] { return cancel && cancel->load(); };

    std::mutex mu;
    std::condition_variable cv;
    std::vector<char> delivered(n, 0);
    std::vector<std::optional<EpochAstrometry>> fresh(n);
    std::deque<int> fitQueue;
    std::deque<QStringList> batches;
    QHash<QString, QList<int>> starsOf;   // one Gaia source may sit in several stars
    std::vector<McmcProgress*> running;
    BulkProgress prog;
    int fetchersAlive = 0, fittersAlive = 0, inFlight = 0;
    std::vector<BulkStarResult> outbox;   // filled under the lock, delivered outside it

    auto finish = [&](int i, Status st, const QString& err, std::shared_ptr<McmcResult> fit = {}) {
        if (delivered[i]) return;
        delivered[i] = 1;
        BulkStarResult r;
        r.starId = inputs[i].starId;
        r.label = inputs[i].label;
        r.status = st;
        r.error = err;
        r.fetched = std::move(fresh[i]);
        fresh[i].reset();
        r.fit = std::move(fit);
        outbox.push_back(std::move(r));
    };
    auto flush = [&](std::unique_lock<std::mutex>& lk) {
        if (outbox.empty()) return;
        std::vector<BulkStarResult> out;
        out.swap(outbox);
        lk.unlock();
        if (onStarDone)
            for (auto& r : out) onStarDone(std::move(r));
        lk.lock();
    };

    {
        QStringList ids;
        for (int i = 0; i < n; ++i) {
            const BulkInput& in = inputs[i];
            if (in.fetch) {
                if (in.sourceId.isEmpty()) {
                    finish(i, Status::FetchFailed, QStringLiteral("No Gaia source id"));
                    continue;
                }
                if (!starsOf.contains(in.sourceId)) ids << in.sourceId;
                starsOf[in.sourceId] << i;
                ++prog.toFetch;
                ++prog.toFit;
            } else if (in.stored) {
                fitQueue.push_back(i);
                ++prog.toFit;
            } else {
                finish(i, Status::NoData, QStringLiteral("No epoch astrometry stored"));
            }
        }
        for (auto& b : makeBatches(ids, cfg.batchSize)) batches.push_back(std::move(b));
    }

    // ── downloads ───────────────────────────────────────────────────────────
    auto fetchLoop = [&] {
        std::unique_lock<std::mutex> lk(mu);
        for (;;) {
            cv.wait(lk, [&] { return cancelled() || !batches.empty() || inFlight == 0; });
            if (cancelled() || (batches.empty() && inFlight == 0)) break;
            QStringList ids = batches.front();
            batches.pop_front();
            ++inFlight;
            lk.unlock();
            std::map<QString, EpochAstrometry> data;
            QStringList missing;
            QString err;
            bool unavailable = false;
            const int timeout = std::min(15 * 60000, cfg.timeoutBaseMs + cfg.timeoutPerIdMs * int(ids.size()));
            const bool ok = fetchBatch(ids, timeout, cancel, data, missing, err, unavailable);
            lk.lock();
            --inFlight;
            if (ok) {
                for (auto& [id, ea] : data)
                    for (int i : starsOf.value(id)) {
                        EpochAstrometry copy = ea;
                        if (inputs[i].stored) keepExclusions(*inputs[i].stored, copy);
                        fresh[i] = std::move(copy);
                        fitQueue.push_back(i);
                        ++prog.fetched;
                    }
                for (const QString& id : missing)
                    for (int i : starsOf.value(id)) {
                        ++prog.fetched;
                        --prog.toFit;
                        finish(i, Status::NoData, QStringLiteral("No Gaia DR4 epoch astrometry for source %1").arg(id));
                    }
            } else if (!cancelled()) {
                if (ids.size() > 1) {
                    // Too much at once for the archive, or one bad id: halve and retry.
                    const int half = int(ids.size()) / 2;
                    batches.push_front(ids.mid(half));
                    batches.push_front(ids.mid(0, half));
                } else {
                    for (int i : starsOf.value(ids.front())) {
                        ++prog.fetched;
                        --prog.toFit;
                        finish(i, Status::FetchFailed, err);
                    }
                }
            }
            cv.notify_all();
            flush(lk);
        }
        --fetchersAlive;
        cv.notify_all();
    };

    // ── orbit searches ──────────────────────────────────────────────────────
    auto fitLoop = [&] {
        std::unique_lock<std::mutex> lk(mu);
        for (;;) {
            cv.wait(lk, [&] { return cancelled() || !fitQueue.empty() || fetchersAlive == 0; });
            if (cancelled() || (fitQueue.empty() && fetchersAlive == 0)) break;
            const int i = fitQueue.front();
            fitQueue.pop_front();
            const EpochAstrometry& ea = fresh[i] ? *fresh[i] : *inputs[i].stored;
            const ModelData data = ModelData::from(ea);
            if (data.size() < kNumLin + 3) {
                ++prog.fitted;
                finish(i, Status::TooFewTransits, QStringLiteral("%1 active transits").arg(data.size()));
                flush(lk);
                continue;
            }
            McmcConfig mc = cfg.mcmc;
            mc.maxThreads = 1;
            mc.seed = seedFor(inputs[i].sourceId.isEmpty() ? inputs[i].starId : inputs[i].sourceId, cfg.mcmc.seed);
            McmcProgress progress;
            running.push_back(&progress);
            lk.unlock();
            std::shared_ptr<McmcResult> res;
            QString err;
            try {
                res = std::make_shared<McmcResult>(runAstrometryMcmc(data, mc, &progress));
            } catch (const std::exception& e) {
                err = QString::fromUtf8(e.what());
            } catch (...) {
                err = QStringLiteral("Unknown exception in the orbit search");
            }
            lk.lock();
            running.erase(std::find(running.begin(), running.end(), &progress));
            ++prog.fitted;
            if (res && (res->cancelled || cancelled()))
                finish(i, Status::Cancelled, QString());
            else if (res && res->ok)
                finish(i, Status::Fitted, QString(), res);
            else
                finish(i, Status::FitFailed, res ? res->error : err);
            flush(lk);
        }
        --fittersAlive;
        cv.notify_all();
    };

    const int hw = static_cast<int>(std::max(1u, std::thread::hardware_concurrency()));
    const int nFit = cfg.fitWorkers > 0 ? cfg.fitWorkers : std::max(1, hw - 1);
    const int nFetch = batches.empty() ? 0 : std::max(1, std::min<int>(cfg.parallelFetches, int(batches.size())));

    std::vector<QThread*> fetchers;   // QThreads: the network calls run a local event loop
    std::vector<std::thread> fitters;
    {
        std::lock_guard<std::mutex> lk(mu);
        fetchersAlive = nFetch;
        fittersAlive = nFit;
    }
    for (int k = 0; k < nFetch; ++k) {
        QThread* t = QThread::create(fetchLoop);
        fetchers.push_back(t);
        t->start();
    }
    for (int k = 0; k < nFit; ++k) fitters.emplace_back(fitLoop);

    {
        std::unique_lock<std::mutex> lk(mu);
        flush(lk);
        bool cancelSent = false;
        for (;;) {
            cv.wait_for(lk, std::chrono::milliseconds(250));
            if (cancelled() && !cancelSent) {
                cancelSent = true;
                for (McmcProgress* p : running) p->cancel.store(true);
                cv.notify_all();
            }
            const BulkProgress snap = prog;
            const bool done = fetchersAlive == 0 && fittersAlive == 0;
            lk.unlock();
            if (onProgress) onProgress(snap);
            lk.lock();
            if (done) break;
        }
    }
    for (QThread* t : fetchers) {
        t->wait();
        delete t;
    }
    for (auto& t : fitters) t.join();

    std::unique_lock<std::mutex> lk(mu);
    for (int i = 0; i < n; ++i)
        if (!delivered[i]) finish(i, Status::Cancelled, QString());
    flush(lk);
}

BulkStoreOutcome storeBulkResult(DatabaseManager& db, Star* star, const BulkStarResult& r, bool adoptSignificant)
{
    BulkStoreOutcome out;
    auto& repo = db.astrometry();
    if (r.fetched && !r.fetched->isEmpty() && !repo.saveEpochs(r.starId, *r.fetched)) {
        out.ok = false;
        out.error = QStringLiteral("Saving the epoch astrometry failed");
    }
    if (r.status == BulkStarResult::Status::Fitted && r.fit) {
        auto recs = recordsFromResult(*r.fit, r.starId);
        if (!recs.empty()) {
            const bool hadAdopted = repo.summaryForStar(r.starId).hasFit();
            if (!repo.saveFits(recs)) {
                out.ok = false;
                out.error = QStringLiteral("Saving the solutions failed");
            } else {
                out.bestDeltaBic = recs.front().deltaBic;
                for (const auto& f : recs) out.bestDeltaBic = std::max(out.bestDeltaBic, f.deltaBic);
                if (adoptSignificant && !hadAdopted && recs.front().deltaBic > 10.0
                    && repo.setBest(r.starId, recs.front().id))
                    out.adoptedFitId = recs.front().id;
            }
        }
    }
    if (star) syncStarSummary(db, *star);
    return out;
}

}  // namespace astra::astrometry
