// The bulk astrometric orbit search: batching, splitting of failed DataLink
// batches, routing of every star to a result, and storing with adoption.
// The network is replaced by a fake; the transits are synthetic.

#include <doctest.h>

#include "astrometry/AstrometricModel.h"
#include "astrometry/AstrometryBulk.h"
#include "core/Project.h"
#include "core/Star.h"
#include "db/AstrometryRepository.h"
#include "db/DatabaseManager.h"

#include <QTemporaryDir>

#include <cmath>
#include <mutex>
#include <random>

using namespace astra::astrometry;

namespace {

/// Transits of a star at 8 mas, with a 2.5 mas photocentre orbit (P = 320 d)
/// or none.
EpochAstrometry synthetic(const QString& sourceId, bool orbit, quint64 seed)
{
    std::mt19937_64 rng(seed);
    std::normal_distribution<double> N(0.0, 1.0);
    std::uniform_real_distribution<double> U(0.0, 1.0);
    const KeplerShape shape{320.0, 0.3, 40.0};
    const auto ti = thieleInnesFromCampbell(Campbell{2.5, 55.0, 40.0, 120.0});
    const double noise = 0.05;
    EpochAstrometry ea;
    ea.sourceId = sourceId;
    ea.release = "Gaia DR4";
    for (int v = 0; v < 40; ++v) {
        const double t0 = -900.0 + 1800.0 * (v + 0.3 * U(rng)) / 40;
        const double theta0 = 360.0 * U(rng);
        for (int k = 0; k < 3; ++k) {
            Transit tr;
            tr.transitId = v * 10 + k;
            const double tDay = t0 + 0.25 * k;
            tr.jdTcb = kJdJ2017_5 + tDay;
            tr.scanAngleDeg = theta0 + 2.0 * k;
            const double s = std::sin(tr.scanAngleDeg * M_PI / 180), c = std::cos(tr.scanAngleDeg * M_PI / 180);
            tr.parallaxFactor = std::sin(2 * M_PI * tDay / 365.25 + theta0);
            const double ty = tDay / 365.25;
            double orbitW = 0.0;
            if (orbit) {
                double X, Y;
                keplerXY(shape, tDay, X, Y);
                orbitW = (ti[1] * X + ti[3] * Y) * s + (ti[0] * X + ti[2] * Y) * c;
            }
            tr.w = (0.3 - 12.0 * ty) * s + (-0.2 + 25.0 * ty) * c + 8.0 * tr.parallaxFactor + orbitW + noise * N(rng);
            tr.wErr = noise;
            tr.nCcd = 9;
            ea.transits.push_back(tr);
        }
    }
    return ea;
}

BulkConfig fastConfig()
{
    BulkConfig cfg;
    cfg.mcmc.nPriorSamples = 1 << 12;
    cfg.mcmc.nWalkers = 16;
    cfg.mcmc.nBurn = 150;
    cfg.mcmc.nSteps = 150;
    cfg.mcmc.maxSolutions = 3;
    cfg.mcmc.seed = 3;
    cfg.batchSize = 3;
    cfg.parallelFetches = 2;
    cfg.fitWorkers = 2;
    return cfg;
}

BulkInput input(const QString& starId, const QString& sourceId)
{
    BulkInput in;
    in.starId = starId;
    in.label = starId;
    in.sourceId = sourceId;
    return in;
}

}  // namespace

TEST_SUITE("astrometry")
{

TEST_CASE("bulk astrometry: ids go out in batches of the given size")
{
    const auto b = makeBatches({"1", "2", "3", "4", "5", "6", "7"}, 3);
    REQUIRE(b.size() == 3);
    CHECK(b[0] == QStringList{"1", "2", "3"});
    CHECK(b[2] == QStringList{"7"});
    CHECK(makeBatches({}, 3).empty());
    CHECK(makeBatches({"1", "2"}, 0).size() == 2);
}

TEST_CASE("bulk astrometry: every star gets one result, failed batches are split")
{
    const QString orbitId = "1001", singleId = "1002", missingId = "1003", badId = "1004";
    std::mutex mu;
    std::vector<QStringList> requests;
    auto fake = [&](const QStringList& ids, int, const std::atomic<bool>*, std::map<QString, EpochAstrometry>& data,
                    QStringList& missing, QString& error, bool& unavailable) {
        {
            std::lock_guard<std::mutex> lk(mu);
            requests.push_back(ids);
        }
        data.clear();
        missing.clear();
        // The archive chokes on any batch holding the bad id.
        if (ids.contains(badId)) {
            error = "timed out";
            unavailable = true;
            return false;
        }
        for (const QString& id : ids) {
            if (id == orbitId) data[id] = synthetic(id, true, 11);
            else if (id == singleId) data[id] = synthetic(id, false, 12);
            else missing << id;
        }
        return true;
    };

    std::vector<BulkInput> in;
    in.push_back(input("A", orbitId));
    in.push_back(input("D", badId));   // shares the first batch with A and B
    in.push_back(input("B", singleId));
    in.push_back(input("C", missingId));
    in.push_back(input("E", QString()));   // no Gaia id
    BulkInput stored = input("F", "1006");  // stored data, no download
    stored.stored = synthetic("1006", false, 13);
    stored.fetch = false;
    in.push_back(stored);
    BulkInput twin = input("G", orbitId);   // same source as A
    in.push_back(twin);

    std::map<QString, BulkStarResult> got;
    BulkProgress last;
    runBulkAstrometry(
        in, fastConfig(),
        [&](BulkStarResult r) {
            std::lock_guard<std::mutex> lk(mu);
            CHECK_FALSE(got.count(r.starId));
            got[r.starId] = std::move(r);
        },
        [&](const BulkProgress& p) { last = p; }, nullptr, fake);

    using Status = BulkStarResult::Status;
    REQUIRE(got.size() == in.size());
    CHECK(got["A"].status == Status::Fitted);
    CHECK(got["G"].status == Status::Fitted);
    CHECK(got["B"].status == Status::Fitted);
    CHECK(got["C"].status == Status::NoData);
    CHECK(got["D"].status == Status::FetchFailed);
    CHECK(got["E"].status == Status::FetchFailed);
    CHECK(got["F"].status == Status::Fitted);
    CHECK(got["A"].fetched.has_value());
    CHECK_FALSE(got["F"].fetched.has_value());   // stored data used as is

    REQUIRE(got["A"].fit);
    REQUIRE_FALSE(got["A"].fit->solutions.empty());
    CHECK(got["A"].fit->solutions.front().deltaBic > 10.0);
    REQUIRE(got["B"].fit);
    for (const auto& s : got["B"].fit->solutions) CHECK(s.deltaBic < 10.0);

    // Twin stars share one id in a request; the bad id was isolated by halving.
    bool badAlone = false;
    for (const auto& r : requests) {
        CHECK(r.count(orbitId) <= 1);
        badAlone |= r == QStringList{badId};
    }
    CHECK(badAlone);
    CHECK(requests.front() == QStringList{orbitId, badId, singleId});
    CHECK(last.fitted == last.toFit);
    CHECK(last.fetched == last.toFetch);
}

TEST_CASE("bulk astrometry: a cancelled run still reports every star")
{
    std::atomic<bool> cancel{true};
    std::vector<BulkInput> in{input("A", "1"), input("B", "2")};
    int n = 0;
    runBulkAstrometry(
        in, fastConfig(),
        [&](BulkStarResult r) {
            ++n;
            CHECK(r.status == BulkStarResult::Status::Cancelled);
        },
        {}, &cancel,
        [](const QStringList&, int, const std::atomic<bool>*, std::map<QString, EpochAstrometry>&, QStringList&,
           QString&, bool&) { return false; });
    CHECK(n == 2);
}

TEST_CASE("bulk astrometry: storing saves transits and solutions, adopts significant orbits once")
{
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    DatabaseManager dbm;
    REQUIRE(dbm.openDatabase(tmp.filePath("astra_test.db")));
    auto project = std::make_shared<Project>("test");
    project->setId("P1");
    REQUIRE(dbm.saveProject(project));
    auto a = std::make_shared<Star>();
    a->setId("A");
    a->setSourceId("1001");
    REQUIRE(dbm.saveStar("P1", a));
    auto b = std::make_shared<Star>();
    b->setId("B");
    b->setSourceId("1002");
    REQUIRE(dbm.saveStar("P1", b));

    std::map<QString, BulkStarResult> got;
    std::mutex mu;
    std::vector<BulkInput> in{input("A", "1001"), input("B", "1002")};
    runBulkAstrometry(
        in, fastConfig(),
        [&](BulkStarResult r) {
            std::lock_guard<std::mutex> lk(mu);
            got[r.starId] = std::move(r);
        },
        {}, nullptr,
        [](const QStringList& ids, int, const std::atomic<bool>*, std::map<QString, EpochAstrometry>& data,
           QStringList&, QString&, bool&) {
            for (const QString& id : ids) data[id] = synthetic(id, id == "1001", 21);
            return true;
        });
    REQUIRE(got.size() == 2);

    const BulkStoreOutcome oa = storeBulkResult(dbm, a.get(), got["A"], true);
    CHECK(oa.ok);
    CHECK_FALSE(oa.adoptedFitId.isEmpty());
    CHECK(oa.bestDeltaBic > 10.0);
    CHECK(a->getAstrometrySummary().hasFit());
    CHECK(a->getAstrometrySummary().nTransits == 120);
    CHECK(a->getAstrometrySummary().bestDeltaBic == doctest::Approx(oa.bestDeltaBic));

    const BulkStoreOutcome ob = storeBulkResult(dbm, b.get(), got["B"], true);
    CHECK(ob.ok);
    CHECK(ob.adoptedFitId.isEmpty());
    CHECK(ob.bestDeltaBic < 10.0);
    CHECK_FALSE(b->getAstrometrySummary().hasFit());
    CHECK(b->getAstrometrySummary().hasData());
    CHECK(std::isfinite(b->getAstrometrySummary().bestDeltaBic));

    // A second significant run does not replace the adopted orbit.
    const BulkStoreOutcome again = storeBulkResult(dbm, a.get(), got["A"], true);
    CHECK(again.adoptedFitId.isEmpty());
    CHECK(a->getAstrometrySummary().fitId == oa.adoptedFitId);
    CHECK(dbm.astrometry().epochsForStar("A").has_value());

    dbm.closeDatabase();
}

}   // TEST_SUITE
