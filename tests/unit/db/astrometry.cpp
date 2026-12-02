// Gaia epoch astrometry and astrometric orbit fits in the database.
//
// What has to hold: a star has one epoch-astrometry row that comes back as
// saved (exclusions included) even after a copy left a second row; a fit comes
// back with its values, asymmetric errors and JSON; at most one fit per star is
// adopted; and deleting a star takes both tables with it.

#include <doctest.h>

#include "astrometry/AstrometryFit.h"
#include "core/StableIds.h"
#include "db/AstrometryRepository.h"
#include "db/DatabaseManager.h"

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

}  // TEST_SUITE
