#include "rv/RVCellFit.h"

#include "core/PhaseUtils.h"
#include "rv/RadialVelocity.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace RVCellFit {

Bounds defaultBounds(const std::vector<double>& rv, const std::vector<int>* comp)
{
    Bounds b;
    if (rv.size() < 2) return b;
    double minRV = rv.front(), maxRV = rv.front();
    for (double v : rv) { minRV = std::min(minRV, v); maxRV = std::max(maxRV, v); }
    const double dRV = maxRV - minRV;
    if (!(dRV > 0.0)) return b;

    // K bounds bracket the per-component estimate K ≈ ΔRV/2. In a joint SB2
    // fit the SAME bracket clamps both K and K₂, so it has to span the two
    // components' spans: taking ΔRV over the merged series would put the
    // weaker component's amplitude below the lower bound and bias its cells.
    double kLo = dRV * 0.5, kHi = dRV * 1.5;
    if (comp && comp->size() == rv.size()) {
        double lo1 = 0, hi1 = 0, lo2 = 0, hi2 = 0;
        bool have1 = false, have2 = false;
        for (size_t i = 0; i < rv.size(); ++i) {
            const double v = rv[i];
            if ((*comp)[i] >= 2) {
                if (!have2) { lo2 = hi2 = v; have2 = true; }
                else { lo2 = std::min(lo2, v); hi2 = std::max(hi2, v); }
            } else {
                if (!have1) { lo1 = hi1 = v; have1 = true; }
                else { lo1 = std::min(lo1, v); hi1 = std::max(hi1, v); }
            }
        }
        if (have1 && have2) {
            const double d1 = hi1 - lo1, d2 = hi2 - lo2;
            if (d1 > 0.0 && d2 > 0.0) {
                kLo = std::min(d1, d2) * 0.5;
                kHi = std::max(d1, d2) * 1.5;
            }
        }
    }
    b.kMin = kLo;
    b.kMax = kHi;
    b.gammaMin = minRV - dRV * 0.25;
    b.gammaMax = maxRV + dRV * 0.25;
    b.ok = true;
    return b;
}

// Solve the n×n linear system A·x = b in place (partial pivoting). false if
// singular. A and b are modified; the solution is written to x.
bool solveLinearN(int n, std::vector<double>& A, std::vector<double>& b,
                  std::vector<double>& x)
{
    auto at = [&](int r, int c) -> double& { return A[r * n + c]; };
    for (int i = 0; i < n; ++i) {
        int piv = i;
        for (int k = i + 1; k < n; ++k)
            if (std::abs(at(k, i)) > std::abs(at(piv, i))) piv = k;
        if (std::abs(at(piv, i)) < 1e-30) return false;
        if (piv != i) {
            for (int j = 0; j < n; ++j) std::swap(at(piv, j), at(i, j));
            std::swap(b[piv], b[i]);
        }
        for (int k = i + 1; k < n; ++k) {
            double f = at(k, i) / at(i, i);
            for (int j = i; j < n; ++j) at(k, j) -= f * at(i, j);
            b[k] -= f * b[i];
        }
    }
    x.assign(n, 0.0);
    for (int i = n - 1; i >= 0; --i) {
        double s = b[i];
        for (int j = i + 1; j < n; ++j) s -= at(i, j) * x[j];
        x[i] = s / at(i, i);
    }
    return true;
}

// ── Bounded per-cell fit for the χ² landscape ──────────────────────────
// Solution of one grid cell's circular fit. Kept so the eccentric cell fit can
// be seeded from it instead of repeating the circular solve.


// Fits Kc, Ks, γ and P with P projected onto [Pmin, Pmax] (no period prior),
// seeded at P0. Returns the pure data χ² = Σ ((y-model)/σ)² at the solution.
// Kept lightweight (capped iterations) since it runs once per grid cell.
// SB2 (fitK2 + per-point components) adds alpha = K2/K exactly as
// fitCircularLM does; without it the system is the previous 4×4 one.
double fitCellChi2(const std::vector<double>& t,
                   const std::vector<double>& y,
                   const std::vector<double>& sigma,
                   double P0, double Pmin, double Pmax,
                   double Kmin, double Kmax, double gMin, double gMax,
                   CellFit* out,
                   const std::vector<int>* comp,
                   bool fitK2)
{
    const int N = int(t.size());
    if (N < 4 || !(P0 > 0)) return std::numeric_limits<double>::infinity();

    const bool sb2 = fitK2 && comp && int(comp->size()) == N;
    const int  np  = sb2 ? 5 : 4;
    auto isSec = [&](int i) { return sb2 && (*comp)[i] >= 2; };

    // Clamp γ and the semi-amplitude K=√(Kc²+Ks²) into their bounds while
    // preserving the phase (scale Kc,Ks together). Two compares + a hypot per
    // call - negligible against the LM step it guards.
    auto clampParams = [&](double& Kc, double& Ks, double& g){
        g = std::clamp(g, gMin, gMax);
        const double K = std::hypot(Kc, Ks);
        if (Kmax > 0.0 && K > Kmax) { const double f = Kmax / K; Kc *= f; Ks *= f; }
        else if (Kmin > 0.0 && K < Kmin) {
            if (K > 1e-12) { const double f = Kmin / K; Kc *= f; Ks *= f; }
            else           { Ks = Kmin; }   // degenerate zero amplitude
        }
    };

    double Kc=0.0, Ks=0.0, gamma=0.0, P=std::clamp(P0, Pmin, Pmax), alpha=1.0;
    {
        double sumW=0, sumY=0;
        for (int i=0;i<N;++i){ double w=1.0/(sigma[i]*sigma[i]); sumW+=w; sumY+=w*y[i]; }
        if (sumW>0) gamma = sumY/sumW;
        double m=0; for (int i=0;i<N;++i) m=std::max(m, std::abs(y[i]-gamma));
        Ks = m;
        clampParams(Kc, Ks, gamma);
    }

    auto residuals = [&](double Kc, double Ks, double gamma, double P,
                         double alpha, std::vector<double>& r){
        r.resize(N);
        for (int i=0;i<N;++i){
            const double w = 2.0*M_PI*t[i]/P;
            const double A = Kc*std::cos(w) + Ks*std::sin(w);
            const double m = isSec(i) ? (gamma - alpha*A) : (gamma + A);
            r[i] = (y[i] - m) / sigma[i];
        }
    };

    std::vector<double> r; residuals(Kc,Ks,gamma,P,alpha,r);
    double chi2=0; for (double v:r) chi2+=v*v;
    double lambda = 1e-3;

    std::vector<double> JTJ, JTr, A, bvec, delta;
    for (int iter=0; iter<60; ++iter){
        JTJ.assign(size_t(np)*np, 0.0);
        JTr.assign(np, 0.0);
        for (int i=0;i<N;++i){
            const double w  = 2.0*M_PI*t[i]/P;
            const double cw = std::cos(w), sw = std::sin(w);
            const double s  = sigma[i];
            const double dP = (2.0*M_PI*t[i]/(P*P)) * (Ks*cw - Kc*sw) / s;
            double Ji[5] = { -cw/s, -sw/s, -1.0/s, dP, 0.0 };
            if (isSec(i)) {
                Ji[0] = alpha*cw/s;
                Ji[1] = alpha*sw/s;
                Ji[3] = -alpha*dP;
                Ji[4] = (Kc*cw + Ks*sw)/s;
            }
            for (int a=0;a<np;++a){
                JTr[a] += Ji[a]*r[i];
                for (int b=0;b<np;++b) JTJ[size_t(a)*np+b] += Ji[a]*Ji[b];
            }
        }
        A = JTJ; bvec.assign(np, 0.0);
        for (int a=0;a<np;++a){
            A[size_t(a)*np+a] *= (1.0+lambda);
            bvec[a] = -JTr[a];
        }
        if (!solveLinearN(np, A, bvec, delta)){
            lambda*=10; if (lambda>1e12) break; continue;
        }
        double Kc2=Kc+delta[0], Ks2=Ks+delta[1], g2=gamma+delta[2];
        double P2=std::clamp(P+delta[3], Pmin, Pmax);
        double a2 = sb2 ? std::max(0.0, alpha+delta[4]) : alpha;
        clampParams(Kc2, Ks2, g2);

        std::vector<double> r2; residuals(Kc2,Ks2,g2,P2,a2,r2);
        double chi2New=0; for (double v:r2) chi2New+=v*v;

        if (chi2New<chi2){
            const double rel=(chi2-chi2New)/std::max(chi2,1e-30);
            Kc=Kc2; Ks=Ks2; gamma=g2; P=P2; alpha=a2; chi2=chi2New; r.swap(r2);
            lambda=std::max(lambda*0.5,1e-10);
            if (rel<1e-9) break;
        } else {
            lambda*=4.0; if (lambda>1e12) break;
        }
    }
    if (out) *out = CellFit{Kc, Ks, gamma, P, sb2 ? alpha : 0.0, chi2};
    return chi2;
}


// Phase seed for an eccentric fit started from a circular solution.
//
// The circular model is K·sin(2πθ + 2πφ_c) with φ_c = atan2(Kc,Ks)/2π; the
// Keplerian model at e = 0 is K·cos(2π(θ − φ) + ω). Equating the two,
//     −2πφ + ω = 2πφ_c − π/2   ⇒   φ = ω/360° + 1/4 − φ_c,
// so the seed depends on the ω the fit starts at. Getting this wrong by the
// half cycle a bare −φ_c gives puts the seed in antiphase with the data, and
// LM answers that by collapsing K to zero instead of finding the orbit.
double eccPhaseSeed(double phiCirc, double omegaDegSeed)
{
    double phi = omegaDegSeed / 360.0 + 0.25 - phiCirc;
    return phi - std::floor(phi);     // φ ∈ [0,1)
}

// ── Bounded per-cell Keplerian fit for the χ² landscape ────────────────
// Eccentric counterpart of fitCellChi2. The cell's circular solution is solved
// first and used as the seed, then the full model [P, K, γ, φ, e, ω] is refined
// with P projected onto [Pmin, Pmax] and e onto [eMin, eMax] (no period prior).
// φ follows the RVFit eccentric convention, M = 2π(t/P − φ), matching keplerLM.
//
// The circular model is the e = 0 special case of this one, so its χ² is an
// upper bound: the smaller of the two is returned, which keeps a stalled or
// diverged cell from punching a spurious bump into the landscape.
double fitCellChi2Kepler(const std::vector<double>& t,
                         const std::vector<double>& y,
                         const std::vector<double>& sigma,
                         double P0, double Pmin, double Pmax,
                         double Kmin, double Kmax, double gMin, double gMax,
                         double eMin, double eMax,
                         const std::vector<int>* comp,
                         bool fitK2,
                         double* Pout)
{
    const int N = int(t.size());
    const bool sb2 = fitK2 && comp && int(comp->size()) == N;
    const int  np  = sb2 ? 7 : 6;     // [P, K, γ, φ, e, ω(, K2)]
    if (Pout) *Pout = 0.0;
    if (N < np || !(P0 > 0)) return std::numeric_limits<double>::infinity();

    auto isSec = [&](int i) { return sb2 && (*comp)[i] >= 2; };

    CellFit c;
    const double chi2Circ = fitCellChi2(t, y, sigma, P0, Pmin, Pmax,
                                        Kmin, Kmax, gMin, gMax, &c,
                                        comp, fitK2);
    if (Pout) *Pout = c.P;
    if (!std::isfinite(chi2Circ) || !(c.P > 0.0)) return chi2Circ;

    eMax = std::min(eMax, 0.95);
    if (eMin < 0.0) eMin = 0.0;
    if (eMin > eMax) std::swap(eMin, eMax);

    constexpr int NPMAX = 7;
    constexpr double omegaSeed = 90.0;
    const double phiCirc = std::atan2(c.Kc, c.Ks) / (2.0 * M_PI);
    double phiEcc = eccPhaseSeed(phiCirc, omegaSeed);
    const double Kcirc = std::hypot(c.Kc, c.Ks);

    double p[NPMAX] = {
        c.P, Kcirc, c.gamma, phiEcc,
        std::clamp(0.1, eMin, eMax), omegaSeed,
        sb2 ? std::max(0.0, c.alpha) * Kcirc : 0.0
    };

    auto project = [&](double* q) {
        q[0] = std::clamp(q[0], Pmin, Pmax);
        if (Kmax > 0.0) q[1] = std::min(q[1], Kmax);
        q[1] = std::max(q[1], Kmin);
        q[2] = std::clamp(q[2], gMin, gMax);
        q[3] -= std::floor(q[3]);                                   // φ ∈ [0,1)
        q[4] = std::clamp(q[4], eMin, eMax);
        q[5] = PhaseUtils::wrap360(q[5]);   // omega in [0, 360)
        if (sb2) {
            if (Kmax > 0.0) q[6] = std::min(q[6], Kmax);
            q[6] = std::max(q[6], std::max(0.0, Kmin));
        }
    };

    auto model = [&](const double* q, double ti, bool secondary) -> double {
        const double M = 2.0 * M_PI * (ti / q[0] - q[3]);
        const double e = q[4];
        const double E = RVFit::solveKepler(M, e);
        const double nu = 2.0 * std::atan2(std::sqrt(1.0 + e) * std::sin(E * 0.5),
                                           std::sqrt(1.0 - e) * std::cos(E * 0.5));
        const double w = q[5] * M_PI / 180.0;
        const double amp = secondary ? -q[6] : q[1];
        return q[2] + amp * (std::cos(nu + w) + e * std::cos(w));
    };

    auto computeRes = [&](const double* q, std::vector<double>& r) {
        r.resize(N);
        for (int i = 0; i < N; ++i)
            r[i] = (y[i] - model(q, t[i], isSec(i))) / sigma[i];
    };

    project(p);
    std::vector<double> r; computeRes(p, r);
    double chi2 = 0; for (double v : r) chi2 += v * v;
    double lambda = 1e-3;

    std::vector<double> J(size_t(N) * np), rr, rn;
    // Capped harder than keplerLM (which runs once, not once per grid cell):
    // the seed already sits in the right basin, so this only has to settle it.
    for (int iter = 0; iter < 40; ++iter) {
        for (int a = 0; a < np; ++a) {
            double step = std::max(std::abs(p[a]) * 1e-6, 1e-7);
            if (a == 3) step = 1e-6;       // φ
            if (a == 4) step = 1e-5;       // e
            if (a == 5) step = 1e-3;       // ω
            double pp[NPMAX]; for (int k = 0; k < np; ++k) pp[k] = p[k];
            pp[a] += step; project(pp);
            double used = pp[a] - p[a];
            if (used == 0.0) {             // parked on a bound: step inward
                for (int k = 0; k < np; ++k) pp[k] = p[k];
                pp[a] -= step; project(pp);
                used = pp[a] - p[a];
            }
            if (used == 0.0) { for (int i = 0; i < N; ++i) J[size_t(i)*np + a] = 0.0; continue; }
            computeRes(pp, rr);
            for (int i = 0; i < N; ++i) J[size_t(i)*np + a] = (rr[i] - r[i]) / used;
        }

        std::vector<double> JTJ(size_t(np) * np, 0.0), JTr(np, 0.0);
        for (int i = 0; i < N; ++i)
            for (int a = 0; a < np; ++a) {
                JTr[a] += J[size_t(i)*np + a] * r[i];
                for (int b = 0; b < np; ++b)
                    JTJ[size_t(a)*np + b] += J[size_t(i)*np + a] * J[size_t(i)*np + b];
            }

        std::vector<double> A = JTJ, bvec(np), delta;
        for (int a = 0; a < np; ++a) { A[size_t(a)*np + a] *= (1.0 + lambda); bvec[a] = -JTr[a]; }
        if (!solveLinearN(np, A, bvec, delta)) {
            lambda *= 10.0;
            if (lambda > 1e12) break;
            continue;
        }

        double pn[NPMAX]; for (int k = 0; k < np; ++k) pn[k] = p[k] + delta[k];
        project(pn);
        computeRes(pn, rn);
        double chi2New = 0; for (double v : rn) chi2New += v * v;

        if (chi2New < chi2) {
            const double rel = (chi2 - chi2New) / std::max(chi2, 1e-30);
            for (int k = 0; k < np; ++k) p[k] = pn[k];
            chi2 = chi2New; r.swap(rn);
            lambda = std::max(lambda * 0.5, 1e-10);
            if (rel < 1e-9) break;
        } else {
            lambda *= 4.0;
            if (lambda > 1e12) break;
        }
    }

    if (std::isfinite(chi2) && chi2 < chi2Circ) {
        if (Pout) *Pout = p[0];
        return chi2;
    }
    return chi2Circ;
}

} // namespace RVCellFit
