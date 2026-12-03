#include "db/AstrometryRepository.h"

#include "app/Logger.h"
#include "core/AsymmetricErrors.h"
#include "core/StableIds.h"
#include "db/DBAccess.h"
#include "db/SqlValue.h"

#include <QJsonDocument>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QSqlRecord>
#include <QTimeZone>

using namespace astra::astrometry;

namespace {

const QStringList& scalarFitColumns()
{
    static const QStringList c = {
        "id", "star_id", "run_id", "created_at", "is_best_fit", "method", "rank", "probability",
        "delta_bic", "chi2", "chi2_no_jitter", "rms", "ln_like", "acceptance", "n_used",
        "period_exceeds_baseline", "config_json", "results_json"};
    return c;
}

const QStringList& allFitColumns()
{
    static const QStringList c = [] {
        QStringList cols = scalarFitColumns();
        for (const QString& q : solutionQuantities()) cols << q << q + "_error_up" << q + "_error_down";
        return cols;
    }();
    return c;
}

QString json(const QJsonObject& o)
{
    return o.isEmpty() ? QString() : QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact));
}

QJsonObject parse(const QVariant& v)
{
    return QJsonDocument::fromJson(v.toString().toUtf8()).object();
}

AstrometryFitRecord fitFromQuery(const QSqlQuery& q)
{
    const QSqlRecord rec = q.record();
    auto val = [&](const char* c) { return q.value(rec.indexOf(QLatin1String(c))); };
    auto dbl = [&](const QString& c) { return SqlValue::toDoubleOrNaN(q, rec.indexOf(c)); };
    AstrometryFitRecord f;
    f.id = val("id").toString();
    f.starId = val("star_id").toString();
    f.runId = val("run_id").toString();
    f.createdAt = QDateTime::fromString(val("created_at").toString(), Qt::ISODateWithMs);
    f.createdAt.setTimeZone(QTimeZone::UTC);
    f.isBest = val("is_best_fit").toInt() != 0;
    f.method = val("method").toString();
    f.rank = val("rank").toInt();
    f.probability = dbl("probability");
    f.deltaBic = dbl("delta_bic");
    f.chi2 = dbl("chi2");
    f.chi2NoJitter = dbl("chi2_no_jitter");
    f.rms = dbl("rms");
    f.lnLike = dbl("ln_like");
    f.acceptance = dbl("acceptance");
    f.nUsed = val("n_used").toInt();
    f.periodExceedsBaseline = val("period_exceeds_baseline").toInt() != 0;
    f.config = parse(val("config_json"));
    f.results = parse(val("results_json"));
    for (const QString& name : solutionQuantities()) {
        Estimate e;
        e.median = dbl(name);
        e.hi = e.median + dbl(name + "_error_up");
        e.lo = e.median - dbl(name + "_error_down");
        e.best = e.median;
        f.q[name] = e;
    }
    // The value at maximum posterior lives in results_json.
    const QJsonObject bestQ = f.results.value("best_quantities").toObject();
    for (auto it = bestQ.begin(); it != bestQ.end(); ++it)
        if (it.value().isDouble() && f.q.count(it.key())) f.q[it.key()].best = it.value().toDouble();
    return f;
}

}  // namespace

AstrometryRepository::AstrometryRepository(DBAccess& db) : _db(db) {}

QStringList AstrometryRepository::createTableSql()
{
    const QString epochs = QStringLiteral(R"(
        CREATE TABLE IF NOT EXISTS astrometry_epochs (
            id TEXT PRIMARY KEY,
            star_id TEXT NOT NULL,
            source_id TEXT,
            release TEXT,
            origin TEXT,
            fetched_at TEXT,
            n_transits INTEGER DEFAULT 0,
            n_active INTEGER DEFAULT 0,
            baseline_days REAL,
            data_json TEXT,
            FOREIGN KEY (star_id) REFERENCES stars(id) ON DELETE CASCADE
        )
    )");
    QStringList cols = {
        "id TEXT PRIMARY KEY",
        "star_id TEXT NOT NULL",
        "run_id TEXT",
        "created_at TEXT",
        "is_best_fit INTEGER DEFAULT 0",
        "method TEXT",
        "rank INTEGER",
        "probability REAL",
        "delta_bic REAL",
        "chi2 REAL",
        "chi2_no_jitter REAL",
        "rms REAL",
        "ln_like REAL",
        "acceptance REAL",
        "n_used INTEGER",
        "period_exceeds_baseline INTEGER DEFAULT 0",
        "config_json TEXT",
        "results_json TEXT",
    };
    for (const QString& q : solutionQuantities())
        cols << q + " REAL" << q + "_error_up REAL" << q + "_error_down REAL";
    cols << "FOREIGN KEY (star_id) REFERENCES stars(id) ON DELETE CASCADE";
    const QString fits =
        QStringLiteral("CREATE TABLE IF NOT EXISTS astrometry_fits (\n  %1\n)").arg(cols.join(",\n  "));
    return {epochs, fits};
}

QStringList AstrometryRepository::indexSql()
{
    return {QStringLiteral("CREATE INDEX IF NOT EXISTS idx_astrometry_epochs_star ON astrometry_epochs(star_id)"),
            QStringLiteral("CREATE INDEX IF NOT EXISTS idx_astrometry_fits_star ON astrometry_fits(star_id)")};
}

bool AstrometryRepository::saveEpochs(const QString& starId, const EpochAstrometry& ea)
{
    // One row per star. A copied star carries a row under a random id (the copy
    // does not know about stable ids), so drop any other row of the star first.
    const QString id = astra::ids::astrometryIdFor(starId);
    {
        QSqlQuery del(_db.threadConnection());
        del.prepare("DELETE FROM astrometry_epochs WHERE star_id = :s AND id <> :id");
        del.bindValue(":s", starId);
        del.bindValue(":id", id);
        del.exec();
    }
    QSqlQuery q(_db.threadConnection());
    q.prepare(QStringLiteral(
        "INSERT OR REPLACE INTO astrometry_epochs (id, star_id, source_id, release, origin, fetched_at, "
        "n_transits, n_active, baseline_days, data_json) VALUES (:id, :star_id, :source_id, :release, "
        ":origin, :fetched_at, :n_transits, :n_active, :baseline_days, :data_json)"));
    q.bindValue(":id", id);
    q.bindValue(":star_id", starId);
    q.bindValue(":source_id", ea.sourceId);
    q.bindValue(":release", ea.release);
    q.bindValue(":origin", SqlValue::textOrNull(ea.origin));
    q.bindValue(":fetched_at",
                ea.fetchedAt.isValid() ? QVariant(ea.fetchedAt.toUTC().toString(Qt::ISODateWithMs)) : QVariant());
    q.bindValue(":n_transits", static_cast<int>(ea.transits.size()));
    q.bindValue(":n_active", ea.activeCount());
    q.bindValue(":baseline_days", SqlValue::fromDouble(ea.baselineDays()));
    q.bindValue(":data_json", json(ea.toJson()));
    if (!q.exec()) {
        LOG_ERROR("Astrometry", QStringLiteral("Saving epoch astrometry of star %1 failed: %2")
                                    .arg(starId, q.lastError().text()));
        return false;
    }
    return refreshStarSummary(starId);
}

std::optional<EpochAstrometry> AstrometryRepository::epochsForStar(const QString& starId)
{
    QSqlQuery q(_db.threadConnection());
    q.prepare("SELECT data_json FROM astrometry_epochs WHERE star_id = :s ORDER BY fetched_at DESC LIMIT 1");
    q.bindValue(":s", starId);
    if (!q.exec() || !q.next()) return std::nullopt;
    return EpochAstrometry::fromJson(parse(q.value(0)));
}

bool AstrometryRepository::deleteEpochs(const QString& starId)
{
    QSqlQuery q(_db.threadConnection());
    q.prepare("DELETE FROM astrometry_epochs WHERE star_id = :s");
    q.bindValue(":s", starId);
    return q.exec() && refreshStarSummary(starId);
}

QHash<QString, int> AstrometryRepository::transitCounts(const QString& projectId)
{
    QHash<QString, int> out;
    QSqlQuery q(_db.threadConnection());
    q.prepare("SELECT a.star_id, a.n_transits FROM astrometry_epochs a JOIN stars s ON s.id = a.star_id "
              "WHERE s.project_id = :p");
    q.bindValue(":p", projectId);
    if (q.exec())
        while (q.next()) out.insert(q.value(0).toString(), q.value(1).toInt());
    return out;
}

bool AstrometryRepository::saveFit(const AstrometryFitRecord& f)
{
    QStringList ph;
    for (const QString& c : allFitColumns()) ph << ":" + c;
    QSqlQuery q(_db.threadConnection());
    q.prepare(QStringLiteral("INSERT OR REPLACE INTO astrometry_fits (%1) VALUES (%2)")
                  .arg(allFitColumns().join(", "), ph.join(", ")));
    q.bindValue(":id", f.id);
    q.bindValue(":star_id", f.starId);
    q.bindValue(":run_id", SqlValue::textOrNull(f.runId));
    q.bindValue(":created_at",
                f.createdAt.isValid() ? QVariant(f.createdAt.toUTC().toString(Qt::ISODateWithMs)) : QVariant());
    q.bindValue(":is_best_fit", f.isBest ? 1 : 0);
    q.bindValue(":method", f.method);
    q.bindValue(":rank", f.rank);
    q.bindValue(":probability", SqlValue::fromDouble(f.probability));
    q.bindValue(":delta_bic", SqlValue::fromDouble(f.deltaBic));
    q.bindValue(":chi2", SqlValue::fromDouble(f.chi2));
    q.bindValue(":chi2_no_jitter", SqlValue::fromDouble(f.chi2NoJitter));
    q.bindValue(":rms", SqlValue::fromDouble(f.rms));
    q.bindValue(":ln_like", SqlValue::fromDouble(f.lnLike));
    q.bindValue(":acceptance", SqlValue::fromDouble(f.acceptance));
    q.bindValue(":n_used", f.nUsed);
    q.bindValue(":period_exceeds_baseline", f.periodExceedsBaseline ? 1 : 0);
    q.bindValue(":config_json", SqlValue::textOrNull(json(f.config)));
    QJsonObject results = f.results;
    QJsonObject bestQ;
    for (const auto& [name, e] : f.q)
        if (std::isfinite(e.best)) bestQ[name] = e.best;
    results["best_quantities"] = bestQ;
    q.bindValue(":results_json", SqlValue::textOrNull(json(results)));
    for (const QString& name : solutionQuantities()) {
        const auto it = f.q.find(name);
        const double nan = std::numeric_limits<double>::quiet_NaN();
        const Estimate e = it == f.q.end() ? Estimate{nan, nan, nan, nan} : it->second;
        q.bindValue(":" + name, SqlValue::fromDouble(e.median));
        q.bindValue(":" + name + "_error_up", SqlValue::fromDouble(e.errUp()));
        q.bindValue(":" + name + "_error_down", SqlValue::fromDouble(e.errDown()));
    }
    if (!q.exec()) {
        LOG_ERROR("Astrometry",
                  QStringLiteral("Saving astrometric fit %1 failed: %2").arg(f.id, q.lastError().text()));
        return false;
    }
    return refreshStarSummary(f.starId);
}

bool AstrometryRepository::saveFits(const std::vector<AstrometryFitRecord>& fits)
{
    QSqlDatabase db = _db.threadConnection();
    const bool own = db.transaction();
    for (const AstrometryFitRecord& f : fits)
        if (!saveFit(f)) {
            if (own) db.rollback();
            return false;
        }
    return !own || db.commit();
}

std::vector<AstrometryFitRecord> AstrometryRepository::fitsForStar(const QString& starId)
{
    std::vector<AstrometryFitRecord> out;
    QSqlQuery q(_db.threadConnection());
    q.prepare("SELECT * FROM astrometry_fits WHERE star_id = :s ORDER BY created_at DESC, run_id, rank, id");
    q.bindValue(":s", starId);
    if (!q.exec()) return out;
    while (q.next()) out.push_back(fitFromQuery(q));
    return out;
}

std::optional<AstrometryFitRecord> AstrometryRepository::fitById(const QString& id)
{
    QSqlQuery q(_db.threadConnection());
    q.prepare("SELECT * FROM astrometry_fits WHERE id = :id");
    q.bindValue(":id", id);
    if (!q.exec() || !q.next()) return std::nullopt;
    return fitFromQuery(q);
}

bool AstrometryRepository::deleteFit(const QString& id)
{
    QString starId;
    {
        QSqlQuery s(_db.threadConnection());
        s.prepare("SELECT star_id FROM astrometry_fits WHERE id = :id");
        s.bindValue(":id", id);
        if (s.exec() && s.next()) starId = s.value(0).toString();
    }
    QSqlQuery q(_db.threadConnection());
    q.prepare("DELETE FROM astrometry_fits WHERE id = :id");
    q.bindValue(":id", id);
    if (!q.exec()) return false;
    return starId.isEmpty() || refreshStarSummary(starId);
}

bool AstrometryRepository::deleteFitsForStar(const QString& starId)
{
    QSqlQuery q(_db.threadConnection());
    q.prepare("DELETE FROM astrometry_fits WHERE star_id = :s");
    q.bindValue(":s", starId);
    return q.exec() && refreshStarSummary(starId);
}

bool AstrometryRepository::setBest(const QString& starId, const QString& fitId)
{
    QSqlDatabase db = _db.threadConnection();
    const bool own = db.transaction();
    QSqlQuery off(db);
    off.prepare("UPDATE astrometry_fits SET is_best_fit = 0 WHERE star_id = :s AND is_best_fit <> 0");
    off.bindValue(":s", starId);
    bool ok = off.exec();
    if (ok && !fitId.isEmpty()) {
        QSqlQuery on(db);
        on.prepare("UPDATE astrometry_fits SET is_best_fit = 1 WHERE id = :id AND star_id = :s");
        on.bindValue(":id", fitId);
        on.bindValue(":s", starId);
        ok = on.exec() && on.numRowsAffected() == 1;
    }
    ok = ok && refreshStarSummary(starId);
    if (own) {
        if (ok) db.commit();
        else db.rollback();
    }
    return ok;
}

StarAstrometrySummary AstrometryRepository::summaryForStar(const QString& starId)
{
    namespace aq = astra::astrom;
    StarAstrometrySummary s;
    {
        QSqlQuery q(_db.threadConnection());
        q.prepare("SELECT n_transits FROM astrometry_epochs WHERE star_id = :s ORDER BY fetched_at DESC LIMIT 1");
        q.bindValue(":s", starId);
        if (q.exec() && q.next()) s.nTransits = q.value(0).toInt();
    }
    {
        QSqlQuery q(_db.threadConnection());
        q.prepare("SELECT MAX(delta_bic) FROM astrometry_fits WHERE star_id = :s AND run_id = "
                  "(SELECT run_id FROM astrometry_fits WHERE star_id = :s2 AND method = 'mcmc' "
                  "ORDER BY created_at DESC LIMIT 1)");
        q.bindValue(":s", starId);
        q.bindValue(":s2", starId);
        if (q.exec() && q.next()) s.bestDeltaBic = SqlValue::toDoubleOrNaN(q, 0);
    }
    QSqlQuery q(_db.threadConnection());
    q.prepare("SELECT * FROM astrometry_fits WHERE star_id = :s AND is_best_fit <> 0 "
              "ORDER BY created_at DESC LIMIT 1");
    q.bindValue(":s", starId);
    if (!q.exec() || !q.next()) return s;
    const QSqlRecord rec = q.record();
    auto dbl = [&](const QString& c) { return SqlValue::toDoubleOrNaN(q, rec.indexOf(c)); };
    s.fitId = q.value(rec.indexOf("id")).toString();
    s.deltaBic = dbl("delta_bic");
    s.probability = dbl("probability");
    for (int i = 0; i < aq::QtyCount; ++i) {
        const QString col = QLatin1String(aq::info(i).fitColumn);
        s.value[i] = dbl(col);
        const double up = dbl(col + "_error_up"), down = dbl(col + "_error_down");
        if (!std::isfinite(s.value[i]) || (!std::isfinite(up) && !std::isfinite(down))) continue;
        const AsymErr::StoredError e = AsymErr::toStorage(up, down);
        s.err[i] = e.sym;
        s.errUp[i] = e.up;
        s.errDown[i] = e.down;
    }
    return s;
}

bool AstrometryRepository::writeStarSummary(const QString& starId, const StarAstrometrySummary& s)
{
    namespace aq = astra::astrom;
    static const QString sql = [] {
        QStringList assign;
        for (const auto& col : aq::starColumns()) assign << col.first + " = :" + col.first;
        return QStringLiteral("UPDATE stars SET %1 WHERE id = :star_id").arg(assign.join(", "));
    }();
    QSqlQuery q(_db.threadConnection());
    q.prepare(sql);
    bindStarAstrometrySummary(q, s);
    q.bindValue(":star_id", starId);
    if (!q.exec()) {
        LOG_ERROR("Astrometry", QStringLiteral("Writing the astrometry summary of star %1 failed: %2")
                                    .arg(starId, q.lastError().text()));
        return false;
    }
    return true;
}

bool AstrometryRepository::refreshStarSummary(const QString& starId, StarAstrometrySummary* out)
{
    const StarAstrometrySummary s = summaryForStar(starId);
    if (out) *out = s;
    return writeStarSummary(starId, s);
}

void bindStarAstrometrySummary(QSqlQuery& q, const StarAstrometrySummary& s)
{
    namespace aq = astra::astrom;
    const bool has = s.hasFit();
    const double nan = StarAstrometrySummary::nan;
    q.bindValue(":astrom_fit_id", has ? QVariant(s.fitId) : QVariant());
    q.bindValue(":astrom_delta_bic", SqlValue::fromDouble(has ? s.deltaBic : nan));
    q.bindValue(":astrom_probability", SqlValue::fromDouble(has ? s.probability : nan));
    q.bindValue(":astrom_n_transits", s.hasData() ? QVariant(s.nTransits) : QVariant());
    q.bindValue(":astrom_best_delta_bic", SqlValue::fromDouble(s.bestDeltaBic));
    for (int i = 0; i < aq::QtyCount; ++i) {
        q.bindValue(":" + aq::starValueColumn(i), SqlValue::fromDouble(has ? s.value[i] : nan));
        q.bindValue(":" + aq::starErrorColumn(i), SqlValue::fromDouble(has ? s.err[i] : nan));
        q.bindValue(":" + aq::starErrorUpColumn(i), SqlValue::fromDouble(has ? s.errUp[i] : nan));
        q.bindValue(":" + aq::starErrorDownColumn(i), SqlValue::fromDouble(has ? s.errDown[i] : nan));
    }
}
