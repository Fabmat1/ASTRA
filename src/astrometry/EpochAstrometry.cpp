#include "astrometry/EpochAstrometry.h"

#include <QHash>
#include <QJsonArray>
#include <QRegularExpression>
#include <QUrl>
#include <QUrlQuery>
#include <QXmlStreamReader>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace astra::astrometry {

namespace {

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

// ── Minimal VOTable reader: FIELD metadata + BINARY2 / BINARY / TABLEDATA ────

struct FieldInfo {
    QString name;
    QString datatype;
    bool variable = false;   ///< arraysize contains '*'
    int fixedCount = 1;      ///< element count when not variable
    bool isArray = false;
};

/// One cell: numbers as double and, for integer types, exactly as int64
/// (obs_time_tcb in ns since 2010 exceeds the 53-bit double mantissa).
struct Cell {
    std::vector<double> d;
    std::vector<qint64> i;
    bool isNull = false;
};

using Row = std::vector<Cell>;

int typeSize(const QString& t)
{
    if (t == QLatin1String("double") || t == QLatin1String("long")) return 8;
    if (t == QLatin1String("float") || t == QLatin1String("int")) return 4;
    if (t == QLatin1String("short") || t == QLatin1String("unicodeChar")) return 2;
    if (t == QLatin1String("floatComplex")) return 8;
    if (t == QLatin1String("doubleComplex")) return 16;
    return 1;   // boolean, unsignedByte, char, bit (approximation)
}

bool isIntegerType(const QString& t)
{
    return t == QLatin1String("long") || t == QLatin1String("int") || t == QLatin1String("short")
           || t == QLatin1String("unsignedByte");
}

class BigEndianCursor {
public:
    explicit BigEndianCursor(const QByteArray& b) : _b(b) {}
    bool has(qsizetype n) const { return _pos + n <= _b.size(); }
    qsizetype pos() const { return _pos; }
    bool atEnd() const { return _pos >= _b.size(); }
    quint64 readU(int n)
    {
        quint64 v = 0;
        for (int k = 0; k < n; ++k) v = (v << 8) | static_cast<quint8>(_b[_pos + k]);
        _pos += n;
        return v;
    }
    void skip(qsizetype n) { _pos += n; }
    char byte() { return _b[_pos++]; }

private:
    const QByteArray& _b;
    qsizetype _pos = 0;
};

void readElement(BigEndianCursor& c, const QString& t, Cell& cell)
{
    const int n = typeSize(t);
    if (t == QLatin1String("double")) {
        const quint64 u = c.readU(8);
        double v;
        std::memcpy(&v, &u, 8);
        cell.d.push_back(v);
    } else if (t == QLatin1String("float")) {
        const quint32 u = static_cast<quint32>(c.readU(4));
        float v;
        std::memcpy(&v, &u, 4);
        cell.d.push_back(static_cast<double>(v));
    } else if (t == QLatin1String("long")) {
        const qint64 v = static_cast<qint64>(c.readU(8));
        cell.i.push_back(v);
        cell.d.push_back(static_cast<double>(v));
    } else if (t == QLatin1String("int")) {
        const qint32 v = static_cast<qint32>(static_cast<quint32>(c.readU(4)));
        cell.i.push_back(v);
        cell.d.push_back(v);
    } else if (t == QLatin1String("short")) {
        const qint16 v = static_cast<qint16>(static_cast<quint16>(c.readU(2)));
        cell.i.push_back(v);
        cell.d.push_back(v);
    } else if (t == QLatin1String("unsignedByte")) {
        const quint8 v = static_cast<quint8>(c.readU(1));
        cell.i.push_back(v);
        cell.d.push_back(v);
    } else if (t == QLatin1String("boolean")) {
        const char ch = c.byte();
        const bool isTrue = ch == 'T' || ch == 't' || ch == '1';
        const bool isFalse = ch == 'F' || ch == 'f' || ch == '0';
        cell.d.push_back(isTrue ? 1.0 : (isFalse ? 0.0 : kNaN));
        cell.i.push_back(isTrue ? 1 : 0);
    } else {
        c.skip(n);   // char / unicodeChar / complex: not needed here
    }
}

bool readBinaryRows(const QByteArray& raw, const std::vector<FieldInfo>& fields, bool binary2,
                    std::vector<Row>& rows, QString* error)
{
    BigEndianCursor c(raw);
    const int nf = static_cast<int>(fields.size());
    const int maskBytes = binary2 ? (nf + 7) / 8 : 0;
    while (!c.atEnd()) {
        if (!c.has(maskBytes)) break;
        std::vector<bool> isNull(nf, false);
        for (int b = 0; b < maskBytes; ++b) {
            const quint8 m = static_cast<quint8>(c.byte());
            for (int k = 0; k < 8 && b * 8 + k < nf; ++k) isNull[b * 8 + k] = (m >> (7 - k)) & 1;
        }
        Row row(nf);
        for (int f = 0; f < nf; ++f) {
            const FieldInfo& fi = fields[f];
            int count = fi.fixedCount;
            if (fi.variable) {
                if (!c.has(4)) {
                    if (error) *error = QStringLiteral("Truncated VOTable binary stream");
                    return false;
                }
                count = static_cast<int>(c.readU(4));
            }
            const qsizetype bytes = static_cast<qsizetype>(count) * typeSize(fi.datatype);
            if (count < 0 || !c.has(bytes)) {
                if (error) *error = QStringLiteral("Truncated VOTable binary stream");
                return false;
            }
            Cell& cell = row[f];
            cell.isNull = isNull[f];
            const bool numeric = fi.datatype != QLatin1String("char")
                                 && fi.datatype != QLatin1String("unicodeChar");
            if (!numeric) {
                c.skip(bytes);
                continue;
            }
            cell.d.reserve(count);
            for (int k = 0; k < count; ++k) readElement(c, fi.datatype, cell);
        }
        rows.push_back(std::move(row));
    }
    return true;
}

Cell parseTextCell(const QString& text, const FieldInfo& fi)
{
    Cell cell;
    const QString s = text.trimmed();
    if (s.isEmpty()) {
        cell.isNull = true;
        return cell;
    }
    const QStringList parts = fi.isArray ? s.split(QRegularExpression(QStringLiteral("[\\s,]+")),
                                                   Qt::SkipEmptyParts)
                                         : QStringList{s};
    for (QString p : parts) {
        p.remove(QLatin1Char('[')).remove(QLatin1Char(']'));
        if (fi.datatype == QLatin1String("boolean")) {
            const bool t = p.startsWith(QLatin1Char('T'), Qt::CaseInsensitive) || p == QLatin1String("1");
            cell.d.push_back(t ? 1.0 : 0.0);
            cell.i.push_back(t ? 1 : 0);
        } else if (isIntegerType(fi.datatype)) {
            bool ok = false;
            const qint64 v = p.toLongLong(&ok);
            cell.i.push_back(ok ? v : 0);
            cell.d.push_back(ok ? static_cast<double>(v) : kNaN);
        } else {
            bool ok = false;
            const double v = p.toDouble(&ok);
            cell.d.push_back(ok ? v : kNaN);
        }
    }
    return cell;
}

struct ParsedTable {
    std::vector<FieldInfo> fields;
    std::vector<Row> rows;
};

bool parseVoTable(const QByteArray& xml, ParsedTable& out, QString* error)
{
    QXmlStreamReader r(xml);
    bool inTableData = false;
    Row currentRow;
    int col = 0;
    while (!r.atEnd()) {
        r.readNext();
        if (r.isStartElement()) {
            const auto name = r.name();
            if (name == QLatin1String("FIELD")) {
                FieldInfo f;
                const auto a = r.attributes();
                f.name = a.value(QLatin1String("name")).toString();
                f.datatype = a.value(QLatin1String("datatype")).toString();
                const QString arraysize = a.value(QLatin1String("arraysize")).toString();
                f.isArray = !arraysize.isEmpty();
                f.variable = arraysize.contains(QLatin1Char('*'));
                if (f.isArray && !f.variable) {
                    int n = 1;
                    for (const QString& d : arraysize.split(QLatin1Char('x'))) n *= std::max(1, d.toInt());
                    f.fixedCount = n;
                }
                out.fields.push_back(f);
            } else if (name == QLatin1String("STREAM")) {
                const QString enc = r.attributes().value(QLatin1String("encoding")).toString();
                if (!enc.isEmpty() && enc != QLatin1String("base64")) {
                    if (error) *error = QStringLiteral("Unsupported VOTable stream encoding: %1").arg(enc);
                    return false;
                }
                const QByteArray raw = QByteArray::fromBase64(r.readElementText().toLatin1());
                // The parent element tells BINARY from BINARY2; both share the stream.
                // BINARY2 is what the Gaia archive serves; detect by trying it first.
                std::vector<Row> rows;
                QString err;
                if (readBinaryRows(raw, out.fields, true, rows, &err)) {
                    out.rows = std::move(rows);
                } else {
                    rows.clear();
                    if (!readBinaryRows(raw, out.fields, false, rows, error)) return false;
                    out.rows = std::move(rows);
                }
            } else if (name == QLatin1String("TABLEDATA")) {
                inTableData = true;
            } else if (inTableData && name == QLatin1String("TR")) {
                currentRow.assign(out.fields.size(), Cell{});
                col = 0;
            } else if (inTableData && name == QLatin1String("TD")) {
                const QString text = r.readElementText();
                if (col < static_cast<int>(out.fields.size()))
                    currentRow[col] = parseTextCell(text, out.fields[col]);
                ++col;
            }
        } else if (r.isEndElement()) {
            if (r.name() == QLatin1String("TR") && inTableData) out.rows.push_back(std::move(currentRow));
            if (r.name() == QLatin1String("TABLEDATA")) inTableData = false;
            if (r.name() == QLatin1String("TABLE") && !out.fields.empty()) break;   // first table only
        }
    }
    if (r.hasError() && out.rows.empty()) {
        if (error) *error = QStringLiteral("Invalid VOTable: %1").arg(r.errorString());
        return false;
    }
    return true;
}

double meanAngleDeg(const std::vector<double>& deg, const std::vector<double>& wt)
{
    double s = 0.0, c = 0.0;
    for (size_t k = 0; k < deg.size(); ++k) {
        s += wt[k] * std::sin(deg[k] * M_PI / 180.0);
        c += wt[k] * std::cos(deg[k] * M_PI / 180.0);
    }
    return std::atan2(s, c) * 180.0 / M_PI;
}

QJsonArray toArray(const std::vector<double>& v)
{
    QJsonArray a;
    for (double x : v) a.append(std::isfinite(x) ? QJsonValue(x) : QJsonValue());
    return a;
}

}  // namespace

int EpochAstrometry::activeCount() const
{
    return static_cast<int>(std::count_if(transits.begin(), transits.end(),
                                          [](const Transit& t) { return t.active; }));
}

double EpochAstrometry::baselineDays() const
{
    double lo = std::numeric_limits<double>::infinity(), hi = -lo;
    for (const Transit& t : transits)
        if (t.active) {
            lo = std::min(lo, t.jdTcb);
            hi = std::max(hi, t.jdTcb);
        }
    return hi > lo ? hi - lo : 0.0;
}

QJsonObject EpochAstrometry::toJson() const
{
    // Column-wise: compact, and readable from Python without a schema.
    QJsonObject o;
    o["source_id"] = sourceId;
    o["release"] = release;
    o["origin"] = origin;
    o["solution_id"] = QString::number(solutionId);
    o["ra0"] = ra0;
    o["dec0"] = dec0;
    o["excess_noise"] = excessNoise;
    o["nu_eff"] = nuEff;
    o["n_transits_raw"] = nTransitsRaw;
    o["n_ccd_used"] = nCcdUsed;
    if (fetchedAt.isValid()) o["fetched_at"] = fetchedAt.toUTC().toString(Qt::ISODateWithMs);
    std::vector<double> jd, w, e, th, pf, cf, nc, sc;
    QJsonArray ids, active, flags;
    for (const Transit& t : transits) {
        ids.append(QString::number(t.transitId));
        jd.push_back(t.jdTcb);
        w.push_back(t.w);
        e.push_back(t.wErr);
        th.push_back(t.scanAngleDeg);
        pf.push_back(t.parallaxFactor);
        cf.push_back(t.colourFactor);
        nc.push_back(t.nCcd);
        sc.push_back(t.ccdScatter);
        active.append(t.active);
        flags.append((t.multipeak ? 1 : 0) | (t.blended ? 2 : 0));
    }
    o["transit_id"] = ids;
    o["jd_tcb"] = toArray(jd);
    o["w"] = toArray(w);
    o["w_error"] = toArray(e);
    o["scan_angle"] = toArray(th);
    o["parallax_factor"] = toArray(pf);
    o["colour_factor"] = toArray(cf);
    o["n_ccd"] = toArray(nc);
    o["ccd_scatter"] = toArray(sc);
    o["active"] = active;
    o["flags"] = flags;
    return o;
}

EpochAstrometry EpochAstrometry::fromJson(const QJsonObject& o)
{
    EpochAstrometry ea;
    ea.sourceId = o["source_id"].toString();
    ea.release = o["release"].toString();
    ea.origin = o["origin"].toString();
    ea.solutionId = o["solution_id"].toString().toLongLong();
    ea.ra0 = o["ra0"].toDouble();
    ea.dec0 = o["dec0"].toDouble();
    ea.excessNoise = o["excess_noise"].toDouble();
    ea.nuEff = o["nu_eff"].toDouble();
    ea.nTransitsRaw = o["n_transits_raw"].toInt();
    ea.nCcdUsed = o["n_ccd_used"].toInt();
    ea.fetchedAt = QDateTime::fromString(o["fetched_at"].toString(), Qt::ISODateWithMs);
    const QJsonArray ids = o["transit_id"].toArray();
    auto num = [&](const char* key, int i) {
        const QJsonValue v = o[QLatin1String(key)].toArray().at(i);
        return v.isDouble() ? v.toDouble() : kNaN;
    };
    const QJsonArray active = o["active"].toArray();
    const QJsonArray flags = o["flags"].toArray();
    for (int i = 0; i < ids.size(); ++i) {
        Transit t;
        t.transitId = ids.at(i).toString().toLongLong();
        t.jdTcb = num("jd_tcb", i);
        t.w = num("w", i);
        t.wErr = num("w_error", i);
        t.scanAngleDeg = num("scan_angle", i);
        t.parallaxFactor = num("parallax_factor", i);
        t.colourFactor = num("colour_factor", i);
        if (!std::isfinite(t.colourFactor)) t.colourFactor = 0.0;
        t.nCcd = static_cast<int>(num("n_ccd", i));
        t.ccdScatter = num("ccd_scatter", i);
        t.active = i < active.size() ? active.at(i).toBool(true) : true;
        const int f = i < flags.size() ? flags.at(i).toInt() : 0;
        t.multipeak = f & 1;
        t.blended = f & 2;
        ea.transits.push_back(t);
    }
    return ea;
}

std::map<QString, EpochAstrometry> parseEpochAstrometryVoTable(const QByteArray& xml, QString* error)
{
    std::map<QString, EpochAstrometry> out;
    ParsedTable tab;
    if (!parseVoTable(xml, tab, error)) return out;

    QHash<QString, int> idx;
    for (int k = 0; k < static_cast<int>(tab.fields.size()); ++k) idx.insert(tab.fields[k].name, k);
    const QStringList required = {"source_id", "obs_time_tcb", "obs_time_bary_corr", "scan_pos_angle",
                                  "parallax_factor_al", "centroid_pos_al", "centroid_pos_error_al"};
    for (const QString& r : required)
        if (!idx.contains(r)) {
            if (error)
                *error = QStringLiteral("Not a Gaia epoch_astrometry table: column %1 is missing").arg(r);
            return out;
        }
    auto cellOf = [&](const Row& row, const char* name) -> const Cell* {
        const int k = idx.value(QLatin1String(name), -1);
        return k < 0 ? nullptr : &row[k];
    };
    auto scalar = [&](const Row& row, const char* name) {
        const Cell* c = cellOf(row, name);
        return (c && !c->isNull && !c->d.empty()) ? c->d.front() : kNaN;
    };

    QString release;
    {
        // <PARAM name="release" value="Gaia DR4_RC3"> in archive files.
        QXmlStreamReader r(xml);
        while (!r.atEnd() && release.isEmpty()) {
            r.readNext();
            if (r.isStartElement() && r.name() == QLatin1String("PARAM")
                && r.attributes().value(QLatin1String("name")) == QLatin1String("release"))
                release = r.attributes().value(QLatin1String("value")).toString();
            if (r.isStartElement() && r.name() == QLatin1String("DATA")) break;
        }
    }

    for (const Row& row : tab.rows) {
        const Cell* sid = cellOf(row, "source_id");
        if (!sid || sid->i.empty()) continue;
        const QString sourceId = QString::number(sid->i.front());
        EpochAstrometry& ea = out[sourceId];
        if (ea.sourceId.isEmpty()) {
            ea.sourceId = sourceId;
            ea.release = release.isEmpty() ? QStringLiteral("Gaia DR4") : release;
            const Cell* sol = cellOf(row, "solution_id");
            ea.solutionId = (sol && !sol->i.empty()) ? sol->i.front() : 0;
            ea.ra0 = scalar(row, "ra0");
            ea.dec0 = scalar(row, "dec0");
            ea.excessNoise = scalar(row, "agis_source_excess_noise");
            ea.nuEff = scalar(row, "nu_eff_used_in_astrometry");
        }
        ++ea.nTransitsRaw;

        const Cell* times = cellOf(row, "obs_time_tcb");
        const Cell* theta = cellOf(row, "scan_pos_angle");
        const Cell* pos = cellOf(row, "centroid_pos_al");
        const Cell* err = cellOf(row, "centroid_pos_error_al");
        const Cell* used = cellOf(row, "used_by_agis_al");
        const Cell* colour = cellOf(row, "colour_factor_al");
        const double bary = scalar(row, "obs_time_bary_corr");
        const double pf = scalar(row, "parallax_factor_al");
        if (!std::isfinite(bary) || !std::isfinite(pf)) continue;

        const size_t n = pos->d.size();
        std::vector<double> ws, wt, ts, th, cf;
        for (size_t k = 0; k < n; ++k) {
            if (used && k < used->d.size() && used->d[k] != 1.0) continue;
            const double w = pos->d[k];
            const double e = k < err->d.size() ? err->d[k] : kNaN;
            const double a = k < theta->d.size() ? theta->d[k] : kNaN;
            if (!std::isfinite(w) || !std::isfinite(e) || e <= 0.0 || !std::isfinite(a)) continue;
            if (k >= times->i.size()) continue;
            // Integer ns sum first: the double conversion then loses nothing that matters.
            const qint64 ns = times->i[k] + static_cast<qint64>(std::llround(bary));
            ws.push_back(w);
            wt.push_back(1.0 / (e * e));
            ts.push_back(kJdJ2010 + static_cast<double>(ns) / 86400e9);
            th.push_back(a);
            const double c = (colour && k < colour->d.size()) ? colour->d[k] : 0.0;
            cf.push_back(std::isfinite(c) ? c : 0.0);
        }
        if (ws.empty()) continue;
        double sw = 0, mw = 0, mt = 0, mc = 0;
        for (size_t k = 0; k < ws.size(); ++k) {
            sw += wt[k];
            mw += wt[k] * ws[k];
            mt += wt[k] * (ts[k] - ts[0]);
            mc += wt[k] * cf[k];
        }
        Transit t;
        const Cell* tid = cellOf(row, "transit_id");
        t.transitId = (tid && !tid->i.empty()) ? tid->i.front() : 0;
        t.w = mw / sw;
        t.wErr = 1.0 / std::sqrt(sw);
        t.jdTcb = ts[0] + mt / sw;
        t.scanAngleDeg = meanAngleDeg(th, wt);
        t.parallaxFactor = pf;
        t.colourFactor = mc / sw;
        t.nCcd = static_cast<int>(ws.size());
        if (ws.size() > 1) {
            double ss = 0;
            for (double w : ws) ss += (w - t.w) * (w - t.w);
            t.ccdScatter = std::sqrt(ss / (ws.size() - 1));
        } else {
            t.ccdScatter = kNaN;
        }
        t.multipeak = scalar(row, "multipeak") == 1.0;
        t.blended = scalar(row, "blended") == 1.0;
        ea.nCcdUsed += t.nCcd;
        ea.transits.push_back(t);
    }
    for (auto& [id, ea] : out)
        std::sort(ea.transits.begin(), ea.transits.end(),
                  [](const Transit& a, const Transit& b) { return a.jdTcb < b.jdTcb; });
    if (out.empty() && error && error->isEmpty()) *error = QStringLiteral("The table holds no epoch astrometry");
    return out;
}

QString dataLinkUrl(const QString& sourceId, const QString& release)
{
    QUrl url(QStringLiteral("https://gea.esac.esa.int/data-server/data"));
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("RETRIEVAL_TYPE"), QStringLiteral("EPOCH_ASTROMETRY"));
    q.addQueryItem(QStringLiteral("DATA_STRUCTURE"), QStringLiteral("DATAMODEL_GAIA"));
    q.addQueryItem(QStringLiteral("RELEASE"), release);
    q.addQueryItem(QStringLiteral("ID"), sourceId);
    q.addQueryItem(QStringLiteral("FORMAT"), QStringLiteral("votable"));
    q.addQueryItem(QStringLiteral("VALID_DATA"), QStringLiteral("false"));
    url.setQuery(q);
    return url.toString(QUrl::FullyEncoded);
}

}  // namespace astra::astrometry
