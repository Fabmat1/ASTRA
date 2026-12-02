// Gaia epoch astrometry: VOTable reading, the along-scan model and the orbit search.
//
// What has to hold: the DataLink VOTable (BINARY2, variable-length arrays,
// 64-bit times) is read exactly and the CCDs of a transit are averaged with
// their weights; Thiele-Innes and Campbell elements convert both ways; the
// linear solve recovers an orbit of known shape; visit positions are exact
// when the scan directions differ; and the MCMC finds a synthetic orbit's
// period, size and inclination.
//
// Set ASTRA_GAIA_DR4_SAMPLE to the DR4 pre-release epoch astrometry XML to
// also check Gaia BH3 against its published orbit.

#include <doctest.h>

#include "astrometry/AstrometryFit.h"
#include "astrometry/AstrometryMCMC.h"
#include "astrometry/AstrometryService.h"
#include "astrometry/EpochAstrometry.h"
#include "core/Star.h"

#include <QByteArray>
#include <QFile>
#include <QString>

#include <cmath>
#include <cstring>
#include <random>

using namespace astra::astrometry;

namespace {

// ── A BINARY2 VOTable writer, just enough for epoch_astrometry ──────────────

void be(QByteArray& b, quint64 v, int n)
{
    for (int k = n - 1; k >= 0; --k) b.append(static_cast<char>((v >> (8 * k)) & 0xFF));
}
void putLong(QByteArray& b, qint64 v) { be(b, static_cast<quint64>(v), 8); }
void putDouble(QByteArray& b, double v)
{
    quint64 u;
    std::memcpy(&u, &v, 8);
    be(b, u, 8);
}
void putFloat(QByteArray& b, float v)
{
    quint32 u;
    std::memcpy(&u, &v, 4);
    be(b, u, 4);
}

struct CcdRow {
    qint64 time;
    double w, err, theta;
    bool used;
};

QByteArray binary2VoTable(qint64 sourceId, const std::vector<std::vector<CcdRow>>& transits, double pf,
                          float bary)
{
    const char* fields =
        "<FIELD name=\"source_id\" datatype=\"long\"/>"
        "<FIELD name=\"transit_id\" datatype=\"long\"/>"
        "<FIELD name=\"ra0\" datatype=\"double\"/>"
        "<FIELD name=\"dec0\" datatype=\"double\"/>"
        "<FIELD name=\"obs_time_tcb\" datatype=\"long\" arraysize=\"*\"/>"
        "<FIELD name=\"obs_time_bary_corr\" datatype=\"float\"/>"
        "<FIELD name=\"scan_pos_angle\" datatype=\"double\" arraysize=\"*\"/>"
        "<FIELD name=\"parallax_factor_al\" datatype=\"float\"/>"
        "<FIELD name=\"centroid_pos_al\" datatype=\"double\" arraysize=\"*\"/>"
        "<FIELD name=\"centroid_pos_error_al\" datatype=\"float\" arraysize=\"*\"/>"
        "<FIELD name=\"used_by_agis_al\" datatype=\"boolean\" arraysize=\"*\"/>"
        "<FIELD name=\"comment\" datatype=\"char\" arraysize=\"*\"/>";
    QByteArray rows;
    qint64 tid = 1000;
    for (const auto& ccds : transits) {
        rows.append(static_cast<char>(0));   // 12 fields: two null-mask bytes
        rows.append(static_cast<char>(0));
        putLong(rows, sourceId);
        putLong(rows, tid++);
        putDouble(rows, 10.5);
        putDouble(rows, -20.25);
        be(rows, ccds.size(), 4);
        for (const auto& c : ccds) putLong(rows, c.time);
        putFloat(rows, bary);
        be(rows, ccds.size(), 4);
        for (const auto& c : ccds) putDouble(rows, c.theta);
        putFloat(rows, static_cast<float>(pf));
        be(rows, ccds.size(), 4);
        for (const auto& c : ccds) putDouble(rows, c.w);
        be(rows, ccds.size(), 4);
        for (const auto& c : ccds) putFloat(rows, static_cast<float>(c.err));
        be(rows, ccds.size(), 4);
        for (const auto& c : ccds) rows.append(c.used ? 'T' : 'F');
        be(rows, 2, 4);
        rows.append("ok");
    }
    QByteArray xml = "<?xml version=\"1.0\"?><VOTABLE version=\"1.4\"><RESOURCE type=\"results\"><TABLE>";
    xml += "<PARAM name=\"release\" datatype=\"char\" arraysize=\"*\" value=\"Gaia DR4\"/>";
    xml += fields;
    xml += "<DATA><BINARY2><STREAM encoding=\"base64\">";
    xml += rows.toBase64();
    xml += "</STREAM></BINARY2></DATA></TABLE></RESOURCE></VOTABLE>";
    return xml;
}

// ── Synthetic epoch astrometry with a known orbit ───────────────────────────

struct Truth {
    double plx = 8.0, pmra = -12.0, pmdec = 25.0, dra = 0.3, ddec = -0.2;
    KeplerShape shape{320.0, 0.35, 40.0};
    Campbell orbit{2.5, 55.0, 40.0, 120.0};
};

EpochAstrometry synthetic(const Truth& t, double noise, int nVisits, quint64 seed)
{
    std::mt19937_64 rng(seed);
    std::normal_distribution<double> N(0.0, 1.0);
    std::uniform_real_distribution<double> U(0.0, 1.0);
    const auto ti = thieleInnesFromCampbell(t.orbit);
    EpochAstrometry ea;
    ea.sourceId = "42";
    ea.release = "Gaia DR4";
    const double T = 1800.0;
    for (int v = 0; v < nVisits; ++v) {
        // A visit: a few transits within ~2 days, nearly the same scan angle.
        const double t0 = -900.0 + T * (v + 0.3 * U(rng)) / nVisits;
        const double theta0 = 360.0 * U(rng);
        const int n = 2 + static_cast<int>(3 * U(rng));
        for (int k = 0; k < n; ++k) {
            Transit tr;
            tr.transitId = v * 10 + k;
            const double tDay = t0 + 0.25 * k;
            tr.jdTcb = kJdJ2017_5 + tDay;
            tr.scanAngleDeg = theta0 + 2.0 * k;
            const double s = std::sin(tr.scanAngleDeg * M_PI / 180), c = std::cos(tr.scanAngleDeg * M_PI / 180);
            tr.parallaxFactor = std::sin(2 * M_PI * tDay / 365.25 + theta0);
            tr.colourFactor = 0.0;
            const double ty = tDay / 365.25;
            double X, Y;
            keplerXY(t.shape, tDay, X, Y);
            const double orbitW = (ti[1] * X + ti[3] * Y) * s + (ti[0] * X + ti[2] * Y) * c;
            tr.w = (t.dra + t.pmra * ty) * s + (t.ddec + t.pmdec * ty) * c + t.plx * tr.parallaxFactor + orbitW
                   + noise * N(rng);
            tr.wErr = noise;
            tr.nCcd = 9;
            ea.transits.push_back(tr);
        }
    }
    return ea;
}

}  // namespace

TEST_SUITE("astrometry")
{

TEST_CASE("epoch astrometry: BINARY2 VOTable is read and CCDs are averaged by weight")
{
    const qint64 t0 = 237'600'000'000'000'000LL;   // ~7.5 yr after J2010 in ns: beyond 2^53
    std::vector<std::vector<CcdRow>> transits = {
        {{t0, 10.0, 0.1, 30.0, false},          // sky mapper: not used by AGIS
         {t0 + 4'400'000'000LL, 1.0, 0.1, 30.0, true},
         {t0 + 8'800'000'000LL, 2.0, 0.2, 30.0, true},
         {t0 + 13'200'000'000LL, std::nan(""), 0.1, 30.0, true}},
        {{t0 + 86'400'000'000'000LL, 5.0, 0.1, 100.0, false}},   // nothing usable: dropped
    };
    const float bary = 2.5e11f;
    const QByteArray xml = binary2VoTable(123456789012345678LL, transits, 0.4, bary);
    QString err;
    const auto all = parseEpochAstrometryVoTable(xml, &err);
    REQUIRE_MESSAGE(all.size() == 1, err.toStdString());
    const EpochAstrometry& ea = all.at("123456789012345678");
    CHECK(ea.release == "Gaia DR4");
    CHECK(ea.ra0 == doctest::Approx(10.5));
    CHECK(ea.dec0 == doctest::Approx(-20.25));
    CHECK(ea.nTransitsRaw == 2);
    REQUIRE(ea.transits.size() == 1);
    const Transit& t = ea.transits.front();
    CHECK(t.nCcd == 2);
    CHECK(ea.nCcdUsed == 2);
    // Weights 100 and 25: mean (100*1 + 25*2)/125 = 1.2, error 1/sqrt(125).
    CHECK(t.w == doctest::Approx(1.2));
    CHECK(t.wErr == doctest::Approx(1.0 / std::sqrt(125.0)));
    CHECK(t.scanAngleDeg == doctest::Approx(30.0));
    CHECK(t.parallaxFactor == doctest::Approx(0.4));
    // Time: weighted CCD time plus the barycentric correction.
    const double tNs = static_cast<double>(t0) + (100 * 4.4e9 + 25 * 8.8e9) / 125.0 + static_cast<double>(bary);
    CHECK(t.jdTcb == doctest::Approx(kJdJ2010 + tNs / 86400e9).epsilon(1e-12));
    CHECK(t.ccdScatter == doctest::Approx(std::sqrt(0.68)));   // about the weighted mean 1.2
}

TEST_CASE("epoch astrometry: which stored ids the archive can be asked for")
{
    Star s;
    QString warn;
    CHECK(dr4SourceIdFor(s, &warn).isEmpty());
    s.setSourceId("Gaia DR4 4318465066420528000");
    s.setGaiaRelease("DR4");
    CHECK(dr4SourceIdFor(s, &warn) == "4318465066420528000");
    CHECK(warn.isEmpty());
    s.setGaiaRelease("DR3");   // no DR4 counterpart
    CHECK(dr4SourceIdFor(s, &warn) == "4318465066420528000");
    CHECK_FALSE(warn.isEmpty());
    s.setGaiaRelease("");      // not checked against DR4 yet
    CHECK_FALSE(dr4SourceIdFor(s, &warn).isEmpty());
    CHECK_FALSE(warn.isEmpty());
    s.setSourceIdDr3("4318465066420528000");   // an import that kept its own DR4 values
    dr4SourceIdFor(s, &warn);
    CHECK(warn.isEmpty());
}

TEST_CASE("epoch astrometry: TABLEDATA VOTable is read too")
{
    const QByteArray xml =
        "<VOTABLE><RESOURCE><TABLE>"
        "<FIELD name=\"source_id\" datatype=\"long\"/>"
        "<FIELD name=\"transit_id\" datatype=\"long\"/>"
        "<FIELD name=\"obs_time_tcb\" datatype=\"long\" arraysize=\"*\"/>"
        "<FIELD name=\"obs_time_bary_corr\" datatype=\"float\"/>"
        "<FIELD name=\"scan_pos_angle\" datatype=\"double\" arraysize=\"*\"/>"
        "<FIELD name=\"parallax_factor_al\" datatype=\"float\"/>"
        "<FIELD name=\"centroid_pos_al\" datatype=\"double\" arraysize=\"*\"/>"
        "<FIELD name=\"centroid_pos_error_al\" datatype=\"float\" arraysize=\"*\"/>"
        "<FIELD name=\"used_by_agis_al\" datatype=\"boolean\" arraysize=\"*\"/>"
        "<DATA><TABLEDATA>"
        "<TR><TD>7</TD><TD>1</TD><TD>100000000000 200000000000</TD><TD>0</TD><TD>10 10</TD><TD>0.5</TD>"
        "<TD>1.0 3.0</TD><TD>0.1 0.1</TD><TD>T T</TD></TR>"
        "</TABLEDATA></DATA></TABLE></RESOURCE></VOTABLE>";
    QString err;
    const auto all = parseEpochAstrometryVoTable(xml, &err);
    REQUIRE_MESSAGE(all.count("7") == 1, err.toStdString());
    REQUIRE(all.at("7").transits.size() == 1);
    CHECK(all.at("7").transits[0].w == doctest::Approx(2.0));
}

TEST_CASE("epoch astrometry: not an epoch_astrometry table is an error")
{
    QString err;
    const auto all = parseEpochAstrometryVoTable(
        "<VOTABLE><RESOURCE><TABLE><FIELD name=\"ra\" datatype=\"double\"/></TABLE></RESOURCE></VOTABLE>", &err);
    CHECK(all.empty());
    CHECK(err.contains("missing"));
}

TEST_CASE("epoch astrometry: JSON round trip keeps exclusions and flags")
{
    EpochAstrometry ea = synthetic(Truth{}, 0.05, 5, 3);
    ea.transits[2].active = false;
    ea.transits[3].multipeak = true;
    ea.solutionId = 1234567890123456789LL;
    const EpochAstrometry back = EpochAstrometry::fromJson(ea.toJson());
    REQUIRE(back.transits.size() == ea.transits.size());
    CHECK(back.solutionId == ea.solutionId);
    CHECK_FALSE(back.transits[2].active);
    CHECK(back.transits[3].multipeak);
    CHECK(back.transits[4].w == doctest::Approx(ea.transits[4].w));
    CHECK(back.transits[4].jdTcb == doctest::Approx(ea.transits[4].jdTcb).epsilon(1e-14));
    EpochAstrometry fresh = ea;
    for (auto& t : fresh.transits) t.active = true;
    keepExclusions(ea, fresh);
    CHECK_FALSE(fresh.transits[2].active);
    CHECK(fresh.activeCount() == ea.activeCount());
}

TEST_CASE("astrometry: Thiele-Innes and Campbell elements convert both ways")
{
    for (const Campbell c : {Campbell{2.0, 30.0, 70.0, 20.0}, Campbell{5.5, 120.0, 300.0, 170.0},
                             Campbell{0.8, 89.0, 10.0, 95.0}}) {
        const auto ti = thieleInnesFromCampbell(c);
        const Campbell back = campbellFromThieleInnes(ti[0], ti[1], ti[2], ti[3]);
        CHECK(back.a0 == doctest::Approx(c.a0));
        CHECK(back.inc == doctest::Approx(c.inc));
        CHECK(back.omega == doctest::Approx(c.omega));
        CHECK(back.bigOmega == doctest::Approx(c.bigOmega));
    }
    // (ω+180°, Ω+180°) gives the same sky orbit: Ω comes back in [0, 180).
    const auto ti = thieleInnesFromCampbell(Campbell{1.0, 40.0, 10.0, 250.0});
    const Campbell back = campbellFromThieleInnes(ti[0], ti[1], ti[2], ti[3]);
    CHECK(back.bigOmega == doctest::Approx(70.0));
    CHECK(back.omega == doctest::Approx(190.0));
}

TEST_CASE("astrometry: the linear solve recovers an orbit of known shape")
{
    const Truth truth;
    const EpochAstrometry ea = synthetic(truth, 0.02, 40, 7);
    const ModelData d = ModelData::from(ea);
    const LinearSolution s = solveLinear(d, &truth.shape, 0.0);
    REQUIRE(s.ok);
    const auto ti = thieleInnesFromCampbell(truth.orbit);
    CHECK(s.x[kPlx] == doctest::Approx(truth.plx).epsilon(0.01));
    CHECK(s.x[kPmRa] == doctest::Approx(truth.pmra).epsilon(0.01));
    CHECK(s.x[kPmDec] == doctest::Approx(truth.pmdec).epsilon(0.01));
    for (int i = 0; i < 4; ++i) CHECK(s.x[kA + i] == doctest::Approx(ti[i]).epsilon(0.02));
    CHECK(s.chi2 / d.size() == doctest::Approx(1.0).epsilon(0.35));
    // The single-star model cannot absorb the orbit.
    CHECK(solveLinear(d, nullptr, 0.0).chi2 > 100 * s.chi2);
}

TEST_CASE("astrometry: a visit scanned from two directions gives the exact 2-D position")
{
    ModelData d;
    for (int k = 0; k < 2; ++k) {
        d.tDay.push_back(100.0 + 0.1 * k);
        d.tYr.push_back(d.tDay.back() / 365.25);
        d.sinT.push_back(k == 0 ? 0.0 : 1.0);   // θ = 0° then 90°
        d.cosT.push_back(k == 0 ? 1.0 : 0.0);
        d.pf.push_back(0.0);
        d.cf.push_back(0.0);
        d.err.push_back(0.1);
        d.index.push_back(k);
    }
    d.w = {-0.7, 1.3};   // Δδ = −0.7 seen along θ = 0°, Δα* = 1.3 along θ = 90°
    std::array<double, kNumLin> x{};
    const auto np = normalPoints(d, x, nullptr, 0.0);
    REQUIRE(np.size() == 1);
    CHECK(np[0].twoDimensional);
    CHECK(np[0].ra == doctest::Approx(1.3));
    CHECK(np[0].dec == doctest::Approx(-0.7));
    CHECK(np[0].varRa == doctest::Approx(0.01));
    CHECK(np[0].varDec == doctest::Approx(0.01));
    CHECK(np[0].corr() == doctest::Approx(0.0));
    // One direction only: 1-D.
    d.sinT[1] = 0.0;
    d.cosT[1] = 1.0;
    const auto one = normalPoints(d, x, nullptr, 0.0);
    REQUIRE(one.size() == 1);
    CHECK_FALSE(one[0].twoDimensional);
}

TEST_CASE("astrometry: mass function and dark companion mass")
{
    // a0 = 1 AU at 1 pc (ϖ = 1000 mas), P = 1 yr: f = 1 M☉.
    CHECK(massFunction(1000.0, 1000.0, 365.25) == doctest::Approx(1.0));
    const double m2 = darkCompanionMass(0.5, 1.0);
    CHECK(m2 * m2 * m2 / ((1.0 + m2) * (1.0 + m2)) == doctest::Approx(0.5));
}

TEST_CASE("astrometry MCMC: finds a synthetic orbit")
{
    const Truth truth;
    const EpochAstrometry ea = synthetic(truth, 0.05, 45, 11);
    const ModelData d = ModelData::from(ea);
    McmcConfig cfg;
    cfg.nPriorSamples = 1 << 15;
    cfg.nWalkers = 24;
    cfg.nBurn = 400;
    cfg.nSteps = 400;
    cfg.seed = 5;
    const McmcResult r = runAstrometryMcmc(d, cfg);
    REQUIRE_MESSAGE(r.ok, r.error.toStdString());
    REQUIRE_FALSE(r.solutions.empty());
    const Solution& s = r.solutions.front();
    CHECK(s.probability > 0.5);
    CHECK(s.deltaBic > 100);
    CHECK(s.q.at("period").median == doctest::Approx(truth.shape.period).epsilon(0.03));
    CHECK(s.q.at("ecc").median == doctest::Approx(truth.shape.ecc).epsilon(0.25));
    CHECK(s.q.at("a0").median == doctest::Approx(truth.orbit.a0).epsilon(0.1));
    CHECK(s.q.at("inc").median == doctest::Approx(truth.orbit.inc).epsilon(0.1));
    CHECK(s.q.at("parallax").median == doctest::Approx(truth.plx).epsilon(0.02));
    CHECK(s.q.at("period").lo < s.q.at("period").median);
    CHECK(s.q.at("period").hi > s.q.at("period").median);

    // Stored form keeps what the plots need.
    const auto recs = recordsFromResult(r, "S1");
    REQUIRE(recs.size() == r.solutions.size());
    CHECK(recs[0].rank == 1);
    CHECK(recs[0].bestShape().period == doctest::Approx(s.bestShape.period));
    CHECK_FALSE(recs[0].draws().empty());
    const auto back = AstrometryFitRecord::fromJson(recs[0].toJson());
    CHECK(back.value("a0") == doctest::Approx(recs[0].value("a0")));
}

TEST_CASE("astrometry MCMC: a single star gets no significant orbit")
{
    Truth flat;
    flat.orbit.a0 = 0.0;
    const EpochAstrometry ea = synthetic(flat, 0.05, 45, 13);
    McmcConfig cfg;
    cfg.nPriorSamples = 1 << 14;
    cfg.nWalkers = 16;
    cfg.nBurn = 200;
    cfg.nSteps = 200;
    const McmcResult r = runAstrometryMcmc(ModelData::from(ea), cfg);
    REQUIRE(r.ok);
    for (const Solution& s : r.solutions) CHECK(s.deltaBic < 10);
}

TEST_CASE("astrometry MCMC: Gaia BH3 from the DR4 pre-release" * doctest::skip(!qEnvironmentVariableIsSet("ASTRA_GAIA_DR4_SAMPLE")))
{
    QString err;
    const auto all = importEpochAstrometryFile(qEnvironmentVariable("ASTRA_GAIA_DR4_SAMPLE"), &err);
    REQUIRE_MESSAGE(all.count("4318465066420528000"), err.toStdString());
    McmcConfig cfg;
    cfg.nPriorSamples = 1 << 16;
    const McmcResult r = runAstrometryMcmc(ModelData::from(all.at("4318465066420528000")), cfg);
    REQUIRE(r.ok);
    const Solution& s = r.solutions.front();
    // Gaia Collaboration (Panuzzo et al. 2024): e = 0.7291, i = 110.58°, Ω = 136.36°, ϖ = 1.6773 mas.
    CHECK(s.q.at("ecc").median == doctest::Approx(0.729).epsilon(0.02));
    CHECK(s.q.at("inc").median == doctest::Approx(110.6).epsilon(0.01));
    CHECK(s.q.at("big_omega").median == doctest::Approx(136.4).epsilon(0.01));
    CHECK(s.q.at("parallax").median == doctest::Approx(1.68).epsilon(0.03));
}

}  // TEST_SUITE
