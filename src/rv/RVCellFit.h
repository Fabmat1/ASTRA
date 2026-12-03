#pragma once

// Bounded per-cell orbit fits of the RV χ² landscape (the Bootstrap / χ²
// landscape tab of the RV fit dialog), shared with the joint RV + astrometry
// search. Each period cell is fitted with K and γ held inside bounds taken
// from the data, so a cell cannot buy a lower χ² with an orbit whose
// amplitude or systemic velocity has nothing to do with the measured
// velocities.

#include <limits>
#include <vector>

namespace RVCellFit {

/// Solution of one grid cell's circular fit, kept so the eccentric cell fit
/// can start from it.
struct CellFit {
    double Kc = 0, Ks = 0, gamma = 0, P = 0;
    double alpha = 0;     ///< K2/K, only meaningful for an SB2 cell fit
    double chi2 = std::numeric_limits<double>::infinity();
};

/// Default bounds of the landscape fits, from the spread of the velocities:
/// K in [ΔRV/2, 1.5 ΔRV] (per component for an SB2: the bracket spans both
/// components' spans) and γ in [min − ΔRV/4, max + ΔRV/4]. ok is false when
/// the velocities have no spread.
struct Bounds {
    double kMin = 0, kMax = 0, gammaMin = 0, gammaMax = 0;
    bool ok = false;
};
Bounds defaultBounds(const std::vector<double>& rv, const std::vector<int>* comp = nullptr);

/// Solve the n×n linear system A·x = b in place (partial pivoting). false if
/// singular. A and b are modified; the solution is written to x.
bool solveLinearN(int n, std::vector<double>& A, std::vector<double>& b, std::vector<double>& x);

/// Circular fit of Kc, Ks, γ and P with P projected onto [Pmin, Pmax] (no
/// period prior), seeded at P0, K = √(Kc²+Ks²) clamped to [Kmin, Kmax] and γ
/// to [gMin, gMax]. Returns the data χ² = Σ ((y − model)/σ)² at the solution.
/// SB2 (fitK2 + per-point components): alpha = K2/K is fitted too and
/// component-2 points follow γ − alpha·(Kc cos w + Ks sin w).
double fitCellChi2(const std::vector<double>& t, const std::vector<double>& y, const std::vector<double>& sigma,
                   double P0, double Pmin, double Pmax, double Kmin, double Kmax, double gMin, double gMax,
                   CellFit* out = nullptr, const std::vector<int>* comp = nullptr, bool fitK2 = false);

/// Phase seed (RVFit eccentric convention) for an eccentric fit started from
/// a circular solution with phase φ_c = atan2(Kc, Ks)/2π.
double eccPhaseSeed(double phiCirc, double omegaDegSeed);

/// Eccentric counterpart of fitCellChi2: the cell's circular solution seeds a
/// fit of [P, K, γ, φ, e, ω(, K2)] with P in [Pmin, Pmax], e in [eMin, eMax]
/// (at most 0.95) and the same K and γ bounds. Returns the smaller of the
/// eccentric and the circular χ².
double fitCellChi2Kepler(const std::vector<double>& t, const std::vector<double>& y,
                         const std::vector<double>& sigma, double P0, double Pmin, double Pmax, double Kmin,
                         double Kmax, double gMin, double gMax, double eMin, double eMax,
                         const std::vector<int>* comp = nullptr, bool fitK2 = false, double* Pout = nullptr);

}  // namespace RVCellFit
