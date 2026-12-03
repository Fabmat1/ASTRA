// Gaia epoch astrometry and astrometric orbit fits in the database.
//
// What has to hold: a star has one epoch-astrometry row that comes back as
// saved (exclusions included) even after a copy left a second row; a fit comes
// back with its values, asymmetric errors and JSON; at most one fit per star is
// adopted; and deleting a star takes both tables with it.

#include <doctest.h>

#include "astrometry/AstrometryFit.h"
#include "astrometry/AstrometryService.h"
#include "astrometry/JointRvFit.h"
#include "rv/RadialVelocity.h"
#include "core/StableIds.h"
#include "db/AstrometryRepository.h"
#include "db/DatabaseManager.h"
#include "core/Star.h"

#include <QJsonArray>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QTimeZone>
#include <QVariant>

using namespace astra::astrometry;

namespace {

bool run(const QString& sql)
{
    QSqlQuery q(QSqlDatabase::database());
    return q.exec(sql);
}

QVariant scalar(const QString& sql)
{
    QSqlQuery q(QSqlDatabase::database());
    if (!q.exec(sql) || !q.next()) return {};
    return q.value(0);
}

EpochAstrometry makeEpochs()
{
    EpochAstrometry ea;
    ea.sourceId = "4318465066420528000";
    ea.release = "Gaia DR4";
    ea.origin = "datalink";
    ea.ra0 = 294.8;
    ea.dec0 = 14.9;
    ea.fetchedAt = QDateTime(QDate(2026, 12, 2), QTime(12, 0), QTimeZone::UTC);
    for (int k = 0; k < 5; ++k) {
        Transit t;
        t.transitId = 1000 + k;
        t.jdTcb = kJdJ2017_5 + 100.0 * k;
        t.w = 0.5 * k;
        t.wErr = 0.03;
        t.scanAngleDeg = 20.0 * k;
        t.parallaxFactor = 0.1 * k;
        t.nCcd = 9;
        t.active = k != 3;
        ea.transits.push_back(t);
    }
    return ea;
}

AstrometryFitRecord makeFit(const QString& id, const QString& starId, int rank)
{
    AstrometryFitRecord f;
    f.id = id;
    f.starId = starId;
    f.runId = "R1";
    f.createdAt = QDateTime(QDate(2026, 12, 2), QTime(13, 0), QTimeZone::UTC);   // one run
    f.rank = rank;
    f.probability = 0.9;
    f.deltaBic = 250.0;
    f.chi2 = 60.0;
    f.nUsed = 63;
    f.config = QJsonObject{{"n_walkers", 48}};
    f.results = QJsonObject{{"best", QJsonObject{{"period", 4200.0}, {"ecc", 0.73}, {"t_peri_rel", 240.0},
                                                 {"x", QJsonArray{0, 0, 1.66, -28, -155, 0, 1, 2, 3, 4}},
                                                 {"jitter", 0.04}}}};
    for (const QString& q : solutionQuantities()) f.q[q] = Estimate{2.0, 1.5, 3.0, 2.1};
    return f;
}

struct Fixture {
    QTemporaryDir tmp;
    DatabaseManager dbm;

    Fixture()
    {
        REQUIRE(tmp.isValid());
        REQUIRE(dbm.openDatabase(tmp.filePath("astra_test.db")));
        REQUIRE(run("INSERT INTO projects (id, name) VALUES ('P1', 'p')"));
        REQUIRE(run("INSERT INTO stars (id, project_id, alias) VALUES ('S1', 'P1', 'Gaia BH3')"));
        REQUIRE(run("INSERT INTO stars (id, project_id, alias) VALUES ('S2', 'P1', 'other')"));
    }
    ~Fixture() { dbm.closeDatabase(); }
};

}  // namespace

TEST_SUITE("db")
{

TEST_CASE("astrometry: epochs come back as saved, one row per star")
{
    Fixture fx;
    auto& repo = fx.dbm.astrometry();
    CHECK_FALSE(repo.epochsForStar("S1").has_value());
    // A copied star arrives with a row under a random id.
    REQUIRE(run("INSERT INTO astrometry_epochs (id, star_id, data_json) VALUES ('copy', 'S1', '{}')"));
    REQUIRE(repo.saveEpochs("S1", makeEpochs()));
    CHECK(scalar("SELECT COUNT(*) FROM astrometry_epochs WHERE star_id = 'S1'").toInt() == 1);
    CHECK(scalar("SELECT id FROM astrometry_epochs WHERE star_id = 'S1'").toString()
          == astra::ids::astrometryIdFor("S1"));
    CHECK(scalar("SELECT n_active FROM astrometry_epochs").toInt() == 4);
    const auto back = repo.epochsForStar("S1");
    REQUIRE(back.has_value());
    CHECK(back->sourceId == "4318465066420528000");
    REQUIRE(back->transits.size() == 5);
    CHECK_FALSE(back->transits[3].active);
    CHECK(back->transits[4].w == doctest::Approx(2.0));
    CHECK(back->fetchedAt == makeEpochs().fetchedAt);
    CHECK(repo.transitCounts("P1").value("S1") == 5);
}

TEST_CASE("astrometry: fits come back as saved and one is adopted")
{
    Fixture fx;
    auto& repo = fx.dbm.astrometry();
    REQUIRE(repo.saveFits({makeFit("F1", "S1", 1), makeFit("F2", "S1", 2)}));
    const auto f = repo.fitById("F1");
    REQUIRE(f.has_value());
    CHECK(f->q.at("period").median == doctest::Approx(2.0));
    CHECK(f->q.at("period").errUp() == doctest::Approx(1.0));
    CHECK(f->q.at("period").errDown() == doctest::Approx(0.5));
    CHECK(f->q.at("period").best == doctest::Approx(2.1));
    CHECK(f->bestShape().period == doctest::Approx(4200.0));
    CHECK(f->bestX()[2] == doctest::Approx(1.66));
    CHECK(f->bestJitter() == doctest::Approx(0.04));
    CHECK(f->deltaBic == doctest::Approx(250.0));

    REQUIRE(repo.setBest("S1", "F2"));
    REQUIRE(repo.setBest("S1", "F1"));
    CHECK(scalar("SELECT group_concat(id) FROM astrometry_fits WHERE is_best_fit = 1").toString() == "F1");
    CHECK_FALSE(repo.setBest("S2", "F1"));   // not that star's fit
    CHECK(scalar("SELECT COUNT(*) FROM astrometry_fits WHERE is_best_fit = 1").toInt() == 1);
    REQUIRE(repo.setBest("S1", QString()));
    CHECK(scalar("SELECT COUNT(*) FROM astrometry_fits WHERE is_best_fit = 1").toInt() == 0);

    const auto list = repo.fitsForStar("S1");
    REQUIRE(list.size() == 2);
    CHECK(list[0].rank == 1);
    REQUIRE(repo.deleteFit("F2"));
    CHECK(repo.fitsForStar("S1").size() == 1);
}

TEST_CASE("astrometry: deleting the star removes its astrometry")
{
    Fixture fx;
    auto& repo = fx.dbm.astrometry();
    REQUIRE(repo.saveEpochs("S1", makeEpochs()));
    REQUIRE(repo.saveFits({makeFit("F1", "S1", 1)}));
    REQUIRE(fx.dbm.deleteStar("P1", "S1"));
    CHECK(scalar("SELECT COUNT(*) FROM astrometry_epochs").toInt() == 0);
    CHECK(scalar("SELECT COUNT(*) FROM astrometry_fits").toInt() == 0);
}

TEST_CASE("astrometry: the star row mirrors the epochs and the adopted fit")
{
    namespace aq = astra::astrom;
    Fixture fx;
    auto& repo = fx.dbm.astrometry();
    auto col = [](const char* c) {
        return scalar(QStringLiteral("SELECT %1 FROM stars WHERE id = 'S1'").arg(QLatin1String(c)));
    };
    CHECK(col("astrom_n_transits").isNull());

    REQUIRE(repo.saveEpochs("S1", makeEpochs()));
    CHECK(col("astrom_n_transits").toInt() == 5);
    CHECK(col("astrom_fit_id").isNull());

    // Saving fits alone adopts nothing.
    auto f1 = makeFit("F1", "S1", 1);
    f1.q["inc"] = Estimate{110.5, 109.0, 112.0, 110.4};   // asymmetric: +1.5 / -1.5 -> symmetric
    f1.q["period"] = Estimate{4207.0, 4100.0, 4400.0, 4200.0};   // +193 / -107
    REQUIRE(repo.saveFits({f1, makeFit("F2", "S1", 2)}));
    CHECK(col("astrom_fit_id").isNull());
    CHECK(std::isnan(repo.summaryForStar("S1").value[aq::Incl]));
    CHECK(col("astrom_best_delta_bic").toDouble() == doctest::Approx(250.0));   // unadopted too

    REQUIRE(repo.setBest("S1", "F1"));
    CHECK(col("astrom_fit_id").toString() == "F1");
    CHECK(col("astrom_delta_bic").toDouble() == doctest::Approx(250.0));
    CHECK(col("astrom_incl").toDouble() == doctest::Approx(110.5));
    CHECK(col("astrom_e_incl").toDouble() == doctest::Approx(1.5));
    CHECK(col("astrom_e_incl_up").isNull());
    CHECK(col("astrom_period").toDouble() == doctest::Approx(4207.0));
    CHECK(col("astrom_e_period_up").toDouble() == doctest::Approx(193.0));
    CHECK(col("astrom_e_period_down").toDouble() == doctest::Approx(107.0));

    // The loaded star carries it, and a full save of that star keeps it.
    auto stars = fx.dbm.loadStars("P1");
    std::shared_ptr<Star> s1;
    for (auto& s : stars)
        if (s->getId() == "S1") s1 = s;
    REQUIRE(s1);
    CHECK(s1->getAstrometrySummary().fitId == "F1");
    CHECK(s1->getAstrometrySummary().nTransits == 5);
    CHECK(s1->getFieldValue("astrom_incl").toDouble() == doctest::Approx(110.5));
    CHECK(s1->getFieldValue("astrom_n_transits").toInt() == 5);
    CHECK(s1->getAstrometrySummary() == repo.summaryForStar("S1"));
    REQUIRE(fx.dbm.saveStar("P1", s1));
    CHECK(col("astrom_fit_id").toString() == "F1");
    CHECK(col("astrom_incl").toDouble() == doctest::Approx(110.5));

    // Deleting the adopted fit clears the orbit, not the transit count.
    REQUIRE(repo.deleteFit("F1"));
    CHECK(col("astrom_fit_id").isNull());
    CHECK(col("astrom_incl").isNull());
    CHECK(col("astrom_n_transits").toInt() == 5);
    REQUIRE(repo.deleteEpochs("S1"));
    CHECK(col("astrom_n_transits").isNull());
    // Other stars are untouched.
    CHECK(scalar("SELECT astrom_n_transits FROM stars WHERE id = 'S2'").isNull());
}


TEST_CASE("astrometry: a joint solution becomes an RV fit and goes with its run")
{
    Fixture fx;
    REQUIRE(run("INSERT INTO rv_curves (id, star_id) VALUES ('RC1', 'S1')"));
    auto star = std::make_shared<Star>();
    star->setId("S1");
    auto curve = std::make_shared<RadialVelocityCurve>();
    curve->setId("RC1");
    curve->setStarId("S1");
    for (int k = 0; k < 6; ++k) {   // reduced BJDs, as points often carry them
        auto p = std::make_shared<RadialVelocityPoint>(10.0 + k, 0.5, 60000.0 + 30 * k, 60000.0 + 30 * k);
        curve->addRVPoint(p);
    }
    star->setRVCurve(curve);

    AstrometryFitRecord rec = makeFit("J1", "S1", 1);
    rec.method = "rv_joint";
    rec.q["period"] = Estimate{100.0, 99.0, 101.0, 100.0};
    rec.q["ecc"] = Estimate{0.3, 0.28, 0.32, 0.3};
    rec.q["t_peri"] = Estimate{2460025.0, 2460024.0, 2460026.0, 2460025.0};   // 25 d after the first point
    auto est = [](double m, double lo, double hi) {
        return QJsonObject{{"median", m}, {"lo", lo}, {"hi", hi}, {"best", m}};
    };
    rec.results.insert("rv_joint", QJsonObject{{"quantities", QJsonObject{{"k", est(12.0, 11.0, 13.5)},
                                                                         {"gamma", est(-4.0, -4.5, -3.5)},
                                                                         {"omega_rv", est(400.0, 395.0, 405.0)},
                                                                         {"k2", est(24.0, 23.0, 25.0)}}}});
    REQUIRE(isJointRecord(rec));
    std::vector<AstrometryFitRecord> recs{rec};
    const QStringList ids = addJointRvFits(fx.dbm, "P1", star, recs, true);
    REQUIRE(ids.size() == 1);
    CHECK(recs[0].results.value("rv_joint").toObject().value("created_rv_fit_id").toString() == ids[0]);
    REQUIRE(curve->getBestFit());
    CHECK(curve->getBestFit()->getId() == ids[0]);

    const auto loaded = fx.dbm.loadRVFits("RC1");
    REQUIRE(loaded.size() == 1);
    const auto& f = loaded.front();
    CHECK(f->getFitMethod() == "rv_astrometry#1");
    CHECK(f->isBestFit());
    CHECK(f->isEccentric());
    CHECK(f->getPeriod() == doctest::Approx(100.0));
    CHECK(f->getEccentricity() == doctest::Approx(0.3));
    CHECK(f->getK() == doctest::Approx(12.0));
    CHECK(f->getKErrorUp() == doctest::Approx(1.5));   // +1.5 / -1.0
    CHECK(f->getKErrorDown() == doctest::Approx(1.0));
    CHECK(f->getK2() == doctest::Approx(24.0));
    CHECK(f->getGamma() == doctest::Approx(-4.0));
    CHECK(f->getOmega() == doctest::Approx(40.0));
    f->setReferenceTime(60000.0, 0.0);
    CHECK(f->getT0BJD() == doctest::Approx(60025.0));   // periastron where the astrometry put it

    // A second fit of a later run does not take over the best fit.
    std::vector<AstrometryFitRecord> again{rec};
    REQUIRE(addJointRvFits(fx.dbm, "P1", star, again, true).size() == 1);
    CHECK(curve->getBestFit()->getId() == ids[0]);
    CHECK(fx.dbm.loadRVFits("RC1").size() == 2);

    CHECK(deleteJointRvFits(fx.dbm, "P1", star, recs) == 1);
    CHECK(fx.dbm.loadRVFits("RC1").size() == 1);
    CHECK(curve->getRVFits().size() == 1);
    CHECK(deleteJointRvFits(fx.dbm, "P1", star, recs) == 0);   // already gone
}

}  // TEST_SUITE
