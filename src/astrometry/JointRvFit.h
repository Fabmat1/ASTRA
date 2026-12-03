#pragma once

// Joint orbit fit of Gaia epoch astrometry and the star's radial velocities
// (SB1 or SB2), with or without a known RV orbit.
//
// Both data sets see the same Keplerian orbit, so they share P, e and T_p. For
// fixed (P, e, T_p) and, for an SB2, the amplitude ratio r = K₂/K₁, each model
// is linear in its own parameters:
//
//   astrometry  w = (single-star terms) + (B X + G Y) sinθ + (A X + F Y) cosθ
//   RV star     v₁ = γ + C (cos ν + e) + S sin ν,       C = K₁ cos ω,  S = −K₁ sin ω
//   companion   v₂ = γ − r [C (cos ν + e) + S sin ν]
//
// The astrometric linear parameters are marginalised exactly, as in
// AstrometryMCMC. The RV ones are sampled with hard bounds, as the RV χ²
// landscape fits them: K₁ (and K₂ = r K₁) at most a multiple of the velocity
// span, γ near the measured velocities. Marginalising them over a flat prior
// instead rewards orbits whose RV basis turns degenerate (a narrow periastron
// spike between sparse points, with huge K and γ), so they are sampled as γ,
// √K₁ cos ω, √K₁ sin ω (uniform in K₁ and ω), next to ln P, √e cos M0,
// √e sin M0, the two jitters and ln r. The log posterior is
// ln L_ast + w ln L_RV, with w the RV weight (1: the plain joint likelihood;
// each data set's own jitter already balances the two).
//
// Without a known RV orbit the period is searched with a χ² landscape: every
// period cell adds the astrometric circular-orbit χ² to the RV landscape's
// bounded cell fit (rv/RVCellFit, eccentric when there are enough velocities).
// The deepest minima are polished (phase and eccentricity scan, then a simplex,
// with the RV parameters at their bounded optimum), the best few become modes
// that the ensemble sampler explores, and each mode's probability follows from
// a Laplace estimate of its evidence. A known RV orbit is just one more
// candidate; with search off it is the only one.
//
// What the combination gives:
//  - ω twice, from the Thiele-Innes constants and from the RV coefficients.
//    Astrometry alone cannot tell (ω, Ω) from (ω+180°, Ω+180°), so they must
//    agree modulo 180° (delta_omega ≈ 0); the RV ω then fixes Ω over 360°.
//  - the true companion mass from the RV mass function and the astrometric
//    inclination (SB1, with M₁), or both dynamical masses (SB2):
//      M₁,₂ sin³i = 1.0361e-7 (1−e²)^1.5 (K₁+K₂)² K₂,₁ P.
//  - D = a0 / (ϖ a₁), the photocentre's size against the RV star's orbit:
//    1 for a dark companion, smaller when the companion shines. For an SB2 the
//    companion's share of the G-band light follows: β = f (1 − D), f = K₁/(K₁+K₂).

#include "astrometry/AstrometryFit.h"
#include "astrometry/AstrometryMCMC.h"

#include <QJsonObject>
#include <QString>
#include <QStringList>

#include <array>
#include <limits>
#include <map>
#include <vector>

namespace astra::astrometry {

/// Radial velocities. Times in days since J2017.5 (BJD; the seconds between
/// TDB and TCB do not matter here). comp: 1 the RV star, 2 its companion (SB2).
struct RvData {
    std::vector<double> tDay, v, err;   ///< km/s
    std::vector<int> comp;
    int size() const { return static_cast<int>(v.size()); }
    int nSecondary() const;
    double baselineDays() const;
    void add(double t, double rv, double e, int component = 1);
};

/// A known RV orbit to start from (period 0: none).
struct RvStart {
    double period = 0.0;      ///< days
    double ePeriod = 0.0;     ///< days (0: unknown)
    double ecc = 0.0;
    double tPeri = 0.0;       ///< days since J2017.5
};

struct JointConfig {
    /// Search the period. Off: start from the RV orbit only (needs RvStart).
    bool search = true;
    double periodMin = 0.0;   ///< days; 0 = 1 d (search) or start period / 2
    double periodMax = 0.0;   ///< days; 0 = max(2000, 4 × Gaia baseline, 2 × RV baseline) or start × 2
    double eccMax = 0.95;
    bool fitJitter = true;    ///< astrometric jitter
    bool fitRvJitter = true;
    double jitterMin = 1e-3, jitterMax = 20.0;       ///< mas
    double rvJitterMin = 1e-3, rvJitterMax = 100.0;  ///< km/s
    double ratioMin = 0.05, ratioMax = 20.0;         ///< K₂/K₁ prior range (SB2)
    double rvWeight = 1.0;    ///< w in ln L_ast + w ln L_RV
    /// K₁ and K₂ at most kMaxFactor × the velocity span (per component; never
    /// below three typical RV errors), as in the RV χ² landscape, and in each
    /// mode never below twice the amplitude its astrometric orbit implies for a
    /// dark companion. γ stays within K_max of the measured velocities.
    /// kMax > 0 sets the bound in km/s for every mode.
    double kMaxFactor = 1.5;
    double kMax = 0.0;
    /// Eccentric RV cell fits in the period scan (as the RV χ² landscape's
    /// eccentric mode) when there are enough velocities; circular otherwise.
    bool eccentricScan = true;
    double oversampling = 10.0;
    int nCandidates = 12;     ///< periodogram peaks polished
    int maxSolutions = 5;
    double minProbability = 1e-3;
    int nWalkers = 48;
    int nBurn = 2000;
    int nSteps = 2000;
    int nStoredDraws = 300;
    double m1 = std::numeric_limits<double>::quiet_NaN();   ///< primary mass [M☉] for M₂ of an SB1; NaN: none
    double m1Err = 0.0;
    quint64 seed = 1;
    int maxThreads = 0;

    QJsonObject toJson() const;
    static JointConfig fromJson(const QJsonObject& o);
};

/// Quantities a joint solution adds to the astrometric ones.
const QStringList& jointQuantities();
QString jointQuantityUnit(const QString& q);
QString jointQuantityLabel(const QString& q);

/// RV part of a posterior draw, parallel to Solution::draws.
enum RvDrawCol : int { rvGamma = 0, rvK, rvOmega, rvJit, rvK2, kNumRvDrawCols };

/// One period mode.
struct JointMode {
    /// Astrometric quantities as runAstrometryMcmc reports them; deltaBic is
    /// single star vs orbit at this orbit (4 extra parameters: A, B, F, G).
    Solution solution;
    std::map<QString, Estimate> joint;                          ///< keyed by jointQuantities()
    std::vector<std::array<double, kNumRvDrawCols>> rvDraws;   ///< parallel to solution.draws
    std::array<double, kNumRvDrawCols> rvBest{};
    double rvChi2 = 0.0, rvRms = 0.0;
    double astroDeltaChi2 = 0.0;   ///< at the single-star jitter
    double astroPValue = 1.0;      ///< χ²(4) survival of astroDeltaChi2
    double lnZ = 0.0;              ///< Laplace estimate of the mode's evidence
    /// RV bounds of this mode [km/s]: JointResult::kMax, raised to twice the
    /// dark-companion amplitude of the mode's astrometric orbit if that is larger.
    double kMax = 0.0, gammaMin = 0.0, gammaMax = 0.0;
    bool kAtBound = false;         ///< the K₁ or K₂ posterior (84 %) reaches 0.9 K_max
};

struct JointResult {
    bool ok = false;
    bool cancelled = false;
    QString error;
    int nAstro = 0, nRv = 0, nRvSecondary = 0;
    double baselineDays = 0.0;     ///< Gaia
    double rvBaselineDays = 0.0;
    JointConfig config;
    RvStart start;
    double kMax = 0.0, gammaMin = 0.0, gammaMax = 0.0;   ///< RV bounds from the velocities [km/s]
    bool scanEccentric = false;
    std::vector<JointMode> modes;  ///< most probable first
    std::vector<double> periodogramPeriod;     ///< combined, downsampled (search only)
    std::vector<double> periodogramDeltaChi2;
    LinearSolution single;
    double singleJitter = 0.0;
    double singleBic = 0.0;
    long long nEvaluations = 0;
};

JointResult runJointRvAstrometry(const ModelData& astro, const RvData& rv, const RvStart& start,
                                 JointConfig cfg, McmcProgress* progress = nullptr);

/// Survival function of χ² with 4 degrees of freedom.
double chi2Survival4(double x);

/// Companion mass from the RV mass function and the inclination (deg).
double companionMassFromRv(double kKms, double periodDays, double ecc, double incDeg, double m1);
/// Dynamical masses of an SB2 with known inclination: {M₁, M₂} [M☉].
std::array<double, 2> dynamicalMasses(double k1, double k2, double periodDays, double ecc, double incDeg);

/// The stored form: one record per mode (method "rv_joint"), sharing a run id.
std::vector<AstrometryFitRecord> recordsFromJointResult(const JointResult& r, const QString& starId,
                                                        const QString& rvFitId);

/// Joint fit records: their RV quantities and best RV parameters.
bool isJointRecord(const AstrometryFitRecord& f);
std::map<QString, Estimate> jointQuantitiesOf(const AstrometryFitRecord& f);
/// γ, K₁, ω (deg), RV jitter, K₂ of the representative draw; NaNs if not joint.
std::array<double, kNumRvDrawCols> jointRvBest(const AstrometryFitRecord& f);

}  // namespace astra::astrometry
