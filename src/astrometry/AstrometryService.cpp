#include "astrometry/AstrometryService.h"

#include "catalog/CdsTapClient.h"
#include "catalog/GaiaRelease.h"
#include "core/Star.h"
#include "rv/RadialVelocity.h"
#include "db/AstrometryRepository.h"
#include "db/DatabaseManager.h"
#include "app/DataChangeBus.h"
#include "core/AsymmetricErrors.h"
#include "core/PhaseUtils.h"

#include <QDateTime>
#include <QFile>
#include <QJsonObject>
#include <QUuid>
#include <QFileInfo>
#include <QNetworkAccessManager>
#include <QRegularExpression>
#include <QSet>

namespace astra::astrometry {

QString gaiaSourceDigits(const QString& text)
{
    static const QRegularExpression re(QStringLiteral("(\\d{6,20})"));
    const auto m = re.match(text);
    return m.hasMatch() ? m.captured(1) : QString();
}

QString dr4SourceIdFor(const Star& star, QString* warning)
{
    const QString id = gaiaSourceDigits(Gaia::bareId(star.getSourceId()));
    if (warning) warning->clear();
    if (id.isEmpty()) return id;
    const QString rel = star.getGaiaRelease();
    // "" with a known DR3 counterpart: an import that kept its own (DR4) values.
    const bool dr4 = rel == Gaia::release() || (rel.isEmpty() && !star.getSourceIdDr3().isEmpty());
    if (!dr4 && warning)
        *warning = rel == Gaia::previousRelease()
                       ? QStringLiteral("Source %1 has no Gaia DR4 counterpart; DR4 epoch astrometry exists only "
                                        "for DR4 sources.").arg(id)
                       : QStringLiteral("Source %1 may still be a Gaia DR3 id (the star was not checked against "
                                        "DR4 yet); the archive knows DR4 ids only.").arg(id);
    return id;
}

FetchResult fetchFromGaiaArchive(const QString& sourceId, const std::atomic<bool>* cancel, int timeoutMs)
{
    FetchResult r;
    const QString id = gaiaSourceDigits(sourceId);
    if (id.isEmpty()) {
        r.error = QStringLiteral("The star has no Gaia source id");
        return r;
    }
    QNetworkAccessManager nam;
    CdsTap::Request req(timeoutMs);
    req.maxAttempts = 3;
    req.cancel = cancel;
    const CdsTap::Response resp = CdsTap::get(&nam, dataLinkUrl(id), req);
    if (resp.cancelled) {
        r.error = QStringLiteral("Cancelled");
        return r;
    }
    if (!resp.ok()) {
        r.error = QStringLiteral("Gaia archive: %1").arg(resp.error);
        r.unavailable = resp.unavailable;
        return r;
    }
    // The data server answers an unknown id (or a source outside the main
    // astrometric processing) with an empty 200.
    if (resp.body.trimmed().isEmpty()) {
        r.noData = true;
        r.error = QStringLiteral("The Gaia archive has no DR4 epoch astrometry for source %1. "
                                 "Is it a Gaia DR4 source_id?")
                      .arg(id);
        return r;
    }
    QString err;
    auto all = parseEpochAstrometryVoTable(resp.body, &err);
    auto it = all.find(id);
    if (it == all.end()) {
        r.noData = true;
        r.error = err.isEmpty() ? QStringLiteral("The archive's answer holds no epoch astrometry for source %1").arg(id)
                                : err;
        return r;
    }
    it->second.origin = QStringLiteral("datalink");
    it->second.fetchedAt = QDateTime::currentDateTimeUtc();
    r.data = std::move(it->second);
    return r;
}

std::map<QString, EpochAstrometry> importEpochAstrometryFile(const QString& path, QString* error)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        if (error) *error = QStringLiteral("Cannot open %1: %2").arg(path, f.errorString());
        return {};
    }
    auto all = parseEpochAstrometryVoTable(f.readAll(), error);
    const QString name = QFileInfo(path).fileName();
    for (auto& [id, ea] : all) {
        ea.origin = name;
        ea.fetchedAt = QDateTime::currentDateTimeUtc();
    }
    return all;
}

void keepExclusions(const EpochAstrometry& previous, EpochAstrometry& fresh)
{
    QSet<qint64> excluded;
    for (const Transit& t : previous.transits)
        if (!t.active) excluded.insert(t.transitId);
    for (Transit& t : fresh.transits)
        if (excluded.contains(t.transitId)) t.active = false;
}

void syncStarSummary(DatabaseManager& db, Star& star)
{
    const StarAstrometrySummary now = db.astrometry().summaryForStar(star.getId());
    if (now == star.getAstrometrySummary()) return;
    star.setAstrometrySummary(now);
    star.notifySummaryChanged();
}

RvInputs rvInputsFor(Star& star)
{
    RvInputs in;
    auto curve = star.getRVCurve();
    if (!curve) {
        in.error = QStringLiteral("The star has no radial velocities.");
        return in;
    }
    // BJD as a full Julian date (reduced dates below 2.4e6 get 2400000 added).
    auto relDay = [](double bjd) { return (bjd < 2.4e6 ? bjd + 2400000.0 : bjd) - kJdJ2017_5; };
    for (const auto& p : curve->getRVPoints()) {
        if (!p || p->isFlagged()) continue;
        const double bjd = p->getBJD();
        const double err = p->getRVError();
        if (!(bjd > 0) || !std::isfinite(p->getRV()) || !(err > 0)) continue;
        in.data.add(relDay(bjd), p->getRV(), err, p->getComponent() >= 2 ? 2 : 1);
    }
    if (in.data.size() < 5 || in.data.size() - in.data.nSecondary() < 2) {
        in.error = QStringLiteral("Only %1 usable radial velocities; at least 5 are needed.").arg(in.data.size());
        return in;
    }
    if (const double m1 = star.getSedMass1(); std::isfinite(m1) && m1 > 0) {
        in.m1 = m1;
        const double e = star.getSedEMass1();
        in.m1Err = std::isfinite(e) && e > 0 ? e : 0.0;
    }
    // The best RV orbit, when there is one, is a starting point.
    const auto fit = curve->getBestFit();
    if (!fit || !(fit->getPeriod() > 0)) return in;
    in.rvFitId = fit->getId();
    in.start.period = fit->getPeriod();
    in.start.ePeriod = std::isfinite(fit->getPeriodError()) ? std::max(0.0, fit->getPeriodError()) : 0.0;
    // Eccentric fits: phase 0 is periastron. Circular fits: phase 0 is where
    // v = γ + K sin(M), i.e. T_p there with ω = 270°; the sampler takes it from e = 0.
    in.start.ecc = fit->isEccentric() && std::isfinite(fit->getEccentricity()) ? fit->getEccentricity() : 0.0;
    // Without a bound reference epoch the phase is unknown here; the joint fit
    // then finds it by scanning the phase.
    const double t0 = fit->getT0BJD();
    in.start.tPeri = std::isfinite(t0) && t0 > 0 ? relDay(t0) : 0.0;
    return in;
}


namespace {

/// The value of the representative orbit with the 15.9/84.1 % range as
/// errors, in RVFit's storage: symmetric, or up/down. The representative values
/// all belong to one posterior draw (the one nearest the medians), so they make
/// the curve the astrometry window draws; medians taken one parameter at a time
/// need not, when the RVs leave the orbit loose and its parameters correlated.
struct RvParam {
    double value = AsymErr::unset, err = 0.0, up = AsymErr::unset, down = AsymErr::unset;
};
RvParam rvParam(const Estimate& e, double scale = 1.0)
{
    RvParam p;
    p.value = std::isfinite(e.best) ? e.best : e.median;
    const double up = std::isfinite(e.hi) ? std::max(0.0, e.hi - p.value) * scale : AsymErr::unset;
    const double down = std::isfinite(e.lo) ? std::max(0.0, p.value - e.lo) * scale : AsymErr::unset;
    if (!std::isfinite(up) || !std::isfinite(down)) return p;
    p.err = 0.5 * (up + down);
    if (!AsymErr::nearlySymmetric(up, down)) {
        p.up = up;
        p.down = down;
    }
    return p;
}

const QString kCreatedRvFit = QStringLiteral("created_rv_fit_id");

void rvChanged(DatabaseManager& db, const QString& projectId, const std::shared_ptr<Star>& star)
{
    star->computeSummaryMetricsFull([&] { db.updateStarRow(projectId, star); });
    DataChangeBus::instance().postStarDataChanged(projectId, star->getId(), QStringLiteral("rv"));
    DataChangeBus::instance().postStarChanged(projectId, star->getId());
}

}  // namespace

std::shared_ptr<RVFit> rvFitFromJointRecord(const AstrometryFitRecord& rec, double referenceBjd)
{
    if (!isJointRecord(rec)) return nullptr;
    const auto jq = jointQuantitiesOf(rec);
    auto get = [&](const std::map<QString, Estimate>& m, const char* k) {
        const auto it = m.find(QLatin1String(k));
        return it == m.end() ? Estimate{} : it->second;
    };
    const Estimate period = get(rec.q, "period");
    if (!(rvParam(period).value > 0)) return nullptr;

    auto f = std::make_shared<RVFit>();
    f->setId(QUuid::createUuid().toString(QUuid::WithoutBraces));
    f->setCreationDate(QDateTime::currentDateTime());
    f->setFitMethod(QStringLiteral("rv_astrometry#%1").arg(std::max(1, rec.rank)));
    f->setEccentric(true);
    f->setBestFit(false);

    const RvParam P = rvParam(period);
    f->setPeriod(P.value);
    f->setPeriodError(P.err);
    f->setPeriodErrorUp(P.up);
    f->setPeriodErrorDown(P.down);
    const RvParam e = rvParam(get(rec.q, "ecc"));
    f->setEccentricity(e.value);
    f->setEccentricityError(e.err);
    f->setEccentricityErrorUp(e.up);
    f->setEccentricityErrorDown(e.down);
    const RvParam k = rvParam(get(jq, "k"));
    f->setK(k.value);
    f->setKError(k.err);
    f->setKErrorUp(k.up);
    f->setKErrorDown(k.down);
    const Estimate k2e = get(jq, "k2");
    if (const double k2v = rvParam(k2e).value; std::isfinite(k2v) && k2v > 0) {
        const RvParam k2 = rvParam(k2e);
        f->setK2(k2.value);
        f->setK2Error(k2.err);
        f->setK2ErrorUp(k2.up);
        f->setK2ErrorDown(k2.down);
    }
    const RvParam g = rvParam(get(jq, "gamma"));
    f->setGamma(g.value);
    f->setGammaError(g.err);
    f->setGammaErrorUp(g.up);
    f->setGammaErrorDown(g.down);
    // Same ω convention: v = γ + K (cos(ν + ω) + e cos ω).
    const Estimate w = get(jq, "omega_rv");
    const RvParam om = rvParam(w);
    f->setOmega(PhaseUtils::wrap360(om.value));
    f->setOmegaError(om.err);
    f->setOmegaErrorUp(om.up);
    f->setOmegaErrorDown(om.down);

    // Eccentric RV fits fold with phase = (t − t_ref)/P − φ and put periastron
    // at phase 0, so φ = (T_p − t_ref)/P. T_p is a full BJD (TCB; the minute
    // to TDB does not matter); the reference is in the points' own convention.
    const Estimate tp = get(rec.q, "t_peri");
    const double ref = referenceBjd < 2.4e6 && referenceBjd > 0 ? referenceBjd + 2400000.0 : referenceBjd;
    const RvParam phi = rvParam(tp, 1.0 / P.value);
    f->setPhi(PhaseUtils::wrap01((phi.value - ref) / P.value));
    f->setPhiError(phi.err);
    f->setPhiErrorUp(phi.up);
    f->setPhiErrorDown(phi.down);
    return f;
}

QStringList addJointRvFits(DatabaseManager& db, const QString& projectId, const std::shared_ptr<Star>& star,
                           std::vector<AstrometryFitRecord>& recs, bool makeBest)
{
    QStringList ids;
    auto curve = star ? star->getRVCurve() : nullptr;
    if (!curve) return ids;
    double refBjd = 0.0, refMjd = 0.0;
    if (!curve->computeReferenceEpoch(refBjd, refMjd) || !(refBjd > 0)) return ids;
    std::vector<std::shared_ptr<RVFit>> fits;
    for (auto& rec : recs) {
        auto f = rvFitFromJointRecord(rec, refBjd);
        if (!f) continue;
        f->setCurveId(curve->getId());
        curve->addRVFit(f);   // binds the reference epoch
        f->updateStatistics(curve->getRVPoints());
        if (!db.saveRVFit(f, curve->getId())) {
            curve->removeRVFit(f->getId());
            continue;
        }
        QJsonObject j = rec.results.value(QStringLiteral("rv_joint")).toObject();
        j.insert(kCreatedRvFit, f->getId());
        rec.results.insert(QStringLiteral("rv_joint"), j);
        fits.push_back(f);
        ids << f->getId();
    }
    if (fits.empty()) return ids;
    if (makeBest && !curve->getBestFit()) {
        curve->setBestFit(fits.front()->getId());
        const bool tx = db.beginTransaction();
        for (const auto& f : curve->getRVFits())
            if (f) db.saveRVFit(f, curve->getId());
        if (tx) db.commitTransaction();
    }
    curve->notifyChanged();
    rvChanged(db, projectId, star);
    return ids;
}

int deleteJointRvFits(DatabaseManager& db, const QString& projectId, const std::shared_ptr<Star>& star,
                      const std::vector<AstrometryFitRecord>& recs)
{
    auto curve = star ? star->getRVCurve() : nullptr;
    if (!curve) return 0;
    int n = 0;
    for (const auto& rec : recs) {
        const QString id =
            rec.results.value(QStringLiteral("rv_joint")).toObject().value(kCreatedRvFit).toString();
        if (id.isEmpty()) continue;
        bool present = false;
        for (const auto& f : curve->getRVFits()) present = present || (f && f->getId() == id);
        if (!present || !db.deleteRVFit(id)) continue;
        curve->removeRVFit(id);
        ++n;
    }
    if (n > 0) {
        curve->notifyChanged();
        rvChanged(db, projectId, star);
    }
    return n;
}

}  // namespace astra::astrometry
