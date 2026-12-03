#include "astrometry/AstrometryMCMC.h"

#include <QJsonArray>

#include <algorithm>
#include <cmath>
#include <limits>
#include <mutex>
#include <numeric>
#include <random>
#include <thread>

namespace astra::astrometry {

namespace {

constexpr double kNegInf = -std::numeric_limits<double>::infinity();
constexpr double kTwoPi = 2.0 * M_PI;

int threadCount(int requested)
{
    const int hw = static_cast<int>(std::max(1u, std::thread::hardware_concurrency()));
    return requested > 0 ? std::min(requested, hw) : hw;
}

/// Run body(i) for i in [0, n) on `threads` threads.
template <class F>
void parallelFor(long long n, int threads, F&& body)
{
    threads = static_cast<int>(std::min<long long>(threads, std::max<long long>(1, n)));
    if (threads <= 1) {
        for (long long i = 0; i < n; ++i) body(i, 0);
        return;
    }
    std::atomic<long long> next{0};
    std::vector<std::thread> pool;
    for (int t = 0; t < threads; ++t)
        pool.emplace_back([&, t] {
            for (;;) {
                const long long start = next.fetch_add(256);
                if (start >= n) break;
                const long long end = std::min(n, start + 256);
                for (long long i = start; i < end; ++i) body(i, t);
            }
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

/// Sampler coordinates: lnP, h = √e cos M0, k = √e sin M0, ln jitter.
struct Point {
    double lnP, h, k, lnJ;
};

KeplerShape shapeOf(const Point& p)
{
    KeplerShape s;
    s.period = std::exp(p.lnP);
    s.ecc = p.h * p.h + p.k * p.k;
    const double M0 = std::atan2(p.k, p.h);   // mean anomaly at J2017.5
    s.tPeri = -M0 / kTwoPi * s.period;
    return s;
}

struct Target {
    const ModelData& d;
    const McmcConfig& cfg;
    double lnPmin, lnPmax, lnJmin, lnJmax;

    bool inPrior(const Point& p) const
    {
        if (p.lnP < lnPmin || p.lnP > lnPmax) return false;
        if (p.h * p.h + p.k * p.k >= cfg.eccMax) return false;
        if (cfg.fitJitter && (p.lnJ < lnJmin || p.lnJ > lnJmax)) return false;
        return true;
    }
    double jitter(const Point& p) const { return cfg.fitJitter ? std::exp(p.lnJ) : 0.0; }
    double lnPost(const Point& p) const
    {
        if (!inPrior(p)) return kNegInf;
        const KeplerShape s = shapeOf(p);
        const LinearSolution sol = solveLinear(d, &s, jitter(p));
        return sol.ok ? sol.lnLike : kNegInf;
    }
};

double percentile(std::vector<double> v, double q)
{
    if (v.empty()) return std::numeric_limits<double>::quiet_NaN();
    std::sort(v.begin(), v.end());
    const double pos = q * (v.size() - 1);
    const size_t i = static_cast<size_t>(pos);
    const double f = pos - i;
    return i + 1 < v.size() ? v[i] * (1 - f) + v[i + 1] * f : v[i];
}

double wrapNear(double v, double ref, double period)
{
    return v - period * std::round((v - ref) / period);
}

}  // namespace

// ── Configuration ────────────────────────────────────────────────────────────

QJsonObject McmcConfig::toJson() const
{
    return QJsonObject{{"period_min", periodMin},     {"period_max", periodMax},
                       {"ecc_max", eccMax},           {"fit_jitter", fitJitter},
                       {"jitter_min", jitterMin},     {"jitter_max", jitterMax},
                       {"oversampling", oversampling}, {"n_prior_samples", nPriorSamples},
                       {"n_walkers", nWalkers},       {"n_burn", nBurn},
                       {"n_steps", nSteps},           {"max_solutions", maxSolutions},
                       {"min_probability", minProbability}, {"seed", QString::number(seed)}};
}

McmcConfig McmcConfig::fromJson(const QJsonObject& o)
{
    McmcConfig c;
    c.periodMin = o.value("period_min").toDouble(c.periodMin);
    c.periodMax = o.value("period_max").toDouble(c.periodMax);
    c.eccMax = o.value("ecc_max").toDouble(c.eccMax);
    c.fitJitter = o.value("fit_jitter").toBool(c.fitJitter);
    c.jitterMin = o.value("jitter_min").toDouble(c.jitterMin);
    c.jitterMax = o.value("jitter_max").toDouble(c.jitterMax);
    c.oversampling = o.value("oversampling").toDouble(c.oversampling);
    c.nPriorSamples = o.value("n_prior_samples").toInt(c.nPriorSamples);
    c.nWalkers = o.value("n_walkers").toInt(c.nWalkers);
    c.nBurn = o.value("n_burn").toInt(c.nBurn);
    c.nSteps = o.value("n_steps").toInt(c.nSteps);
    c.maxSolutions = o.value("max_solutions").toInt(c.maxSolutions);
    c.minProbability = o.value("min_probability").toDouble(c.minProbability);
    if (o.contains("seed")) c.seed = o.value("seed").toString().toULongLong();
    return c;
}

const QStringList& solutionQuantities()
{
    static const QStringList q = {"period", "ecc", "t_peri", "a0", "inc", "omega", "big_omega",
                                  "ti_a", "ti_b", "ti_f", "ti_g", "parallax", "pmra", "pmdec",
                                  "dra", "ddec", "jitter", "mass_function"};
    return q;
}

QString quantityUnit(const QString& q)
{
    static const std::map<QString, QString> u = {
        {"period", "d"}, {"ecc", ""}, {"t_peri", "BJD (TCB)"}, {"a0", "mas"}, {"inc", "deg"},
        {"omega", "deg"}, {"big_omega", "deg"}, {"ti_a", "mas"}, {"ti_b", "mas"}, {"ti_f", "mas"},
        {"ti_g", "mas"}, {"parallax", "mas"}, {"pmra", "mas/yr"}, {"pmdec", "mas/yr"},
        {"dra", "mas"}, {"ddec", "mas"}, {"jitter", "mas"}, {"mass_function", "M☉"}};
    const auto it = u.find(q);
    return it == u.end() ? QString() : it->second;
}

QString quantityLabel(const QString& q)
{
    static const std::map<QString, QString> l = {
        {"period", "P"}, {"ecc", "e"}, {"t_peri", "T_p"}, {"a0", "a₀"}, {"inc", "i"},
        {"omega", "ω"}, {"big_omega", "Ω"}, {"ti_a", "A"}, {"ti_b", "B"}, {"ti_f", "F"},
        {"ti_g", "G"}, {"parallax", "ϖ"}, {"pmra", "μα*"}, {"pmdec", "μδ"}, {"dra", "Δα*"},
        {"ddec", "Δδ"}, {"jitter", "σ_jit"}, {"mass_function", "f(M)"}};
    const auto it = l.find(q);
    return it == l.end() ? q : it->second;
}

std::map<QString, double> derivedQuantities(const std::array<double, kNumDrawCols>& d)
{
    std::map<QString, double> m;
    const Campbell c = campbellFromThieleInnes(d[dA], d[dB], d[dF], d[dG]);
    m["period"] = d[dP];
    m["ecc"] = d[dE];
    m["t_peri"] = d[dTp] + kJdJ2017_5;
    m["a0"] = c.a0;
    m["inc"] = c.inc;
    m["omega"] = c.omega;
    m["big_omega"] = c.bigOmega;
    m["ti_a"] = d[dA];
    m["ti_b"] = d[dB];
    m["ti_f"] = d[dF];
    m["ti_g"] = d[dG];
    m["parallax"] = d[dPlx];
    m["pmra"] = d[dPmRa];
    m["pmdec"] = d[dPmDec];
    m["dra"] = d[dRa];
    m["ddec"] = d[dDec];
    m["jitter"] = d[dJit];
    m["mass_function"] = massFunction(c.a0, d[dPlx], d[dP]);
    return m;
}

double singleStarJitter(const ModelData& data, double jitterMax)
{
    auto f = [&](double lnJ) {
        const LinearSolution s = solveLinear(data, nullptr, std::exp(lnJ));
        return s.ok ? s.lnLike : kNegInf;
    };
    double a = std::log(1e-4), b = std::log(jitterMax);
    const double g = 0.5 * (std::sqrt(5.0) - 1.0);
    double c = b - g * (b - a), d = a + g * (b - a);
    double fc = f(c), fd = f(d);
    for (int it = 0; it < 80; ++it) {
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
    const double j = std::exp(0.5 * (a + b));
    return j < 2e-4 ? 0.0 : j;
}

// ── The run ──────────────────────────────────────────────────────────────────

McmcResult runAstrometryMcmc(const ModelData& d, McmcConfig cfg, McmcProgress* progress)
{
    McmcResult res;
    res.nUsed = d.size();
    res.baselineDays = d.baselineDays();
    const double T = std::max(res.baselineDays, 1.0);
    if (cfg.periodMax <= 0) cfg.periodMax = std::max(2000.0, 4.0 * T);
    cfg.periodMin = std::max(cfg.periodMin, 0.05);
    cfg.eccMax = std::clamp(cfg.eccMax, 0.0, 0.99);
    cfg.nWalkers = std::max(8, cfg.nWalkers + (cfg.nWalkers % 2));
    res.config = cfg;
    if (d.size() < kNumLin + 3) {
        res.error = QStringLiteral("Too few transits (%1) for an orbit with %2 linear parameters")
                        .arg(d.size())
                        .arg(kNumLin);
        return res;
    }
    if (cfg.periodMax <= cfg.periodMin) {
        res.error = QStringLiteral("The period range is empty");
        return res;
    }
    const int threads = threadCount(cfg.maxThreads);
    auto cancelled = [&] { return progress && progress->cancel.load(); };
    auto setStage = [&](int s, long long total) {
        if (!progress) return;
        progress->stage = s;
        progress->done = 0;
        progress->total = total;
    };
    std::atomic<long long> evals{0};

    res.single = solveLinear(d, nullptr, 0.0);
    if (!res.single.ok) {
        res.error = QStringLiteral("The single-star model is singular for these transits");
        return res;
    }
    res.singleChi2 = res.single.chi2;
    res.singleJitter = singleStarJitter(d, cfg.jitterMax);
    const int nJit = cfg.fitJitter ? 1 : 0;
    const double lnN = std::log(static_cast<double>(d.size()));
    res.singleBic = -2.0 * solveLinear(d, nullptr, cfg.fitJitter ? res.singleJitter : 0.0).lnLikeProfile
                    + (kNumSingle + nJit) * lnN;

    // ── 1. Circular-orbit periodogram ───────────────────────────────────────
    const double fMin = 1.0 / cfg.periodMax, fMax = 1.0 / cfg.periodMin;
    const double df = 1.0 / (cfg.oversampling * T);
    const long long nFreq = std::min<long long>(4'000'000, static_cast<long long>((fMax - fMin) / df) + 1);
    std::vector<double> pgChi2(nFreq);
    setStage(1, nFreq);
    // A smooth jitter keeps a few bad transits from dominating the peak heights.
    const double pgJitter = cfg.fitJitter ? res.singleJitter * 0.5 : 0.0;
    parallelFor(nFreq, threads, [&](long long i, int) {
        if (cancelled()) return;
        KeplerShape s{1.0 / (fMin + i * df), 0.0, 0.0};
        const LinearSolution sol = solveLinear(d, &s, pgJitter);
        pgChi2[i] = sol.ok ? sol.chi2 : std::numeric_limits<double>::infinity();
        if (progress) ++progress->done;
    });
    evals += nFreq;
    if (cancelled()) {
        res.cancelled = true;
        return res;
    }
    const double chi2Ref = solveLinear(d, nullptr, pgJitter).chi2;
    {
        // Downsample for storage: keep the deepest χ² per log-period bin.
        const int bins = 1500;
        const double l0 = std::log(cfg.periodMin), l1 = std::log(cfg.periodMax);
        std::vector<double> best(bins, std::numeric_limits<double>::infinity());
        for (long long i = 0; i < nFreq; ++i) {
            const double lp = -std::log(fMin + i * df);
            const int b = std::clamp(static_cast<int>((lp - l0) / (l1 - l0) * bins), 0, bins - 1);
            best[b] = std::min(best[b], pgChi2[i]);
        }
        for (int b = 0; b < bins; ++b)
            if (std::isfinite(best[b])) {
                res.periodogramPeriod.push_back(std::exp(l0 + (b + 0.5) / bins * (l1 - l0)));
                res.periodogramDeltaChi2.push_back(chi2Ref - best[b]);
            }
    }
    // Peaks: local minima of χ², best first, distinct by > 3 frequency steps.
    struct Peak { double period; double chi2; };
    std::vector<Peak> peaks;
    for (long long i = 0; i < nFreq; ++i) {
        const bool left = i == 0 || pgChi2[i] <= pgChi2[i - 1];
        const bool right = i == nFreq - 1 || pgChi2[i] <= pgChi2[i + 1];
        if (left && right && std::isfinite(pgChi2[i])) peaks.push_back({1.0 / (fMin + i * df), pgChi2[i]});
    }
    std::sort(peaks.begin(), peaks.end(), [](const Peak& a, const Peak& b) { return a.chi2 < b.chi2; });
    if (peaks.size() > 30) peaks.resize(30);

    // ── 2. Importance sampling over the whole prior ─────────────────────────
    const Target target{d, cfg, std::log(cfg.periodMin), std::log(cfg.periodMax),
                        std::log(cfg.jitterMin), std::log(cfg.jitterMax)};
    const double lnRange = target.lnPmax - target.lnPmin;
    struct Sample { Point p; double lnL; double lnW; };
    const int nS = std::max(1000, cfg.nPriorSamples);
    std::vector<Sample> samples(nS);
    std::vector<double> peakSigma;
    for (const Peak& pk : peaks) peakSigma.push_back(std::clamp(0.5 * pk.period / T, 1e-5, 0.3));
    setStage(2, nS);
    parallelFor(nS, threads, [&](long long i, int) {
        if (cancelled()) return;
        std::mt19937_64 rng(cfg.seed * 0x9E3779B97F4A7C15ULL + static_cast<quint64>(i) * 7919ULL + 17);
        std::uniform_real_distribution<double> U(0.0, 1.0);
        std::normal_distribution<double> N01;
        Sample s;
        if (!peaks.empty() && U(rng) < 0.5) {
            const int k = std::min(static_cast<int>(U(rng) * peaks.size()), static_cast<int>(peaks.size()) - 1);
            s.p.lnP = std::log(peaks[k].period) + peakSigma[k] * N01(rng);
        } else {
            s.p.lnP = target.lnPmin + lnRange * U(rng);
        }
        const double e = cfg.eccMax * U(rng);
        const double M0 = kTwoPi * U(rng);
        s.p.h = std::sqrt(e) * std::cos(M0);
        s.p.k = std::sqrt(e) * std::sin(M0);
        s.p.lnJ = target.lnJmin + (target.lnJmax - target.lnJmin) * U(rng);
        s.lnL = target.lnPost(s.p);
        // Proposal density in lnP (the e, M0, lnJ parts equal the prior).
        double q = peaks.empty() ? 1.0 / lnRange : 0.5 / lnRange;
        if (!peaks.empty())
            for (size_t m = 0; m < peaks.size(); ++m) {
                const double z = (s.p.lnP - std::log(peaks[m].period)) / peakSigma[m];
                q += 0.5 / peaks.size() * std::exp(-0.5 * z * z) / (peakSigma[m] * std::sqrt(kTwoPi));
            }
        const bool inside = s.p.lnP >= target.lnPmin && s.p.lnP <= target.lnPmax;
        s.lnW = inside ? s.lnL + std::log(1.0 / lnRange) - std::log(q) : kNegInf;
        samples[i] = s;
        if (progress) ++progress->done;
    });
    evals += nS;
    if (cancelled()) {
        res.cancelled = true;
        return res;
    }

    // Modes in ln P, built greedily from the heaviest samples.
    std::vector<int> order(nS);
    std::iota(order.begin(), order.end(), 0);
    std::sort(order.begin(), order.end(), [&](int a, int b) { return samples[a].lnW > samples[b].lnW; });
    const double lnWmax = samples[order.front()].lnW;
    if (!std::isfinite(lnWmax)) {
        res.error = QStringLiteral("No orbit in the prior range fits the data");
        return res;
    }
    struct Mode { double lnP; double tol; std::vector<int> members; double lnZ = kNegInf; };
    std::vector<Mode> modes;
    std::vector<double> allW;
    allW.reserve(nS);
    for (const Sample& s : samples) allW.push_back(s.lnW);
    const double lnZtot = logSumExp(allW);
    for (int idx : order) {
        const Sample& s = samples[idx];
        if (!(s.lnW > lnWmax - 40.0)) break;
        Mode* home = nullptr;
        for (Mode& m : modes)
            if (std::abs(s.p.lnP - m.lnP) < m.tol) {
                home = &m;
                break;
            }
        if (!home) {
            if (modes.size() >= 200) continue;
            const double P = std::exp(s.p.lnP);
            modes.push_back({s.p.lnP, std::clamp(1.5 * P / T, 0.002, 0.5), {}, kNegInf});
            home = &modes.back();
        }
        home->members.push_back(idx);
    }
    // Samples below the cut still carry evidence: attach them to the nearest mode.
    std::vector<std::vector<double>> modeW(modes.size());
    for (int i = 0; i < nS; ++i) {
        if (!std::isfinite(samples[i].lnW)) continue;
        int best = -1;
        double bestDist = 1e300;
        for (size_t m = 0; m < modes.size(); ++m) {
            const double dist = std::abs(samples[i].p.lnP - modes[m].lnP) / modes[m].tol;
            if (dist < bestDist) {
                bestDist = dist;
                best = static_cast<int>(m);
            }
        }
        if (best >= 0 && bestDist < 1.0) modeW[best].push_back(samples[i].lnW);
    }
    for (size_t m = 0; m < modes.size(); ++m) modes[m].lnZ = logSumExp(modeW[m]);
    std::sort(modes.begin(), modes.end(), [](const Mode& a, const Mode& b) { return a.lnZ > b.lnZ; });
    std::vector<Mode> kept;
    for (const Mode& m : modes) {
        const double prob = std::exp(m.lnZ - lnZtot);
        if (prob < cfg.minProbability && !kept.empty()) continue;
        if (static_cast<int>(kept.size()) >= cfg.maxSolutions) break;
        kept.push_back(m);
    }

    // ── 3. Ensemble MCMC inside each mode ───────────────────────────────────
    const int nw = cfg.nWalkers;
    const long long stepsPerMode = static_cast<long long>(cfg.nBurn + cfg.nSteps);
    setStage(3, stepsPerMode * static_cast<long long>(kept.size()));
    std::vector<Solution> sols(kept.size());
    std::mutex mu;
    const int modeThreads = std::max(1, std::min<int>(threads, static_cast<int>(kept.size())));
    const int innerThreads = std::max(1, threads / modeThreads);
    parallelFor(static_cast<long long>(kept.size()), modeThreads, [&](long long mi, int) {
        const Mode& mode = kept[mi];
        std::mt19937_64 rng(cfg.seed * 1000003ULL + static_cast<quint64>(mi) * 104729ULL + 5);
        std::uniform_real_distribution<double> U(0.0, 1.0);
        std::normal_distribution<double> N01;

        // Start: the mode's best samples, spread a little.
        std::vector<Point> walkers(nw);
        std::vector<double> lp(nw);
        const double sigLnP = std::min(mode.tol * 0.1, 0.01);
        for (int w = 0; w < nw; ++w) {
            const Sample& src = samples[mode.members[w % mode.members.size()]];
            for (int tries = 0; tries < 100; ++tries) {
                Point p = src.p;
                if (w >= static_cast<int>(mode.members.size()) || tries > 0) {
                    p.lnP += sigLnP * N01(rng);
                    p.h += 0.02 * N01(rng);
                    p.k += 0.02 * N01(rng);
                    p.lnJ += 0.1 * N01(rng);
                }
                const double v = target.lnPost(p);
                if (std::isfinite(v)) {
                    walkers[w] = p;
                    lp[w] = v;
                    break;
                }
                walkers[w] = src.p;
                lp[w] = src.lnL;
            }
        }
        const int dim = cfg.fitJitter ? 4 : 3;
        auto get = [](const Point& p, int i) { return i == 0 ? p.lnP : i == 1 ? p.h : i == 2 ? p.k : p.lnJ; };
        auto set = [](Point& p, int i, double v) {
            (i == 0 ? p.lnP : i == 1 ? p.h : i == 2 ? p.k : p.lnJ) = v;
        };
        const double a = 2.0;
        std::vector<Point> chain;
        chain.reserve(static_cast<size_t>(cfg.nSteps) * nw);
        long long accepted = 0, proposed = 0;
        std::vector<Point> prop(nw / 2);
        std::vector<double> propLp(nw / 2), zs(nw / 2);
        for (long long step = 0; step < stepsPerMode; ++step) {
            if (cancelled()) return;
            for (int half = 0; half < 2; ++half) {
                const int off = half * (nw / 2), other = (1 - half) * (nw / 2);
                for (int j = 0; j < nw / 2; ++j) {
                    const double u = U(rng);
                    const double z = std::pow((a - 1.0) * u + 1.0, 2) / a;
                    const Point& xj = walkers[other + static_cast<int>(U(rng) * (nw / 2)) % (nw / 2)];
                    Point y = walkers[off + j];
                    for (int c = 0; c < dim; ++c)
                        set(y, c, get(xj, c) + z * (get(walkers[off + j], c) - get(xj, c)));
                    prop[j] = y;
                    zs[j] = z;
                }
                if (innerThreads > 1) {
                    parallelFor(nw / 2, innerThreads, [&](long long j, int) { propLp[j] = target.lnPost(prop[j]); });
                } else {
                    for (int j = 0; j < nw / 2; ++j) propLp[j] = target.lnPost(prop[j]);
                }
                for (int j = 0; j < nw / 2; ++j) {
                    const double lnr = (dim - 1) * std::log(zs[j]) + propLp[j] - lp[off + j];
                    ++proposed;
                    if (std::isfinite(propLp[j]) && std::log(U(rng)) < lnr) {
                        walkers[off + j] = prop[j];
                        lp[off + j] = propLp[j];
                        ++accepted;
                    }
                }
            }
            if (step >= cfg.nBurn) chain.insert(chain.end(), walkers.begin(), walkers.end());
            if (progress) ++progress->done;
        }
        evals += stepsPerMode * nw;

        // ── Summaries: draw the linear parameters for a thinned chain ───────
        Solution sol;
        sol.probability = std::exp(mode.lnZ - lnZtot);
        sol.acceptance = proposed ? double(accepted) / proposed : 0.0;
        sol.nUsed = d.size();
        const size_t nDraw = std::min<size_t>(chain.size(), 4000);
        std::vector<std::array<double, kNumDrawCols>> draws;
        std::vector<Point> drawPoints;
        draws.reserve(nDraw);
        drawPoints.reserve(nDraw);
        double bestLp = kNegInf;
        Point bestPoint = chain.empty() ? walkers.front() : chain.front();
        for (size_t s = 0; s < nDraw; ++s) {
            const Point& p = chain[s * chain.size() / nDraw];
            const KeplerShape shape = shapeOf(p);
            const double jit = target.jitter(p);
            const LinearSolution ls = solveLinear(d, &shape, jit);
            if (!ls.ok) continue;
            if (ls.lnLike > bestLp) {
                bestLp = ls.lnLike;
                bestPoint = p;
            }
            // x = x̂ + L⁻ᵀ z with N = L Lᵀ.
            double z[kNumLin], x[kNumLin];
            for (int i = 0; i < kNumLin; ++i) z[i] = N01(rng);
            for (int i = kNumLin - 1; i >= 0; --i) {
                double sum = z[i];
                for (int m = i + 1; m < kNumLin; ++m) sum -= ls.chol[m * kNumLin + i] * x[m];
                x[i] = sum / ls.chol[i * kNumLin + i];
            }
            std::array<double, kNumDrawCols> dr{};
            dr[dP] = shape.period;
            dr[dE] = shape.ecc;
            dr[dTp] = shape.tPeri;
            dr[dA] = ls.x[kA] + x[kA];
            dr[dB] = ls.x[kB] + x[kB];
            dr[dF] = ls.x[kF] + x[kF];
            dr[dG] = ls.x[kG] + x[kG];
            dr[dRa] = ls.x[kRa] + x[kRa];
            dr[dDec] = ls.x[kDec] + x[kDec];
            dr[dPlx] = ls.x[kPlx] + x[kPlx];
            dr[dPmRa] = ls.x[kPmRa] + x[kPmRa];
            dr[dPmDec] = ls.x[kPmDec] + x[kPmDec];
            dr[dJit] = jit;
            draws.push_back(dr);
            drawPoints.push_back(p);
        }
        if (draws.empty()) return;

        // The significance is that of the best orbit: the maximum posterior.
        {
            const KeplerShape maxShape = shapeOf(bestPoint);
            const LinearSolution mx = solveLinear(d, &maxShape, target.jitter(bestPoint));
            sol.lnLikeMax = mx.lnLike;
            sol.deltaBic = res.singleBic - (-2.0 * mx.lnLikeProfile + (kNumLin + 3 + nJit) * lnN);
        }
        // The orbit shown and reported: the representative draw, nearest the
        // medians of P, e and the periastron phase.
        {
            std::vector<std::vector<double>> coords;
            coords.reserve(drawPoints.size());
            const double tRef = shapeOf(bestPoint).tPeri;
            for (const Point& p : drawPoints) {
                const KeplerShape sh = shapeOf(p);
                coords.push_back({sh.period, sh.ecc, wrapNear(sh.tPeri, tRef, sh.period) / sh.period});
            }
            bestPoint = drawPoints[drawNearestMedian(coords)];
        }
        sol.bestShape = shapeOf(bestPoint);
        sol.bestJitter = target.jitter(bestPoint);
        const LinearSolution best = solveLinear(d, &sol.bestShape, sol.bestJitter);
        sol.bestX = best.x;
        sol.chi2 = best.chi2;
        sol.chi2NoJitter = solveLinear(d, &sol.bestShape, 0.0).chi2;
        double ss = 0;
        for (int k = 0; k < d.size(); ++k) {
            const double r = d.w[k] - modelW(d, k, best.x, &sol.bestShape);
            ss += r * r;
        }
        sol.rms = std::sqrt(ss / std::max(1, d.size()));
        sol.periodExceedsBaseline = sol.bestShape.period > T;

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
        const auto bestQ = derivedQuantities(bestDraw);

        // T_p and the angles are periodic: unwrap each draw next to the best value.
        std::map<QString, std::vector<double>> cols;
        for (auto& dr : draws) {
            dr[dTp] = wrapNear(dr[dTp], bestDraw[dTp], dr[dP]);
            const auto q = derivedQuantities(dr);
            for (const auto& [name, v] : q) {
                double val = v;
                if (name == "omega") val = wrapNear(v, bestQ.at("omega"), 360.0);
                if (name == "big_omega") val = wrapNear(v, bestQ.at("big_omega"), 180.0);
                cols[name].push_back(val);
            }
        }
        for (const QString& name : solutionQuantities()) {
            Estimate e;
            const auto& v = cols[name];
            e.median = percentile(v, 0.5);
            e.lo = percentile(v, 0.15865);
            e.hi = percentile(v, 0.84135);
            e.best = bestQ.at(name);
            sol.q[name] = e;
        }
        const size_t keep = std::min<size_t>(draws.size(), std::max(0, cfg.nStoredDraws));
        for (size_t s = 0; s < keep; ++s) sol.draws.push_back(draws[s * draws.size() / keep]);

        std::lock_guard<std::mutex> lock(mu);
        sols[mi] = std::move(sol);
    });
    if (cancelled()) {
        res.cancelled = true;
        return res;
    }
    setStage(4, 1);

    // Modes whose chains converged onto the same period are one solution.
    std::vector<Solution> merged;
    for (Solution& s : sols) {
        if (s.draws.empty()) continue;
        bool dup = false;
        for (Solution& m : merged) {
            const double p1 = m.q["period"].median, p2 = s.q["period"].median;
            const double width = std::max(m.q["period"].hi - m.q["period"].lo, 1e-9);
            if (std::abs(p1 - p2) < std::max(0.5 * width, 1e-3 * p1)) {
                m.probability += s.probability;
                dup = true;
                break;
            }
        }
        if (!dup) merged.push_back(std::move(s));
    }
    std::sort(merged.begin(), merged.end(),
              [](const Solution& a, const Solution& b) { return a.probability > b.probability; });
    res.solutions = std::move(merged);
    res.nEvaluations = evals.load();
    res.ok = !res.solutions.empty();
    if (!res.ok) res.error = QStringLiteral("The sampler found no orbit");
    return res;
}

size_t drawNearestMedian(const std::vector<std::vector<double>>& coords)
{
    if (coords.empty()) return 0;
    const size_t nc = coords.front().size();
    std::vector<double> med(nc), scale(nc);
    for (size_t c = 0; c < nc; ++c) {
        std::vector<double> v;
        v.reserve(coords.size());
        for (const auto& row : coords) v.push_back(row[c]);
        med[c] = percentile(v, 0.5);
        const double s = 0.5 * (percentile(v, 0.84135) - percentile(v, 0.15865));
        scale[c] = s > 0 && std::isfinite(s) ? s : 0.0;
    }
    size_t best = 0;
    double bestD = std::numeric_limits<double>::infinity();
    for (size_t i = 0; i < coords.size(); ++i) {
        double d2 = 0.0;
        for (size_t c = 0; c < nc; ++c) {
            if (!(scale[c] > 0)) continue;
            const double z = (coords[i][c] - med[c]) / scale[c];
            d2 += std::isfinite(z) ? z * z : 1e300;
        }
        if (d2 < bestD) {
            bestD = d2;
            best = i;
        }
    }
    return best;
}

}  // namespace astra::astrometry
