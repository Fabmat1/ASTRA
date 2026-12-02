// src/catalog/GaiaRelease.cpp

#include "catalog/GaiaRelease.h"

#include "catalog/StarMatching.h"
#include "core/Star.h"

#include <QUrlQuery>

#include <algorithm>
#include <cmath>

namespace Gaia {

namespace {

// ids per ADQL IN list. 1000 Gaia ids are about 20 kB of form body, which the
// ESA archive takes in one sync query.
constexpr int kIdsPerQuery = 1000;

QStringList splitCsvLine(const QByteArray &line) {
    QStringList out;
    QString     cur;
    bool        quoted = false;
    for (const QChar c : QString::fromUtf8(line)) {
        if (c == '"')
            quoted = !quoted;
        else if (c == ',' && !quoted) {
            out << cur.trimmed();
            cur.clear();
        } else
            cur += c;
    }
    out << cur.trimmed();
    return out;
}

double toDouble(const QString &s) {
    bool         ok = false;
    const double v  = s.toDouble(&ok);
    return ok ? v : Record::NaN;
}

bool isTrue(const QString &s) {
    const QString t = s.trimmed().toLower();
    return t == QLatin1String("true") || t == QLatin1String("t") || t == QLatin1String("1");
}

}   // namespace

QString bareId(const QString &raw) {
    return StarMatching::normalizeSourceId(raw);
}

QString dr3IdOf(const Star &star) {
    if (!star.getSourceIdDr3().trimmed().isEmpty())
        return bareId(star.getSourceIdDr3());
    // Rows written before DR4 (or with no DR4 counterpart) still hold a DR3
    // id in source_id.
    if (star.getGaiaRelease() != release())
        return bareId(star.getSourceId());
    return QString();
}

QString simbadIdent(const Star &star) {
    const QString id = dr3IdOf(star);
    return id.isEmpty() ? QString() : QStringLiteral("Gaia DR3 ") + id;
}

QString designation(const Star &star) {
    const QString id = bareId(star.getSourceId());
    if (id.isEmpty())
        return QString();
    const QString rel =
        star.getGaiaRelease() == release() ? release() : previousRelease();
    return QStringLiteral("Gaia %1 %2").arg(rel, id);
}

QStringList recordColumns() {
    return {QStringLiteral("Source"),      QStringLiteral("RA_ICRS"),
            QStringLiteral("DE_ICRS"),     QStringLiteral("pmRA"),
            QStringLiteral("pmDE"),        QStringLiteral("e_pmRA"),
            QStringLiteral("e_pmDE"),      QStringLiteral("Plx"),
            QStringLiteral("e_Plx"),       QStringLiteral("PlxBias"),
            QStringLiteral("Gmag"),        QStringLiteral("e_Gmag"),
            QStringLiteral("BPmag"),       QStringLiteral("e_BPmag"),
            QStringLiteral("RPmag"),       QStringLiteral("e_RPmag"),
            QStringLiteral("pmRApmDEcor"), QStringLiteral("PlxpmRAcor"),
            QStringLiteral("PlxpmDEcor")};
}

QHash<QString, Record> parseRecords(const QByteArray &csv) {
    QHash<QString, Record> out;
    const QList<QByteArray> lines = csv.split('\n');
    if (lines.isEmpty())
        return out;

    QHash<QString, int> col;
    const QStringList   header = splitCsvLine(lines.first().trimmed());
    for (int i = 0; i < header.size(); ++i)
        col.insert(header[i].toLower(), i);
    auto at = [&col](const QStringList &v, const char *name) {
        const int i = col.value(QLatin1String(name), -1);
        return i >= 0 && i < v.size() ? v[i] : QString();
    };
    auto num = [&](const QStringList &v, const char *name) {
        return toDouble(at(v, name));
    };

    for (int l = 1; l < lines.size(); ++l) {
        const QByteArray line = lines[l].trimmed();
        if (line.isEmpty())
            continue;
        const QStringList v = splitCsvLine(line);
        Record            r;
        r.sourceId = bareId(at(v, "source"));
        if (r.sourceId.isEmpty())
            continue;
        r.ra            = num(v, "ra_icrs");
        r.dec           = num(v, "de_icrs");
        r.pmra          = num(v, "pmra");
        r.pmdec         = num(v, "pmde");
        r.ePmra         = num(v, "e_pmra");
        r.ePmdec        = num(v, "e_pmde");
        r.plx           = num(v, "plx");
        r.ePlx          = num(v, "e_plx");
        r.plxBias       = num(v, "plxbias");
        r.gmag          = num(v, "gmag");
        r.eGmag         = num(v, "e_gmag");
        r.bp            = num(v, "bpmag");
        r.eBp           = num(v, "e_bpmag");
        r.rp            = num(v, "rpmag");
        r.eRp           = num(v, "e_rpmag");
        r.pmraPmdecCorr = num(v, "pmrapmdecor");
        r.plxPmraCorr   = num(v, "plxpmracor");
        r.plxPmdecCorr  = num(v, "plxpmdecor");
        out.insert(r.sourceId, r);
    }
    return out;
}

IdLinks parseNeighbourhood(const QByteArray &csv) {
    IdLinks                 links;
    const QList<QByteArray> lines = csv.split('\n');
    if (lines.isEmpty())
        return links;

    QHash<QString, int> col;
    const QStringList   header = splitCsvLine(lines.first().trimmed());
    for (int i = 0; i < header.size(); ++i)
        col.insert(header[i].toLower(), i);
    const int cDr3  = col.value(QStringLiteral("dr3_source_id"), -1);
    const int cDr4  = col.value(QStringLiteral("source_id"), -1);
    const int cDist = col.value(QStringLiteral("angular_distance"), -1);
    const int cProb = col.value(QStringLiteral("probable_match"), -1);
    if (cDr3 < 0 || cDr4 < 0 || cProb < 0)
        return links;

    QHash<QString, double> bestDr3, bestDr4;   // nearest distance so far
    for (int l = 1; l < lines.size(); ++l) {
        const QByteArray line = lines[l].trimmed();
        if (line.isEmpty())
            continue;
        const QStringList v = splitCsvLine(line);
        const int need = std::max({cDr3, cDr4, cProb, cDist});
        if (v.size() <= need || !isTrue(v[cProb]))
            continue;
        const QString dr3  = bareId(v[cDr3]);
        const QString dr4  = bareId(v[cDr4]);
        double        dist = cDist >= 0 ? toDouble(v[cDist]) : 0.0;
        if (std::isnan(dist))
            dist = 0.0;
        if (dr3.isEmpty() || dr4.isEmpty())
            continue;
        if (!bestDr3.contains(dr3) || dist < bestDr3.value(dr3)) {
            bestDr3.insert(dr3, dist);
            links.dr4ForDr3.insert(dr3, dr4);
        }
        if (!bestDr4.contains(dr4) || dist < bestDr4.value(dr4)) {
            bestDr4.insert(dr4, dist);
            links.dr3ForDr4.insert(dr4, dr3);
        }
    }
    return links;
}

CdsTap::Response resolveIds(QNetworkAccessManager *nam, const QStringList &idsIn,
                            QHash<QString, Resolved> &out,
                            const CdsTap::Request &req) {
    CdsTap::Response response;
    QStringList      ids;
    for (const QString &raw : idsIn) {
        const QString id = bareId(raw);
        bool          numeric = !id.isEmpty();
        for (const QChar c : id)
            numeric = numeric && c.isDigit();
        if (numeric && !ids.contains(id))
            ids << id;
    }

    IdLinks links;
    for (int i = 0; i < ids.size(); i += kIdsPerQuery) {
        const QString list = ids.mid(i, kIdsPerQuery).join(',');
        QUrlQuery     form;
        form.addQueryItem(QStringLiteral("REQUEST"), QStringLiteral("doQuery"));
        form.addQueryItem(QStringLiteral("LANG"), QStringLiteral("ADQL"));
        form.addQueryItem(QStringLiteral("FORMAT"), QStringLiteral("csv"));
        // Both directions in one go: the stored id may be either release's.
        form.addQueryItem(
            QStringLiteral("QUERY"),
            QString("SELECT dr3_source_id, source_id, angular_distance, "
                    "probable_match FROM gaiadr4.dr3_neighbourhood "
                    "WHERE dr3_source_id IN (%1) OR source_id IN (%1)")
                .arg(list));
        const CdsTap::Response r = CdsTap::postGaiaArchiveForm(nam, form, req);
        response.attempts += r.attempts;
        if (!r.ok()) {
            response.error       = r.error;
            response.cancelled   = r.cancelled;
            response.unavailable = r.unavailable;
            response.url         = r.url;
            return response;
        }
        const IdLinks part = parseNeighbourhood(r.body);
        for (auto it = part.dr4ForDr3.cbegin(); it != part.dr4ForDr3.cend(); ++it)
            links.dr4ForDr3.insert(it.key(), it.value());
        for (auto it = part.dr3ForDr4.cbegin(); it != part.dr3ForDr4.cend(); ++it)
            links.dr3ForDr4.insert(it.key(), it.value());
    }

    // A DR3 reading wins: stored and published ids are DR3 unless they were
    // written by ASTRA after the switch, and those carry gaia_release = DR4.
    for (const QString &id : ids) {
        Resolved r;
        if (links.dr4ForDr3.contains(id)) {
            r.dr4 = links.dr4ForDr3.value(id);
            r.dr3 = id;
        } else {
            r.dr4 = id;
            r.dr3 = links.dr3ForDr4.value(id);
        }
        out.insert(id, r);
    }
    response.url = CdsTap::gaiaArchiveTapUrl();
    return response;
}

CdsTap::Response fetchRecords(QNetworkAccessManager *nam, const QStringList &dr4Ids,
                              QHash<QString, Record> &out,
                              const CdsTap::Request &req) {
    CdsTap::VizierLookup lookup;
    lookup.table     = lookupTable();
    lookup.columns   = recordColumns();
    lookup.keyColumn = QStringLiteral("Source");
    for (const QString &id : dr4Ids) {
        const QString b = bareId(id);
        if (!b.isEmpty() && !lookup.keys.contains(b))
            lookup.keys << b;
    }
    if (lookup.keys.isEmpty())
        return CdsTap::Response{};

    const CdsTap::Response r = CdsTap::lookupVizier(nam, lookup, req);
    if (r.ok()) {
        const QHash<QString, Record> recs = parseRecords(r.body);
        for (auto it = recs.cbegin(); it != recs.cend(); ++it)
            out.insert(it.key(), it.value());
    }
    return r;
}

bool applyRecord(Star &star, const Record &rec, bool overwrite) {
    bool changed = false;

    auto setStr = [&](const QString &now, const QString &want,
                      void (Star::*setter)(const QString &)) {
        if (now != want) {
            (star.*setter)(want);
            changed = true;
        }
    };
    // Keep a "Gaia DR3 ..." style prefix out of source_id from here on: a bare
    // number is what the matching code and every archive client expect.
    setStr(star.getSourceId(), rec.sourceId, &Star::setSourceId);
    if (!rec.dr3SourceId.isEmpty())
        setStr(star.getSourceIdDr3(), rec.dr3SourceId, &Star::setSourceIdDr3);

    // Filling keeps values the star already had (an imported table's own
    // astrometry, say); the row is then not wholly DR4 and stays pending.
    bool keptOwn = false;
    auto set = [&](double now, double v, void (Star::*setter)(double)) {
        if (!overwrite && Star::isSet(now)) {
            keptOwn = true;
            return;
        }
        if (!overwrite && std::isnan(v))
            return;
        const bool same = (std::isnan(now) && std::isnan(v)) || now == v;
        if (!same) {
            (star.*setter)(v);
            changed = true;
        }
    };

    // Positions are only filled, never replaced: a star's coordinates may be
    // the user's own, and the DR3 (J2016.0) and DR4 (J2017.5) positions
    // differ by 1.5 years of proper motion at most.
    if (!Star::isSet(star.getRa()) || !Star::isSet(star.getDec())) {
        if (!std::isnan(rec.ra) && !std::isnan(rec.dec)) {
            star.setRa(rec.ra);
            star.setDec(rec.dec);
            changed = true;
        }
    }
    set(star.getPmra(), rec.pmra, &Star::setPmra);
    set(star.getPmdec(), rec.pmdec, &Star::setPmdec);
    set(star.getEPmra(), rec.ePmra, &Star::setEPmra);
    set(star.getEPmdec(), rec.ePmdec, &Star::setEPmdec);
    set(star.getPlx(), rec.plx, &Star::setPlx);
    set(star.getEPlx(), rec.ePlx, &Star::setEPlx);
    set(star.getGmag(), rec.gmag, &Star::setGmag);
    set(star.getEGmag(), rec.eGmag, &Star::setEGmag);
    set(star.getBp(), rec.bp, &Star::setBp);
    set(star.getEBp(), rec.eBp, &Star::setEBp);
    set(star.getRp(), rec.rp, &Star::setRp);
    set(star.getERp(), rec.eRp, &Star::setERp);
    set(star.getPmraPmdecCorr(), rec.pmraPmdecCorr, &Star::setPmraPmdecCorr);
    set(star.getPlxPmraCorr(), rec.plxPmraCorr, &Star::setPlxPmraCorr);
    set(star.getPlxPmdecCorr(), rec.plxPmdecCorr, &Star::setPlxPmdecCorr);

    const double bpRp = Star::isSet(star.getBp()) && Star::isSet(star.getRp())
                            ? star.getBp() - star.getRp()
                            : Record::NaN;
    if (!overwrite && Star::isSet(star.getBpRp()))
        keptOwn = keptOwn || !(Star::isSet(bpRp) && star.getBpRp() == bpRp);
    else
        set(star.getBpRp(), bpRp, &Star::setBpRp);
    if (overwrite || !keptOwn)
        setStr(star.getGaiaRelease(), release(), &Star::setGaiaRelease);
    return changed;
}

}   // namespace Gaia
