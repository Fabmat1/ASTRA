#pragma once

// The along-scan model of Gaia epoch astrometry and its linear algebra.
//
//   w = Δα* sinθ + Δδ cosθ + ϖ f_AL + (μα* sinθ + μδ cosθ) t + Δν c_AL
//     + (B X + G Y) sinθ + (A X + F Y) cosθ
//
// The first line is the single-star (5 parameters + pseudo-colour) model of
// Gaia DR4, the second a Keplerian photocentre orbit in Thiele-Innes form with
// X = cos E − e, Y = √(1−e²) sin E. For fixed (P, e, T_p) every coefficient
// enters linearly, so they are solved for (or marginalised over) exactly and
// only P, e, T_p and a jitter remain non-linear.
//
// Sky-plane photocentre offset of the orbit: Δα* = B X + G Y, Δδ = A X + F Y.

#include "astrometry/EpochAstrometry.h"

#include <array>
#include <vector>

namespace astra::astrometry {

/// Indices into the linear parameter vector.
enum LinParam : int {
    kRa = 0,      ///< Δα* [mas] at J2017.5, relative to (ra0, dec0)
    kDec,         ///< Δδ [mas]
    kPlx,         ///< ϖ [mas]
    kPmRa,        ///< μα* [mas/yr]
    kPmDec,       ///< μδ [mas/yr]
    kColour,      ///< Δν [µm⁻¹] pseudo-colour offset, Gaussian prior σ = 0.085 µm⁻¹ (as AGIS)
    kA, kB, kF, kG,   ///< Thiele-Innes constants [mas]
    kNumLin
};
constexpr int kNumSingle = kColour + 1;
constexpr double kColourPriorSigma = 0.085;

/// The non-linear part of a Keplerian orbit.
struct KeplerShape {
    double period = 0.0;    ///< days
    double ecc = 0.0;
    double tPeri = 0.0;     ///< time of periastron, days since J2017.5 (TCB)
};

/// Campbell elements of the photocentre orbit.
struct Campbell {
    double a0 = 0.0;        ///< semi-major axis [mas]
    double inc = 0.0;       ///< inclination [deg], 0..180
    double omega = 0.0;     ///< argument of periastron [deg], 0..360
    double bigOmega = 0.0;  ///< longitude of the ascending node [deg], 0..180
};

Campbell campbellFromThieleInnes(double A, double B, double F, double G);
std::array<double, 4> thieleInnesFromCampbell(const Campbell& c);   ///< A, B, F, G

/// Solve Kepler's equation; returns E.
double eccentricAnomaly(double meanAnomaly, double ecc);
/// X = cos E − e, Y = √(1−e²) sin E at time t [days since J2017.5].
void keplerXY(const KeplerShape& k, double tDay, double& X, double& Y);

/// The active transits as flat arrays.
struct ModelData {
    std::vector<double> tDay, tYr, w, err, sinT, cosT, pf, cf;
    std::vector<int> index;   ///< index into EpochAstrometry::transits
    int size() const { return static_cast<int>(w.size()); }
    double baselineDays() const { return tDay.empty() ? 0.0 : tDay.back() - tDay.front(); }
    static ModelData from(const EpochAstrometry& ea, bool activeOnly = true);
};

struct LinearSolution {
    bool ok = false;
    int nPar = 0;
    std::array<double, kNumLin> x{};                ///< best-fit (= conditional posterior mean)
    std::array<double, kNumLin * kNumLin> cov{};    ///< covariance (row-major, nPar×nPar used)
    std::array<double, kNumLin * kNumLin> chol{};   ///< lower Cholesky factor of the inverse covariance
    double chi2 = 0.0;
    /// log marginal likelihood over the linear parameters (flat priors except
    /// the colour prior), up to a constant shared by models with the same nPar.
    double lnLike = 0.0;
    /// Maximum log likelihood (profile, not marginalised): -χ²/2 - Σ ln(2πσ²)/2.
    double lnLikeProfile = 0.0;
    double covAt(int i, int j) const { return cov[i * kNumLin + j]; }
};

/// Weighted least squares for fixed orbit shape (nullptr: single star) and
/// per-transit jitter [mas] added in quadrature.
LinearSolution solveLinear(const ModelData& d, const KeplerShape* orbit, double jitter);

/// Model abscissa for transit k.
double modelW(const ModelData& d, int k, const std::array<double, kNumLin>& x,
              const KeplerShape* orbit);
/// Orbital part only (Thiele-Innes term) of the abscissa model at transit k.
double orbitW(const ModelData& d, int k, const std::array<double, kNumLin>& x, const KeplerShape& orbit);

/// Sky-plane photocentre offset of the orbit [mas] at time t.
void orbitOffset(const std::array<double, kNumLin>& x, const KeplerShape& orbit, double tDay,
                 double& dRaStar, double& dDec);

/// A 2-D position built from the transits within a time window: the orbital
/// offset (Δα*, Δδ) relative to the barycentre with its full covariance.
/// Gaia scans a source from nearly the same direction within one visit (a few
/// transits over ~1-2 days), so a single visit only constrains the along-scan
/// direction. A wider window combines visits with different scan angles; the
/// model's orbital motion inside the window is taken out, so the point is the
/// position at the window's mean time (model-assisted, as Hipparcos IAD plots).
struct NormalPoint {
    double tDay = 0.0;
    int nTransits = 0;
    double ra = 0.0, dec = 0.0;              ///< [mas]
    double varRa = 0.0, varDec = 0.0, covRaDec = 0.0;
    double scanSpreadDeg = 0.0;              ///< range of scan angles in the group
    bool twoDimensional = false;             ///< ellipse axis ratio below the limit
    double corr() const;
    /// Semi-axes (1σ) and position angle of the major axis (deg, from +Δδ towards +Δα*).
    void ellipse(double& major, double& minor, double& paDeg) const;
};

/// Normal points of the orbital signal. `x` holds the fitted linear parameters,
/// `orbit` the fitted shape (nullptr: single-star residuals). A group spans at
/// most `windowDays` from its first transit. Groups whose error ellipse is
/// thinner than 1 : maxAxisRatio stay 1-D (along the mean scan direction).
std::vector<NormalPoint> normalPoints(const ModelData& d, const std::array<double, kNumLin>& x,
                                      const KeplerShape* orbit, double jitter,
                                      double windowDays = 4.0, double maxAxisRatio = 10.0);

/// A sensible window for normalPoints: one visit without an orbit, else up to
/// a tenth of the period (at most 120 d), so the orbit barely moves within it.
double defaultVisitWindow(const KeplerShape* orbit);

/// Astrometric mass function (a0/ϖ)³/P² [M☉], P in days, a0 and ϖ in mas.
double massFunction(double a0, double parallax, double periodDays);
/// Companion mass for a dark companion given the primary mass [M☉].
double darkCompanionMass(double massFunction, double m1);

}  // namespace astra::astrometry
