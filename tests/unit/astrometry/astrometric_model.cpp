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
#include "astrometry/JointRvFit.h"
#include "core/Star.h"
#include "rv/RadialVelocity.h"

#include <QByteArray>
#include <QJsonArray>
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

/// Radial velocities of the star whose photocentre follows `t` (a dark
/// companion): K from a0/ϖ, RV ω = `rvOmega` (deg).
RvData syntheticRv(const Truth& t, double rvOmega, double noise, int n, quint64 seed, double* kOut = nullptr,
                   double kOverride = 0.0, double k2 = 0.0, double tStart = -1500.0, double tLen = 3000.0)
{
    // Default K: the RV star's orbit is the photocentre's (a dark companion).
    std::mt19937_64 rng(seed);
    std::normal_distribution<double> N(0.0, 1.0);
    std::uniform_real_distribution<double> U(0.0, 1.0);
    const double e = t.shape.ecc, P = t.shape.period;
    const double a1sini = t.orbit.a0 / t.plx * std::sin(t.orbit.inc * M_PI / 180);   // AU
    const double K = kOverride > 0 ? kOverride
                                   : 2 * M_PI * a1sini / (P * std::sqrt(1 - e * e) * (86400.0 / 1.495978707e8));
    if (kOut) *kOut = K;
    const double w = rvOmega * M_PI / 180;
    RvData rv;
    for (int i = 0; i < n; ++i) {
        const double tDay = tStart + tLen * U(rng);
        const double M = 2 * M_PI * (tDay - t.shape.tPeri) / P;
        const double E = eccentricAnomaly(M, e);
        const double nu = 2 * std::atan2(std::sqrt(1 + e) * std::sin(E / 2), std::sqrt(1 - e) * std::cos(E / 2));
        const double unit = std::cos(nu + w) + e * std::cos(w);
        rv.add(tDay, 12.0 + K * unit + noise * N(rng), noise, 1);
        if (k2 > 0) rv.add(tDay, 12.0 - k2 * unit + noise * N(rng), noise, 2);
    }
    return rv;
}


/// rms of (RV fit − measured) over the RVs, with the fit's phase counted from
/// the first RV epoch given as a reduced BJD (BJD − 2400000), as stored points
/// often are.
double firstReducedBjd(const RvData& rv)
{
    double ref = 1e300;
    for (double t : rv.tDay) ref = std::min(ref, t + kJdJ2017_5 - 2400000.0);
    return ref;
}

double rvFitRms(const RVFit& f, const RvData& rv)
{
    RVFit g = f;
    g.setReferenceTime(firstReducedBjd(rv), 0.0);
    double ss = 0;
    for (int k = 0; k < rv.size(); ++k) {
        const double r = g.calculateRV(rv.tDay[k] + kJdJ2017_5 - 2400000.0, rv.comp[k]) - rv.v[k];
        ss += r * r;
    }
    return std::sqrt(ss / rv.size());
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

TEST_CASE("joint RV + astrometry: inclination, node, dilution and M2 of a dark companion")
{
    const Truth truth;   // P 320 d, e 0.35, a0 2.5 mas, i 55°, ω 40°, Ω 120°, ϖ 8 mas
    const ModelData d = ModelData::from(synthetic(truth, 0.1, 45, 21));
    double K = 0;
    const RvData rv = syntheticRv(truth, truth.orbit.omega, 0.5, 30, 22, &K);
    RvStart start{truth.shape.period * 1.002, 0.5, 0.3, truth.shape.tPeri + 3.0};
    JointConfig cfg;
    cfg.search = false;
    cfg.nWalkers = 24;
    cfg.nBurn = 600;
    cfg.nSteps = 600;
    cfg.m1 = 1.0;
    cfg.seed = 3;
    const JointResult r = runJointRvAstrometry(d, rv, start, cfg);
    REQUIRE_MESSAGE(r.ok, r.error.toStdString());
    REQUIRE(r.modes.size() == 1);
    const JointMode& m = r.modes.front();
    const auto& q = m.solution.q;
    CHECK(q.at("period").median == doctest::Approx(truth.shape.period).epsilon(0.01));
    CHECK(q.at("ecc").median == doctest::Approx(truth.shape.ecc).epsilon(0.05));
    CHECK(q.at("inc").median == doctest::Approx(truth.orbit.inc).epsilon(0.05));
    CHECK(q.at("a0").median == doctest::Approx(truth.orbit.a0).epsilon(0.08));
    CHECK(m.joint.at("k").median == doctest::Approx(K).epsilon(0.05));
    CHECK(m.joint.at("gamma").median == doctest::Approx(12.0).epsilon(0.02));
    CHECK(m.joint.at("gamma").best == doctest::Approx(12.0).epsilon(0.02));
    CHECK(std::abs(m.joint.at("delta_omega").median) < 10.0);
    CHECK(m.joint.at("big_omega_full").median == doctest::Approx(120.0).epsilon(0.05));
    CHECK(m.joint.at("dilution").median == doctest::Approx(1.0).epsilon(0.12));
    const double m2Truth = darkCompanionMass(massFunction(truth.orbit.a0, truth.plx, truth.shape.period), 1.0);
    CHECK(m.joint.at("m2").median == doctest::Approx(m2Truth).epsilon(0.12));
    CHECK(std::isnan(m.joint.at("k2").median));
    CHECK(m.astroPValue < 1e-10);
    CHECK(m.solution.deltaBic > 50);

    const auto recs = recordsFromJointResult(r, "S1", "RVFIT");
    REQUIRE(recs.size() == 1);
    const AstrometryFitRecord& f = recs.front();
    CHECK(isJointRecord(f));
    CHECK(f.bestShape().period == doctest::Approx(m.solution.bestShape.period));
    CHECK(jointQuantitiesOf(f).at("m2").median == doctest::Approx(m.joint.at("m2").median));
    CHECK(jointRvBest(f)[rvK] == doctest::Approx(m.rvBest[rvK]));
    // As an RV fit it reproduces the velocities (noise 0.5 km/s).
    const auto rvFit = rvFitFromJointRecord(f, firstReducedBjd(rv));
    REQUIRE(rvFit);
    CHECK(rvFit->isEccentric());
    CHECK(rvFit->getFitMethod() == QStringLiteral("rv_astrometry#1"));
    CHECK(rvFit->getK() == doctest::Approx(m.rvBest[rvK]));
    CHECK(rvFit->getGamma() == doctest::Approx(m.rvBest[rvGamma]));
    CHECK(rvFit->getOmega() == doctest::Approx(m.rvBest[rvOmega]));
    CHECK(rvFit->getPeriod() == doctest::Approx(m.solution.bestShape.period));
    CHECK(rvFit->getEccentricity() == doctest::Approx(m.solution.bestShape.ecc));
    CHECK_FALSE(rvFit->hasK2());
    CHECK(rvFitRms(*rvFit, rv) < 0.8);
    const auto back = AstrometryFitRecord::fromJson(f.toJson());
    CHECK(isJointRecord(back));
    CHECK(jointQuantitiesOf(back).at("k").median == doctest::Approx(m.joint.at("k").median));
}

TEST_CASE("joint RV + astrometry: the RV omega resolves the node over 360 degrees")
{
    // The same projected photocentre orbit with (ω+180°, Ω+180°): astrometry
    // cannot tell the two apart, the RV curve can.
    const Truth truth;
    const ModelData d = ModelData::from(synthetic(truth, 0.1, 45, 31));
    const RvData rv = syntheticRv(truth, truth.orbit.omega + 180.0, 0.5, 30, 32);
    RvStart start{truth.shape.period, 0.5, truth.shape.ecc, truth.shape.tPeri};
    JointConfig cfg;
    cfg.search = false;
    cfg.nWalkers = 24;
    cfg.nBurn = 400;
    cfg.nSteps = 400;
    const JointResult r = runJointRvAstrometry(d, rv, start, cfg);
    REQUIRE(r.ok);
    CHECK(std::abs(r.modes.front().joint.at("delta_omega").median) < 10.0);
    CHECK(r.modes.front().joint.at("big_omega_full").median == doctest::Approx(300.0).epsilon(0.03));
}

TEST_CASE("joint RV + astrometry: a start with the wrong phase still converges")
{
    // A circular RV fit's epoch, or one in another convention, is not periastron.
    const Truth truth;
    const ModelData d = ModelData::from(synthetic(truth, 0.1, 45, 51));
    const RvData rv = syntheticRv(truth, truth.orbit.omega, 0.5, 30, 52);
    RvStart start{truth.shape.period, 0.3, 0.0, truth.shape.tPeri + 0.37 * truth.shape.period};
    JointConfig cfg;
    cfg.search = false;
    cfg.nWalkers = 24;
    cfg.nBurn = 500;
    cfg.nSteps = 400;
    const JointResult r = runJointRvAstrometry(d, rv, start, cfg);
    REQUIRE(r.ok);
    CHECK(r.modes.front().solution.q.at("ecc").median == doctest::Approx(truth.shape.ecc).epsilon(0.05));
    CHECK(r.modes.front().solution.q.at("inc").median == doctest::Approx(truth.orbit.inc).epsilon(0.05));
}

TEST_CASE("joint RV + astrometry: the period is found without an RV orbit")
{
    const Truth truth;
    const ModelData d = ModelData::from(synthetic(truth, 0.1, 45, 61));
    double K = 0;
    const RvData rv = syntheticRv(truth, truth.orbit.omega, 0.5, 25, 62, &K);
    JointConfig cfg;   // search over the default range
    cfg.nWalkers = 24;
    cfg.nBurn = 500;
    cfg.nSteps = 400;
    cfg.maxSolutions = 3;
    cfg.seed = 9;
    const JointResult r = runJointRvAstrometry(d, rv, RvStart{}, cfg);
    REQUIRE_MESSAGE(r.ok, r.error.toStdString());
    CHECK_FALSE(r.periodogramPeriod.empty());
    const JointMode& m = r.modes.front();
    CHECK(m.solution.probability > 0.9);
    CHECK(m.solution.q.at("period").median == doctest::Approx(truth.shape.period).epsilon(0.005));
    CHECK(m.solution.q.at("inc").median == doctest::Approx(truth.orbit.inc).epsilon(0.05));
    CHECK(m.joint.at("k").median == doctest::Approx(K).epsilon(0.05));
    const auto recs = recordsFromJointResult(r, "S1", QString());
    REQUIRE(recs.size() == r.modes.size());
    CHECK(recs.front().rank == 1);
    CHECK(recs.front().runId == recs.back().runId);
    CHECK_FALSE(recs.front().results.value("periodogram").toObject().value("period").toArray().isEmpty());
}

TEST_CASE("joint RV + astrometry: an SB2 gives both dynamical masses and the companion's light")
{
    // M1 = 1.0, M2 = 0.5 M☉, P = 320 d, i = 55°: a_rel = (1.5 (P/yr)²)^(1/3) AU.
    // The companion supplies β = 0.1 of the G-band light, so the photocentre
    // orbit is a_rel (f − β) with f = M2 / (M1 + M2) = 1/3.
    Truth truth;
    const double P = truth.shape.period, e = truth.shape.ecc, inc = truth.orbit.inc * M_PI / 180;
    const double aRel = std::cbrt(1.5 * std::pow(P / 365.25, 2));   // AU
    const double f = 1.0 / 3.0, beta = 0.1;
    truth.orbit.a0 = aRel * (f - beta) * truth.plx;
    const double k1 = 2 * M_PI * aRel * f * std::sin(inc) / (P * std::sqrt(1 - e * e) * (86400.0 / 1.495978707e8));
    const double k2 = 2.0 * k1;   // K1/K2 = M2/M1
    const ModelData d = ModelData::from(synthetic(truth, 0.1, 45, 71));
    const RvData rv = syntheticRv(truth, truth.orbit.omega, 0.5, 25, 72, nullptr, k1, k2);
    REQUIRE(rv.nSecondary() == 25);
    JointConfig cfg;
    cfg.nWalkers = 24;
    cfg.nBurn = 600;
    cfg.nSteps = 500;
    cfg.maxSolutions = 2;
    cfg.seed = 13;
    const JointResult r = runJointRvAstrometry(d, rv, RvStart{}, cfg);
    REQUIRE_MESSAGE(r.ok, r.error.toStdString());
    const JointMode& m = r.modes.front();
    CHECK(m.solution.q.at("period").median == doctest::Approx(P).epsilon(0.005));
    CHECK(m.joint.at("k").median == doctest::Approx(k1).epsilon(0.05));
    CHECK(m.joint.at("k2").median == doctest::Approx(k2).epsilon(0.05));
    CHECK(m.joint.at("mass_ratio").median == doctest::Approx(0.5).epsilon(0.05));
    CHECK(m.joint.at("m1_dyn").median == doctest::Approx(1.0).epsilon(0.15));
    CHECK(m.joint.at("m2_dyn").median == doctest::Approx(0.5).epsilon(0.15));
    CHECK(m.joint.at("light_fraction").median == doctest::Approx(beta).epsilon(0.5));
    CHECK(m.joint.at("dilution").median < 0.85);
    CHECK(std::isnan(m.joint.at("m2").median));   // an SB2 needs no M1
    const auto recs = recordsFromJointResult(r, "S1", QString());
    const auto rvFit = rvFitFromJointRecord(recs.front(), firstReducedBjd(rv));
    REQUIRE(rvFit);
    CHECK(rvFit->getK2() == doctest::Approx(m.rvBest[rvK2]));
    CHECK(rvFitRms(*rvFit, rv) < 0.8);   // both components
}

TEST_CASE("joint RV + astrometry: no astrometric orbit at the RV period")
{
    Truth flat;
    flat.orbit.a0 = 0.0;
    Truth rvTruth;   // RV of a real orbit, astrometry of a single star
    const ModelData d = ModelData::from(synthetic(flat, 0.1, 45, 41));
    const RvData rv = syntheticRv(rvTruth, 40.0, 0.5, 30, 42);
    RvStart start{rvTruth.shape.period, 0.5, rvTruth.shape.ecc, rvTruth.shape.tPeri};
    JointConfig cfg;
    cfg.search = false;
    cfg.nWalkers = 24;
    cfg.nBurn = 300;
    cfg.nSteps = 300;
    const JointResult r = runJointRvAstrometry(d, rv, start, cfg);
    REQUIRE(r.ok);
    CHECK(r.modes.front().astroPValue > 1e-3);
    CHECK(r.modes.front().solution.deltaBic < 0);
    CHECK(r.modes.front().solution.q.at("period").median == doctest::Approx(rvTruth.shape.period).epsilon(0.01));
}


TEST_CASE("joint RV + astrometry: a few clustered RVs cannot buy a spike of huge amplitude")
{
    // Five velocities within 40 days constrain neither K nor γ. Marginalised
    // over a flat prior they used to pull the fit to e → e_max with a
    // periastron spike of thousands of km/s between the points; with the RV
    // landscape's bound K stays below 1.5 × the velocity span, or twice
    // the amplitude the astrometric orbit implies for a dark companion.
    const Truth truth;   // P 320 d, e 0.35
    const ModelData d = ModelData::from(synthetic(truth, 0.1, 45, 81));
    double K = 0;
    const RvData rv = syntheticRv(truth, truth.orbit.omega, 0.3, 5, 82, &K, 0.0, 0.0, 100.0, 40.0);
    JointConfig cfg;
    cfg.nWalkers = 24;
    cfg.nBurn = 500;
    cfg.nSteps = 400;
    cfg.maxSolutions = 3;
    cfg.seed = 21;
    const JointResult r = runJointRvAstrometry(d, rv, RvStart{}, cfg);
    REQUIRE_MESSAGE(r.ok, r.error.toStdString());
    const double vLo = *std::min_element(rv.v.begin(), rv.v.end());
    const double vHi = *std::max_element(rv.v.begin(), rv.v.end());
    CHECK(r.kMax == doctest::Approx(std::max(1.5 * (vHi - vLo), 0.9)));
    for (const JointMode& m : r.modes) {
        // Never below the landscape bound nor below twice K of a dark companion.
        CHECK(m.kMax >= r.kMax);
        CHECK(m.kMax < 3.0 * K);
        CHECK(m.gammaMin == doctest::Approx(vLo - m.kMax));
        CHECK(m.gammaMax == doctest::Approx(vHi + m.kMax));
        CHECK(m.rvBest[rvK] <= m.kMax * (1 + 1e-9));
        CHECK(m.rvBest[rvGamma] >= m.gammaMin);
        CHECK(m.rvBest[rvGamma] <= m.gammaMax);
        for (const auto& rd : m.rvDraws) {
            CHECK(rd[rvK] <= m.kMax * (1 + 1e-9));
            CHECK(rd[rvGamma] >= m.gammaMin);
            CHECK(rd[rvGamma] <= m.gammaMax);
        }
    }
    // The astrometry still sets the orbit.
    const JointMode& m = r.modes.front();
    CHECK(m.solution.q.at("period").median == doctest::Approx(truth.shape.period).epsilon(0.01));
    CHECK(m.solution.q.at("ecc").median == doctest::Approx(truth.shape.ecc).epsilon(0.3));
    // and K does not fall below what that orbit needs (D would exceed 1).
    CHECK(m.joint.at("dilution").median < 1.5);
}



TEST_CASE("joint RV + astrometry: a weak orbit with uninformative RVs shows a representative orbit")
{
    // As PG 1359+077: a 0.4 mas photocentre orbit and 12 RVs with 15 km/s
    // errors. The maximum of the posterior density then sits in a thin
    // high-eccentricity corner and jumps between runs; the orbit shown (and
    // turned into an RV fit) is the draw nearest the medians instead.
    Truth weak;
    weak.plx = 0.44;
    weak.shape = KeplerShape{590.0, 0.4, 100.0};
    weak.orbit = Campbell{0.4, 50.0, 210.0, 165.0};
    const ModelData d = ModelData::from(synthetic(weak, 0.1, 18, 91));
    const RvData rv = syntheticRv(weak, 210.0, 15.0, 12, 92);
    JointConfig cfg;
    cfg.nWalkers = 32;
    cfg.nBurn = 800;
    cfg.nSteps = 800;
    cfg.maxSolutions = 3;
    cfg.seed = 91;
    cfg.periodMin = 100;
    cfg.periodMax = 2000;
    const JointResult r = runJointRvAstrometry(d, rv, RvStart{}, cfg);
    REQUIRE_MESSAGE(r.ok, r.error.toStdString());
    const JointMode& m = r.modes.front();
    for (const char* name : {"period", "ecc", "t_peri", "inc", "a0"}) {
        const Estimate& e = m.solution.q.at(name);
        INFO(name << ": shown " << e.best << ", median " << e.median << " [" << e.lo << ", " << e.hi << "]");
        CHECK(e.best >= e.lo);
        CHECK(e.best <= e.hi);
    }
    const Estimate& ecc = m.solution.q.at("ecc");
    CHECK(std::abs(ecc.best - ecc.median) < 0.25 * (ecc.hi - ecc.lo));
    for (const char* name : {"k", "gamma", "omega_rv"}) {
        const Estimate& e = m.joint.at(name);
        INFO(name << ": shown " << e.best << ", median " << e.median << " [" << e.lo << ", " << e.hi << "]");
        CHECK(e.best >= e.lo);
        CHECK(e.best <= e.hi);
    }
    CHECK(m.rvBest[rvK] == doctest::Approx(m.joint.at("k").best));
    CHECK(m.solution.bestShape.ecc == doctest::Approx(ecc.best));

    // The astrometry-only search shows its representative orbit as well.
    McmcConfig ac;
    ac.nPriorSamples = 1 << 15;
    ac.nWalkers = 32;
    ac.nBurn = 600;
    ac.nSteps = 600;
    ac.seed = 91;
    ac.periodMin = 100;
    ac.periodMax = 2000;
    const McmcResult a = runAstrometryMcmc(d, ac);
    REQUIRE(a.ok);
    const Estimate& ea = a.solutions.front().q.at("ecc");
    CHECK(std::abs(ea.best - ea.median) < 0.25 * (ea.hi - ea.lo));
    CHECK(a.solutions.front().bestShape.ecc == doctest::Approx(ea.best));
}

}  // TEST_SUITE
