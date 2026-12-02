#include "astrometry/AstrometricModel.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace astra::astrometry {

namespace {
constexpr double kDeg = M_PI / 180.0;
constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

double wrap360(double a)
{
    a = std::fmod(a, 360.0);
    return a < 0 ? a + 360.0 : a;
}

/// Design row of transit k; returns the number of columns filled.
int designRow(const ModelData& d, int k, const KeplerShape* orbit, double* r)
{
    const double s = d.sinT[k], c = d.cosT[k], t = d.tYr[k];
    r[kRa] = s;
    r[kDec] = c;
    r[kPlx] = d.pf[k];
    r[kPmRa] = t * s;
    r[kPmDec] = t * c;
    r[kColour] = d.cf[k];
    if (!orbit) return kNumSingle;
    double X, Y;
    keplerXY(*orbit, d.tDay[k], X, Y);
    r[kA] = X * c;
    r[kB] = X * s;
    r[kF] = Y * c;
    r[kG] = Y * s;
    return kNumLin;
}
}  // namespace

Campbell campbellFromThieleInnes(double A, double B, double F, double G)
{
    Campbell c;
    const double u = 0.5 * (A * A + B * B + F * F + G * G);
    const double v = A * G - B * F;   // = a0² cos i
    c.a0 = std::sqrt(u + std::sqrt(std::max(0.0, (u + v) * (u - v))));
    if (c.a0 <= 0.0) return c;
    c.inc = std::acos(std::clamp(v / (c.a0 * c.a0), -1.0, 1.0)) / kDeg;
    const double sum = std::atan2(B - F, A + G);    // ω + Ω
    const double diff = std::atan2(-B - F, A - G);  // ω − Ω
    double omega = 0.5 * (sum + diff) / kDeg;
    double bigOmega = 0.5 * (sum - diff) / kDeg;
    // Astrometry alone cannot tell (ω, Ω) from (ω+180°, Ω+180°): keep Ω in [0, 180).
    bigOmega = wrap360(bigOmega);
    if (bigOmega >= 180.0) {
        bigOmega -= 180.0;
        omega += 180.0;
    }
    c.omega = wrap360(omega);
    c.bigOmega = bigOmega;
    return c;
}

std::array<double, 4> thieleInnesFromCampbell(const Campbell& c)
{
    const double cw = std::cos(c.omega * kDeg), sw = std::sin(c.omega * kDeg);
    const double cW = std::cos(c.bigOmega * kDeg), sW = std::sin(c.bigOmega * kDeg);
    const double ci = std::cos(c.inc * kDeg);
    return {c.a0 * (cw * cW - sw * sW * ci), c.a0 * (cw * sW + sw * cW * ci),
            -c.a0 * (sw * cW + cw * sW * ci), -c.a0 * (sw * sW - cw * cW * ci)};
}

double eccentricAnomaly(double M, double e)
{
    M = std::remainder(M, 2.0 * M_PI);
    double E = e < 0.8 ? M : (M >= 0 ? M_PI : -M_PI);
    for (int it = 0; it < 50; ++it) {
        const double f = E - e * std::sin(E) - M;
        const double fp = 1.0 - e * std::cos(E);
        const double dE = f / fp;
        E -= dE;
        if (std::abs(dE) < 1e-12) break;
    }
    return E;
}

void keplerXY(const KeplerShape& k, double tDay, double& X, double& Y)
{
    const double M = 2.0 * M_PI * (tDay - k.tPeri) / k.period;
    const double E = eccentricAnomaly(M, k.ecc);
    X = std::cos(E) - k.ecc;
    Y = std::sqrt(std::max(0.0, 1.0 - k.ecc * k.ecc)) * std::sin(E);
}

ModelData ModelData::from(const EpochAstrometry& ea, bool activeOnly)
{
    ModelData d;
    for (int i = 0; i < static_cast<int>(ea.transits.size()); ++i) {
        const Transit& t = ea.transits[i];
        if (activeOnly && !t.active) continue;
        if (!std::isfinite(t.w) || !std::isfinite(t.wErr) || t.wErr <= 0) continue;
        d.tDay.push_back(t.tDay());
        d.tYr.push_back(t.tYear());
        d.w.push_back(t.w);
        d.err.push_back(t.wErr);
        d.sinT.push_back(std::sin(t.scanAngleDeg * kDeg));
        d.cosT.push_back(std::cos(t.scanAngleDeg * kDeg));
        d.pf.push_back(t.parallaxFactor);
        d.cf.push_back(t.colourFactor);
        d.index.push_back(i);
    }
    return d;
}

LinearSolution solveLinear(const ModelData& d, const KeplerShape* orbit, double jitter)
{
    LinearSolution s;
    const int n = orbit ? kNumLin : kNumSingle;
    s.nPar = n;
    double N[kNumLin][kNumLin] = {};
    double b[kNumLin] = {};
    double yy = 0.0, lnNorm = 0.0;
    double r[kNumLin];
    const double j2 = jitter * jitter;
    for (int k = 0; k < d.size(); ++k) {
        designRow(d, k, orbit, r);
        const double var = d.err[k] * d.err[k] + j2;
        const double wk = 1.0 / var;
        lnNorm += std::log(2.0 * M_PI * var);
        const double y = d.w[k];
        yy += wk * y * y;
        for (int i = 0; i < n; ++i) {
            const double ri = wk * r[i];
            b[i] += ri * y;
            for (int j = 0; j <= i; ++j) N[i][j] += ri * r[j];
        }
    }
    N[kColour][kColour] += 1.0 / (kColourPriorSigma * kColourPriorSigma);

    // Cholesky N = L Lᵀ (lower triangle of N holds the data).
    double L[kNumLin][kNumLin] = {};
    double logDet = 0.0;
    for (int i = 0; i < n; ++i) {
        for (int j = 0; j <= i; ++j) {
            double sum = N[i][j];
            for (int m = 0; m < j; ++m) sum -= L[i][m] * L[j][m];
            if (i == j) {
                if (!(sum > 0.0)) return s;   // singular: too few transits / degenerate orbit
                L[i][i] = std::sqrt(sum);
                logDet += 2.0 * std::log(L[i][i]);
            } else {
                L[i][j] = sum / L[j][j];
            }
        }
    }
    double z[kNumLin];
    for (int i = 0; i < n; ++i) {
        double sum = b[i];
        for (int m = 0; m < i; ++m) sum -= L[i][m] * z[m];
        z[i] = sum / L[i][i];
    }
    double zz = 0.0;
    for (int i = 0; i < n; ++i) zz += z[i] * z[i];
    for (int i = n - 1; i >= 0; --i) {
        double sum = z[i];
        for (int m = i + 1; m < n; ++m) sum -= L[m][i] * s.x[m];
        s.x[i] = sum / L[i][i];
    }
    // Covariance = N⁻¹ = L⁻ᵀ L⁻¹.
    double Linv[kNumLin][kNumLin] = {};
    for (int i = 0; i < n; ++i) {
        Linv[i][i] = 1.0 / L[i][i];
        for (int j = i + 1; j < n; ++j) {
            double sum = 0.0;
            for (int m = i; m < j; ++m) sum -= L[j][m] * Linv[m][i];
            Linv[j][i] = sum / L[j][j];
        }
    }
    for (int i = 0; i < n; ++i)
        for (int j = 0; j < n; ++j) {
            double sum = 0.0;
            for (int m = std::max(i, j); m < n; ++m) sum += Linv[m][i] * Linv[m][j];
            s.cov[i * kNumLin + j] = sum;
        }
    for (int i = 0; i < n; ++i)
        for (int j = 0; j <= i; ++j) s.chol[i * kNumLin + j] = L[i][j];

    s.chi2 = std::max(0.0, yy - zz);
    s.lnLike = -0.5 * s.chi2 - 0.5 * lnNorm - 0.5 * logDet;
    s.lnLikeProfile = -0.5 * s.chi2 - 0.5 * lnNorm;
    s.ok = true;
    return s;
}

double modelW(const ModelData& d, int k, const std::array<double, kNumLin>& x, const KeplerShape* orbit)
{
    double r[kNumLin];
    const int n = designRow(d, k, orbit, r);
    double w = 0.0;
    for (int i = 0; i < n; ++i) w += r[i] * x[i];
    return w;
}

double orbitW(const ModelData& d, int k, const std::array<double, kNumLin>& x, const KeplerShape& orbit)
{
    double X, Y;
    keplerXY(orbit, d.tDay[k], X, Y);
    return (x[kB] * X + x[kG] * Y) * d.sinT[k] + (x[kA] * X + x[kF] * Y) * d.cosT[k];
}

void orbitOffset(const std::array<double, kNumLin>& x, const KeplerShape& orbit, double tDay,
                 double& dRaStar, double& dDec)
{
    double X, Y;
    keplerXY(orbit, tDay, X, Y);
    dRaStar = x[kB] * X + x[kG] * Y;
    dDec = x[kA] * X + x[kF] * Y;
}

double NormalPoint::corr() const
{
    const double den = std::sqrt(varRa * varDec);
    return den > 0 ? covRaDec / den : kNaN;
}

void NormalPoint::ellipse(double& major, double& minor, double& paDeg) const
{
    const double tr = varRa + varDec;
    const double det = varRa * varDec - covRaDec * covRaDec;
    const double disc = std::sqrt(std::max(0.0, tr * tr / 4.0 - det));
    const double l1 = tr / 2.0 + disc, l2 = std::max(0.0, tr / 2.0 - disc);
    major = std::sqrt(l1);
    minor = std::sqrt(l2);
    // Eigenvector of l1 in (Δα*, Δδ); PA from +Δδ (north) towards +Δα* (east).
    double ex = covRaDec, ey = l1 - varRa;
    if (std::abs(ex) < 1e-300 && std::abs(ey) < 1e-300) {
        ex = varRa >= varDec ? 1.0 : 0.0;
        ey = varRa >= varDec ? 0.0 : 1.0;
    }
    paDeg = std::atan2(ex, ey) / kDeg;
}

std::vector<NormalPoint> normalPoints(const ModelData& d, const std::array<double, kNumLin>& x,
                                      const KeplerShape* orbit, double jitter, double windowDays,
                                      double maxAxisRatio)
{
    std::vector<NormalPoint> out;
    const int n = d.size();
    int start = 0;
    const double j2 = jitter * jitter;
    while (start < n) {
        int end = start + 1;
        while (end < n && d.tDay[end] - d.tDay[start] <= windowDays) ++end;

        NormalPoint p;
        p.nTransits = end - start;
        double sw = 0.0;
        for (int k = start; k < end; ++k) {
            const double wk = 1.0 / (d.err[k] * d.err[k] + j2);
            sw += wk;
            p.tDay += wk * d.tDay[k];
        }
        p.tDay /= sw;
        double orbRa = 0.0, orbDec = 0.0;
        if (orbit) orbitOffset(x, *orbit, p.tDay, orbRa, orbDec);

        // Orbital signal along scan, moved to the group's mean time.
        double M00 = 0, M01 = 0, M11 = 0, v0 = 0, v1 = 0;
        double minA = 1e9, maxA = -1e9, sRes = 0, sinM = 0, cosM = 0;
        for (int k = start; k < end; ++k) {
            const double wk = 1.0 / (d.err[k] * d.err[k] + j2);
            std::array<double, kNumLin> single = x;
            for (int i = kA; i < kNumLin; ++i) single[i] = 0.0;
            double sig = d.w[k] - modelW(d, k, single, nullptr);
            if (orbit) {
                const double orbHere = orbitW(d, k, x, *orbit);
                const double orbMean = orbRa * d.sinT[k] + orbDec * d.cosT[k];
                sig -= orbHere - orbMean;
            }
            const double s = d.sinT[k], c = d.cosT[k];
            M00 += wk * s * s;
            M01 += wk * s * c;
            M11 += wk * c * c;
            v0 += wk * s * sig;
            v1 += wk * c * sig;
            // Scan direction is an axis: fold θ and θ+180° together.
            double a = std::fmod(std::atan2(s, c) / kDeg + 360.0, 180.0);
            minA = std::min(minA, a);
            maxA = std::max(maxA, a);
            sRes += wk * (sig - (orbRa * s + orbDec * c));
            sinM += wk * std::sin(2 * std::atan2(s, c));
            cosM += wk * std::cos(2 * std::atan2(s, c));
        }
        p.scanSpreadDeg = std::min(maxA - minA, 180.0 - (maxA - minA));
        const double det = M00 * M11 - M01 * M01;
        const double tr = M00 + M11;
        const double disc = std::sqrt(std::max(0.0, tr * tr / 4.0 - det));
        const double lMax = tr / 2.0 + disc, lMin = tr / 2.0 - disc;
        const bool well = p.nTransits >= 2 && lMin > 0 && std::sqrt(lMax / lMin) <= maxAxisRatio;
        if (well) {
            p.varRa = M11 / det;
            p.varDec = M00 / det;
            p.covRaDec = -M01 / det;
            p.ra = p.varRa * v0 + p.covRaDec * v1;
            p.dec = p.covRaDec * v0 + p.varDec * v1;
            p.twoDimensional = true;
        } else {
            // 1-D: the model position, moved along the mean scan direction by
            // the weighted mean residual; only that direction is constrained.
            const double th = 0.5 * std::atan2(sinM, cosM);
            const double s = std::sin(th), c = std::cos(th);
            const double off = sRes / sw;
            const double var = 1.0 / sw;
            p.ra = orbRa + off * s;
            p.dec = orbDec + off * c;
            p.varRa = var * s * s;
            p.varDec = var * c * c;
            p.covRaDec = var * s * c;
            p.twoDimensional = false;
        }
        out.push_back(p);
        start = end;
    }
    return out;
}

double defaultVisitWindow(const KeplerShape* orbit)
{
    if (!orbit || !(orbit->period > 0)) return 4.0;
    return std::clamp(orbit->period / 10.0, 4.0, 120.0);
}

double massFunction(double a0, double parallax, double periodDays)
{
    if (!(parallax > 0) || !(periodDays > 0)) return kNaN;
    const double aAu = a0 / parallax;
    const double pYr = periodDays / kDaysPerJulianYear;
    return aAu * aAu * aAu / (pYr * pYr);
}

double darkCompanionMass(double f, double m1)
{
    // Solve M2³ / (M1 + M2)² = f for M2 by Newton iteration (monotonic in M2).
    if (!(f > 0) || !(m1 > 0)) return kNaN;
    double m2 = std::max(std::cbrt(f * m1 * m1), f);
    for (int it = 0; it < 100; ++it) {
        const double s = m1 + m2;
        const double g = m2 * m2 * m2 / (s * s) - f;
        const double gp = (3 * m2 * m2 * s - 2 * m2 * m2 * m2) / (s * s * s);
        const double step = g / gp;
        m2 = std::max(m2 - step, 1e-6);
        if (std::abs(step) < 1e-10 * m2) break;
    }
    return m2;
}

}  // namespace astra::astrometry
