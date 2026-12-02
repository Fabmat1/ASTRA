#include "astrometry/AstrometryService.h"

#include "catalog/CdsTapClient.h"
#include "catalog/GaiaRelease.h"
#include "core/Star.h"

#include <QFile>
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

}  // namespace astra::astrometry
