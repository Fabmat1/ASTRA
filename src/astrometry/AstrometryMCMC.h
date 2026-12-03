#pragma once

// Searching Gaia epoch astrometry for Keplerian photocentre orbits.
//
// The linear parameters (position, parallax, proper motion, pseudo-colour and
// the four Thiele-Innes constants) are marginalised analytically, so the
// sampler only explores P, e, the mean anomaly at J2017.5 and a per-transit
// jitter. The posterior in P is usually multimodal (aliases, harmonics, long
// periods that the 5.5-year baseline does not close), so the run is a search
// first and an MCMC second:
//
//   1. a circular-orbit periodogram (exactly linear, no phase to sample) on a
//      fine frequency grid locates the candidate periods;
//   2. importance sampling from a proposal that mixes the prior with the
//      periodogram peaks maps the whole posterior and gives each period mode
//      its probability (its share of the evidence);
//   3. an affine-invariant ensemble sampler (Goodman & Weare stretch move)
//      runs inside each mode, and every sample draws the linear parameters
//      from their exact conditional Gaussian, giving Campbell elements,
//      parallax and mass function with honest errors.
//
// Each mode becomes one "possible solution".
//
// Priors: log-uniform P in [periodMin, periodMax], uniform e in [0, eccMax),
// uniform mean anomaly, log-uniform jitter, flat in the Thiele-Innes constants
// (as Gaia DR3/DR4 NSS processing), and the AGIS N(0, 0.085 µm⁻¹) prior on the
// pseudo-colour offset.

#include "astrometry/AstrometricModel.h"

#include <QJsonObject>
#include <QString>
#include <QStringList>

#include <atomic>
#include <map>
#include <vector>

namespace astra::astrometry {

struct McmcConfig {
    double periodMin = 2.0;        ///< days
    double periodMax = 0.0;        ///< days; 0 = 4 × baseline (at least 2000 d)
    double eccMax = 0.95;
    bool fitJitter = true;
    double jitterMin = 1e-3;       ///< mas
    double jitterMax = 20.0;       ///< mas
    double oversampling = 10.0;    ///< periodogram frequency step = 1 / (oversampling × baseline)
    int nPriorSamples = 1 << 18;   ///< importance samples of stage 2
    int nWalkers = 48;
    int nBurn = 1500;
    int nSteps = 1500;
    int maxSolutions = 5;
    double minProbability = 1e-3;  ///< drop modes with less posterior probability
    int nStoredDraws = 300;        ///< posterior draws kept per solution (orbit plots)
    quint64 seed = 1;
    int maxThreads = 0;            ///< 0 = hardware concurrency

    QJsonObject toJson() const;
    static McmcConfig fromJson(const QJsonObject& o);
};

struct McmcProgress {
    std::atomic<int> stage{0};            ///< 1 periodogram, 2 search, 3 MCMC, 4 summary
    std::atomic<long long> done{0};
    std::atomic<long long> total{0};
    std::atomic<bool> cancel{false};
};

/// Median and 16th/84th percentiles, plus the value of the representative
/// orbit (see drawNearestMedian; stored as "best").
struct Estimate {
    double median = 0.0, lo = 0.0, hi = 0.0, best = 0.0;
    double errUp() const { return hi - median; }
    double errDown() const { return median - lo; }
};

/// Names of the summarised quantities, in a fixed order (also DB columns).
const QStringList& solutionQuantities();
/// Unit and display label of a quantity.
QString quantityUnit(const QString& q);
QString quantityLabel(const QString& q);

/// The representative draw: the one closest to the posterior medians, each
/// coordinate scaled by its 15.9-84.1 % half range (rows: draws; periodic
/// coordinates unwrapped by the caller). Its orbit is what the plots draw and
/// the "best" values report. The maximum of the posterior density is a poor
/// choice for that: with a weak orbit it sits in a thin corner (often at the
/// largest eccentricity) that holds little of the posterior and moves from run
/// to run, and medians taken one parameter at a time are not one orbit.
size_t drawNearestMedian(const std::vector<std::vector<double>>& coords);

/// Columns of a stored posterior draw.
enum DrawCol : int {
    dP = 0, dE, dTp, dA, dB, dF, dG, dRa, dDec, dPlx, dPmRa, dPmDec, dJit, kNumDrawCols
};

struct Solution {
    double probability = 0.0;             ///< posterior probability of this period mode
    double lnLikeMax = 0.0;
    double chi2 = 0.0;                    ///< of the representative orbit, with the fitted jitter
    double chi2NoJitter = 0.0;            ///< same orbit, jitter = 0
    double rms = 0.0;                     ///< unweighted RMS of the AL residuals [mas]
    int nUsed = 0;
    double acceptance = 0.0;
    /// BIC(single star) − BIC(orbit), both with their best jitter; > 10 is
    /// strong evidence for the orbit.
    double deltaBic = 0.0;
    std::map<QString, Estimate> q;        ///< keyed by solutionQuantities()
    KeplerShape bestShape;
    std::array<double, kNumLin> bestX{};
    double bestJitter = 0.0;
    std::vector<std::array<double, kNumDrawCols>> draws;
    bool periodExceedsBaseline = false;
};

struct McmcResult {
    bool ok = false;
    bool cancelled = false;
    QString error;
    int nUsed = 0;
    double baselineDays = 0.0;
    McmcConfig config;
    LinearSolution single;                ///< single-star fit (jitter 0)
    double singleJitter = 0.0;            ///< maximum-likelihood jitter of the single-star model
    double singleChi2 = 0.0;              ///< χ² of the single-star model, jitter 0
    double singleBic = 0.0;               ///< BIC of the single-star model with its jitter
    std::vector<double> periodogramPeriod;  ///< circular-orbit periodogram (downsampled)
    std::vector<double> periodogramDeltaChi2;
    std::vector<Solution> solutions;      ///< most probable first
    long long nEvaluations = 0;
};

McmcResult runAstrometryMcmc(const ModelData& data, McmcConfig cfg, McmcProgress* progress = nullptr);

/// Evaluate a solution's quantity set from a full parameter draw.
std::map<QString, double> derivedQuantities(const std::array<double, kNumDrawCols>& draw);

/// Maximum-likelihood jitter of the single-star model (golden section in ln σ).
double singleStarJitter(const ModelData& data, double jitterMax = 20.0);

}  // namespace astra::astrometry
