// Unit tests for catalog/GaiaRelease: the DR3 -> DR4 id bridge and the
// gaia_source record handling, offline. The neighbourhood rows are the ESA
// archive's replies for real DR3 ids on 2026-12-02 (DR4 release day).

#include <doctest.h>

#include "catalog/GaiaRelease.h"
#include "core/Star.h"

#include <cmath>

TEST_SUITE("catalog") {

TEST_CASE("dr3_neighbourhood: probable matches only, nearest wins") {
    const QByteArray csv =
        "dr3_source_id,source_id,angular_distance,probable_match\n"
        // Unchanged id.
        "785814333240812544,785814333240812544,0.015401922,true\n"
        // DR3 id that changed: two neighbours, one probable.
        "4451857537880419328,4451857542180374528,199.80261,false\n"
        "4451857537880419328,4451857542180374656,4.687232,true\n"
        // Three neighbours, the nearest is the probable one.
        "4042348525299026944,4042348525424762496,423.59473,false\n"
        "4042348525299026944,4042348525247757184,1610.3973,false\n"
        "4042348525299026944,4042348525424762624,0.24411573,true\n"
        // Two probable matches: the nearer one is taken.
        "111,222,5.0,true\n"
        "111,333,1.0,true\n"
        // No probable match at all.
        "999,888,300.0,false\n";
    const Gaia::IdLinks l = Gaia::parseNeighbourhood(csv);

    CHECK(l.dr4ForDr3.value("785814333240812544") == "785814333240812544");
    CHECK(l.dr4ForDr3.value("4451857537880419328") == "4451857542180374656");
    CHECK(l.dr3ForDr4.value("4451857542180374656") == "4451857537880419328");
    CHECK(l.dr4ForDr3.value("4042348525299026944") == "4042348525424762624");
    CHECK(l.dr4ForDr3.value("111") == "333");
    CHECK_FALSE(l.dr4ForDr3.contains("999"));
    CHECK_FALSE(l.dr3ForDr4.contains("888"));
}

TEST_CASE("dr3_neighbourhood: header order and boolean spellings") {
    const QByteArray csv =
        "probable_match,source_id,dr3_source_id,angular_distance\n"
        "1,20,10,0.1\n"
        "\"t\",21,11,0.1\n"
        "False,22,12,0.1\n";
    const Gaia::IdLinks l = Gaia::parseNeighbourhood(csv);
    CHECK(l.dr4ForDr3.value("10") == "20");
    CHECK(l.dr4ForDr3.value("11") == "21");
    CHECK_FALSE(l.dr4ForDr3.contains("12"));
}

TEST_CASE("gaia_source records parse by header name") {
    const QByteArray csv =
        "Source,RA_ICRS,DE_ICRS,Plx,e_Plx,PlxBias,Gmag,BPmag,RPmag,pmRA\n"
        "3600841623951744640,180.44,-3.76,1.679007,0.05,-0.0506,14.716,14.2,15.1,\n";
    const auto recs = Gaia::parseRecords(csv);
    REQUIRE(recs.contains("3600841623951744640"));
    const Gaia::Record& r = recs.value("3600841623951744640");
    CHECK(r.plx == doctest::Approx(1.679007));
    CHECK(r.plxBias == doctest::Approx(-0.0506));
    CHECK(r.gmag == doctest::Approx(14.716));
    CHECK(std::isnan(r.pmra));    // empty cell
    CHECK(std::isnan(r.pmdec));   // column absent
}

TEST_CASE("bareId strips any release prefix") {
    CHECK(Gaia::bareId("Gaia DR3 385485619900166400") == "385485619900166400");
    CHECK(Gaia::bareId("Gaia DR4 385485619900166400") == "385485619900166400");
    CHECK(Gaia::bareId(" 385485619900166400 ") == "385485619900166400");
}

TEST_CASE("SIMBAD ident and designation follow the stored release") {
    Star pre;   // a row written before DR4
    pre.setSourceId("1234567890123");
    CHECK(Gaia::dr3IdOf(pre) == "1234567890123");
    CHECK(Gaia::simbadIdent(pre) == "Gaia DR3 1234567890123");
    CHECK(Gaia::designation(pre) == "Gaia DR3 1234567890123");

    Star moved;
    moved.setSourceId("2222222222222");
    moved.setSourceIdDr3("1111111111111");
    moved.setGaiaRelease(Gaia::release());
    CHECK(Gaia::simbadIdent(moved) == "Gaia DR3 1111111111111");
    CHECK(Gaia::designation(moved) == "Gaia DR4 2222222222222");

    Star dr4Only;   // a DR4 source with no DR3 counterpart
    dr4Only.setSourceId("3333333333333");
    dr4Only.setGaiaRelease(Gaia::release());
    CHECK(Gaia::simbadIdent(dr4Only).isEmpty());
    CHECK(Gaia::designation(dr4Only) == "Gaia DR4 3333333333333");
}

TEST_CASE("applyRecord: overwrite replaces, fill keeps, positions only filled") {
    Gaia::Record rec;
    rec.sourceId    = "2222222222222";
    rec.dr3SourceId = "1111111111111";
    rec.ra          = 10.0;
    rec.dec         = 20.0;
    rec.plx         = 2.0;
    rec.ePlx        = 0.1;
    rec.gmag        = 15.0;
    rec.bp          = 15.3;
    rec.rp          = 14.6;
    // pmra deliberately missing in "DR4"

    Star s;
    s.setSourceId("Gaia DR3 1111111111111");
    s.setRa(10.0001);
    s.setDec(20.0001);
    s.setPlx(1.5);
    s.setPmra(3.0);

    SUBCASE("overwrite") {
        CHECK(Gaia::applyRecord(s, rec, true));
        CHECK(s.getSourceId() == "2222222222222");
        CHECK(s.getSourceIdDr3() == "1111111111111");
        CHECK(s.getGaiaRelease() == Gaia::release());
        CHECK(s.getPlx() == doctest::Approx(2.0));
        CHECK(std::isnan(s.getPmra()));           // no DR3 value left behind
        CHECK(s.getRa() == doctest::Approx(10.0001));   // user position kept
        CHECK(s.getBpRp() == doctest::Approx(0.7));
        CHECK_FALSE(Gaia::applyRecord(s, rec, true));   // idempotent
    }
    SUBCASE("fill") {
        CHECK(Gaia::applyRecord(s, rec, false));
        CHECK(s.getPlx() == doctest::Approx(1.5));
        CHECK(s.getPmra() == doctest::Approx(3.0));
        CHECK(s.getEPlx() == doctest::Approx(0.1));
        CHECK(s.getSourceId() == "2222222222222");
        CHECK(s.getSourceIdDr3() == "1111111111111");
        // Own values kept: not wholly DR4, so still pending for the refresh.
        CHECK(s.getGaiaRelease().isEmpty());
    }
    SUBCASE("position filled when missing") {
        Star bare;
        bare.setSourceId("2222222222222");
        Gaia::applyRecord(bare, rec, false);
        CHECK(bare.getRa() == doctest::Approx(10.0));
        CHECK(bare.getDec() == doctest::Approx(20.0));
        CHECK(bare.getGaiaRelease() == Gaia::release());
    }
}

}   // TEST_SUITE
