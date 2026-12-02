// The Gaia DR4 columns (source_id_dr3, gaia_release) round-trip, and the
// narrow read/write the DR4 refresh uses touches only the Gaia columns.

#include <doctest.h>

#include "core/Project.h"
#include "core/Star.h"
#include "db/DatabaseManager.h"

#include <QTemporaryDir>

#include <cmath>

TEST_SUITE("db")
{

TEST_CASE("Gaia DR4 columns: round trip, pending rows, narrow update")
{
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    DatabaseManager dbm;
    REQUIRE(dbm.openDatabase(tmp.filePath("astra_test.db")));

    auto project = std::make_shared<Project>("test");
    project->setId("P1");
    REQUIRE(dbm.saveProject(project));

    auto pre = std::make_shared<Star>();   // written before DR4
    pre->setId("S1");
    pre->setSourceId("1111111111111");
    pre->setPlx(1.5);
    pre->setPmra(3.0);
    pre->setTeff(30000.0);
    REQUIRE(dbm.saveStar("P1", pre));

    auto done = std::make_shared<Star>();
    done->setId("S2");
    done->setSourceId("2222222222222");
    done->setSourceIdDr3("2222222222221");
    done->setGaiaRelease("DR4");
    REQUIRE(dbm.saveStar("P1", done));

    auto noId = std::make_shared<Star>();
    noId->setId("S3");
    REQUIRE(dbm.saveStar("P1", noId));

    // Full round trip of the new columns.
    QString pid;
    auto back = dbm.loadStar("S2", &pid);
    REQUIRE(back);
    CHECK(back->getSourceIdDr3() == "2222222222221");
    CHECK(back->getGaiaRelease() == "DR4");

    // Pending = has a source_id, no release yet.
    auto pending = dbm.loadGaiaRows(QString(), /*pendingOnly=*/true);
    REQUIRE(pending.size() == 1);
    CHECK(pending[0].projectId == "P1");
    CHECK(pending[0].star->getId() == "S1");
    CHECK(pending[0].star->getPlx() == doctest::Approx(1.5));
    CHECK(dbm.loadGaiaRows("P1", false).size() == 2);

    // Narrow update: Gaia columns change, everything else stays.
    auto s = pending[0].star;
    s->setSourceId("1111111111119");
    s->setSourceIdDr3("1111111111111");
    s->setGaiaRelease("DR4");
    s->setPlx(1.6);
    s->setPmra(std::nan(""));
    REQUIRE(dbm.updateGaiaColumns({s}));

    auto after = dbm.loadStar("S1", &pid);
    REQUIRE(after);
    CHECK(after->getSourceId() == "1111111111119");
    CHECK(after->getSourceIdDr3() == "1111111111111");
    CHECK(after->getGaiaRelease() == "DR4");
    CHECK(after->getPlx() == doctest::Approx(1.6));
    // Stored as NULL. (The full loader reads NULL astrometry as 0.0, an
    // older convention; the narrow reader keeps it NaN.)
    {
        const auto rows = dbm.loadGaiaRows("P1", false);
        bool seen = false;
        for (const auto& r : rows)
            if (r.star->getId() == "S1") {
                seen = true;
                CHECK(std::isnan(r.star->getPmra()));
            }
        CHECK(seen);
    }
    CHECK(after->getTeff() == doctest::Approx(30000.0));
    CHECK(dbm.loadGaiaRows(QString(), true).empty());

    // An import keyed by the DR3 id still finds the star.
    CHECK(dbm.findMatchingStarId("P1", "Gaia DR3 1111111111111", "", "", "",
                                 std::nan(""), std::nan("")) == "S1");

    dbm.closeDatabase();
}

}   // TEST_SUITE
