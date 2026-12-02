// src/catalog/GaiaRelease.h
//
// The Gaia data release ASTRA works with, and the bridge from the one before.
//
// Gaia DR4 (2026-12-02) replaced DR3 everywhere ASTRA queries Gaia. Three
// things changed that callers must not hard-code:
//   * the table: gaiadr4.gaia_source on the ESA archive. VizieR had no DR4
//     table on release day, so lookups go to ESA (CdsTap::lookupVizier routes
//     lookupTable() there);
//   * the reference epoch: J2017.5 (DR3 was J2016.0);
//   * some source_ids: about 1.6% of DR3 sources carry a new id in DR4. The
//     archive's gaiadr4.dr3_neighbourhood links the two, and SIMBAD, the TIC
//     and most published tables still name stars by their DR3 id, so a star
//     keeps that id in source_id_dr3.

#ifndef GAIARELEASE_H
#define GAIARELEASE_H

#include <QDate>
#include <QHash>
#include <QString>
#include <QStringList>

#include <limits>

#include "catalog/CdsTapClient.h"

class QNetworkAccessManager;
class Star;

namespace Gaia {

inline QString release() { return QStringLiteral("DR4"); }
inline QString label() { return QStringLiteral("Gaia DR4"); }
inline QString previousRelease() { return QStringLiteral("DR3"); }

// The archive table, for ADQL written directly against the ESA archive.
inline QString sourceTable() { return QStringLiteral("gaiadr4.gaia_source"); }
// CdsTap::VizierLookup::table value for Gaia lookups by source_id. The
// columns stay VizieR's names ("Source", "RA_ICRS", "Plx", ...), mapped to
// gaia_source by CdsTap::gaiaArchiveExpression().
inline QString lookupTable() { return sourceTable(); }

inline constexpr double kRefEpoch = 2017.5;   // Julian year of ra/dec

// Stars still holding DR3 values are refreshed from DR4 automatically from
// this date on; until then only by hand (Data > Refresh from Gaia DR4). The
// week's grace keeps ASTRA off the archive while it is swamped after the
// release.
inline QDate autoRefreshFrom() { return QDate(2026, 12, 9); }

// The catalogue number in "Gaia DR3 123...", "Gaia DR4 123..." or a bare id.
QString bareId(const QString &raw);

// The DR3 id SIMBAD and other DR3-keyed services know the star by, or an
// empty string when it is unknown (a DR4-only source).
QString dr3IdOf(const Star &star);
// "Gaia DR3 <id>" for SIMBAD, or empty (see dr3IdOf).
QString simbadIdent(const Star &star);
// The star's Gaia designation in the release its source_id belongs to:
// "Gaia DR4 <id>", or "Gaia DR3 <id>" for a row not moved to DR4 yet. Empty
// without a source_id.
QString designation(const Star &star);

// One gaia_source row in the units ASTRA stores.
struct Record {
    static constexpr double NaN = std::numeric_limits<double>::quiet_NaN();
    QString sourceId;      // DR4
    QString dr3SourceId;   // empty when the source has no DR3 counterpart
    double ra = NaN, dec = NaN;
    double pmra = NaN, pmdec = NaN, ePmra = NaN, ePmdec = NaN;
    double plx = NaN, ePlx = NaN;
    double plxBias = NaN;   // tentative_parallax_bias [mas]
    double gmag = NaN, eGmag = NaN, bp = NaN, eBp = NaN, rp = NaN, eRp = NaN;
    double pmraPmdecCorr = NaN, plxPmraCorr = NaN, plxPmdecCorr = NaN;
};

// VizieR-style column names of a Record, the header fetchRecords asks for.
QStringList recordColumns();

// Parses lookup CSV (header = recordColumns(), any order) into records keyed
// by source_id. Exposed for tests.
QHash<QString, Record> parseRecords(const QByteArray &csv);

// DR3 <-> DR4 id pairs from gaiadr4.dr3_neighbourhood rows (CSV with
// dr3_source_id, source_id, angular_distance, probable_match). Only probable
// matches count; among several, the nearest wins. Exposed for tests.
struct IdLinks {
    QHash<QString, QString> dr4ForDr3;
    QHash<QString, QString> dr3ForDr4;
};
IdLinks parseNeighbourhood(const QByteArray &csv);

// Resolves ids that may be DR3 or DR4 numbers. For each input id the result
// holds the DR4 id to query and the matching DR3 id (when there is one). An
// input that is a DR3 id with a probable DR4 match maps to that match; one
// that is not maps to itself.
struct Resolved {
    QString dr4;
    QString dr3;
};
CdsTap::Response resolveIds(QNetworkAccessManager *nam, const QStringList &ids,
                            QHash<QString, Resolved> &out,
                            const CdsTap::Request &req);

// gaia_source rows for DR4 ids, keyed by DR4 source_id.
CdsTap::Response fetchRecords(QNetworkAccessManager *nam, const QStringList &dr4Ids,
                              QHash<QString, Record> &out,
                              const CdsTap::Request &req);

// Copies a record into a star. With overwrite the Gaia columns are replaced
// (a value DR4 lacks is cleared, not left at its DR3 value); without, only
// unset ones are filled. Sets source_id and source_id_dr3 in both modes, and
// gaia_release unless filling kept some of the star's own values. Positions
// are only ever filled. Returns whether anything changed.
bool applyRecord(Star &star, const Record &rec, bool overwrite);

}   // namespace Gaia

#endif // GAIARELEASE_H
