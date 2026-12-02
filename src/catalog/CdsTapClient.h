// src/utils/CdsTapClient.h
//
// Synchronous helper for the CDS TAP services (VizieR / SIMBAD).
//
// The TAPVizieR cluster answers roughly one request in five with a transient
// failure: 503 "TAP service too busy", or 400 "Incorrect ADQL query: 1
// unresolved identifiers" from a backend whose catalogue metadata is out of
// sync. Both are independent of the query itself - the very same POST succeeds
// on the next try - so every VizieR call in ASTRA goes through here, which
// retries across the CDS mirrors before giving up and reports the server's own
// error text instead of a bare "server replied: 400".

#ifndef CDSTAPCLIENT_H
#define CDSTAPCLIENT_H

#include <QByteArray>
#include <QString>
#include <QStringList>

#include <atomic>
#include <functional>

class QHttpMultiPart;
class QNetworkAccessManager;
class QUrlQuery;

namespace CdsTap {

// Canonical service endpoints (the u-strasbg.fr names are legacy aliases).
const QStringList &vizierMirrors();

// SIMBAD is served by CDS and mirrored at the CfA (simbad.harvard.edu), which
// answers sim-script and sim-tap identically. Base URLs without a path, CDS
// first. CDS was down for weeks in November 2026 while the CfA kept working.
// The environment variable ASTRA_SIMBAD_MIRRORS (comma-separated bases)
// replaces the list.
const QStringList &simbadMirrors();

// The SIMBAD base to point a browser at: the mirror that last answered a
// query, else CDS unless CDS has failed recently.
QString simbadWebBase();

// ESA's own Gaia archive, independent of CDS: the only source of Gaia DR4
// (see catalog/GaiaRelease.h), and the fallback for DR3 lookups when every
// VizieR front end is down.
QString gaiaArchiveTapUrl();

// Whether a host has failed at the transport level within the last few
// minutes (see Request::trackHealth).
bool isHostDown(const QString &url);

struct Response {
    QByteArray body;
    QString    error;   // empty on success
    QString    url;     // mirror that produced this result
    int        attempts = 0;
    bool       cancelled = false;   // caller's flag went up mid-request
    // Absolute target of a 3xx that was not followed, set only when the
    // caller asked for manual redirects. UWS job submission answers 303 with
    // the job URL in Location and nothing in the body, so that header is the
    // only handle on the job.
    QString    redirectUrl;
    // Every attempt failed for reasons of the service rather than the query
    // (busy, down, timed out), so the same request may work elsewhere.
    bool       unavailable = false;
    // Answered by a VizieR ASU mirror because TAPVizieR was unavailable.
    bool       viaAsu = false;
    // Answered by the ESA Gaia archive because TAPVizieR was unavailable.
    bool       viaGaiaArchive = false;

    bool ok() const { return error.isEmpty(); }
};

// Reports bytes received / total for the attempt currently in flight.
using ProgressFn = std::function<void(qint64, qint64)>;

// Per-call knobs. Constructible from a plain timeout so the many
// `postVizierForm(nam, form, 30000)` call sites read unchanged.
//
// `cancel` matters for the archive clients: their discovery loops run on
// worker threads and can sit for minutes inside one request, so without a
// flag to poll here, "Stop" would not take effect until the service answers.
// `maxAttempts` bounds the retry loop for callers that issue one request per
// star and cannot afford the full mirror rotation on every one of them.
struct Request {
    int timeoutMs   = 60000;   // per attempt
    int maxAttempts = 0;       // 0 = the service default
    const std::atomic<bool>* cancel = nullptr;
    ProgressFn onProgress;
    // Off for UWS: a 3xx is the answer there, not a detour to it, and
    // following it would discard the Location the job lives at.
    bool followRedirects = true;
    // Off for services whose front end stalls Qt's HTTP/2 negotiation on a
    // fresh connection (China-VO / LAMOST): they are then spoken to in 1.1.
    bool allowHttp2 = true;
    // Remember hosts that fail at the transport level (timeout, connection
    // refused, an HTML error page instead of a TAP document) for a few
    // minutes, try them last, and give up early once every endpoint of the
    // call is known down. Set by the mirror-rotating helpers below; off for
    // generic GETs, where a 404 may just mean a missing file.
    bool trackHealth = false;

    Request() = default;
    Request(int ms) : timeoutMs(ms) {}   // NOLINT(google-explicit-constructor)
};

// POST an application/x-www-form-urlencoded TAP request (REQUEST, LANG,
// FORMAT, QUERY, ...) to VizieR, retrying transient failures.
Response postVizierForm(QNetworkAccessManager *nam, const QUrlQuery &form,
                        const Request &req);

// Same, for requests that need multipart/form-data (VOTable uploads). The
// factory is invoked once per attempt because a QHttpMultiPart cannot be
// replayed.
Response postVizierMultipart(QNetworkAccessManager                     *nam,
                             const std::function<QHttpMultiPart *()> &makeBody,
                             const Request                            &req);

// Generic-endpoint variants for non-CDS services (ESO TAP, SkyServer, SSAP,
// ...): same retry/backoff loop and TAP error extraction, but against one
// explicit URL instead of the VizieR mirror rotation.
Response postForm(QNetworkAccessManager *nam, const QString &url,
                  const QUrlQuery &form, const Request &req);

Response postMultipart(QNetworkAccessManager                     *nam,
                       const QString                             &url,
                       const std::function<QHttpMultiPart *()> &makeBody,
                       const Request                            &req);

Response get(QNetworkAccessManager *nam, const QString &url,
             const Request &req);

// SIMBAD sim-script (the script as the multipart "scriptFile") and sim-tap
// (sync TAP form), rotated over simbadMirrors(). A SIMBAD "::error::" block
// is a successful reply here; the caller parses it.
Response postSimbadScript(QNetworkAccessManager *nam, const QString &script,
                          const Request &req);
Response postSimbadTap(QNetworkAccessManager *nam, const QUrlQuery &form,
                       const Request &req);

// Sync TAP form against the ESA Gaia archive (gaiaArchiveTapUrl()).
Response postGaiaArchiveForm(QNetworkAccessManager *nam, const QUrlQuery &form,
                             const Request &req);
Response postGaiaArchiveMultipart(QNetworkAccessManager                     *nam,
                                  const std::function<QHttpMultiPart *()> &makeBody,
                                  const Request                            &req);

// The gaia_source expression for a VizieR I/355/gaiadr3-style column, or
// an empty string for a column with no mapping. gaiadr3 and gaiadr4 share the
// column names. Magnitude errors are derived
// the way VizieR derives them (flux error plus the band zero-point error), so
// the values agree with VizieR's to the printed digit.
QString gaiaArchiveExpression(const QString &vizierColumn);

// "expr AS \"Col\", ..." for `columns`, each expression prefixed with
// `tableAlias.` when one is given. False when any column has no mapping.
bool gaiaArchiveSelectList(const QStringList &columns, const QString &tableAlias,
                           QString &out);

// The rows of one VizieR table whose integer `keyColumn` is one of `keys`:
// the Gaia by-source_id lookups. Unlike free ADQL this has an ASU
// (viz-bin) equivalent, and the ASU front ends are separate services from the
// TAP cluster - on 2026-10-18 TAPVizieR answered every request with a 503
// while CDS's ASU kept working.
struct VizierLookup {
    QString     table;       // "I/355/gaiadr3", or Gaia::lookupTable()
    QStringList columns;     // output columns, VizieR names
    QString     keyColumn;   // "Source"
    QStringList keys;        // decimal integers
};

struct AsuMirror {
    QString url;
    // The CfA mirror answers a comma-separated list with no rows at all (or
    // not at all), so it is asked one key per request.
    bool    acceptsLists;
};

// CDS first, then CfA and IDIA (Cape Town). NAOJ, IUCAA, China-VO and INASAN
// timed out or refused connections when this was written; IDIA, like the
// CfA, answers one key per request.
const QList<AsuMirror> &vizierAsuMirrors();

// Runs the lookup on TAPVizieR and, when TAP is unavailable, repeats it on
// the ESA Gaia archive (I/355/gaiadr3 only) and then the ASU mirrors. A
// lookup of Gaia::lookupTable() (DR4) goes to the ESA archive alone. Either way the body is CSV with `columns` as the header,
// so callers parse one format. A query TAP rejects is not retried on ASU.
Response lookupVizier(QNetworkAccessManager *nam, const VizierLookup &lookup,
                      const Request &req);

// --- Exposed for tests ---------------------------------------------------

// Splits keys into comma-joined lists of at most `maxChars` characters. CDS's
// ASU answers a constraint past about 4000 characters with an empty table
// rather than an error, so the lists must stay below that.
QStringList chunkKeys(const QStringList &keys, int maxChars);

// Converts an asu-tsv reply into CSV with exactly `columns`, in that order;
// columns the reply lacks come out empty and are named in `missing`. Returns
// false when the reply holds no table at all, which is how ASU reports an
// unknown catalogue or a constraint it cannot parse.
bool asuTsvToCsv(const QByteArray &tsv, const QStringList &columns,
                 QByteArray &csv, QStringList *missing = nullptr);

}   // namespace CdsTap

#endif   // CDSTAPCLIENT_H
