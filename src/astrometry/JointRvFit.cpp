#include "astrometry/JointRvFit.h"

#include "rv/RVCellFit.h"

#include <QJsonArray>
#include <QUuid>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <numeric>
#include <random>
#include <thread>

namespace astra::astrometry {

namespace {

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
constexpr double kNegInf = -std::numeric_limits<double>::infinity();
constexpr double kInf = std::numeric_limits<double>::infinity();
constexpr double kTwoPi = 2.0 * M_PI;
constexpr double kRad = M_PI / 180.0;
/// km/s × day in AU.
constexpr double kAuPerKmsDay = 86400.0 / 1.495978707e8;
/// RV mass function constant: f = kRvMassFn (1−e²)^1.5 K³ P [M☉; km/s, d].
constexpr double kRvMassFn = 1.0361e-7;

QJsonValue num(double v) { return std::isfinite(v) ? QJsonValue(v) : QJsonValue(); }
double numOf(const QJsonValue& v) { return v.isDouble() ? v.toDouble() : kNaN; }

template <class T>
QJsonArray arr(const T& v, int n)
{
    QJsonArray a;
    for (int i = 0; i < n; ++i) a.append(num(v[i]));
    return a;
}

int threadCount(int requested)
{
    const int hw = static_cast<int>(std::max(1u, std::thread::hardware_concurrency()));
    return requested > 0 ? std::min(requested, hw) : hw;
}

template <class F>
void parallelFor(int n, int threads, F&& body)
{
    threads = std::min(threads, std::max(1, n));
    if (threads <= 1) {
        for (int i = 0; i < n; ++i) body(i);
        return;
    }
    std::atomic<int> next{0};
    std::vector<std::thread> pool;
    for (int t = 0; t < threads; ++t)
        pool.emplace_back([&] {
            for (int i; (i = next.fetch_add(1)) < n;) body(i);
        });
    for (auto& th : pool) th.join();
}

double logSumExp(const std::vector<double>& v)
{
    double m = kNegInf;
    for (double x : v) m = std::max(m, x);
    if (!std::isfinite(m)) return m;
    double s = 0.0;
    for (double x : v) s += std::exp(x - m);
    return m + std::log(s);
}

double percentile(std::vector<double> v, double q)
{
    v.erase(std::remove_if(v.begin(), v.end(), [](double x) { return !std::isfinite(x); }), v.end());
    if (v.empty()) return kNaN;
    std::sort(v.begin(), v.end());
    const double pos = q * (v.size() - 1);
    const size_t i = static_cast<size_t>(pos);
    const double f = pos - i;
    return i + 1 < v.size() ? v[i] * (1 - f) + v[i + 1] * f : v[i];
}

double wrapNear(double v, double ref, double period)
{
    if (!std::isfinite(v) || !std::isfinite(ref)) return v;
    return v - period * std::round((v - ref) / period);
}

/// Golden-section maximum of f over [a, b].
template <class F>
double goldenMax(F&& f, double a, double b, int iterations = 60)
{
    const double g = 0.5 * (std::sqrt(5.0) - 1.0);
    double c = b - g * (b - a), d = a + g * (b - a);
    double fc = f(c), fd = f(d);
    for (int it = 0; it < iterations; ++it) {
        if (fc > fd) {
            b = d;
            d = c;
            fd = fc;
            c = b - g * (b - a);
            fc = f(c);
        } else {
            a = c;
            c = d;
            fc = fd;
            d = a + g * (b - a);
            fd = f(d);
        }
    }
    return 0.5 * (a + b);
}

/// Small weighted least squares: χ² and, optionally, the solution, the lower
/// Cholesky factor of the normal matrix and its log determinant. F holds n
/// basis values per row. false if singular.
template <int n>
bool smallLsq(const std::vector<std::array<double, n>>& F, const std::vector<double>& y,
              const std::vector<double>& w, double* x, double* chol, double& chi2, double& logDet)
{
    double N[n][n] = {}, b[n] = {};
    for (size_t k = 0; k < y.size(); ++k)
        for (int i = 0; i < n; ++i) {
            b[i] += w[k] * F[k][i] * y[k];
            for (int j = 0; j <= i; ++j) N[i][j] += w[k] * F[k][i] * F[k][j];
        }
    double L[n][n] = {};
    logDet = 0.0;
    for (int i = 0; i < n; ++i)
        for (int j = 0; j <= i; ++j) {
            double sum = N[i][j];
            for (int m = 0; m < j; ++m) sum -= L[i][m] * L[j][m];
            if (i == j) {
                if (!(sum > 1e-300)) return false;
                L[i][i] = std::sqrt(sum);
                logDet += 2.0 * std::log(L[i][i]);
            } else {
                L[i][j] = sum / L[j][j];
            }
        }
    double z[n], xs[n];
    for (int i = 0; i < n; ++i) {
        double sum = b[i];
        for (int m = 0; m < i; ++m) sum -= L[i][m] * z[m];
        z[i] = sum / L[i][i];
    }
    for (int i = n - 1; i >= 0; --i) {
        double sum = z[i];
        for (int m = i + 1; m < n; ++m) sum -= L[m][i] * xs[m];
        xs[i] = sum / L[i][i];
    }
    chi2 = 0.0;
    for (size_t k = 0; k < y.size(); ++k) {
        double model = 0.0;
        for (int i = 0; i < n; ++i) model += F[k][i] * xs[i];
        const double r = y[k] - model;
        chi2 += r * r * w[k];
    }
    if (x)
        for (int i = 0; i < n; ++i) x[i] = xs[i];
    if (chol)
        for (int i = 0; i < n; ++i)
            for (int j = 0; j < n; ++j) chol[i * n + j] = L[i][j];
    return true;
}

// ── RV model ────────────────────────────────────────────────────────────────
//
// v₁ = γ + C (cos ν + e) + S sin ν with C = K₁ cos ω, S = −K₁ sin ω, and
// v₂ = γ − r (C (cos ν + e) + S sin ν) for the companion. For a fixed orbit
// shape χ² is a quadratic form in x = (γ, C, S), kept as its normal matrix.

constexpr int kRvLin = 3;

void trueAnomalyBasis(const KeplerShape& s, double t, double& f1, double& f2)
{
    const double M = kTwoPi * (t - s.tPeri) / s.period;
    const double E = eccentricAnomaly(M, s.ecc);
    const double nu = 2.0 * std::atan2(std::sqrt(1.0 + s.ecc) * std::sin(0.5 * E),
                                       std::sqrt(1.0 - s.ecc) * std::cos(0.5 * E));
    f1 = std::cos(nu) + s.ecc;
    f2 = std::sin(nu);
}

/// χ²(x) = yy − 2 xᵀy + xᵀ N x and the Gaussian normalisation Σ ln 2πσ².
struct RvQuad {
    bool ok = false;
    double N[kRvLin][kRvLin] = {};
    double y[kRvLin] = {};
    double yy = 0.0, lnNorm = 0.0;

    double chi2(const double* x) const
    {
        double c = yy;
        for (int i = 0; i < kRvLin; ++i) {
            c -= 2.0 * x[i] * y[i];
            for (int j = 0; j < kRvLin; ++j) c += x[i] * N[i][j] * x[j];
        }
        return std::max(c, 0.0);
    }
    double lnLike(const double* x) const { return -0.5 * chi2(x) - 0.5 * lnNorm; }
};

/// ratio: K₂/K₁ for companion points (ignored for an SB1).
RvQuad rvQuad(const RvData& rv, const KeplerShape& s, double jitter, double ratio)
{
    RvQuad q;
    for (int k = 0; k < rv.size(); ++k) {
        double f1, f2;
        trueAnomalyBasis(s, rv.tDay[k], f1, f2);
        const double sign = rv.comp[k] >= 2 ? -ratio : 1.0;
        const double F[kRvLin] = {1.0, sign * f1, sign * f2};
        const double var = rv.err[k] * rv.err[k] + jitter * jitter;
        if (!(var > 0)) return q;
        const double w = 1.0 / var;
        for (int i = 0; i < kRvLin; ++i) {
            q.y[i] += w * F[i] * rv.v[k];
            for (int j = 0; j < kRvLin; ++j) q.N[i][j] += w * F[i] * F[j];
        }
        q.yy += w * rv.v[k] * rv.v[k];
        q.lnNorm += std::log(kTwoPi * var);
    }
    q.ok = true;
    return q;
}

/// Bounds of the RV parameters. As in the RV χ² landscape, the amplitude may
/// not exceed a multiple of the velocity span and γ stays near the measured
/// velocities, so no orbit can fit a few points with a spike of thousands of
/// km/s where there are no data.
struct RvBounds {
    double kMax = kInf, gammaMin = kNegInf, gammaMax = kInf;
    double kMin = 0.0, scanGammaMin = kNegInf, scanGammaMax = kInf;   ///< landscape cells only
};

/// The (γ, C, S) that minimise χ² subject to √(C²+S²) ≤ kCap and γ within its
/// bounds. The problem is convex, so the optimum is the free solution when that
/// is allowed, and otherwise lies on a bound: γ on its bound with the amplitude
/// free, or the amplitude on its bound (scanned over ω, γ solved within its
/// bounds).
bool boundedRv(const RvQuad& q, double kCap, double gLo, double gHi, double* xOut, double& chi2Out)
{
    if (!q.ok) return false;
    double best[kRvLin] = {0, 0, 0};
    double bestChi2 = kInf;
    auto consider = [&](double g, double C, double S) {
        const double x[kRvLin] = {g, C, S};
        const double c = q.chi2(x);
        if (c < bestChi2) {
            bestChi2 = c;
            std::copy(x, x + kRvLin, best);
        }
    };
    const auto& N = q.N;
    // Free solution (Cramer's rule on the 3×3 normal equations).
    {
        const double det = N[0][0] * (N[1][1] * N[2][2] - N[1][2] * N[2][1]) -
                           N[0][1] * (N[1][0] * N[2][2] - N[1][2] * N[2][0]) +
                           N[0][2] * (N[1][0] * N[2][1] - N[1][1] * N[2][0]);
        const double scale = std::abs(N[0][0] * N[1][1] * N[2][2]);
        if (std::abs(det) > 1e-12 * scale && scale > 0) {
            double x[kRvLin];
            for (int c = 0; c < kRvLin; ++c) {
                double M[kRvLin][kRvLin];
                for (int i = 0; i < kRvLin; ++i)
                    for (int j = 0; j < kRvLin; ++j) M[i][j] = j == c ? q.y[i] : N[i][j];
                x[c] = (M[0][0] * (M[1][1] * M[2][2] - M[1][2] * M[2][1]) -
                        M[0][1] * (M[1][0] * M[2][2] - M[1][2] * M[2][0]) +
                        M[0][2] * (M[1][0] * M[2][1] - M[1][1] * M[2][0])) /
                       det;
            }
            if (std::hypot(x[1], x[2]) <= kCap && x[0] >= gLo && x[0] <= gHi) {
                std::copy(x, x + kRvLin, xOut);
                chi2Out = q.chi2(x);
                return true;
            }
            if (x[0] < gLo || x[0] > gHi) {
                const double g = std::clamp(x[0], gLo, gHi);
                const double b1 = q.y[1] - N[1][0] * g, b2 = q.y[2] - N[2][0] * g;
                const double d2 = N[1][1] * N[2][2] - N[1][2] * N[2][1];
                if (std::abs(d2) > 1e-12 * std::abs(N[1][1] * N[2][2])) {
                    const double C = (b1 * N[2][2] - N[1][2] * b2) / d2;
                    const double S = (N[1][1] * b2 - N[2][1] * b1) / d2;
                    if (std::hypot(C, S) <= kCap) consider(g, C, S);
                }
            }
        }
    }
    // Amplitude on its bound.
    if (kCap > 0 && N[0][0] > 0) {
        auto at = [&](double w, double* x) {
            x[1] = kCap * std::cos(w);
            x[2] = -kCap * std::sin(w);
            x[0] = std::clamp((q.y[0] - N[0][1] * x[1] - N[0][2] * x[2]) / N[0][0], gLo, gHi);
            return q.chi2(x);
        };
        constexpr int nGrid = 72;
        double bestW = 0.0, bestC = kInf, x[kRvLin];
        for (int i = 0; i < nGrid; ++i) {
            const double w = kTwoPi * i / nGrid;
            const double c = at(w, x);
            if (c < bestC) bestC = c, bestW = w;
        }
        const double step = kTwoPi / nGrid;
        const double w = goldenMax([&](double ww) { return -at(ww, x); }, bestW - step, bestW + step, 40);
        at(w, x);
        consider(x[0], x[1], x[2]);
    } else {
        consider(std::clamp(q.y[0] / std::max(N[0][0], 1e-300), gLo, gHi), 0.0, 0.0);
    }
    if (!std::isfinite(bestChi2)) return false;
    std::copy(best, best + kRvLin, xOut);
    chi2Out = bestChi2;
    return true;
}

double rvConstantChi2(const RvData& rv)
{
    double sw = 0, swv = 0;
    for (int k = 0; k < rv.size(); ++k) {
        const double w = 1.0 / (rv.err[k] * rv.err[k]);
        sw += w;
        swv += w * rv.v[k];
    }
    const double mean = sw > 0 ? swv / sw : 0.0;
    double chi2 = 0;
    for (int k = 0; k < rv.size(); ++k) {
        const double r = (rv.v[k] - mean) / rv.err[k];
        chi2 += r * r;
    }
    return chi2;
}

/// x̂ + L⁻ᵀ z, z ~ N(0, 1): a draw from the conditional Gaussian with
/// precision N = L Lᵀ.
template <int n, class Rng>
void conditionalDraw(const double* xhat, const double* chol, Rng& rng, double* out)
{
    std::normal_distribution<double> N01;
    double z[n], x[n];
    for (int i = 0; i < n; ++i) z[i] = N01(rng);
    for (int i = n - 1; i >= 0; --i) {
        double sum = z[i];
        for (int m = i + 1; m < n; ++m) sum -= chol[m * n + i] * x[m];
        x[i] = sum / chol[i * n + i];
    }
    for (int i = 0; i < n; ++i) out[i] = xhat[i] + x[i];
}

// ── The sampled parameters ──────────────────────────────────────────────────

/// ln P, √e cos M0, √e sin M0, ln jitter_ast, ln jitter_RV, ln (K₂/K₁),
/// γ, √K₁ cos ω, √K₁ sin ω. The last two are flat, so K₁ and ω are uniform.
constexpr int kDim = 9;
enum : int { pLnP = 0, pEc, pEs, pJit, pRvJit, pRatio, pGamma, pU, pV };
using Point = std::array<double, kDim>;

KeplerShape shapeOf(const Point& p)
{
    KeplerShape s;
    s.period = std::exp(p[pLnP]);
    s.ecc = p[pEc] * p[pEc] + p[pEs] * p[pEs];
    s.tPeri = -std::atan2(p[pEs], p[pEc]) / kTwoPi * s.period;
    return s;
}

/// (γ, C, S) of a point.
void rvLinearOf(const Point& p, double* x)
{
    const double sk = std::sqrt(p[pU] * p[pU] + p[pV] * p[pV]);   // √K₁
    x[0] = p[pGamma];
    x[1] = sk * p[pU];
    x[2] = -sk * p[pV];
}

struct Target {
    const ModelData& d;
    const RvData& rv;
    const JointConfig& cfg;
    double lnPmin, lnPmax;
    bool sb2;
    RvBounds bounds;

    double jitter(const Point& p) const { return cfg.fitJitter ? std::exp(p[pJit]) : 0.0; }
    double rvJitter(const Point& p) const { return cfg.fitRvJitter ? std::exp(p[pRvJit]) : 0.0; }
    double ratio(const Point& p) const { return sb2 ? std::exp(p[pRatio]) : 0.0; }
    /// Largest K₁ allowed: K₁ and, for an SB2, K₂ = r K₁ stay below kMax.
    double kCap(const Point& p) const { return sb2 ? std::min(bounds.kMax, bounds.kMax / ratio(p)) : bounds.kMax; }
    bool inShapePrior(const Point& p) const
    {
        if (!(p[pLnP] >= lnPmin && p[pLnP] <= lnPmax)) return false;
        if (!(p[pEc] * p[pEc] + p[pEs] * p[pEs] < cfg.eccMax)) return false;
        if (cfg.fitJitter && !(p[pJit] >= std::log(cfg.jitterMin) && p[pJit] <= std::log(cfg.jitterMax)))
            return false;
        if (cfg.fitRvJitter &&
            !(p[pRvJit] >= std::log(cfg.rvJitterMin) && p[pRvJit] <= std::log(cfg.rvJitterMax)))
            return false;
        if (sb2 && !(p[pRatio] >= std::log(cfg.ratioMin) && p[pRatio] <= std::log(cfg.ratioMax))) return false;
        return true;
    }
    bool inPrior(const Point& p) const
    {
        if (!inShapePrior(p)) return false;
        if (!(p[pGamma] >= bounds.gammaMin && p[pGamma] <= bounds.gammaMax)) return false;
        return p[pU] * p[pU] + p[pV] * p[pV] <= kCap(p);
    }
    double lnPost(const Point& p) const
    {
        if (!inPrior(p)) return kNegInf;
        const KeplerShape s = shapeOf(p);
        const LinearSolution a = solveLinear(d, &s, jitter(p));
        if (!a.ok) return kNegInf;
        const RvQuad q = rvQuad(rv, s, rvJitter(p), ratio(p));
        if (!q.ok) return kNegInf;
        double x[kRvLin];
        rvLinearOf(p, x);
        return a.lnLike + cfg.rvWeight * q.lnLike(x);
    }
    /// The RV parameters set to their bounded optimum for the rest of p.
    bool profileRv(Point& p, double* lnLikeRv = nullptr) const
    {
        const RvQuad q = rvQuad(rv, shapeOf(p), rvJitter(p), ratio(p));
        double x[kRvLin], c2;
        if (!boundedRv(q, kCap(p), bounds.gammaMin, bounds.gammaMax, x, c2)) return false;
        const double K = std::hypot(x[1], x[2]);
        const double w = std::atan2(-x[2], x[1]);
        p[pGamma] = x[0];
        p[pU] = std::sqrt(K) * std::cos(w);
        p[pV] = std::sqrt(K) * std::sin(w);
        // Inside the disk despite rounding.
        const double r2 = p[pU] * p[pU] + p[pV] * p[pV], cap = kCap(p);
        if (r2 > cap && r2 > 0) {
            const double f = std::sqrt(cap / r2) * (1.0 - 1e-12);
            p[pU] *= f;
            p[pV] *= f;
        }
        if (lnLikeRv) *lnLikeRv = -0.5 * c2 - 0.5 * q.lnNorm;
        return true;
    }
    /// ln posterior with the RV parameters at their bounded optimum.
    double lnProfile(const Point& p) const
    {
        if (!inShapePrior(p)) return kNegInf;
        const KeplerShape s = shapeOf(p);
        const LinearSolution a = solveLinear(d, &s, jitter(p));
        if (!a.ok) return kNegInf;
        Point pp = p;
        double lr;
        if (!profileRv(pp, &lr)) return kNegInf;
        return a.lnLike + cfg.rvWeight * lr;
    }
};

/// K₁ [km/s] that the astrometric orbit of this shape implies when the
/// photocentre is the RV star (a dark companion, D = 1); NaN if undefined.
double darkAmplitude(const ModelData& d, const KeplerShape& s, double jitter)
{
    const LinearSolution a = solveLinear(d, &s, jitter);
    if (!a.ok || !(a.x[kPlx] > 0)) return kNaN;
    std::array<double, kNumDrawCols> dr{};
    dr[dP] = s.period;
    dr[dE] = s.ecc;
    dr[dTp] = s.tPeri;
    dr[dA] = a.x[kA];
    dr[dB] = a.x[kB];
    dr[dF] = a.x[kF];
    dr[dG] = a.x[kG];
    dr[dRa] = a.x[kRa];
    dr[dDec] = a.x[kDec];
    dr[dPlx] = a.x[kPlx];
    dr[dPmRa] = a.x[kPmRa];
    dr[dPmDec] = a.x[kPmDec];
    dr[dJit] = jitter;
    const auto q = derivedQuantities(dr);
    const double a1 = q.at("a0") / a.x[kPlx];   // AU
    return kTwoPi * a1 * std::abs(std::sin(q.at("inc") * kRad)) /
           (s.period * std::sqrt(std::max(1e-12, 1.0 - s.ecc * s.ecc)) * kAuPerKmsDay);
}

/// Nelder-Mead on the active coordinates, maximising f.
template <class F>
Point nelderMead(F&& f, Point start, const Point& step, const std::vector<int>& active, int maxEval)
{
    const int n = static_cast<int>(active.size());
    std::vector<Point> s(n + 1, start);
    std::vector<double> v(n + 1);
    for (int i = 0; i < n; ++i) s[i + 1][active[i]] += step[active[i]];
    for (int i = 0; i <= n; ++i) v[i] = f(s[i]);
    int evals = n + 1;
    auto comb = [&](const Point& a, const Point& b, double t) {
        Point r = a;
        for (int c : active) r[c] = a[c] + t * (b[c] - a[c]);
        return r;
    };
    while (evals < maxEval) {
        std::vector<int> idx(n + 1);
        std::iota(idx.begin(), idx.end(), 0);
        std::sort(idx.begin(), idx.end(), [&](int a, int b) { return v[a] > v[b]; });
        const int best = idx[0], worst = idx[n], second = idx[n - 1];
        if (std::isfinite(v[best]) && std::isfinite(v[worst]) && v[best] - v[worst] < 1e-7) break;
        Point centroid = start;
        for (int c : active) {
            double sum = 0.0;
            for (int i = 0; i <= n; ++i)
                if (i != worst) sum += s[i][c];
            centroid[c] = sum / n;
        }
        const Point xr = comb(centroid, s[worst], -1.0);
        const double fr = f(xr);
        ++evals;
        if (fr > v[best]) {
            const Point xe = comb(centroid, s[worst], -2.0);
            const double fe = f(xe);
            ++evals;
            if (fe > fr) { s[worst] = xe; v[worst] = fe; }
            else { s[worst] = xr; v[worst] = fr; }
        } else if (fr > v[second]) {
            s[worst] = xr;
            v[worst] = fr;
        } else {
            const Point xc = comb(centroid, s[worst], 0.5);
            const double fc = f(xc);
            ++evals;
            if (fc > v[worst]) {
                s[worst] = xc;
                v[worst] = fc;
            } else {
                for (int i = 0; i <= n; ++i) {
                    if (i == best) continue;
                    s[i] = comb(s[best], s[i], 0.5);
                    v[i] = f(s[i]);
                    ++evals;
                }
            }
        }
    }
    int best = 0;
    for (int i = 1; i <= n; ++i)
        if (v[i] > v[best]) best = i;
    return s[best];
}

}  // namespace

// ── Small public helpers ────────────────────────────────────────────────────

int RvData::nSecondary() const
{
    return static_cast<int>(std::count_if(comp.begin(), comp.end(), [](int c) { return c >= 2; }));
}

double RvData::baselineDays() const
{
    if (tDay.empty()) return 0.0;
    const auto [lo, hi] = std::minmax_element(tDay.begin(), tDay.end());
    return *hi - *lo;
}

void RvData::add(double t, double rv, double e, int component)
{
    tDay.push_back(t);
    v.push_back(rv);
    err.push_back(e);
    comp.push_back(component);
}

double chi2Survival4(double x)
{
    if (!(x > 0)) return 1.0;
    return std::exp(-0.5 * x) * (1.0 + 0.5 * x);
}

double companionMassFromRv(double k, double p, double e, double incDeg, double m1)
{
    const double si = std::sin(incDeg * kRad);
    if (!(k > 0) || !(p > 0) || !(m1 > 0) || !(std::abs(si) > 1e-6) || !(e >= 0 && e < 1)) return kNaN;
    const double f = kRvMassFn * std::pow(1.0 - e * e, 1.5) * k * k * k * p;
    return darkCompanionMass(f / std::pow(std::abs(si), 3), m1);
}

std::array<double, 2> dynamicalMasses(double k1, double k2, double p, double e, double incDeg)
{
    const double s3 = std::pow(std::abs(std::sin(incDeg * kRad)), 3);
    if (!(k1 > 0) || !(k2 > 0) || !(p > 0) || !(s3 > 1e-15) || !(e >= 0 && e < 1)) return {kNaN, kNaN};
    const double c = kRvMassFn * std::pow(1.0 - e * e, 1.5) * (k1 + k2) * (k1 + k2) * p / s3;
    return {c * k2, c * k1};
}

QJsonObject JointConfig::toJson() const
{
    return QJsonObject{{"search", search},           {"period_min", periodMin},
                       {"period_max", periodMax},     {"ecc_max", eccMax},
                       {"fit_jitter", fitJitter},     {"fit_rv_jitter", fitRvJitter},
                       {"jitter_min", jitterMin},     {"jitter_max", jitterMax},
                       {"rv_jitter_min", rvJitterMin}, {"rv_jitter_max", rvJitterMax},
                       {"ratio_min", ratioMin},       {"ratio_max", ratioMax},
                       {"rv_weight", rvWeight},       {"oversampling", oversampling},
                       {"k_max_factor", kMaxFactor},  {"k_max", kMax},
                       {"eccentric_scan", eccentricScan},
                       {"n_candidates", nCandidates}, {"max_solutions", maxSolutions},
                       {"min_probability", minProbability},
                       {"n_walkers", nWalkers},       {"n_burn", nBurn},
                       {"n_steps", nSteps},           {"m1", num(m1)},
                       {"m1_err", num(m1Err)},        {"seed", QString::number(seed)}};
}

JointConfig JointConfig::fromJson(const QJsonObject& o)
{
    JointConfig c;
    c.search = o.value("search").toBool(c.search);
    c.periodMin = o.value("period_min").toDouble(c.periodMin);
    c.periodMax = o.value("period_max").toDouble(c.periodMax);
    c.eccMax = o.value("ecc_max").toDouble(c.eccMax);
    c.fitJitter = o.value("fit_jitter").toBool(c.fitJitter);
    c.fitRvJitter = o.value("fit_rv_jitter").toBool(c.fitRvJitter);
    c.jitterMin = o.value("jitter_min").toDouble(c.jitterMin);
    c.jitterMax = o.value("jitter_max").toDouble(c.jitterMax);
    c.rvJitterMin = o.value("rv_jitter_min").toDouble(c.rvJitterMin);
    c.rvJitterMax = o.value("rv_jitter_max").toDouble(c.rvJitterMax);
    c.ratioMin = o.value("ratio_min").toDouble(c.ratioMin);
    c.ratioMax = o.value("ratio_max").toDouble(c.ratioMax);
    c.rvWeight = o.value("rv_weight").toDouble(c.rvWeight);
    c.kMaxFactor = o.value("k_max_factor").toDouble(c.kMaxFactor);
    c.kMax = o.value("k_max").toDouble(c.kMax);
    c.eccentricScan = o.value("eccentric_scan").toBool(c.eccentricScan);
    c.oversampling = o.value("oversampling").toDouble(c.oversampling);
    c.nCandidates = o.value("n_candidates").toInt(c.nCandidates);
    c.maxSolutions = o.value("max_solutions").toInt(c.maxSolutions);
    c.minProbability = o.value("min_probability").toDouble(c.minProbability);
    c.nWalkers = o.value("n_walkers").toInt(c.nWalkers);
    c.nBurn = o.value("n_burn").toInt(c.nBurn);
    c.nSteps = o.value("n_steps").toInt(c.nSteps);
    c.m1 = numOf(o.value("m1"));
    const double e = numOf(o.value("m1_err"));
    c.m1Err = std::isfinite(e) ? e : 0.0;
    if (o.contains("seed")) c.seed = o.value("seed").toString().toULongLong();
    return c;
}

const QStringList& jointQuantities()
{
    static const QStringList q = {"k",       "gamma",   "omega_rv",       "delta_omega",
                                  "big_omega_full", "a1sini", "a0_dark",  "dilution",
                                  "mass_function_rv", "m2", "k2",         "mass_ratio",
                                  "m1_dyn",  "m2_dyn",  "light_fraction", "rv_jitter"};
    return q;
}

QString jointQuantityUnit(const QString& q)
{
    static const std::map<QString, QString> u = {
        {"k", "km/s"},           {"gamma", "km/s"},         {"omega_rv", "deg"},
        {"delta_omega", "deg"},  {"big_omega_full", "deg"}, {"a1sini", "AU"},
        {"a0_dark", "mas"},      {"dilution", ""},          {"mass_function_rv", "M☉"},
        {"m2", "M☉"},            {"k2", "km/s"},            {"mass_ratio", ""},
        {"m1_dyn", "M☉"},        {"m2_dyn", "M☉"},          {"light_fraction", ""},
        {"rv_jitter", "km/s"}};
    const auto it = u.find(q);
    return it == u.end() ? QString() : it->second;
}

QString jointQuantityLabel(const QString& q)
{
    static const std::map<QString, QString> l = {
        {"k", "K₁"},
        {"gamma", "γ"},
        {"omega_rv", "ω (RV)"},
        {"delta_omega", "ω_ast − ω_RV (mod 180°)"},
        {"big_omega_full", "Ω (0-360°, from RV)"},
        {"a1sini", "a₁ sin i"},
        {"a0_dark", "a₀ if dark companion"},
        {"dilution", "D = a₀ / a₀(dark)"},
        {"mass_function_rv", "f(M) RV"},
        {"m2", "M₂ (RV + i, for M₁)"},
        {"k2", "K₂"},
        {"mass_ratio", "q = M₂/M₁ = K₁/K₂"},
        {"m1_dyn", "M₁ (SB2 + i)"},
        {"m2_dyn", "M₂ (SB2 + i)"},
        {"light_fraction", "Companion G-band light fraction"},
        {"rv_jitter", "σ_jit (RV)"}};
    const auto it = l.find(q);
    return it == l.end() ? q : it->second;
}

// ── The run ─────────────────────────────────────────────────────────────────

JointResult runJointRvAstrometry(const ModelData& d, const RvData& rvIn, const RvStart& start, JointConfig cfg,
                                 McmcProgress* progress)
{
    JointResult res;
    RvData rv = rvIn;
    if (rv.comp.size() != rv.v.size()) rv.comp.assign(rv.v.size(), 1);
    const bool sb2 = rv.nSecondary() > 0;
    res.nAstro = d.size();
    res.nRv = rv.size();
    res.nRvSecondary = rv.nSecondary();
    res.baselineDays = d.baselineDays();
    res.rvBaselineDays = rv.baselineDays();
    res.start = start;

    // The full time span of both data sets sets the frequency resolution.
    double tLo = kInf, tHi = kNegInf;
    for (double t : d.tDay) tLo = std::min(tLo, t), tHi = std::max(tHi, t);
    for (double t : rv.tDay) tLo = std::min(tLo, t), tHi = std::max(tHi, t);
    const double span = std::max(tHi - tLo, 1.0);

    if (!cfg.search) {
        if (!(start.period > 0)) {
            res.error = QStringLiteral("Without the period search an RV orbit to start from is needed");
            return res;
        }
        if (cfg.periodMin <= 0) cfg.periodMin = 0.5 * start.period;
        if (cfg.periodMax <= 0) cfg.periodMax = 2.0 * start.period;
    } else {
        if (cfg.periodMin <= 0) cfg.periodMin = 1.0;
        if (cfg.periodMax <= 0)
            cfg.periodMax = std::max({2000.0, 4.0 * res.baselineDays, 2.0 * res.rvBaselineDays});
        if (start.period > 0) {
            cfg.periodMin = std::min(cfg.periodMin, 0.9 * start.period);
            cfg.periodMax = std::max(cfg.periodMax, 1.1 * start.period);
        }
    }
    cfg.eccMax = std::clamp(cfg.eccMax, 0.0, 0.99);
    cfg.nWalkers = std::max(12, cfg.nWalkers + (cfg.nWalkers % 2));
    cfg.rvWeight = std::max(cfg.rvWeight, 1e-6);
    cfg.maxSolutions = std::max(1, cfg.maxSolutions);
    res.config = cfg;

    if (d.size() < kNumLin + 3) {
        res.error = QStringLiteral("Too few transits (%1) for an orbit").arg(d.size());
        return res;
    }
    if (rv.size() < kRvLin + 2) {
        res.error = QStringLiteral("Too few radial velocities (%1)").arg(rv.size());
        return res;
    }
    if (rv.size() - rv.nSecondary() < 2) {
        res.error = QStringLiteral("Too few radial velocities of the RV star (component 1)");
        return res;
    }
    if (cfg.periodMax <= cfg.periodMin) {
        res.error = QStringLiteral("The period range is empty");
        return res;
    }

    // Bounds of the RV parameters, as in the RV χ² landscape: K₁ (and K₂) at
    // most kMaxFactor × the velocity span (never below three typical errors),
    // γ within K_max of the measured velocities. The landscape cells also keep
    // the landscape's own lower K bound and its tighter γ range.
    double medErr = 0.0;
    {
        std::vector<double> errs(rv.err);
        std::nth_element(errs.begin(), errs.begin() + errs.size() / 2, errs.end());
        medErr = errs[errs.size() / 2];
    }
    RvBounds bounds;
    const double vLo = *std::min_element(rv.v.begin(), rv.v.end());
    const double vHi = *std::max_element(rv.v.begin(), rv.v.end());
    {
        const RVCellFit::Bounds b = RVCellFit::defaultBounds(rv.v, sb2 ? &rv.comp : nullptr);
        const double rvSpan = b.ok ? b.kMax / 1.5 : 0.0;   // per component for an SB2
        bounds.kMax = cfg.kMax > 0 ? cfg.kMax : std::max(cfg.kMaxFactor * rvSpan, 3.0 * medErr);
        bounds.gammaMin = vLo - bounds.kMax;
        bounds.gammaMax = vHi + bounds.kMax;
        bounds.kMin = b.ok ? std::min(b.kMin, 0.5 * bounds.kMax) : 0.0;
        bounds.scanGammaMin = b.ok ? b.gammaMin : bounds.gammaMin;
        bounds.scanGammaMax = b.ok ? b.gammaMax : bounds.gammaMax;
    }
    res.kMax = bounds.kMax;
    res.gammaMin = bounds.gammaMin;
    res.gammaMax = bounds.gammaMax;

    auto cancelled = [&] { return progress && progress->cancel.load(); };
    auto setStage = [&](int s, long long total) {
        if (!progress) return;
        progress->stage = s;
        progress->done = 0;
        progress->total = total;
    };
    const int threads = threadCount(cfg.maxThreads);
    const int nJit = cfg.fitJitter ? 1 : 0;
    const double lnN = std::log(static_cast<double>(d.size()));

    // Single-star reference.
    res.single = solveLinear(d, nullptr, 0.0);
    if (!res.single.ok) {
        res.error = QStringLiteral("The single-star model is singular for these transits");
        return res;
    }
    res.singleJitter = cfg.fitJitter ? singleStarJitter(d, cfg.jitterMax) : 0.0;
    res.singleBic = -2.0 * solveLinear(d, nullptr, res.singleJitter).lnLikeProfile + (kNumSingle + nJit) * lnN;

    const Target target{d, rv, cfg, std::log(cfg.periodMin), std::log(cfg.periodMax), sb2, bounds};
    std::atomic<long long> evals{0};
    auto lnPost = [&](const Point& p) {
        ++evals;
        return target.lnPost(p);
    };
    auto lnProfile = [&](const Point& p) {
        ++evals;
        return target.lnProfile(p);
    };

    std::vector<int> active = {0, 1, 2};
    if (cfg.fitJitter) active.push_back(3);
    if (cfg.fitRvJitter) active.push_back(4);
    if (sb2) active.push_back(5);
    const std::vector<int> shapeActive = active;   // the RV parameters are profiled while polishing
    for (int c : {pGamma, pU, pV}) active.push_back(c);
    const int dim = static_cast<int>(active.size());

    // Starting values of the nuisance coordinates.
    Point base{};
    {
        base[3] = cfg.fitJitter ? std::log(std::clamp(0.5 * res.singleJitter, cfg.jitterMin * 2, cfg.jitterMax / 2))
                                : 0.0;
        base[4] = cfg.fitRvJitter ? std::log(std::clamp(0.3 * medErr, cfg.rvJitterMin * 2, cfg.rvJitterMax / 2))
                                  : 0.0;
        if (sb2) {
            // Amplitude ratio from the spread of each component's velocities.
            auto spread = [&](int c) {
                std::vector<double> v;
                for (int k = 0; k < rv.size(); ++k)
                    if ((rv.comp[k] >= 2) == (c == 2)) v.push_back(rv.v[k]);
                return percentile(v, 0.9) - percentile(v, 0.1);
            };
            const double r = spread(2) / std::max(spread(1), 1e-3);
            base[5] = std::log(std::clamp(std::isfinite(r) ? r : 1.0, cfg.ratioMin * 1.1, cfg.ratioMax / 1.1));
        }
    }
    auto pointAt = [&](double period, double ecc, double M0) {
        Point p = base;
        p[0] = std::log(period);
        p[1] = std::sqrt(ecc) * std::cos(M0);
        p[2] = std::sqrt(ecc) * std::sin(M0);
        return p;
    };

    // ── 1. Candidate periods ────────────────────────────────────────────────
    std::vector<double> candidates;
    if (cfg.search) {
        const double fMin = 1.0 / cfg.periodMax, fMax = 1.0 / cfg.periodMin;
        const double df = 1.0 / (cfg.oversampling * span);
        const long long nFreq = std::min<long long>(2'000'000, static_cast<long long>((fMax - fMin) / df) + 1);
        std::vector<double> pg(static_cast<size_t>(nFreq));
        setStage(1, nFreq);
        const double pgJitter = cfg.fitJitter ? res.singleJitter * 0.5 : 0.0;
        // Each cell: the astrometric circular orbit (exact, its phase is absorbed
        // by the Thiele-Innes constants) plus the RV χ² landscape's bounded cell
        // fit, eccentric when there are enough velocities and the grid is not too
        // large for it.
        const bool eccScan = cfg.eccentricScan && rv.size() >= 7 + (sb2 ? 1 : 0) &&
                             static_cast<double>(nFreq) * rv.size() <= 4e7;
        res.scanEccentric = eccScan;
        const std::vector<int>* comp = sb2 ? &rv.comp : nullptr;
        const double rvFlat = rvConstantChi2(rv);
        parallelFor(static_cast<int>(nFreq), threads, [&](int i) {
            if (cancelled()) return;
            const double f = fMin + i * df;
            KeplerShape s{1.0 / f, 0.0, 0.0};
            const LinearSolution a = solveLinear(d, &s, pgJitter);
            const double pLo = 1.0 / (f + 0.5 * df), pHi = 1.0 / std::max(f - 0.5 * df, 0.5 * f);
            double rvChi2 =
                eccScan ? RVCellFit::fitCellChi2Kepler(rv.tDay, rv.v, rv.err, 1.0 / f, pLo, pHi, bounds.kMin,
                                                       bounds.kMax, bounds.scanGammaMin, bounds.scanGammaMax, 0.0,
                                                       cfg.eccMax, comp, sb2)
                        : RVCellFit::fitCellChi2(rv.tDay, rv.v, rv.err, 1.0 / f, pLo, pHi, bounds.kMin, bounds.kMax,
                                                 bounds.scanGammaMin, bounds.scanGammaMax, nullptr, comp, sb2);
            if (!std::isfinite(rvChi2)) rvChi2 = rvFlat;
            pg[i] = (a.ok ? a.chi2 : kInf) + cfg.rvWeight * rvChi2;
            if (progress) ++progress->done;
        });
        evals += nFreq;
        if (cancelled()) {
            res.cancelled = true;
            return res;
        }
        const double ref = solveLinear(d, nullptr, pgJitter).chi2 + cfg.rvWeight * rvFlat;
        {
            const int bins = 1500;
            const double l0 = std::log(cfg.periodMin), l1 = std::log(cfg.periodMax);
            std::vector<double> best(bins, kInf);
            for (long long i = 0; i < nFreq; ++i) {
                const double lp = -std::log(fMin + i * df);
                const int b = std::clamp(static_cast<int>((lp - l0) / (l1 - l0) * bins), 0, bins - 1);
                best[b] = std::min(best[b], pg[i]);
            }
            for (int b = 0; b < bins; ++b)
                if (std::isfinite(best[b])) {
                    res.periodogramPeriod.push_back(std::exp(l0 + (b + 0.5) / bins * (l1 - l0)));
                    res.periodogramDeltaChi2.push_back(ref - best[b]);
                }
        }
        struct Peak { double period, chi2; };
        std::vector<Peak> peaks;
        for (long long i = 0; i < nFreq; ++i) {
            const bool left = i == 0 || pg[i] <= pg[i - 1];
            const bool right = i == nFreq - 1 || pg[i] <= pg[i + 1];
            if (left && right && std::isfinite(pg[i])) peaks.push_back({1.0 / (fMin + i * df), pg[i]});
        }
        std::sort(peaks.begin(), peaks.end(), [](const Peak& a, const Peak& b) { return a.chi2 < b.chi2; });
        for (const Peak& pk : peaks) {
            if (static_cast<int>(candidates.size()) >= cfg.nCandidates) break;
            // An eccentric orbit also shows at P/2 in a circular periodogram: try 2P.
            candidates.push_back(pk.period);
            if (2 * pk.period <= cfg.periodMax && static_cast<int>(candidates.size()) < cfg.nCandidates)
                candidates.push_back(2 * pk.period);
        }
    }

    // ── 2. Polish each candidate: phase / eccentricity scan, then a simplex ──
    struct Cand { Point p; double lp = kNegInf; };
    std::vector<Cand> cands(candidates.size() + (start.period > 0 ? 1 : 0));
    setStage(2, static_cast<long long>(cands.size()));
    const double eMaxScan = 0.95 * cfg.eccMax;
    const std::vector<double> eGrid = {0.0, std::min(0.25, eMaxScan), std::min(0.5, eMaxScan), std::min(0.75, eMaxScan)};
    parallelFor(static_cast<int>(cands.size()), threads, [&](int c) {
        if (cancelled()) return;
        const bool isStart = c == static_cast<int>(candidates.size());
        const double P = isStart ? start.period : candidates[c];
        Point best{};
        double bestV = kNegInf;
        auto consider = [&](const Point& p) {
            const double v = lnProfile(p);
            if (v > bestV) bestV = v, best = p;
        };
        if (isStart) {
            const double e0 = std::clamp(start.ecc, 0.0, eMaxScan);
            consider(pointAt(P, e0, -kTwoPi * start.tPeri / P));
        }
        for (double e : eGrid)
            for (int k = 0; k < 24; ++k) consider(pointAt(P, std::max(e, 1e-6), kTwoPi * k / 24.0));
        if (!std::isfinite(bestV)) return;
        // Period step: a tenth of a resolution element of the combined span.
        const double dlnP = std::clamp(0.1 * P / span, 1e-7, 0.05);
        const Point step{dlnP, 0.05, 0.05, 0.3, 0.3, 0.1};
        Point opt = nelderMead(lnProfile, best, step, shapeActive, 1000);
        opt = nelderMead(lnProfile, opt, Point{dlnP * 0.3, 0.02, 0.02, 0.1, 0.1, 0.03}, shapeActive, 700);
        if (!target.profileRv(opt)) return;
        cands[c] = {opt, lnPost(opt)};
        if (progress) ++progress->done;
    });
    if (cancelled()) {
        res.cancelled = true;
        return res;
    }
    std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) { return a.lp > b.lp; });
    std::vector<Cand> modesStart;
    for (const Cand& c : cands) {
        if (!std::isfinite(c.lp)) continue;
        if (!modesStart.empty() && c.lp < modesStart.front().lp - 50.0) break;
        const double P = std::exp(c.p[0]);
        const double tol = std::clamp(P / span, 1e-6, 0.3);
        bool dup = false;
        for (const Cand& m : modesStart)
            if (std::abs(m.p[0] - c.p[0]) < tol) dup = true;
        if (dup) continue;
        modesStart.push_back(c);
        if (static_cast<int>(modesStart.size()) >= cfg.maxSolutions) break;
    }
    if (modesStart.empty()) {
        res.error = QStringLiteral("No orbit in the period range fits both data sets");
        return res;
    }

    // ── 3. Ensemble sampler in each mode ────────────────────────────────────
    const int nw = cfg.nWalkers;
    const long long nTotal = static_cast<long long>(cfg.nBurn) + cfg.nSteps;
    setStage(3, nTotal * static_cast<long long>(modesStart.size()));
    std::vector<JointMode> modes(modesStart.size());
    std::vector<bool> modeOk(modesStart.size(), false);
    const int modeThreads = std::max(1, std::min<int>(threads, static_cast<int>(modesStart.size())));
    const int innerThreads = std::max(1, threads / modeThreads);
    parallelFor(static_cast<int>(modesStart.size()), modeThreads, [&](int mi) {
        // The mode's own bounds. RVs that cover a small part of a long orbit
        // span much less than 2K, and a bound from their span alone would force
        // K below what the astrometric orbit itself implies (D > 1). So K_max is
        // never below twice the dark-companion amplitude of this mode's orbit.
        RvBounds mb = bounds;
        if (!(cfg.kMax > 0)) {
            const double kDark = darkAmplitude(d, shapeOf(modesStart[mi].p), target.jitter(modesStart[mi].p));
            if (std::isfinite(kDark) && 2.0 * kDark > mb.kMax) {
                mb.kMax = 2.0 * kDark;
                mb.gammaMin = vLo - mb.kMax;
                mb.gammaMax = vHi + mb.kMax;
            }
        }
        Target modeTarget = target;
        modeTarget.bounds = mb;
        auto lnPostM = [&](const Point& p) {
            ++evals;
            return modeTarget.lnPost(p);
        };
        Point opt = modesStart[mi].p;
        modeTarget.profileRv(opt);
        const double optLp = lnPostM(opt);
        if (!std::isfinite(optLp)) return;
        std::mt19937_64 rng(cfg.seed * 7919ULL + static_cast<quint64>(mi) * 104729ULL + 17);
        std::uniform_real_distribution<double> U(0.0, 1.0);
        std::normal_distribution<double> N01;
        const double P0 = std::exp(opt[0]);
        const double su = 0.02 * std::sqrt(std::max(mb.kMax, 1e-6));
        const Point spread{std::clamp(0.03 * P0 / span, 1e-8, 0.01), 0.01, 0.01, 0.05, 0.05, 0.02,
                           0.05 * std::max(medErr, 1e-3), su, su};
        std::vector<Point> walkers(nw);
        std::vector<double> lp(nw);
        for (int w = 0; w < nw; ++w) {
            walkers[w] = opt;
            lp[w] = optLp;
            for (int tries = 0; tries < 200; ++tries) {
                Point p = opt;
                for (int c : active) p[c] += spread[c] * N01(rng);
                const double v = lnPostM(p);
                if (std::isfinite(v)) {
                    walkers[w] = p;
                    lp[w] = v;
                    break;
                }
            }
        }
        const double a = 2.0;
        std::vector<Point> chain;
        chain.reserve(static_cast<size_t>(cfg.nSteps) * nw);
        long long accepted = 0, proposed = 0;
        const int half = nw / 2;
        std::vector<Point> prop(half);
        std::vector<double> propLp(half), zs(half);
        for (long long it = 0; it < nTotal; ++it) {
            if (cancelled()) return;
            for (int h = 0; h < 2; ++h) {
                const int off = h * half, other = (1 - h) * half;
                for (int j = 0; j < half; ++j) {
                    const double z = std::pow((a - 1.0) * U(rng) + 1.0, 2) / a;
                    const Point& xj = walkers[other + static_cast<int>(U(rng) * half) % half];
                    Point y = walkers[off + j];
                    for (int c : active) y[c] = xj[c] + z * (walkers[off + j][c] - xj[c]);
                    prop[j] = y;
                    zs[j] = z;
                }
                parallelFor(half, innerThreads, [&](int j) { propLp[j] = lnPostM(prop[j]); });
                for (int j = 0; j < half; ++j) {
                    const double lnr = (dim - 1) * std::log(zs[j]) + propLp[j] - lp[off + j];
                    if (it >= cfg.nBurn) ++proposed;
                    if (std::isfinite(propLp[j]) && std::log(U(rng)) < lnr) {
                        walkers[off + j] = prop[j];
                        lp[off + j] = propLp[j];
                        if (it >= cfg.nBurn) ++accepted;
                    }
                }
            }
            // Halfway through burn-in, walkers stranded far below the rest restart
            // next to the good ones.
            if (it == cfg.nBurn / 2) {
                const double top = *std::max_element(lp.begin(), lp.end());
                std::vector<int> good;
                for (int w = 0; w < nw; ++w)
                    if (lp[w] > top - 25.0) good.push_back(w);
                for (int w = 0; w < nw; ++w) {
                    if (lp[w] > top - 25.0) continue;
                    const int g = good[static_cast<size_t>(U(rng) * good.size()) % good.size()];
                    Point p = walkers[g];
                    for (int c : active) p[c] += 1e-3 * spread[c] * N01(rng);
                    const double v = lnPostM(p);
                    walkers[w] = std::isfinite(v) ? p : walkers[g];
                    lp[w] = std::isfinite(v) ? v : lp[g];
                }
            }
            if (it >= cfg.nBurn) chain.insert(chain.end(), walkers.begin(), walkers.end());
            if (progress) ++progress->done;
        }
        if (chain.empty()) return;

        // ── Draws of every parameter ────────────────────────────────────────
        JointMode& mode = modes[mi];
        Solution& sol = mode.solution;
        const size_t nDraw = std::min<size_t>(chain.size(), 4000);
        std::vector<std::array<double, kNumDrawCols>> draws;
        std::vector<std::array<double, kNumRvDrawCols>> rvDraws;
        std::vector<double> m1Draws;
        std::vector<Point> drawPoints;
        draws.reserve(nDraw);
        rvDraws.reserve(nDraw);
        drawPoints.reserve(nDraw);
        double bestLp = kNegInf;
        Point bestPoint = opt;
        std::normal_distribution<double> m1Dist(std::isfinite(cfg.m1) ? cfg.m1 : 0.0, std::max(cfg.m1Err, 1e-12));
        for (size_t s = 0; s < nDraw; ++s) {
            const Point& p = chain[s * chain.size() / nDraw];
            const KeplerShape shape = shapeOf(p);
            const double jit = modeTarget.jitter(p), rvJitter = modeTarget.rvJitter(p), ratio = modeTarget.ratio(p);
            const LinearSolution ls = solveLinear(d, &shape, jit);
            const RvQuad rq = rvQuad(rv, shape, rvJitter, ratio);
            if (!ls.ok || !rq.ok) continue;
            double y[kRvLin];
            rvLinearOf(p, y);
            const double v = ls.lnLike + cfg.rvWeight * rq.lnLike(y);
            if (v > bestLp) {
                bestLp = v;
                bestPoint = p;
            }
            double x[kNumLin];
            conditionalDraw<kNumLin>(ls.x.data(), ls.chol.data(), rng, x);
            std::array<double, kNumDrawCols> dr{};
            dr[dP] = shape.period;
            dr[dE] = shape.ecc;
            dr[dTp] = shape.tPeri;
            dr[dA] = x[kA];
            dr[dB] = x[kB];
            dr[dF] = x[kF];
            dr[dG] = x[kG];
            dr[dRa] = x[kRa];
            dr[dDec] = x[kDec];
            dr[dPlx] = x[kPlx];
            dr[dPmRa] = x[kPmRa];
            dr[dPmDec] = x[kPmDec];
            dr[dJit] = jit;
            draws.push_back(dr);
            std::array<double, kNumRvDrawCols> rd{};
            rd[rvGamma] = y[0];
            rd[rvK] = std::hypot(y[1], y[2]);
            rd[rvOmega] = std::fmod(std::atan2(-y[2], y[1]) / kRad + 360.0, 360.0);
            rd[rvJit] = rvJitter;
            rd[rvK2] = sb2 ? ratio * rd[rvK] : kNaN;
            rvDraws.push_back(rd);
            m1Draws.push_back(std::isfinite(cfg.m1) ? (cfg.m1Err > 0 ? std::max(m1Dist(rng), 1e-3) : cfg.m1) : kNaN);
            drawPoints.push_back(p);
        }
        if (draws.empty()) return;

        // Laplace estimate of the mode's evidence: peak × posterior widths.
        {
            double lnWidth = 0.0;
            for (int c : active) {
                double m = 0, m2 = 0;
                for (const Point& p : chain) m += p[c], m2 += p[c] * p[c];
                m /= chain.size();
                lnWidth += 0.5 * std::log(std::max(m2 / chain.size() - m * m, 1e-300));
            }
            // Uniform priors on γ and on (√K cos ω, √K sin ω) inside the disk of
            // radius² K_max: their densities differ between modes with different bounds.
            mode.lnZ = bestLp + lnWidth - std::log(M_PI * mb.kMax) - std::log(mb.gammaMax - mb.gammaMin);
        }

        // The significance (ΔBIC, p-value) is that of the best orbit, the
        // maximum posterior. The orbit shown, reported and turned into an RV fit
        // is the representative draw, nearest the medians of P, e, the
        // periastron phase, K₁, γ and ω_RV (see drawNearestMedian).
        const KeplerShape maxShape = shapeOf(bestPoint);
        const double maxJitter = modeTarget.jitter(bestPoint);
        {
            std::vector<std::vector<double>> coords;
            coords.reserve(drawPoints.size());
            const double tRef = maxShape.tPeri;
            double wRef = 0.0;
            {
                double y[kRvLin];
                rvLinearOf(bestPoint, y);
                wRef = std::atan2(-y[2], y[1]) / kRad;
            }
            for (size_t i = 0; i < drawPoints.size(); ++i) {
                const KeplerShape sh = shapeOf(drawPoints[i]);
                const auto& rd = rvDraws[i];
                coords.push_back({sh.period, sh.ecc, wrapNear(sh.tPeri, tRef, sh.period) / sh.period, rd[rvK],
                                  rd[rvGamma], wrapNear(rd[rvOmega], wRef, 360.0)});
            }
            bestPoint = drawPoints[drawNearestMedian(coords)];
        }

        sol.nUsed = d.size();
        sol.acceptance = proposed ? double(accepted) / proposed : 0.0;
        sol.bestShape = shapeOf(bestPoint);
        sol.bestJitter = modeTarget.jitter(bestPoint);
        const LinearSolution best = solveLinear(d, &sol.bestShape, sol.bestJitter);
        const double bestRatio = modeTarget.ratio(bestPoint);
        const RvQuad rvBestQ = rvQuad(rv, sol.bestShape, modeTarget.rvJitter(bestPoint), bestRatio);
        double rvBestX[kRvLin];
        rvLinearOf(bestPoint, rvBestX);
        sol.bestX = best.x;
        sol.lnLikeMax = solveLinear(d, &maxShape, maxJitter).lnLike;
        sol.chi2 = best.chi2;
        sol.chi2NoJitter = solveLinear(d, &sol.bestShape, 0.0).chi2;
        {
            double ss = 0;
            for (int k = 0; k < d.size(); ++k) {
                const double r = d.w[k] - modelW(d, k, best.x, &sol.bestShape);
                ss += r * r;
            }
            sol.rms = std::sqrt(ss / std::max(1, d.size()));
        }
        sol.periodExceedsBaseline = sol.bestShape.period > std::max(res.baselineDays, 1.0);
        mode.rvBest[rvGamma] = rvBestX[0];
        mode.rvBest[rvK] = std::hypot(rvBestX[1], rvBestX[2]);
        mode.rvBest[rvOmega] = std::fmod(std::atan2(-rvBestX[2], rvBestX[1]) / kRad + 360.0, 360.0);
        mode.rvBest[rvJit] = modeTarget.rvJitter(bestPoint);
        mode.rvBest[rvK2] = sb2 ? bestRatio * mode.rvBest[rvK] : kNaN;
        mode.rvChi2 = rvBestQ.chi2(rvBestX);
        mode.kMax = mb.kMax;
        mode.gammaMin = mb.gammaMin;
        mode.gammaMax = mb.gammaMax;
        {
            double ss = 0;
            for (int k = 0; k < rv.size(); ++k) {
                double f1, f2;
                trueAnomalyBasis(sol.bestShape, rv.tDay[k], f1, f2);
                const double sign = rv.comp[k] >= 2 ? -bestRatio : 1.0;
                const double r = rv.v[k] - (rvBestX[0] + sign * (f1 * rvBestX[1] + f2 * rvBestX[2]));
                ss += r * r;
            }
            mode.rvRms = std::sqrt(ss / std::max(1, rv.size()));
        }

        // Astrometric significance at this orbit: only A, B, F, G are new.
        {
            const double js = res.singleJitter;
            const double chiSingle = solveLinear(d, nullptr, js).chi2;
            const double chiOrbit = solveLinear(d, &maxShape, js).chi2;
            mode.astroDeltaChi2 = std::max(0.0, chiSingle - chiOrbit);
            mode.astroPValue = chi2Survival4(mode.astroDeltaChi2);
            double jo = 0.0;
            if (cfg.fitJitter) {
                const double lnJo = goldenMax(
                    [&](double lnJ) {
                        const LinearSolution s = solveLinear(d, &maxShape, std::exp(lnJ));
                        return s.ok ? s.lnLikeProfile : kNegInf;
                    },
                    std::log(1e-4), std::log(cfg.jitterMax));
                jo = std::exp(lnJo) < 2e-4 ? 0.0 : std::exp(lnJo);
            }
            const double bicOrbit =
                -2.0 * solveLinear(d, &maxShape, jo).lnLikeProfile + (kNumLin + nJit) * lnN;
            sol.deltaBic = res.singleBic - bicOrbit;
        }

        std::array<double, kNumDrawCols> bestDraw{};
        bestDraw[dP] = sol.bestShape.period;
        bestDraw[dE] = sol.bestShape.ecc;
        bestDraw[dTp] = sol.bestShape.tPeri;
        bestDraw[dA] = best.x[kA];
        bestDraw[dB] = best.x[kB];
        bestDraw[dF] = best.x[kF];
        bestDraw[dG] = best.x[kG];
        bestDraw[dRa] = best.x[kRa];
        bestDraw[dDec] = best.x[kDec];
        bestDraw[dPlx] = best.x[kPlx];
        bestDraw[dPmRa] = best.x[kPmRa];
        bestDraw[dPmDec] = best.x[kPmDec];
        bestDraw[dJit] = sol.bestJitter;

        auto jointOf = [&](const std::array<double, kNumDrawCols>& dr, const std::map<QString, double>& q,
                           const std::array<double, kNumRvDrawCols>& rd, double m1) {
            std::map<QString, double> j;
            const double e = dr[dE], P = dr[dP], inc = q.at("inc");
            const double wAst = q.at("omega"), bigOm = q.at("big_omega");
            const double k1 = rd[rvK], k2 = rd[rvK2];
            j["k"] = k1;
            j["gamma"] = rd[rvGamma];
            j["omega_rv"] = rd[rvOmega];
            double dw = wAst - rd[rvOmega];
            dw -= 360.0 * std::round(dw / 360.0);   // (−180, 180]
            j["delta_omega"] = dw - 180.0 * std::round(dw / 180.0);
            j["big_omega_full"] = std::fmod(std::abs(dw) <= 90.0 ? bigOm : bigOm + 180.0, 360.0);
            const double a1sini = k1 * P * std::sqrt(std::max(0.0, 1.0 - e * e)) * kAuPerKmsDay / kTwoPi;
            j["a1sini"] = a1sini;
            const double si = std::sin(inc * kRad);
            const double a0Dark = std::abs(si) > 1e-6 ? a1sini / std::abs(si) * dr[dPlx] : kNaN;
            j["a0_dark"] = a0Dark;
            const double D = a0Dark > 0 ? q.at("a0") / a0Dark : kNaN;
            j["dilution"] = D;
            j["mass_function_rv"] = kRvMassFn * std::pow(1.0 - e * e, 1.5) * k1 * k1 * k1 * P;
            j["m2"] = std::isfinite(m1) && !sb2 ? companionMassFromRv(k1, P, e, inc, m1) : kNaN;
            j["k2"] = k2;
            j["mass_ratio"] = sb2 && k2 > 0 ? k1 / k2 : kNaN;
            const auto dm = sb2 ? dynamicalMasses(k1, k2, P, e, inc) : std::array<double, 2>{kNaN, kNaN};
            j["m1_dyn"] = dm[0];
            j["m2_dyn"] = dm[1];
            j["light_fraction"] = sb2 && k1 + k2 > 0 ? k1 / (k1 + k2) * (1.0 - D) : kNaN;
            j["rv_jitter"] = rd[rvJit];
            return j;
        };
        const auto bestQ = derivedQuantities(bestDraw);
        const auto bestJ = jointOf(bestDraw, bestQ, mode.rvBest, cfg.m1);

        std::map<QString, std::vector<double>> cols, jcols;
        for (size_t s = 0; s < draws.size(); ++s) {
            auto& dr = draws[s];
            dr[dTp] = wrapNear(dr[dTp], bestDraw[dTp], dr[dP]);
            const auto q = derivedQuantities(dr);
            for (const auto& [name, v] : q) {
                double val = v;
                if (name == "omega") val = wrapNear(v, bestQ.at("omega"), 360.0);
                if (name == "big_omega") val = wrapNear(v, bestQ.at("big_omega"), 180.0);
                cols[name].push_back(val);
            }
            const auto j = jointOf(dr, q, rvDraws[s], m1Draws[s]);
            for (const auto& [name, v] : j) {
                double val = v;
                if (name == "omega_rv" || name == "big_omega_full") val = wrapNear(v, bestJ.at(name), 360.0);
                if (name == "delta_omega") val = wrapNear(v, bestJ.at(name), 180.0);
                jcols[name].push_back(val);
            }
        }
        auto estimate = [](const std::vector<double>& v, double bestVal) {
            Estimate e;
            e.median = percentile(v, 0.5);
            e.lo = percentile(v, 0.15865);
            e.hi = percentile(v, 0.84135);
            e.best = bestVal;
            return e;
        };
        for (const QString& name : solutionQuantities()) sol.q[name] = estimate(cols[name], bestQ.at(name));
        for (const QString& name : jointQuantities()) mode.joint[name] = estimate(jcols[name], bestJ.at(name));
        // The RVs leave K free up to its bound: the posterior reaches it.
        mode.kAtBound = mode.joint["k"].hi >= 0.9 * mb.kMax || (sb2 && mode.joint["k2"].hi >= 0.9 * mb.kMax);

        const size_t keep = std::min<size_t>(draws.size(), std::max(0, cfg.nStoredDraws));
        for (size_t s = 0; s < keep; ++s) {
            const size_t i = s * draws.size() / keep;
            sol.draws.push_back(draws[i]);
            mode.rvDraws.push_back(rvDraws[i]);
        }
        modeOk[mi] = true;
    });
    if (cancelled()) {
        res.cancelled = true;
        return res;
    }
    setStage(4, 1);

    // Modes that converged onto the same period are one; probabilities from
    // the Laplace evidences.
    std::vector<JointMode> merged;
    for (size_t i = 0; i < modes.size(); ++i) {
        if (!modeOk[i]) continue;
        JointMode& m = modes[i];
        bool dup = false;
        for (JointMode& k : merged) {
            const Estimate& a = k.solution.q.at("period");
            const Estimate& b = m.solution.q.at("period");
            const double width = std::max(a.hi - a.lo, 1e-9);
            if (std::abs(a.median - b.median) < std::max(0.5 * width, 1e-6 * a.median)) {
                k.lnZ = logSumExp({k.lnZ, m.lnZ});
                dup = true;
                break;
            }
        }
        if (!dup) merged.push_back(std::move(m));
    }
    if (merged.empty()) {
        res.error = QStringLiteral("The sampler produced no valid draws");
        return res;
    }
    std::vector<double> lz;
    for (const auto& m : merged) lz.push_back(m.lnZ);
    const double lnZtot = logSumExp(lz);
    for (auto& m : merged) m.solution.probability = std::exp(m.lnZ - lnZtot);
    std::sort(merged.begin(), merged.end(),
              [](const JointMode& a, const JointMode& b) { return a.solution.probability > b.solution.probability; });
    for (auto& m : merged)
        if (res.modes.empty() || m.solution.probability >= cfg.minProbability) res.modes.push_back(std::move(m));
    res.nEvaluations = evals.load();
    res.ok = true;
    return res;
}

// ── Stored form ─────────────────────────────────────────────────────────────

std::vector<AstrometryFitRecord> recordsFromJointResult(const JointResult& r, const QString& starId,
                                                        const QString& rvFitId)
{
    std::vector<AstrometryFitRecord> out;
    const QString runId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const QDateTime now = QDateTime::currentDateTimeUtc();
    QJsonArray pgP, pgC;
    for (size_t i = 0; i < r.periodogramPeriod.size(); ++i) {
        pgP.append(num(r.periodogramPeriod[i]));
        pgC.append(num(r.periodogramDeltaChi2[i]));
    }
    int rank = 0;
    for (const JointMode& m : r.modes) {
        const Solution& s = m.solution;
        AstrometryFitRecord f;
        f.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        f.starId = starId;
        f.runId = runId;
        f.createdAt = now;
        f.method = QStringLiteral("rv_joint");
        f.rank = ++rank;
        f.probability = s.probability;
        f.deltaBic = s.deltaBic;
        f.chi2 = s.chi2;
        f.chi2NoJitter = s.chi2NoJitter;
        f.rms = s.rms;
        f.lnLike = s.lnLikeMax;
        f.acceptance = s.acceptance;
        f.nUsed = s.nUsed;
        f.periodExceedsBaseline = s.periodExceedsBaseline;
        f.config = r.config.toJson();
        f.q = s.q;

        QJsonArray draws, rvDraws;
        for (const auto& d : s.draws) draws.append(arr(d, kNumDrawCols));
        for (const auto& d : m.rvDraws) rvDraws.append(arr(d, kNumRvDrawCols));
        QJsonObject quantities;
        for (const auto& [name, e] : m.joint)
            quantities[name] = QJsonObject{{"median", num(e.median)}, {"lo", num(e.lo)}, {"hi", num(e.hi)},
                                           {"best", num(e.best)}};
        const QJsonObject joint{
            {"rv_fit_id", rvFitId},
            {"n_rv", r.nRv},
            {"n_rv_secondary", r.nRvSecondary},
            {"rv_baseline_days", num(r.rvBaselineDays)},
            {"searched", r.config.search},
            {"rv_weight", r.config.rvWeight},
            {"start", QJsonObject{{"period", num(r.start.period)}, {"e_period", num(r.start.ePeriod)},
                                  {"ecc", num(r.start.ecc)}, {"t_peri_rel", num(r.start.tPeri)}}},
            {"rv_best", arr(m.rvBest, kNumRvDrawCols)},
            {"rv_draw_columns", QJsonArray{"gamma", "k", "omega", "jitter", "k2"}},
            {"rv_draws", rvDraws},
            {"rv_chi2", num(m.rvChi2)},
            {"rv_rms", num(m.rvRms)},
            {"astro_delta_chi2", num(m.astroDeltaChi2)},
            {"astro_p_value", num(m.astroPValue)},
            {"k_max", num(m.kMax)},
            {"gamma_min", num(m.gammaMin)},
            {"gamma_max", num(m.gammaMax)},
            {"k_at_bound", m.kAtBound},
            {"scan_eccentric", r.scanEccentric},
            {"quantities", quantities},
        };
        f.results = QJsonObject{
            {"best", QJsonObject{{"period", num(s.bestShape.period)},
                                 {"ecc", num(s.bestShape.ecc)},
                                 {"t_peri_rel", num(s.bestShape.tPeri)},
                                 {"x", arr(s.bestX, kNumLin)},
                                 {"jitter", num(s.bestJitter)}}},
            {"draw_columns", QJsonArray{"period", "ecc", "t_peri_rel", "A", "B", "F", "G", "dra", "ddec",
                                        "parallax", "pmra", "pmdec", "jitter"}},
            {"draws", draws},
            {"single_star", QJsonObject{{"x", arr(r.single.x, kNumSingle)},
                                        {"chi2", num(r.single.chi2)},
                                        {"jitter", num(r.singleJitter)},
                                        {"bic", num(r.singleBic)}}},
            {"baseline_days", num(r.baselineDays)},
            {"periodogram", QJsonObject{{"period", pgP}, {"delta_chi2", pgC}}},
            {"n_solutions", static_cast<int>(r.modes.size())},
            {"rv_joint", joint},
        };
        out.push_back(std::move(f));
    }
    return out;
}

bool isJointRecord(const AstrometryFitRecord& f)
{
    return f.method == QLatin1String("rv_joint");
}

std::map<QString, Estimate> jointQuantitiesOf(const AstrometryFitRecord& f)
{
    std::map<QString, Estimate> out;
    const QJsonObject q = f.results.value("rv_joint").toObject().value("quantities").toObject();
    for (auto it = q.begin(); it != q.end(); ++it) {
        const QJsonObject o = it.value().toObject();
        out[it.key()] = Estimate{numOf(o.value("median")), numOf(o.value("lo")), numOf(o.value("hi")),
                                 numOf(o.value("best"))};
    }
    return out;
}

std::array<double, kNumRvDrawCols> jointRvBest(const AstrometryFitRecord& f)
{
    std::array<double, kNumRvDrawCols> b;
    b.fill(kNaN);
    const QJsonArray a = f.results.value("rv_joint").toObject().value("rv_best").toArray();
    for (int i = 0; i < kNumRvDrawCols && i < a.size(); ++i) b[i] = numOf(a.at(i));
    return b;
}

}  // namespace astra::astrometry
