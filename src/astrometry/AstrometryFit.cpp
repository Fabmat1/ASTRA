#include "astrometry/AstrometryFit.h"

#include <QJsonArray>
#include <QUuid>

#include <cmath>
#include <limits>

namespace astra::astrometry {

namespace {
constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

QJsonValue num(double v) { return std::isfinite(v) ? QJsonValue(v) : QJsonValue(); }
double numOf(const QJsonValue& v) { return v.isDouble() ? v.toDouble() : kNaN; }

QJsonArray arr(const double* v, int n)
{
    QJsonArray a;
    for (int i = 0; i < n; ++i) a.append(num(v[i]));
    return a;
}
}  // namespace

double AstrometryFitRecord::value(const QString& name) const
{
    const auto it = q.find(name);
    return it == q.end() ? kNaN : it->second.median;
}

KeplerShape AstrometryFitRecord::bestShape() const
{
    const QJsonObject b = results.value("best").toObject();
    KeplerShape s;
    s.period = numOf(b.value("period"));
    s.ecc = numOf(b.value("ecc"));
    s.tPeri = numOf(b.value("t_peri_rel"));
    return s;
}

std::array<double, kNumLin> AstrometryFitRecord::bestX() const
{
    std::array<double, kNumLin> x{};
    const QJsonArray a = results.value("best").toObject().value("x").toArray();
    for (int i = 0; i < kNumLin && i < a.size(); ++i) x[i] = numOf(a.at(i));
    return x;
}

double AstrometryFitRecord::bestJitter() const
{
    const double j = numOf(results.value("best").toObject().value("jitter"));
    return std::isfinite(j) ? j : 0.0;
}

std::vector<std::array<double, kNumDrawCols>> AstrometryFitRecord::draws() const
{
    std::vector<std::array<double, kNumDrawCols>> out;
    for (const QJsonValue& v : results.value("draws").toArray()) {
        const QJsonArray a = v.toArray();
        if (a.size() < kNumDrawCols) continue;
        std::array<double, kNumDrawCols> d{};
        for (int i = 0; i < kNumDrawCols; ++i) d[i] = numOf(a.at(i));
        out.push_back(d);
    }
    return out;
}

QJsonObject AstrometryFitRecord::toJson() const
{
    QJsonObject o;
    o["id"] = id;
    o["star_id"] = starId;
    o["run_id"] = runId;
    o["created_at"] = createdAt.toUTC().toString(Qt::ISODateWithMs);
    o["is_best_fit"] = isBest;
    o["method"] = method;
    o["rank"] = rank;
    o["probability"] = num(probability);
    o["delta_bic"] = num(deltaBic);
    o["chi2"] = num(chi2);
    o["chi2_no_jitter"] = num(chi2NoJitter);
    o["rms"] = num(rms);
    o["ln_like"] = num(lnLike);
    o["acceptance"] = num(acceptance);
    o["n_used"] = nUsed;
    o["period_exceeds_baseline"] = periodExceedsBaseline;
    o["config"] = config;
    o["results"] = results;
    QJsonObject qs;
    for (const auto& [name, e] : q)
        qs[name] = QJsonObject{{"median", num(e.median)}, {"lo", num(e.lo)}, {"hi", num(e.hi)},
                               {"best", num(e.best)}};
    o["quantities"] = qs;
    return o;
}

AstrometryFitRecord AstrometryFitRecord::fromJson(const QJsonObject& o)
{
    AstrometryFitRecord f;
    f.id = o["id"].toString();
    f.starId = o["star_id"].toString();
    f.runId = o["run_id"].toString();
    f.createdAt = QDateTime::fromString(o["created_at"].toString(), Qt::ISODateWithMs);
    f.isBest = o["is_best_fit"].toBool();
    f.method = o["method"].toString(QStringLiteral("mcmc"));
    f.rank = o["rank"].toInt();
    f.probability = numOf(o["probability"]);
    f.deltaBic = numOf(o["delta_bic"]);
    f.chi2 = numOf(o["chi2"]);
    f.chi2NoJitter = numOf(o["chi2_no_jitter"]);
    f.rms = numOf(o["rms"]);
    f.lnLike = numOf(o["ln_like"]);
    f.acceptance = numOf(o["acceptance"]);
    f.nUsed = o["n_used"].toInt();
    f.periodExceedsBaseline = o["period_exceeds_baseline"].toBool();
    f.config = o["config"].toObject();
    f.results = o["results"].toObject();
    const QJsonObject qs = o["quantities"].toObject();
    for (auto it = qs.begin(); it != qs.end(); ++it) {
        const QJsonObject e = it.value().toObject();
        f.q[it.key()] = Estimate{numOf(e["median"]), numOf(e["lo"]), numOf(e["hi"]), numOf(e["best"])};
    }
    return f;
}

std::vector<AstrometryFitRecord> recordsFromResult(const McmcResult& r, const QString& starId)
{
    std::vector<AstrometryFitRecord> out;
    const QString runId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const QDateTime now = QDateTime::currentDateTimeUtc();

    QJsonArray pgP, pgC;
    for (size_t i = 0; i < r.periodogramPeriod.size(); ++i) {
        pgP.append(num(r.periodogramPeriod[i]));
        pgC.append(num(r.periodogramDeltaChi2[i]));
    }
    const QJsonObject single{{"x", arr(r.single.x.data(), kNumSingle)},
                             {"chi2", num(r.singleChi2)},
                             {"jitter", num(r.singleJitter)},
                             {"bic", num(r.singleBic)}};
    int rank = 0;
    for (const Solution& s : r.solutions) {
        AstrometryFitRecord f;
        f.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        f.starId = starId;
        f.runId = runId;
        f.createdAt = now;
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
        QJsonArray draws;
        for (const auto& d : s.draws) draws.append(arr(d.data(), kNumDrawCols));
        f.results = QJsonObject{
            {"best", QJsonObject{{"period", num(s.bestShape.period)},
                                 {"ecc", num(s.bestShape.ecc)},
                                 {"t_peri_rel", num(s.bestShape.tPeri)},
                                 {"x", arr(s.bestX.data(), kNumLin)},
                                 {"jitter", num(s.bestJitter)}}},
            {"draw_columns", QJsonArray{"period", "ecc", "t_peri_rel", "A", "B", "F", "G", "dra", "ddec",
                                        "parallax", "pmra", "pmdec", "jitter"}},
            {"draws", draws},
            {"single_star", single},
            {"baseline_days", num(r.baselineDays)},
            {"periodogram", QJsonObject{{"period", pgP}, {"delta_chi2", pgC}}},
            {"n_solutions", static_cast<int>(r.solutions.size())},
        };
        out.push_back(std::move(f));
    }
    return out;
}

QString significanceText(const AstrometryFitRecord& f)
{
    if (!std::isfinite(f.deltaBic)) return QStringLiteral("unknown significance");
    if (f.deltaBic < 0) return QStringLiteral("not significant (single star preferred)");
    if (f.deltaBic < 10) return QStringLiteral("weak evidence");
    if (f.periodExceedsBaseline) return QStringLiteral("significant, period longer than the baseline");
    return QStringLiteral("significant orbit");
}

}  // namespace astra::astrometry
