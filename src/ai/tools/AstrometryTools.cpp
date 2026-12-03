// Agent tools for Gaia epoch astrometry and astrometric orbit solutions.
// The MCMC itself is a job: run_astrometry_mcmc in JobTools.cpp.

#include "ai/AiHost.h"
#include "ai/AiRuntime.h"
#include "ai/AuditLog.h"
#include "ai/ToolRegistry.h"
#include "ai/tools/ToolHelpers.h"
#include "app/DataChangeBus.h"
#include "astrometry/AstrometryFit.h"
#include "astrometry/AstrometryService.h"
#include "astrometry/JointRvFit.h"
#include "core/Star.h"
#include "db/AstrometryRepository.h"
#include "db/DatabaseManager.h"

#include <QFutureWatcher>
#include <QJsonArray>
#include <QSet>
#include <QtConcurrent>

#include <cmath>
#include <functional>

namespace astra::ai {

using namespace tools;
namespace as = astra::astrometry;

namespace {

QJsonValue strOrNull(const QString& s) { return s.isEmpty() ? QJsonValue() : QJsonValue(s); }

void postChanged(AiHost* host, const QString& pid, const QString& starId)
{
    if (auto s = host->star(starId)) as::syncStarSummary(*host->db(), *s);
    DataChangeBus::instance().postStarDataChanged(pid, starId, QStringLiteral("astrometry"));
}

QJsonObject estimateJson(const as::Estimate& e, const QString& unit)
{
    QJsonObject o{{QStringLiteral("value"), num(e.median)},
                  {QStringLiteral("error_up"), num(e.errUp())},
                  {QStringLiteral("error_down"), num(e.errDown())},
                  {QStringLiteral("representative"), num(e.best)}};
    if (!unit.isEmpty()) o.insert(QStringLiteral("unit"), unit);
    return o;
}

}  // namespace

namespace tools {

QJsonObject astrometryFitJson(const as::AstrometryFitRecord& f)
{
    QJsonObject o;
    o.insert(QStringLiteral("fit_id"), f.id);
    o.insert(QStringLiteral("run_id"), f.runId);
    o.insert(QStringLiteral("created"), f.createdAt.toUTC().toString(Qt::ISODate));
    o.insert(QStringLiteral("rank"), f.rank);
    o.insert(QStringLiteral("adopted"), f.isBest);
    o.insert(QStringLiteral("probability"), num(f.probability));
    o.insert(QStringLiteral("delta_bic"), num(f.deltaBic));
    o.insert(QStringLiteral("verdict"), as::significanceText(f));
    o.insert(QStringLiteral("period_exceeds_baseline"), f.periodExceedsBaseline);
    o.insert(QStringLiteral("chi2"), num(f.chi2));
    o.insert(QStringLiteral("rms_mas"), num(f.rms));
    o.insert(QStringLiteral("n_transits"), f.nUsed);
    QJsonObject vals;
    for (const QString& q : as::solutionQuantities()) {
        const auto it = f.q.find(q);
        if (it == f.q.end() || !std::isfinite(it->second.median)) continue;
        vals.insert(q, estimateJson(it->second, as::quantityUnit(q)));
    }
    o.insert(QStringLiteral("values"), vals);
    o.insert(QStringLiteral("method"), f.method);
    if (as::isJointRecord(f)) {
        QJsonObject jv;
        for (const auto& [name, e] : as::jointQuantitiesOf(f))
            if (std::isfinite(e.median)) jv.insert(name, estimateJson(e, as::jointQuantityUnit(name)));
        o.insert(QStringLiteral("rv_values"), jv);
        const QJsonObject j = f.results.value(QStringLiteral("rv_joint")).toObject();
        o.insert(QStringLiteral("rv_fit_id"), j.value(QStringLiteral("rv_fit_id")));
        o.insert(QStringLiteral("created_rv_fit_id"), j.value(QStringLiteral("created_rv_fit_id")));
        o.insert(QStringLiteral("n_rv"), j.value(QStringLiteral("n_rv")));
        o.insert(QStringLiteral("astrometric_p_value"), j.value(QStringLiteral("astro_p_value")));
        o.insert(QStringLiteral("rv_rms_kms"), j.value(QStringLiteral("rv_rms")));
        o.insert(QStringLiteral("k_max_kms"), j.value(QStringLiteral("k_max")));
        o.insert(QStringLiteral("k_at_bound"), j.value(QStringLiteral("k_at_bound")));
    }
    return o;
}

}  // namespace tools

void registerAstrometryTools(AiRuntime& rt)
{
    ToolRegistry* reg = rt.tools();
    AiHost* host = rt.host();
    AiRuntime* rtp = &rt;

    std::vector<std::function<ToolDef()>> makers;

    // ── get_astrometry ──────────────────────────────────────────────────────
    makers.push_back([host] {
        ToolDef t;
        t.name = QStringLiteral("get_astrometry");
        t.title = QStringLiteral("Get Gaia epoch astrometry");
        t.group = QStringLiteral("astrometry");
        t.description = QStringLiteral(
            "A star's Gaia DR4 epoch astrometry. Gaia measures one coordinate per transit: the "
            "abscissa w along the scan direction (mas, local plane at ra0/dec0), with scan angle θ "
            "(dw/dα* = sin θ, dw/dδ = cos θ) and parallax factor f_AL; times are barycentric TCB "
            "(JD). Each transit is the weighted mean of its CCDs used by AGIS. Returns the "
            "transits (active = used in fits), the single-star solution (Δα*, Δδ, parallax, "
            "proper motion with errors and correlations), and per-visit 2-D positions: the "
            "orbital photocentre offset (Δα*, Δδ) relative to the adopted orbit's barycentre (or "
            "the single-star model) with its covariance and correlation ρ. One Gaia visit is "
            "scanned from a single direction and is 1-D; a wider visit_window_days combines "
            "visits (the model's orbital motion inside the window is removed). Also lists the "
            "stored orbit solutions.");
        t.inputSchema = Schema()
            .str(QStringLiteral("star_id"), QStringLiteral("Star id"), true)
            .boolean(QStringLiteral("include_transits"), QStringLiteral("List every transit (default true)"))
            .str(QStringLiteral("fit_id"),
                 QStringLiteral("Orbit solution the residuals and visits refer to (default: the adopted one)"))
            .num(QStringLiteral("visit_window_days"),
                 QStringLiteral("Time window combined into one 2-D position (default: P/10 within 4-120 d "
                                "with an orbit, else 4 d = one visit)"));
        t.risk = Risk::Read;
        t.handler = ToolDef::sync([host](const ToolCall& c) {
            auto s = resolveStar(*host, c);
            auto& repo = host->db()->astrometry();
            const auto ea = repo.epochsForStar(s->getId());
            const auto fits = repo.fitsForStar(s->getId());
            QJsonObject out;
            out.insert(QStringLiteral("star"), starBrief(*s));
            QJsonArray fj;
            const as::AstrometryFitRecord* ref = nullptr;
            const QString wanted = c.str(QStringLiteral("fit_id"));
            for (const auto& f : fits) {
                fj.append(astrometryFitJson(f));
                if ((!wanted.isEmpty() && f.id == wanted) || (wanted.isEmpty() && f.isBest)) ref = &f;
            }
            if (!wanted.isEmpty() && !ref) throw ToolError(QStringLiteral("No astrometric fit %1 on this star").arg(wanted));
            out.insert(QStringLiteral("fits"), fj);
            if (!ea) {
                out.insert(QStringLiteral("has_epoch_astrometry"), false);
                out.insert(QStringLiteral("hint"),
                           QStringLiteral("Use fetch_astrometry (Gaia archive) or import_astrometry_votable."));
                return ToolResult::json(out);
            }
            out.insert(QStringLiteral("has_epoch_astrometry"), true);
            out.insert(QStringLiteral("source_id"), ea->sourceId);
            out.insert(QStringLiteral("release"), ea->release);
            out.insert(QStringLiteral("origin"), ea->origin);
            out.insert(QStringLiteral("ra0_deg"), ea->ra0);
            out.insert(QStringLiteral("dec0_deg"), ea->dec0);
            out.insert(QStringLiteral("agis_excess_noise_mas"), num(ea->excessNoise));
            out.insert(QStringLiteral("n_transits"), static_cast<int>(ea->transits.size()));
            out.insert(QStringLiteral("n_active"), ea->activeCount());
            out.insert(QStringLiteral("baseline_days"), num(ea->baselineDays()));

            const as::ModelData d = as::ModelData::from(*ea);
            as::KeplerShape shape;
            std::array<double, as::kNumLin> x{};
            double jit = 0.0;
            if (ref) {
                shape = ref->bestShape();
                x = ref->bestX();
                jit = ref->bestJitter();
                out.insert(QStringLiteral("reference_fit_id"), ref->id);
            }
            const as::LinearSolution single = as::solveLinear(d, nullptr, 0.0);
            if (single.ok) {
                static const char* names[] = {"dra_mas", "ddec_mas", "parallax_mas", "pmra_mas_yr", "pmdec_mas_yr",
                                              "colour_offset_um-1"};
                QJsonObject sj;
                for (int i = 0; i < as::kNumSingle; ++i)
                    sj.insert(QLatin1String(names[i]),
                              QJsonObject{{QStringLiteral("value"), num(single.x[i])},
                                          {QStringLiteral("error"), num(std::sqrt(single.covAt(i, i)))}});
                QJsonArray corr;
                for (int i = 0; i < 5; ++i) {
                    QJsonArray row;
                    for (int j = 0; j < 5; ++j)
                        row.append(num(single.covAt(i, j) / std::sqrt(single.covAt(i, i) * single.covAt(j, j))));
                    corr.append(row);
                }
                sj.insert(QStringLiteral("correlation_5p"), corr);
                sj.insert(QStringLiteral("chi2"), num(single.chi2));
                sj.insert(QStringLiteral("ruwe_like"), num(std::sqrt(single.chi2 / std::max(1, d.size() - 6))));
                out.insert(QStringLiteral("single_star"), sj);
                if (!ref) x = single.x;
            }
            QJsonArray visits;
            const double window = c.num(QStringLiteral("visit_window_days"), 0.0) > 0
                                      ? c.num(QStringLiteral("visit_window_days"), 0.0)
                                      : as::defaultVisitWindow(ref ? &shape : nullptr);
            out.insert(QStringLiteral("visit_window_days"), window);
            for (const auto& v : as::normalPoints(d, x, ref ? &shape : nullptr, jit, window)) {
                double a, b, pa;
                v.ellipse(a, b, pa);
                QJsonObject o{{QStringLiteral("epoch_jd_tcb"), num(as::kJdJ2017_5 + v.tDay)},
                              {QStringLiteral("n_transits"), v.nTransits},
                              {QStringLiteral("two_dimensional"), v.twoDimensional},
                              {QStringLiteral("scan_angle_spread_deg"), num(v.scanSpreadDeg)},
                              {QStringLiteral("ellipse_major_mas"), num(a)},
                              {QStringLiteral("ellipse_minor_mas"), num(b)},
                              {QStringLiteral("ellipse_pa_deg"), num(std::fmod(pa + 360.0, 180.0))}};
                o.insert(QStringLiteral("dra_mas"), num(v.ra));
                o.insert(QStringLiteral("ddec_mas"), num(v.dec));
                if (v.twoDimensional) {
                    o.insert(QStringLiteral("sigma_dra_mas"), num(std::sqrt(v.varRa)));
                    o.insert(QStringLiteral("sigma_ddec_mas"), num(std::sqrt(v.varDec)));
                    o.insert(QStringLiteral("corr"), num(v.corr()));
                }
                visits.append(o);
            }
            out.insert(QStringLiteral("visits"), visits);
            if (c.flag(QStringLiteral("include_transits"), true)) {
                const as::ModelData all = as::ModelData::from(*ea, false);
                QJsonArray tr;
                for (int k = 0; k < all.size(); ++k) {
                    const as::Transit& t = ea->transits[all.index[k]];
                    tr.append(QJsonObject{
                        {QStringLiteral("transit_id"), QString::number(t.transitId)},
                        {QStringLiteral("jd_tcb"), num(t.jdTcb)},
                        {QStringLiteral("w_mas"), num(t.w)},
                        {QStringLiteral("sigma_w_mas"), num(t.wErr)},
                        {QStringLiteral("scan_angle_deg"), num(t.scanAngleDeg)},
                        {QStringLiteral("parallax_factor"), num(t.parallaxFactor)},
                        {QStringLiteral("n_ccd"), t.nCcd},
                        {QStringLiteral("ccd_scatter_mas"), num(t.ccdScatter)},
                        {QStringLiteral("o_minus_c_mas"), num(t.w - as::modelW(all, k, x, ref ? &shape : nullptr))},
                        {QStringLiteral("active"), t.active},
                        {QStringLiteral("flags"), QString(t.multipeak ? "multipeak " : "") + (t.blended ? "blended" : "")}});
                }
                out.insert(QStringLiteral("transits"), tr);
            }
            return ToolResult::json(out);
        });
        return t;
    });

    // ── fetch_astrometry ────────────────────────────────────────────────────
    makers.push_back([host] {
        ToolDef t;
        t.name = QStringLiteral("fetch_astrometry");
        t.title = QStringLiteral("Fetch Gaia epoch astrometry");
        t.group = QStringLiteral("astrometry");
        t.description = QStringLiteral(
            "Downloads a star's Gaia DR4 epoch astrometry from the ESA Gaia archive (DataLink "
            "EPOCH_ASTROMETRY) by its Gaia DR4 source_id and stores it, replacing earlier data "
            "(transits the user excluded stay excluded). Takes a few seconds to minutes when the "
            "archive is busy.");
        t.inputSchema = Schema()
            .str(QStringLiteral("star_id"), QStringLiteral("Star id"), true)
            .str(QStringLiteral("source_id"),
                 QStringLiteral("Gaia DR4 source_id to use instead of the star's own"));
        t.risk = Risk::Remote;
        t.handler = [host](const ToolCallPtr& call) {
            std::shared_ptr<Star> s;
            QString pid;
            try {
                s = resolveStar(*host, *call, &pid);
            } catch (const ToolError& e) {
                call->fail(QString::fromUtf8(e.what()));
                return;
            }
            QString warn;
            QString sid = as::gaiaSourceDigits(call->str(QStringLiteral("source_id")));
            if (sid.isEmpty()) sid = as::dr4SourceIdFor(*s, &warn);
            if (sid.isEmpty()) {
                call->fail(QStringLiteral("The star has no Gaia source id; pass source_id."));
                return;
            }
            const QString starId = s->getId();
            auto* watcher = new QFutureWatcher<as::FetchResult>();
            QObject::connect(watcher, &QFutureWatcher<as::FetchResult>::finished, [host, watcher, call, starId, pid, warn] {
                watcher->deleteLater();
                const as::FetchResult r = watcher->result();
                if (!r.data) {
                    call->fail(r.error + (r.unavailable ? QStringLiteral(" (archive busy; retry later)") : QString())
                               + (warn.isEmpty() ? QString() : QStringLiteral(" ") + warn));
                    return;
                }
                as::EpochAstrometry ea = *r.data;
                auto& repo = host->db()->astrometry();
                if (auto old = repo.epochsForStar(starId)) as::keepExclusions(*old, ea);
                if (!repo.saveEpochs(starId, ea)) {
                    call->fail(QStringLiteral("Saving the epoch astrometry failed"));
                    return;
                }
                postChanged(host, pid, starId);
                call->finish(ToolResult::json(QJsonObject{
                    {QStringLiteral("source_id"), ea.sourceId},
                    {QStringLiteral("release"), ea.release},
                    {QStringLiteral("n_transits"), static_cast<int>(ea.transits.size())},
                    {QStringLiteral("n_active"), ea.activeCount()},
                    {QStringLiteral("n_ccd_measurements"), ea.nCcdUsed},
                    {QStringLiteral("baseline_days"), num(ea.baselineDays())},
                    {QStringLiteral("warning"), warn.isEmpty() ? QJsonValue() : QJsonValue(warn)},
                    {QStringLiteral("next"), QStringLiteral("run_astrometry_mcmc to search for an orbit")}}));
            });
            watcher->setFuture(QtConcurrent::run([sid] { return as::fetchFromGaiaArchive(sid); }));
        };
        return t;
    });

    // ── import_astrometry_votable ───────────────────────────────────────────
    makers.push_back([host] {
        ToolDef t;
        t.name = QStringLiteral("import_astrometry_votable");
        t.title = QStringLiteral("Import epoch astrometry file");
        t.group = QStringLiteral("astrometry");
        t.description = QStringLiteral(
            "Stores Gaia epoch astrometry for a star from a local epoch_astrometry VOTable (a "
            "DataLink download or the DR4 pre-release file with several sources). The source is "
            "the star's own Gaia id unless source_id is given.");
        t.inputSchema = Schema()
            .str(QStringLiteral("star_id"), QStringLiteral("Star id"), true)
            .str(QStringLiteral("path"), QStringLiteral("Absolute path of the VOTable"), true)
            .str(QStringLiteral("source_id"), QStringLiteral("Which source of the file to take"));
        t.risk = Risk::Modify;
        t.handler = ToolDef::sync([host](const ToolCall& c) {
            QString pid;
            auto s = resolveStar(*host, c, &pid);
            QString err;
            auto all = as::importEpochAstrometryFile(c.requireStr(QStringLiteral("path")), &err);
            if (all.empty()) throw ToolError(err.isEmpty() ? QStringLiteral("No epoch astrometry in the file") : err);
            QString sid = as::gaiaSourceDigits(c.str(QStringLiteral("source_id")));
            if (sid.isEmpty()) sid = as::dr4SourceIdFor(*s);
            if (!all.count(sid)) {
                if (all.size() != 1) {
                    QStringList ids;
                    for (const auto& [id, e] : all) ids << id;
                    throw ToolError(QStringLiteral("The file holds sources %1; pass source_id.").arg(ids.join(", ")));
                }
                sid = all.begin()->first;
            }
            as::EpochAstrometry ea = all.at(sid);
            auto& repo = host->db()->astrometry();
            if (auto old = repo.epochsForStar(s->getId())) as::keepExclusions(*old, ea);
            if (!repo.saveEpochs(s->getId(), ea)) throw ToolError(QStringLiteral("Saving failed"));
            postChanged(host, pid, s->getId());
            return ToolResult::json(QJsonObject{{QStringLiteral("source_id"), sid},
                                                {QStringLiteral("n_transits"), static_cast<int>(ea.transits.size())},
                                                {QStringLiteral("n_active"), ea.activeCount()}});
        });
        return t;
    });

    // ── set_astrometry_transits_active ──────────────────────────────────────
    makers.push_back([host] {
        ToolDef t;
        t.name = QStringLiteral("set_astrometry_transits_active");
        t.title = QStringLiteral("Include or exclude transits");
        t.group = QStringLiteral("astrometry");
        t.description = QStringLiteral(
            "Includes or excludes transits (transit_id from get_astrometry) of a star's epoch "
            "astrometry in orbit fits, e.g. to drop outliers. Takes effect in the next "
            "run_astrometry_mcmc.");
        t.inputSchema = Schema()
            .str(QStringLiteral("star_id"), QStringLiteral("Star id"), true)
            .strArray(QStringLiteral("transit_ids"), QStringLiteral("Transit ids"), true)
            .boolean(QStringLiteral("active"), QStringLiteral("true = use, false = exclude"), true);
        t.risk = Risk::Modify;
        t.handler = ToolDef::sync([host](const ToolCall& c) {
            QString pid;
            auto s = resolveStar(*host, c, &pid);
            auto& repo = host->db()->astrometry();
            auto ea = repo.epochsForStar(s->getId());
            if (!ea) throw ToolError(QStringLiteral("The star has no epoch astrometry"));
            QSet<qint64> ids;
            for (const QString& id : c.strList(QStringLiteral("transit_ids"))) ids.insert(id.toLongLong());
            const bool active = c.flag(QStringLiteral("active"));
            int changed = 0, found = 0;
            for (auto& t : ea->transits)
                if (ids.contains(t.transitId)) {
                    ++found;
                    if (t.active != active) {
                        t.active = active;
                        ++changed;
                    }
                }
            if (found == 0) throw ToolError(QStringLiteral("None of the transit ids belongs to this star"));
            if (changed && !repo.saveEpochs(s->getId(), *ea)) throw ToolError(QStringLiteral("Saving failed"));
            if (changed) postChanged(host, pid, s->getId());
            return ToolResult::json(QJsonObject{{QStringLiteral("changed"), changed},
                                                {QStringLiteral("not_found"), static_cast<int>(ids.size()) - found},
                                                {QStringLiteral("n_active"), ea->activeCount()}});
        });
        return t;
    });

    // ── list_astrometry_fits ────────────────────────────────────────────────
    makers.push_back([host] {
        ToolDef t;
        t.name = QStringLiteral("list_astrometry_fits");
        t.title = QStringLiteral("List astrometric orbit solutions");
        t.group = QStringLiteral("astrometry");
        t.description = QStringLiteral(
            "A star's astrometric orbit solutions, newest run first, ranked within a run. Each "
            "is one period mode of an MCMC run: probability (its share of the run's posterior), "
            "delta_bic (single star minus orbit; > 10 strong evidence for the orbit), and "
            "values with errors to the 15.87/84.13 % quantiles: period [d], ecc, t_peri [BJD "
            "TCB], a0 [mas, photocentre semi-major axis], inc, omega, big_omega [deg], "
            "Thiele-Innes ti_a/b/f/g [mas], parallax [mas], pmra/pmdec [mas/yr], dra/ddec "
            "[mas], jitter [mas], mass_function [Msun] = (a0/parallax)^3/P[yr]^2.");
        t.inputSchema = Schema().str(QStringLiteral("star_id"), QStringLiteral("Star id"), true);
        t.risk = Risk::Read;
        t.handler = ToolDef::sync([host](const ToolCall& c) {
            auto s = resolveStar(*host, c);
            QJsonArray fits;
            QString adopted;
            for (const auto& f : host->db()->astrometry().fitsForStar(s->getId())) {
                fits.append(astrometryFitJson(f));
                if (f.isBest) adopted = f.id;
            }
            return ToolResult::json(QJsonObject{{QStringLiteral("star"), starBrief(*s)},
                                                {QStringLiteral("adopted_fit_id"), strOrNull(adopted)},
                                                {QStringLiteral("fits"), fits}});
        });
        return t;
    });

    // ── set_best_astrometry_fit ─────────────────────────────────────────────
    makers.push_back([host, rtp] {
        ToolDef t;
        t.name = QStringLiteral("set_best_astrometry_fit");
        t.title = QStringLiteral("Adopt an astrometric orbit");
        t.group = QStringLiteral("astrometry");
        t.description = QStringLiteral(
            "Makes one astrometric orbit solution (fit_id from list_astrometry_fits) the star's "
            "adopted one; fit_id \"none\" clears it. Returns a change id for revert_change.");
        t.inputSchema = Schema()
            .str(QStringLiteral("star_id"), QStringLiteral("Star id"), true)
            .str(QStringLiteral("fit_id"), QStringLiteral("Fit id, or \"none\""), true);
        t.risk = Risk::Modify;
        t.handler = ToolDef::sync([host, rtp](const ToolCall& c) {
            QString pid;
            auto s = resolveStar(*host, c, &pid);
            QString fitId = c.requireStr(QStringLiteral("fit_id")).trimmed();
            if (fitId.compare(QStringLiteral("none"), Qt::CaseInsensitive) == 0) fitId.clear();
            auto& repo = host->db()->astrometry();
            QString prev;
            bool found = fitId.isEmpty();
            for (const auto& f : repo.fitsForStar(s->getId())) {
                if (f.isBest) prev = f.id;
                if (f.id == fitId) found = true;
            }
            if (!found) throw ToolError(QStringLiteral("No astrometric fit %1 on this star").arg(fitId));
            if (!repo.setBest(s->getId(), fitId)) throw ToolError(QStringLiteral("Saving failed"));
            postChanged(host, pid, s->getId());
            const QString changeId = rtp->audit()->recordChange(
                QStringLiteral("best_astrometry_fit"), c.tool(),
                QJsonObject{{QStringLiteral("star_id"), s->getId()}, {QStringLiteral("fit_id"), strOrNull(prev)}},
                QJsonObject{{QStringLiteral("star_id"), s->getId()}, {QStringLiteral("fit_id"), strOrNull(fitId)}});
            return ToolResult::json(QJsonObject{{QStringLiteral("adopted_fit_id"), strOrNull(fitId)},
                                                {QStringLiteral("previous_fit_id"), strOrNull(prev)},
                                                {QStringLiteral("change_id"), changeId}});
        });
        return t;
    });

    // ── delete_astrometry_fit ───────────────────────────────────────────────
    makers.push_back([host] {
        ToolDef t;
        t.name = QStringLiteral("delete_astrometry_fit");
        t.title = QStringLiteral("Delete astrometric orbit solutions");
        t.group = QStringLiteral("astrometry");
        t.description = QStringLiteral(
            "Permanently deletes one astrometric orbit solution (fit_id) or a whole run (run_id) "
            "of a star, with the RV fits a joint RV + astrometry fit added for them. Needs the user's "
            "approval unless ASTRA is in auto mode.");
        t.inputSchema = Schema()
            .str(QStringLiteral("star_id"), QStringLiteral("Star id"), true)
            .str(QStringLiteral("fit_id"), QStringLiteral("Fit id"))
            .str(QStringLiteral("run_id"), QStringLiteral("Run id: deletes all its solutions"));
        t.risk = Risk::Destructive;
        t.handler = ToolDef::sync([host](const ToolCall& c) {
            QString pid;
            auto s = resolveStar(*host, c, &pid);
            const QString fitId = c.str(QStringLiteral("fit_id")).trimmed();
            const QString runId = c.str(QStringLiteral("run_id")).trimmed();
            if (fitId.isEmpty() == runId.isEmpty()) throw ToolError(QStringLiteral("Pass either fit_id or run_id"));
            auto& repo = host->db()->astrometry();
            QJsonArray gone;
            std::vector<as::AstrometryFitRecord> deleted;
            for (const auto& f : repo.fitsForStar(s->getId()))
                if (f.id == fitId || (!runId.isEmpty() && f.runId == runId)) {
                    if (!repo.deleteFit(f.id)) throw ToolError(QStringLiteral("Deleting %1 failed").arg(f.id));
                    gone.append(f.id);
                    deleted.push_back(f);
                }
            if (gone.isEmpty()) throw ToolError(QStringLiteral("Nothing matched on this star"));
            // The RV fits a joint fit added go with it.
            const int nRv = as::deleteJointRvFits(*host->db(), pid, s, deleted);
            postChanged(host, pid, s->getId());
            return ToolResult::json(QJsonObject{{QStringLiteral("deleted"), gone},
                                                {QStringLiteral("deleted_rv_fits"), nRv}});
        });
        return t;
    });

    for (const auto& make : makers) reg->add(make());

    rt.addReverter(QStringLiteral("best_astrometry_fit"), [host](const QJsonObject& before, const QJsonObject&) {
        QString pid;
        auto s = host->star(before.value(QStringLiteral("star_id")).toString(), &pid);
        if (!s) throw ToolError(QStringLiteral("The star no longer exists."));
        if (!host->db()->astrometry().setBest(s->getId(), before.value(QStringLiteral("fit_id")).toString()))
            throw ToolError(QStringLiteral("Could not restore the adopted astrometric fit"));
        postChanged(host, pid, s->getId());
        return 1;
    });
}

}  // namespace astra::ai
