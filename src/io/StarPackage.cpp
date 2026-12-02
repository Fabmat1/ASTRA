#include "io/StarPackage.h"

#include "fitting/ElementAbundances.h"
#include "core/Instrument.h"
#include "core/InstrumentMode.h"
#include "lightcurve/Photometry.h"
#include "rv/RadialVelocity.h"
#include "spectra/Spectrum.h"
#include "core/Star.h"
#include "core/Time.h"
#include "evolution/TrackFit.h"

#include <QBuffer>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QStandardPaths>
#include <QSysInfo>
#include <QTemporaryFile>
#include <QThreadPool>
#include <QtConcurrent>
#include <QtEndian>

#include <zlib.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <set>

namespace {

constexpr char MAGIC[8] = {'A', 'S', 'T', 'R', 'A', 'P', 'K', 'G'};
constexpr int  HEADER_SIZE =
    20; // magic(8)+verMaj(2)+verMin(2)+bo(1)+rsv(3)+flags(4)
constexpr int COMPRESS_LVL = 6;

const double kNaN = std::numeric_limits<double>::quiet_NaN();

inline quint8 hostByteOrderCode() {
    return (QSysInfo::ByteOrder == QSysInfo::LittleEndian) ? 0 : 1;
}
inline double bswapD(double d) {
    quint64 u;
    std::memcpy(&u, &d, 8);
    u = qbswap(u);
    std::memcpy(&d, &u, 8);
    return d;
}

// ── Scalar JSON helpers (NaN-safe) ──────────────────────────────────────────
inline QJsonValue jD(double v) {
    return std::isfinite(v) ? QJsonValue(v) : QJsonValue(QJsonValue::Null);
}
inline double rD(const QJsonObject &o, const char *k, double def = kNaN) {
    const QJsonValue v = o.value(QLatin1String(k));
    if (v.isUndefined() || v.isNull())
        return def;
    return v.toDouble(def);
}
inline void pD(QJsonObject &o, const char *k, double v) {
    o[QLatin1String(k)] = jD(v);
}
inline QString rS(const QJsonObject &o, const char *k) {
    return o.value(QLatin1String(k)).toString();
}
inline int rI(const QJsonObject &o, const char *k, int d = 0) {
    return o.value(QLatin1String(k)).toInt(d);
}
inline bool rB(const QJsonObject &o, const char *k, bool d = false) {
    return o.value(QLatin1String(k)).toBool(d);
}

QString dtToIso(const QDateTime &dt) {
    return dt.isValid() ? dt.toUTC().toString(Qt::ISODate) : QString();
}
QDateTime dtFromIso(const QString &s) {
    return s.isEmpty() ? QDateTime() : QDateTime::fromString(s, Qt::ISODate);
}

// ── Blob pool (writer) ──────────────────────────────────────────────────────
// One star's blobs. Stars are serialised in parallel, each into a pool of its
// own; writePackage() then appends them to the package in order, moving each
// star's blob indices past those of the stars before it.
struct BlobPool {
    QByteArray data;
    QJsonArray dir;

    int add(const char *p, qint64 len) {
        if (len <= 0)
            return -1;
        QJsonObject e;
        e["o"] = double(data.size());
        e["l"] = double(len);
        data.append(p, qsizetype(len));
        dir.append(e);
        return dir.size() - 1;
    }
    int addDoubles(const std::vector<double> &v) {
        return add(reinterpret_cast<const char *>(v.data()), qint64(v.size()) * 8);
    }
    int addBytes(const std::vector<uint8_t> &v) {
        return add(reinterpret_cast<const char *>(v.data()), qint64(v.size()));
    }
};

// ── Blob pool (reader) ──────────────────────────────────────────────────────
// Reads blobs from `pool` on demand (a temporary file for a large package).
struct BlobReader {
    QIODevice   *pool     = nullptr;
    QJsonArray   dir;
    bool         swap     = false;
    QStringList *warnings = nullptr;

    void warn(const QString &w) {
        if (warnings)
            *warnings << w;
    }

    // Offset and length of blob `idx`, or false (with a warning) when the
    // entry does not fit the pool or is not a whole number of `unit`s.
    bool entry(int idx, qint64 unit, qint64 &off, qint64 &len, const char *what) {
        if (idx >= dir.size()) {
            warn(QStringLiteral("blob index out of range (%1)").arg(what));
            return false;
        }
        const QJsonObject e = dir.at(idx).toObject();
        off                 = qint64(e.value("o").toDouble());
        len                 = qint64(e.value("l").toDouble());
        if (off < 0 || len < 0 || off + len > pool->size() || (len % unit) != 0) {
            warn(QStringLiteral("corrupt blob entry (%1)").arg(what));
            return false;
        }
        return true;
    }
    bool readAt(qint64 off, char *dst, qint64 len) {
        return len == 0 || (pool->seek(off) && pool->read(dst, len) == len);
    }

    std::vector<double> getDoubles(int idx) {
        qint64 off = 0, len = 0;
        if (idx < 0 || !entry(idx, 8, off, len, "doubles"))
            return {};
        std::vector<double> v(static_cast<size_t>(len / 8));
        if (!readAt(off, reinterpret_cast<char *>(v.data()), len)) {
            warn("short read in blob pool");
            return {};
        }
        if (swap)
            for (auto &x : v)
                x = bswapD(x);
        return v;
    }
    std::vector<uint8_t> getBytes(int idx) {
        qint64 off = 0, len = 0;
        if (idx < 0 || !entry(idx, 1, off, len, "bytes"))
            return {};
        std::vector<uint8_t> v(static_cast<size_t>(len));
        if (!readAt(off, reinterpret_cast<char *>(v.data()), len)) {
            warn("short read in blob pool");
            return {};
        }
        return v;
    }
};

// ═════════════════════════════════════════════════════════════════════════════
//  Time
// ═════════════════════════════════════════════════════════════════════════════
QJsonObject timeToJson(const Time &t) {
    QJsonObject o;
    o["scale"] = Time::scaleToString(t.nativeScale());
    pD(o, "val", t.nativeValue());
    if (t.mjd())
        pD(o, "mjd", *t.mjd());
    if (t.hasBjd()) {
        if (auto b = t.bjd())
            pD(o, "bjd", *b);
    }
    if (t.hjd())
        pD(o, "hjd", *t.hjd());
    if (t.hasExposureTime())
        pD(o, "exp", t.exposureTimeSec());
    return o;
}
Time timeFromJson(const QJsonObject &o) {
    Time   t(rD(o, "val", 0.0), Time::stringToScale(rS(o, "scale")));
    double m = rD(o, "mjd");
    if (std::isfinite(m))
        t.setMJD(m);
    double b = rD(o, "bjd");
    if (std::isfinite(b))
        t.setBJD(b);
    double h = rD(o, "hjd");
    if (std::isfinite(h))
        t.setHJD(h);
    double e = rD(o, "exp");
    if (std::isfinite(e))
        t.setExposureTime(e);
    return t;
}

// ═════════════════════════════════════════════════════════════════════════════
//  SpectralFit
// ═════════════════════════════════════════════════════════════════════════════

// Fitted abundances, in the same shape the abundances_json database column
// uses: {"FE":{"v":…,"e":…,"b":<limit side>,"f":<frozen>}, …}. Elements
// without a value are left out.
QJsonObject abundanceMapToJson(const QMap<QString, FittedAbundance> &m) {
    QJsonObject o;
    for (auto it = m.constBegin(); it != m.constEnd(); ++it) {
        if (!it->isSet())
            continue;
        QJsonObject e;
        pD(e, "v", it->value);
        pD(e, "e", it->error);
        e["b"] = it->limitSide;
        e["f"] = it->frozen;
        o.insert(it.key(), e);
    }
    return o;
}
QMap<QString, FittedAbundance> abundanceMapFromJson(const QJsonObject &o) {
    QMap<QString, FittedAbundance> m;
    for (auto it = o.constBegin(); it != o.constEnd(); ++it) {
        const QJsonObject e = it->toObject();
        FittedAbundance   a;
        a.value     = rD(e, "v");
        a.error     = rD(e, "e", 0.0);
        a.limitSide = rI(e, "b");
        a.frozen    = rB(e, "f");
        m.insert(it.key(), a);
    }
    return m;
}

QJsonObject fitToJson(const SpectralFit &f, BlobPool &bp) {
    QJsonObject o;
    o["id"]        = f.getId();
    o["modelId"]   = f.modelId;
    o["isBestFit"] = f.isBestFit;
    o["isFlagged"] = f.isFlagged;
    if (f.isAdopted) o["isAdopted"] = true;
    o["created"]   = dtToIso(f.creationDate);

    pD(o, "teff", f.teff);
    pD(o, "teffErr", f.teffError);
    pD(o, "logg", f.logg);
    pD(o, "loggErr", f.loggError);
    pD(o, "he", f.he);
    pD(o, "heErr", f.heError);
    pD(o, "vsini", f.vsini);
    pD(o, "vsiniErr", f.vsiniError);
    pD(o, "rv", f.radialVelocity);
    pD(o, "rvErr", f.radialVelocityError);
    pD(o, "chi2", f.chi2);
    pD(o, "metal", f.metallicity);
    pD(o, "metalErr", f.metallicityError);
    pD(o, "macro", f.macroturbulence);
    pD(o, "macroErr", f.macroturbulenceError);
    pD(o, "micro", f.microturbulence);
    pD(o, "microErr", f.microturbulenceError);

    pD(o, "teffErrUp", f.teffErrorUp);
    pD(o, "teffErrDown", f.teffErrorDown);
    pD(o, "loggErrUp", f.loggErrorUp);
    pD(o, "loggErrDown", f.loggErrorDown);
    pD(o, "heErrUp", f.heErrorUp);
    pD(o, "heErrDown", f.heErrorDown);
    pD(o, "vsiniErrUp", f.vsiniErrorUp);
    pD(o, "vsiniErrDown", f.vsiniErrorDown);
    pD(o, "rvErrUp", f.radialVelocityErrorUp);
    pD(o, "rvErrDown", f.radialVelocityErrorDown);
    pD(o, "metalErrUp", f.metallicityErrorUp);
    pD(o, "metalErrDown", f.metallicityErrorDown);
    pD(o, "macroErrUp", f.macroturbulenceErrorUp);
    pD(o, "macroErrDown", f.macroturbulenceErrorDown);
    pD(o, "microErrUp", f.microturbulenceErrorUp);
    pD(o, "microErrDown", f.microturbulenceErrorDown);

    // Second stellar component; only meaningful when nComp == 2.
    o["nComp"] = f.nComponents;
    pD(o, "teff2", f.teff2);
    pD(o, "teff2Err", f.teff2Error);
    pD(o, "logg2", f.logg2);
    pD(o, "logg2Err", f.logg2Error);
    pD(o, "he2", f.he2);
    pD(o, "he2Err", f.he2Error);
    pD(o, "vsini2", f.vsini2);
    pD(o, "vsini2Err", f.vsini2Error);
    pD(o, "rv2", f.radialVelocity2);
    pD(o, "rv2Err", f.radialVelocity2Error);
    pD(o, "metal2", f.metallicity2);
    pD(o, "metal2Err", f.metallicity2Error);
    pD(o, "macro2", f.macroturbulence2);
    pD(o, "macro2Err", f.macroturbulence2Error);
    pD(o, "micro2", f.microturbulence2);
    pD(o, "micro2Err", f.microturbulence2Error);
    pD(o, "surRatio", f.surRatio);
    pD(o, "surRatioErr", f.surRatioError);

    // Element abundances of both components
    QJsonObject       abund;
    const QJsonObject c1 = abundanceMapToJson(f.abundances);
    if (!c1.isEmpty())
        abund.insert("c1", c1);
    if (f.nComponents >= 2) {
        const QJsonObject c2 = abundanceMapToJson(f.abundances2);
        if (!c2.isEmpty())
            abund.insert("c2", c2);
    }
    if (!abund.isEmpty())
        o["abund"] = abund;

    // Parameters pinned at a grid edge (SpectralFit::limits)
    if (!f.limits.isEmpty()) {
        QJsonObject lim;
        for (auto it = f.limits.constBegin(); it != f.limits.constEnd(); ++it)
            lim.insert(it.key(), it.value());
        o["limits"] = lim;
    }

    // Fitted telluric component
    o["hasTelluric"] = f.hasTelluric;
    pD(o, "tellAirmass", f.telluricAirmass);
    pD(o, "tellAirmassErr", f.telluricAirmassError);
    pD(o, "tellPwv", f.telluricPwv);
    pD(o, "tellPwvErr", f.telluricPwvError);
    pD(o, "tellBarycorr", f.telluricBarycorr);

    // Model arrays are lazy: after a normal DB load only the side-file path is
    // set (loadSpectralFits does not read the blob). Pull it in here so fits
    // are always exported with their data, regardless of whether the UI
    // happened to load them. Load into a temporary to avoid mutating the live
    // model object that may be shared with the UI.
    const SpectralFit *src = &f;
    SpectralFit        loaded;
    if (!f.hasData() && !f.getModelDataFile().isEmpty()) {
        loaded = f;
        if (loaded.loadDataFromFile(loaded.getModelDataFile()))
            src = &loaded;
    }
    if (src->hasData()) {
        o["b_modelWl"]   = bp.addDoubles(src->modelWavelengths);
        o["b_modelFlux"] = bp.addDoubles(src->modelFluxes);
        o["b_rebinFlux"] = bp.addDoubles(src->rebinnedFluxes);
        o["b_rebinSig"]  = bp.addDoubles(src->rebinnedSigmas);
        o["b_splines"]   = bp.addDoubles(src->modelSplines);
        o["b_ignore"]    = bp.addBytes(src->modelIgnore);
        o["b_modelC1"]   = bp.addDoubles(src->modelFluxesComp1);
        o["b_modelC2"]   = bp.addDoubles(src->modelFluxesComp2);
        o["b_lightC1"]   = bp.addDoubles(src->lightFractionComp1);
        o["b_telluric"]  = bp.addDoubles(src->telluricTransmission);
    }
    return o;
}
std::shared_ptr<SpectralFit> fitFromJson(const QJsonObject &o, BlobReader &br) {
    auto f = std::make_shared<SpectralFit>();
    f->setId(rS(o, "id"));
    f->modelId      = rS(o, "modelId");
    f->isBestFit    = rB(o, "isBestFit");
    f->isFlagged    = rB(o, "isFlagged");
    f->isAdopted    = rB(o, "isAdopted");
    f->creationDate = dtFromIso(rS(o, "created"));

    f->teff                 = rD(o, "teff");
    f->teffError            = rD(o, "teffErr");
    f->logg                 = rD(o, "logg");
    f->loggError            = rD(o, "loggErr");
    f->he                   = rD(o, "he");
    f->heError              = rD(o, "heErr");
    f->vsini                = rD(o, "vsini");
    f->vsiniError           = rD(o, "vsiniErr");
    f->radialVelocity       = rD(o, "rv");
    f->radialVelocityError  = rD(o, "rvErr");
    f->chi2                 = rD(o, "chi2");
    f->metallicity          = rD(o, "metal");
    f->metallicityError     = rD(o, "metalErr");
    f->macroturbulence      = rD(o, "macro");
    f->macroturbulenceError = rD(o, "macroErr");
    f->microturbulence      = rD(o, "micro");
    f->microturbulenceError = rD(o, "microErr");

    f->teffErrorUp             = rD(o, "teffErrUp");
    f->teffErrorDown           = rD(o, "teffErrDown");
    f->loggErrorUp             = rD(o, "loggErrUp");
    f->loggErrorDown           = rD(o, "loggErrDown");
    f->heErrorUp               = rD(o, "heErrUp");
    f->heErrorDown             = rD(o, "heErrDown");
    f->vsiniErrorUp            = rD(o, "vsiniErrUp");
    f->vsiniErrorDown          = rD(o, "vsiniErrDown");
    f->radialVelocityErrorUp   = rD(o, "rvErrUp");
    f->radialVelocityErrorDown = rD(o, "rvErrDown");
    f->metallicityErrorUp      = rD(o, "metalErrUp");
    f->metallicityErrorDown    = rD(o, "metalErrDown");
    f->macroturbulenceErrorUp  = rD(o, "macroErrUp");
    f->macroturbulenceErrorDown = rD(o, "macroErrDown");
    f->microturbulenceErrorUp  = rD(o, "microErrUp");
    f->microturbulenceErrorDown = rD(o, "microErrDown");

    // A package written before two-component fits existed has no "nComp";
    // such a fit had exactly one component.
    f->nComponents           = rI(o, "nComp", 1);
    if (f->nComponents < 1)
        f->nComponents = 1;
    f->teff2                 = rD(o, "teff2");
    f->teff2Error            = rD(o, "teff2Err", 0.0);
    f->logg2                 = rD(o, "logg2");
    f->logg2Error            = rD(o, "logg2Err", 0.0);
    f->he2                   = rD(o, "he2");
    f->he2Error              = rD(o, "he2Err", 0.0);
    f->vsini2                = rD(o, "vsini2");
    f->vsini2Error           = rD(o, "vsini2Err", 0.0);
    f->radialVelocity2       = rD(o, "rv2");
    f->radialVelocity2Error  = rD(o, "rv2Err", 0.0);
    f->metallicity2          = rD(o, "metal2");
    f->metallicity2Error     = rD(o, "metal2Err", 0.0);
    f->macroturbulence2      = rD(o, "macro2");
    f->macroturbulence2Error = rD(o, "macro2Err", 0.0);
    f->microturbulence2      = rD(o, "micro2");
    f->microturbulence2Error = rD(o, "micro2Err", 0.0);
    f->surRatio              = rD(o, "surRatio");
    f->surRatioError         = rD(o, "surRatioErr", 0.0);

    const QJsonObject abund = o.value(QLatin1String("abund")).toObject();
    f->abundances  = abundanceMapFromJson(abund.value("c1").toObject());
    f->abundances2 = abundanceMapFromJson(abund.value("c2").toObject());

    const QJsonObject lim = o.value(QLatin1String("limits")).toObject();
    for (auto it = lim.constBegin(); it != lim.constEnd(); ++it)
        if (const int side = it.value().toInt(0); side != 0)
            f->limits.insert(it.key(), side < 0 ? -1 : 1);

    f->hasTelluric          = rB(o, "hasTelluric");
    f->telluricAirmass      = rD(o, "tellAirmass");
    f->telluricAirmassError = rD(o, "tellAirmassErr", 0.0);
    f->telluricPwv          = rD(o, "tellPwv");
    f->telluricPwvError     = rD(o, "tellPwvErr", 0.0);
    f->telluricBarycorr     = rD(o, "tellBarycorr");

    f->modelWavelengths = br.getDoubles(rI(o, "b_modelWl", -1));
    f->modelFluxes      = br.getDoubles(rI(o, "b_modelFlux", -1));
    f->rebinnedFluxes   = br.getDoubles(rI(o, "b_rebinFlux", -1));
    f->rebinnedSigmas   = br.getDoubles(rI(o, "b_rebinSig", -1));
    f->modelSplines     = br.getDoubles(rI(o, "b_splines", -1));
    f->modelIgnore      = br.getBytes(rI(o, "b_ignore", -1));
    f->modelFluxesComp1 = br.getDoubles(rI(o, "b_modelC1", -1));
    f->modelFluxesComp2 = br.getDoubles(rI(o, "b_modelC2", -1));
    f->lightFractionComp1 = br.getDoubles(rI(o, "b_lightC1", -1));
    f->telluricTransmission = br.getDoubles(rI(o, "b_telluric", -1));
    return f;
}

// ═════════════════════════════════════════════════════════════════════════════
//  Spectrum
// ═════════════════════════════════════════════════════════════════════════════
QJsonObject spectrumToJson(Spectrum &s, BlobPool &bp,
                           const StarPackage::ExportOptions &opt) {
    QJsonObject o;
    o["id"]           = s.getId();
    o["file"]         = s.getFile();
    o["instrument"]   = s.getInstrument();
    o["instrumentId"] = s.getInstrumentId();
    o["modeKey"]      = s.getModeKey();
    o["flagged"]      = s.isFlagged();
    o["baryCorr"]     = s.isBarycentricallyCorrected();
    o["time"]         = timeToJson(s.time());
    if (s.isFetched()) {
        o["origin"]     = s.getOrigin();
        o["originId"]   = s.getOriginId();
        o["isCoadd"]    = s.isCoadd();
        if (!s.getOriginMeta().isEmpty())
            o["originMeta"] = s.getOriginMeta();
    }
    if (s.isDerived()) {
        o["derivedKind"] = s.getDerivedKind();
        if (!s.getDerivedMeta().isEmpty())
            o["derivedMeta"] = s.getDerivedMeta();
    }

    // Raw spectrum arrays are lazy too: loadSpectra only stores the data_file
    // path, so getWavelengths() is empty until something loads it. Pull it in
    // (into a temporary) so the spectrum is never exported without its data.
    std::vector<double> wl = s.getWavelengths();
    std::vector<double> fl = s.getFluxes();
    std::vector<double> er = s.getFluxErrors();
    if (wl.empty() && !s.getDataFile().isEmpty()) {
        Spectrum tmp;
        if (tmp.loadDataFromFile(s.getDataFile())) {
            wl = tmp.getWavelengths();
            fl = tmp.getFluxes();
            er = tmp.getFluxErrors();
        }
    }
    o["b_wl"]   = bp.addDoubles(wl);
    o["b_flux"] = bp.addDoubles(fl);
    o["b_err"]  = bp.addDoubles(er);

    if (opt.includeSpectralFits) {
        QJsonArray fits;
        for (const auto &f : s.getSpectralFits())
            if (f)
                fits.append(fitToJson(*f, bp));
        o["fits"] = fits;
    }
    return o;
}
std::shared_ptr<Spectrum> spectrumFromJson(const QJsonObject &o,
                                           BlobReader        &br) {
    auto s = std::make_shared<Spectrum>();
    s->setId(rS(o, "id"));
    s->setFile(rS(o, "file"));
    s->setInstrument(rS(o, "instrument"));
    s->setInstrumentId(rS(o, "instrumentId"));
    s->setModeKey(rS(o, "modeKey"));
    s->setFlagged(rB(o, "flagged"));
    s->setBarycentricallyCorrected(rB(o, "baryCorr"));
    s->setTime(timeFromJson(o.value("time").toObject()));
    s->setOrigin(rS(o, "origin"));
    s->setOriginId(rS(o, "originId"));
    s->setIsCoadd(o.value("isCoadd").toBool(true));
    s->setOriginMeta(rS(o, "originMeta"));
    s->setDerivedKind(rS(o, "derivedKind"));
    s->setDerivedMeta(rS(o, "derivedMeta"));

    s->setData(br.getDoubles(rI(o, "b_wl", -1)),
               br.getDoubles(rI(o, "b_flux", -1)),
               br.getDoubles(rI(o, "b_err", -1)));

    QString bestFitId;
    for (const QJsonValue &fv : o.value("fits").toArray()) {
        auto f = fitFromJson(fv.toObject(), br);
        if (f->isBestFit)
            bestFitId = f->getId();
        s->addSpectralFit(f);
    }
    if (!bestFitId.isEmpty())
        s->setBestFitById(bestFitId);
    return s;
}

// ═════════════════════════════════════════════════════════════════════════════
//  Lightcurve (columnar blobs)
// ═════════════════════════════════════════════════════════════════════════════
QJsonObject lightcurveToJson(const std::vector<LightcurvePoint> &pts,
                             BlobPool                           &bp) {
    QJsonObject o;
    const int   n = int(pts.size());
    o["n"]        = n;

    std::vector<double> val(n), mjd(n), bjd(n), flux(n), ferr(n), mag(n),
        merr(n), qual(n);
    std::vector<uint8_t>   scale(n), uflag(n), filtIdx(n);
    QStringList            filters; // unique-filter dictionary
    std::map<QString, int> filtMap;

    for (int i = 0; i < n; ++i) {
        const LightcurvePoint &p = pts[i];
        val[i]                   = p.time.nativeValue();
        scale[i] = uint8_t(static_cast<int>(p.time.nativeScale()));
        mjd[i]   = p.time.mjd() ? *p.time.mjd() : kNaN;
        bjd[i]   = p.time.hasBjd() ? p.time.bjdOr(kNaN) : kNaN;
        flux[i]  = p.flux;
        ferr[i]  = p.fluxError;
        mag[i]   = p.magnitude;
        merr[i]  = p.magnitudeError;
        qual[i]  = double(p.qualityFlag);
        uflag[i] = p.userFlagged ? 1 : 0;
        auto it  = filtMap.find(p.filter);
        int  fi;
        if (it == filtMap.end()) {
            fi                = filters.size();
            filtMap[p.filter] = fi;
            filters << p.filter;
        } else
            fi = it->second;
        filtIdx[i] = uint8_t(fi & 0xff);
    }
    o["b_val"]   = bp.addDoubles(val);
    o["b_scale"] = bp.addBytes(scale);
    o["b_mjd"]   = bp.addDoubles(mjd);
    o["b_bjd"]   = bp.addDoubles(bjd);
    o["b_flux"]  = bp.addDoubles(flux);
    o["b_ferr"]  = bp.addDoubles(ferr);
    o["b_mag"]   = bp.addDoubles(mag);
    o["b_merr"]  = bp.addDoubles(merr);
    o["b_qual"]  = bp.addDoubles(qual);
    o["b_uflag"] = bp.addBytes(uflag);
    o["b_fidx"]  = bp.addBytes(filtIdx);
    o["filters"] = QJsonArray::fromStringList(filters);
    return o;
}
std::vector<LightcurvePoint> lightcurveFromJson(const QJsonObject &o,
                                                BlobReader        &br) {
    const int            n    = rI(o, "n");
    std::vector<double>  val  = br.getDoubles(rI(o, "b_val", -1));
    std::vector<uint8_t> sc   = br.getBytes(rI(o, "b_scale", -1));
    std::vector<double>  mjd  = br.getDoubles(rI(o, "b_mjd", -1));
    std::vector<double>  bjd  = br.getDoubles(rI(o, "b_bjd", -1));
    std::vector<double>  flux = br.getDoubles(rI(o, "b_flux", -1));
    std::vector<double>  ferr = br.getDoubles(rI(o, "b_ferr", -1));
    std::vector<double>  mag  = br.getDoubles(rI(o, "b_mag", -1));
    std::vector<double>  merr = br.getDoubles(rI(o, "b_merr", -1));
    std::vector<double>  qual = br.getDoubles(rI(o, "b_qual", -1));
    std::vector<uint8_t> uf   = br.getBytes(rI(o, "b_uflag", -1));
    std::vector<uint8_t> fidx = br.getBytes(rI(o, "b_fidx", -1));
    QStringList          filters;
    for (const QJsonValue &v : o.value("filters").toArray())
        filters << v.toString();

    auto at = [](const std::vector<double> &v, int i) {
        return (i < int(v.size())) ? v[i] : kNaN;
    };

    std::vector<LightcurvePoint> pts;
    pts.reserve(n);
    for (int i = 0; i < n; ++i) {
        LightcurvePoint p;
        const TimeScale ts = (i < int(sc.size()))
                                 ? static_cast<TimeScale>(sc[i])
                                 : TimeScale::Unknown;
        p.time             = Time(at(val, i), ts);
        double m           = at(mjd, i);
        if (std::isfinite(m))
            p.time.setMJD(m);
        double b = at(bjd, i);
        if (std::isfinite(b))
            p.time.setBJD(b);
        p.flux           = at(flux, i);
        p.fluxError      = at(ferr, i);
        p.magnitude      = at(mag, i);
        p.magnitudeError = at(merr, i);
        p.qualityFlag    = (i < int(qual.size())) ? int(qual[i]) : 0;
        p.userFlagged    = (i < int(uf.size())) && uf[i] != 0;
        const int fi     = (i < int(fidx.size())) ? fidx[i] : -1;
        if (fi >= 0 && fi < filters.size())
            p.filter = filters[fi];
        pts.push_back(std::move(p));
    }
    return pts;
}

// ═════════════════════════════════════════════════════════════════════════════
//  SED model
// ═════════════════════════════════════════════════════════════════════════════
QJsonObject sedPointToJson(const SEDPhotometryPoint &p) {
    QJsonObject o;
    pD(o, "lmin", p.lambdaMin);
    pD(o, "l", p.lambda);
    pD(o, "lmax", p.lambdaMax);
    pD(o, "fmin", p.fluxMin);
    pD(o, "f", p.flux);
    pD(o, "fmax", p.fluxMax);
    pD(o, "diff", p.diff);
    pD(o, "diffErr", p.diffErr);
    o["passband"] = p.passband;
    o["system"]   = p.system;
    o["flag"]     = p.flag;
    o["vizier"]   = p.vizierCatalog;
    pD(o, "mag", p.magnitude);
    pD(o, "magErr", p.magnitudeErr);
    o["type"] = p.type;
    pD(o, "angDist", p.angularDist);
    return o;
}
SEDPhotometryPoint sedPointFromJson(const QJsonObject &o) {
    SEDPhotometryPoint p;
    p.lambdaMin     = rD(o, "lmin", 0);
    p.lambda        = rD(o, "l", 0);
    p.lambdaMax     = rD(o, "lmax", 0);
    p.fluxMin       = rD(o, "fmin", 0);
    p.flux          = rD(o, "f", 0);
    p.fluxMax       = rD(o, "fmax", 0);
    p.diff          = rD(o, "diff", 0);
    p.diffErr       = rD(o, "diffErr", 0);
    p.passband      = rS(o, "passband");
    p.system        = rS(o, "system");
    p.flag          = rI(o, "flag");
    p.vizierCatalog = rS(o, "vizier");
    p.magnitude     = rD(o, "mag", 0);
    p.magnitudeErr  = rD(o, "magErr", 0);
    p.type          = rS(o, "type");
    p.angularDist   = rD(o, "angDist", 0);
    return p;
}
QJsonObject sedModelToJson(const SEDModel &m, BlobPool &bp) {
    QJsonObject o;
    o["id"]            = m.getId();
    o["modelId"]       = m.modelId;
    o["objectName"]    = m.objectName;
    o["isBestFit"]     = m.isBestFit;
    o["numComponents"] = m.numComponents;
    o["created"]       = dtToIso(m.creationDate);
    pD(o, "ebvSFD", m.ebvSFD);
    pD(o, "ebvSFDErr", m.ebvSFDError);
    pD(o, "ebvSF", m.ebvSF);
    pD(o, "ebvSFErr", m.ebvSFError);
    pD(o, "e4455", m.e4455);
    pD(o, "e4455Err", m.e4455Error);
    pD(o, "r55", m.r55);
    pD(o, "logTheta", m.logTheta);
    pD(o, "logThetaErr", m.logThetaError);
    pD(o, "plx", m.parallax);
    pD(o, "plxErr", m.parallaxError);
    pD(o, "ruwe", m.parallaxRuwe);
    pD(o, "zpo", m.parallaxZpo);
    pD(o, "distMode", m.distanceMode);
    pD(o, "distModeErr", m.distanceModeError);
    pD(o, "distMed", m.distanceMedian);
    pD(o, "distMedErr", m.distanceMedianError);
    pD(o, "chi2r", m.chi2Reduced);
    pD(o, "excessNoise", m.excessNoise);

    QJsonArray comps;
    for (const auto &c : m.components)
        comps.append(c.toJson());
    o["components"] = comps;
    // The model curve and the per-fit residual points are lazy: after a
    // normal DB load only the side-file path is set (loadSEDModels does not
    // read it), so a fit the SED window never showed was exported without
    // them. Read them into a temporary, as for spectral fits, so the live
    // model shared with the UI is left as it is.
    const SEDModel *src = &m;
    SEDModel        loaded;
    if (m.modelWavelengths.empty() && m.observedPoints.empty() &&
        !m.getModelDataFile().isEmpty()) {
        loaded = m;
        if (loaded.loadDataFromFile(loaded.getModelDataFile()))
            src = &loaded;
    }

    QJsonArray obs;
    for (const auto &p : src->observedPoints)
        obs.append(sedPointToJson(p));
    o["observed"] = obs;

    o["b_modelWl"]   = bp.addDoubles(src->modelWavelengths);
    o["b_modelFlux"] = bp.addDoubles(src->modelFluxes);
    QJsonArray cf;
    for (const auto &comp : src->componentFluxes)
        cf.append(bp.addDoubles(comp));
    o["b_compFlux"] = cf;
    return o;
}
std::shared_ptr<SEDModel> sedModelFromJson(const QJsonObject &o,
                                           BlobReader        &br) {
    auto m = std::make_shared<SEDModel>();
    m->setId(rS(o, "id"));
    m->modelId             = rS(o, "modelId");
    m->objectName          = rS(o, "objectName");
    m->isBestFit           = rB(o, "isBestFit");
    m->numComponents       = rI(o, "numComponents", 1);
    m->creationDate        = dtFromIso(rS(o, "created"));
    m->ebvSFD              = rD(o, "ebvSFD", 0);
    m->ebvSFDError         = rD(o, "ebvSFDErr", 0);
    m->ebvSF               = rD(o, "ebvSF", 0);
    m->ebvSFError          = rD(o, "ebvSFErr", 0);
    m->e4455               = rD(o, "e4455", 0);
    m->e4455Error          = rD(o, "e4455Err", 0);
    m->r55                 = rD(o, "r55", 0);
    m->logTheta            = rD(o, "logTheta", 0);
    m->logThetaError       = rD(o, "logThetaErr", 0);
    m->parallax            = rD(o, "plx", 0);
    m->parallaxError       = rD(o, "plxErr", 0);
    m->parallaxRuwe        = rD(o, "ruwe", 0);
    m->parallaxZpo         = rD(o, "zpo", 0);
    m->distanceMode        = rD(o, "distMode", 0);
    m->distanceModeError   = rD(o, "distModeErr", 0);
    m->distanceMedian      = rD(o, "distMed", 0);
    m->distanceMedianError = rD(o, "distMedErr", 0);
    m->chi2Reduced         = rD(o, "chi2r", 0);
    m->excessNoise         = rD(o, "excessNoise", 0);

    for (const QJsonValue &v : o.value("components").toArray())
        m->components.push_back(SEDComponentParams::fromJson(v.toObject()));
    for (const QJsonValue &v : o.value("observed").toArray())
        m->observedPoints.push_back(sedPointFromJson(v.toObject()));

    m->modelWavelengths = br.getDoubles(rI(o, "b_modelWl", -1));
    m->modelFluxes      = br.getDoubles(rI(o, "b_modelFlux", -1));
    for (const QJsonValue &v : o.value("b_compFlux").toArray())
        m->componentFluxes.push_back(br.getDoubles(v.toInt(-1)));
    return m;
}

// ═════════════════════════════════════════════════════════════════════════════
//  LC fit
// ═════════════════════════════════════════════════════════════════════════════
QJsonObject lcDataToJson(const std::vector<LCFitDataPoint> &v, BlobPool &bp) {
    QJsonObject o;
    const int   n = int(v.size());
    o["n"]        = n;
    std::vector<double> ph(n), dph(n), fl(n), fe(n), w(n), fac(n);
    for (int i = 0; i < n; ++i) {
        const auto &p = v[i];
        ph[i]         = p.phase;
        dph[i]        = p.dPhase;
        fl[i]         = p.flux;
        fe[i]         = p.fluxError;
        w[i]          = p.weight;
        fac[i]        = p.factor;
    }
    o["b_phase"]  = bp.addDoubles(ph);
    o["b_dphase"] = bp.addDoubles(dph);
    o["b_flux"]   = bp.addDoubles(fl);
    o["b_ferr"]   = bp.addDoubles(fe);
    o["b_w"]      = bp.addDoubles(w);
    o["b_fac"]    = bp.addDoubles(fac);
    return o;
}
std::vector<LCFitDataPoint> lcDataFromJson(const QJsonObject &o,
                                           BlobReader        &br) {
    const int n   = rI(o, "n");
    auto      ph  = br.getDoubles(rI(o, "b_phase", -1));
    auto      dph = br.getDoubles(rI(o, "b_dphase", -1));
    auto      fl  = br.getDoubles(rI(o, "b_flux", -1));
    auto      fe  = br.getDoubles(rI(o, "b_ferr", -1));
    auto      w   = br.getDoubles(rI(o, "b_w", -1));
    auto      fac = br.getDoubles(rI(o, "b_fac", -1));
    auto      at  = [](const std::vector<double> &v, int i) {
        return i < int(v.size()) ? v[i] : 0.0;
    };
    std::vector<LCFitDataPoint> out;
    out.reserve(n);
    for (int i = 0; i < n; ++i) {
        LCFitDataPoint p;
        p.phase     = at(ph, i);
        p.dPhase    = at(dph, i);
        p.flux      = at(fl, i);
        p.fluxError = at(fe, i);
        p.weight    = at(w, i);
        p.factor    = at(fac, i);
        out.push_back(p);
    }
    return out;
}
QJsonObject lcFitToJson(const LCFit &f, BlobPool &bp) {
    QJsonObject o;
    o["id"]        = f.getId();
    o["label"]     = f.label;
    o["isBestFit"] = f.isBestFit;
    o["created"]   = dtToIso(f.creationDate);
    o["filter"]    = f.filter;
    pD(o, "wavelengthNm", f.wavelengthNm);
    pD(o, "q", f.q);
    pD(o, "qErr", f.qError);
    pD(o, "incl", f.inclination);
    pD(o, "inclErr", f.inclinationError);
    pD(o, "r1", f.r1);
    pD(o, "r1Err", f.r1Error);
    pD(o, "r2", f.r2);
    pD(o, "r2Err", f.r2Error);
    pD(o, "vscale", f.velocityScale);
    pD(o, "vscaleErr", f.velocityScaleError);
    pD(o, "t1", f.t1);
    pD(o, "t1Err", f.t1Error);
    pD(o, "t2", f.t2);
    pD(o, "t2Err", f.t2Error);
    pD(o, "period", f.period);
    pD(o, "periodErr", f.periodError);
    pD(o, "t0BJD", f.t0BJD);
    pD(o, "t0BJDErr", f.t0BJDError);
    pD(o, "qErrUp", f.qErrorUp);
    pD(o, "qErrDown", f.qErrorDown);
    pD(o, "inclErrUp", f.inclinationErrorUp);
    pD(o, "inclErrDown", f.inclinationErrorDown);
    pD(o, "r1ErrUp", f.r1ErrorUp);
    pD(o, "r1ErrDown", f.r1ErrorDown);
    pD(o, "r2ErrUp", f.r2ErrorUp);
    pD(o, "r2ErrDown", f.r2ErrorDown);
    pD(o, "vscaleErrUp", f.velocityScaleErrorUp);
    pD(o, "vscaleErrDown", f.velocityScaleErrorDown);
    pD(o, "t1ErrUp", f.t1ErrorUp);
    pD(o, "t1ErrDown", f.t1ErrorDown);
    pD(o, "t2ErrUp", f.t2ErrorUp);
    pD(o, "t2ErrDown", f.t2ErrorDown);
    pD(o, "periodErrUp", f.periodErrorUp);
    pD(o, "periodErrDown", f.periodErrorDown);
    pD(o, "t0BJDErrUp", f.t0BJDErrorUp);
    pD(o, "t0BJDErrDown", f.t0BJDErrorDown);
    pD(o, "chi2", f.chi2);
    pD(o, "rms", f.rms);
    o["config"] = f.config.json();
    o["input"]  = lcDataToJson(f.inputPoints, bp);
    o["model"]  = lcDataToJson(f.modelPoints, bp);
    return o;
}
std::shared_ptr<LCFit> lcFitFromJson(const QJsonObject &o, BlobReader &br) {
    auto f = std::make_shared<LCFit>();
    f->setId(rS(o, "id"));
    f->label              = rS(o, "label");
    f->isBestFit          = rB(o, "isBestFit");
    f->creationDate       = dtFromIso(rS(o, "created"));
    f->filter             = rS(o, "filter");
    f->wavelengthNm       = rD(o, "wavelengthNm", 0);
    f->q                  = rD(o, "q", 0);
    f->qError             = rD(o, "qErr", 0);
    f->inclination        = rD(o, "incl", 0);
    f->inclinationError   = rD(o, "inclErr", 0);
    f->r1                 = rD(o, "r1", 0);
    f->r1Error            = rD(o, "r1Err", 0);
    f->r2                 = rD(o, "r2", 0);
    f->r2Error            = rD(o, "r2Err", 0);
    f->velocityScale      = rD(o, "vscale", 0);
    f->velocityScaleError = rD(o, "vscaleErr", 0);
    f->t1                 = rD(o, "t1", 0);
    f->t1Error            = rD(o, "t1Err", 0);
    f->t2                 = rD(o, "t2", 0);
    f->t2Error            = rD(o, "t2Err", 0);
    f->period             = rD(o, "period", 0);
    f->periodError        = rD(o, "periodErr", 0);
    f->t0BJD              = rD(o, "t0BJD", 0);
    f->t0BJDError         = rD(o, "t0BJDErr", 0);
    f->qErrorUp             = rD(o, "qErrUp");
    f->qErrorDown           = rD(o, "qErrDown");
    f->inclinationErrorUp   = rD(o, "inclErrUp");
    f->inclinationErrorDown = rD(o, "inclErrDown");
    f->r1ErrorUp            = rD(o, "r1ErrUp");
    f->r1ErrorDown          = rD(o, "r1ErrDown");
    f->r2ErrorUp            = rD(o, "r2ErrUp");
    f->r2ErrorDown          = rD(o, "r2ErrDown");
    f->velocityScaleErrorUp   = rD(o, "vscaleErrUp");
    f->velocityScaleErrorDown = rD(o, "vscaleErrDown");
    f->t1ErrorUp            = rD(o, "t1ErrUp");
    f->t1ErrorDown          = rD(o, "t1ErrDown");
    f->t2ErrorUp            = rD(o, "t2ErrUp");
    f->t2ErrorDown          = rD(o, "t2ErrDown");
    f->periodErrorUp        = rD(o, "periodErrUp");
    f->periodErrorDown      = rD(o, "periodErrDown");
    f->t0BJDErrorUp         = rD(o, "t0BJDErrUp");
    f->t0BJDErrorDown       = rD(o, "t0BJDErrDown");
    f->chi2               = rD(o, "chi2", 0);
    f->rms                = rD(o, "rms", 0);
    f->config.json()      = o.value("config").toObject();
    f->inputPoints        = lcDataFromJson(o.value("input").toObject(), br);
    f->modelPoints        = lcDataFromJson(o.value("model").toObject(), br);
    return f;
}

// ═════════════════════════════════════════════════════════════════════════════
//  Photometry
// ═════════════════════════════════════════════════════════════════════════════
QJsonObject photometryToJson(Photometry &ph, BlobPool &bp,
                             const StarPackage::ExportOptions &opt) {
    QJsonObject o;
    o["id"] = ph.getId();

    // General photometric points (small → inline JSON)
    QJsonArray pts;
    for (const auto &p : ph.getPhotometricPoints()) {
        QJsonObject po;
        po["instrument"] = p.instrument;
        po["filter"]     = p.filter;
        pD(po, "mag", p.magnitude);
        pD(po, "magErr", p.magnitudeError);
        pD(po, "flux", p.flux);
        pD(po, "fluxErr", p.fluxError);
        pD(po, "wl", p.wavelength);
        pts.append(po);
    }
    o["points"] = pts;

    // The star's measured SED photometry, shared by all of its SED fits.
    // Packages before v1.1 left it out, so an SED fit arrived with nothing
    // to plot against.
    if (opt.includeSEDModels || opt.includePhotometry) {
        QJsonArray sedPts;
        for (const auto &p : ph.getSedPhotometryPoints())
            sedPts.append(sedPointToJson(p));
        if (!sedPts.isEmpty())
            o["sedPoints"] = sedPts;
    }

    if (opt.includeLightcurves) {
        // A lightcurve not loaded yet is read into a temporary: loading it
        // through the live photometry would keep every exported lightcurve
        // in memory for as long as the project stays open.
        QJsonObject lcs;
        for (const QString &src : ph.getLightcurveSources()) {
            if (ph.hasLightcurveLoaded(src)) {
                lcs[src] = lightcurveToJson(ph.getLightcurve(src), bp);
                continue;
            }
            Photometry tmp;
            tmp.loadLightcurveFromFile(src, ph.getLightcurveFile(src));
            lcs[src] = lightcurveToJson(tmp.getLightcurve(src), bp);
        }
        o["lightcurves"] = lcs;
    }
    if (opt.includeSEDModels) {
        QJsonArray seds;
        for (const auto &m : ph.getSEDModels())
            if (m)
                seds.append(sedModelToJson(*m, bp));
        o["sedModels"] = seds;
    }
    if (opt.includeLCFits) {
        QJsonObject fitsBySrc;
        for (const QString &src : ph.getLightcurveSources()) {
            QJsonArray arr;
            for (const auto &f : ph.getLCFits(src))
                if (f)
                    arr.append(lcFitToJson(*f, bp));
            if (!arr.isEmpty())
                fitsBySrc[src] = arr;
        }
        o["lcFits"] = fitsBySrc;
    }
    return o;
}
std::shared_ptr<Photometry> photometryFromJson(const QJsonObject &o,
                                               BlobReader        &br) {
    auto ph = std::make_shared<Photometry>();
    ph->setId(rS(o, "id"));

    for (const QJsonValue &v : o.value("points").toArray()) {
        const QJsonObject po = v.toObject();
        PhotometricPoint  p;
        p.instrument     = rS(po, "instrument");
        p.filter         = rS(po, "filter");
        p.magnitude      = rD(po, "mag", 0);
        p.magnitudeError = rD(po, "magErr", 0);
        p.flux           = rD(po, "flux", 0);
        p.fluxError      = rD(po, "fluxErr", 0);
        p.wavelength     = rD(po, "wl", 0);
        ph->addPhotometricPoint(p);
    }
    {
        std::vector<SEDPhotometryPoint> sedPts;
        for (const QJsonValue &v : o.value("sedPoints").toArray())
            sedPts.push_back(sedPointFromJson(v.toObject()));
        if (!sedPts.empty())
            ph->setSedPhotometryPoints(sedPts);
    }
    const QJsonObject lcs = o.value("lightcurves").toObject();
    for (auto it = lcs.begin(); it != lcs.end(); ++it)
        ph->addLightcurve(it.key(),
                          lightcurveFromJson(it.value().toObject(), br));

    for (const QJsonValue &v : o.value("sedModels").toArray())
        ph->addSEDModel(sedModelFromJson(v.toObject(), br));

    const QJsonObject lcFits = o.value("lcFits").toObject();
    for (auto it = lcFits.begin(); it != lcFits.end(); ++it)
        for (const QJsonValue &fv : it.value().toArray())
            ph->addLCFit(it.key(), lcFitFromJson(fv.toObject(), br));
    return ph;
}

// ═════════════════════════════════════════════════════════════════════════════
//  Radial velocity
// ═════════════════════════════════════════════════════════════════════════════
QJsonObject rvFitToJson(const RVFit &f) {
    QJsonObject o;
    o["id"]        = f.getId();
    o["isBestFit"] = f.isBestFit();
    o["method"]    = f.getFitMethod();
    o["created"]   = dtToIso(f.getCreationDate());
    pD(o, "K", f.getK());
    pD(o, "KErr", f.getKError());
    pD(o, "K2", f.getK2());
    pD(o, "K2Err", f.getK2Error());
    pD(o, "K2ErrUp", f.getK2ErrorUp());
    pD(o, "K2ErrDown", f.getK2ErrorDown());
    pD(o, "gamma", f.getGamma());
    pD(o, "gammaErr", f.getGammaError());
    pD(o, "period", f.getPeriod());
    pD(o, "periodErr", f.getPeriodError());
    pD(o, "phi", f.getPhi());
    pD(o, "phiErr", f.getPhiError());
    pD(o, "t0", f.getT0());
    pD(o, "t0Err", f.getT0Error());
    o["eccentric"] = f.isEccentric();
    pD(o, "ecc", f.getEccentricity());
    pD(o, "eccErr", f.getEccentricityError());
    pD(o, "omega", f.getOmega());
    pD(o, "omegaErr", f.getOmegaError());
    pD(o, "KErrUp", f.getKErrorUp());
    pD(o, "KErrDown", f.getKErrorDown());
    pD(o, "gammaErrUp", f.getGammaErrorUp());
    pD(o, "gammaErrDown", f.getGammaErrorDown());
    pD(o, "periodErrUp", f.getPeriodErrorUp());
    pD(o, "periodErrDown", f.getPeriodErrorDown());
    pD(o, "phiErrUp", f.getPhiErrorUp());
    pD(o, "phiErrDown", f.getPhiErrorDown());
    pD(o, "t0ErrUp", f.getT0ErrorUp());
    pD(o, "t0ErrDown", f.getT0ErrorDown());
    pD(o, "eccErrUp", f.getEccentricityErrorUp());
    pD(o, "eccErrDown", f.getEccentricityErrorDown());
    pD(o, "omegaErrUp", f.getOmegaErrorUp());
    pD(o, "omegaErrDown", f.getOmegaErrorDown());
    pD(o, "chi2", f.getChi2());
    pD(o, "rms", f.getRms());
    return o;
}
std::shared_ptr<RVFit> rvFitFromJson(const QJsonObject &o) {
    auto f = std::make_shared<RVFit>();
    f->setId(rS(o, "id"));
    f->setBestFit(rB(o, "isBestFit"));
    f->setFitMethod(rS(o, "method"));
    f->setCreationDate(dtFromIso(rS(o, "created")));
    f->setK(rD(o, "K", 0));
    f->setKError(rD(o, "KErr", 0));
    f->setK2(rD(o, "K2"));                 // NaN default = SB1 (old packages)
    const double k2e = rD(o, "K2Err");
    f->setK2Error(std::isfinite(k2e) ? k2e : 0.0);
    f->setK2ErrorUp(rD(o, "K2ErrUp"));
    f->setK2ErrorDown(rD(o, "K2ErrDown"));
    f->setGamma(rD(o, "gamma", 0));
    f->setGammaError(rD(o, "gammaErr", 0));
    f->setPeriod(rD(o, "period", 0));
    f->setPeriodError(rD(o, "periodErr", 0));
    f->setPhi(rD(o, "phi", 0));
    f->setPhiError(rD(o, "phiErr", 0));
    f->setT0(rD(o, "t0", 0));
    f->setT0Error(rD(o, "t0Err", 0));
    f->setEccentricity(rD(o, "ecc", 0));
    f->setEccentricityError(rD(o, "eccErr", 0));
    // Packages written before the "eccentric" key existed fall back to the old
    // eccentricity > 0 guess.
    f->setEccentric(rB(o, "eccentric", rD(o, "ecc", 0) > 0));
    f->setOmega(rD(o, "omega", 0));
    f->setOmegaError(rD(o, "omegaErr", 0));
    f->setKErrorUp(rD(o, "KErrUp"));
    f->setKErrorDown(rD(o, "KErrDown"));
    f->setGammaErrorUp(rD(o, "gammaErrUp"));
    f->setGammaErrorDown(rD(o, "gammaErrDown"));
    f->setPeriodErrorUp(rD(o, "periodErrUp"));
    f->setPeriodErrorDown(rD(o, "periodErrDown"));
    f->setPhiErrorUp(rD(o, "phiErrUp"));
    f->setPhiErrorDown(rD(o, "phiErrDown"));
    f->setT0ErrorUp(rD(o, "t0ErrUp"));
    f->setT0ErrorDown(rD(o, "t0ErrDown"));
    f->setEccentricityErrorUp(rD(o, "eccErrUp"));
    f->setEccentricityErrorDown(rD(o, "eccErrDown"));
    f->setOmegaErrorUp(rD(o, "omegaErrUp"));
    f->setOmegaErrorDown(rD(o, "omegaErrDown"));
    f->setChi2(rD(o, "chi2", 0));
    f->setRms(rD(o, "rms", 0));
    return f;
}
QJsonObject rvPointToJson(const RadialVelocityPoint &p) {
    QJsonObject o;
    o["id"] = p.getId();
    pD(o, "rv", p.getRV());
    pD(o, "errFormal", p.getRVErrorFormal());
    pD(o, "errSys", p.getRVErrorSystematic());
    pD(o, "helio", p.getHeliocentricCorrection());
    o["helioApplied"]  = p.isHeliocentricCorrectionApplied();
    o["spectrumId"]    = p.getSpectrumId();
    o["spectralFitId"] = p.getSpectralFitId();
    o["source"]        = p.getSource();
    o["component"]     = p.getComponent();
    o["flagged"]       = p.isFlagged();
    o["rvSource"]      = int(p.getRVSource());
    pD(o, "rvManual", p.getRVManual());
    pD(o, "rvManualErrFormal", p.getRVManualErrorFormal());
    pD(o, "rvManualErrSys", p.getRVManualErrorSystematic());
    o["instrumentId"] =
        p.getInstrument() ? p.getInstrument()->getId() : QString();
    o["time"] = timeToJson(p.time());
    return o;
}
std::shared_ptr<RadialVelocityPoint> rvPointFromJson(
    const QJsonObject                                    &o,
    const std::map<QString, std::shared_ptr<Instrument>> &instById) {
    auto p = std::make_shared<RadialVelocityPoint>();
    p->setId(rS(o, "id"));
    p->setRV(rD(o, "rv"));
    p->setRVErrorFormal(rD(o, "errFormal", 0));
    p->setRVErrorSystematic(rD(o, "errSys", 0));
    p->setHeliocentricCorrection(rD(o, "helio", 0));
    p->setHeliocentricCorrectionApplied(rB(o, "helioApplied"));
    p->setSpectrumId(rS(o, "spectrumId"));
    p->setSpectralFitId(rS(o, "spectralFitId"));
    p->setSource(rS(o, "source"));
    p->setComponent(std::max(1, rI(o, "component", 1)));
    p->setFlagged(rB(o, "flagged"));
    p->setRVSource(
        static_cast<RadialVelocityPoint::RVSource>(rI(o, "rvSource")));
    double rm = rD(o, "rvManual");
    if (std::isfinite(rm))
        p->setRVManual(rm);
    p->setRVManualErrorFormal(rD(o, "rvManualErrFormal", 0));
    p->setRVManualErrorSystematic(rD(o, "rvManualErrSys", 0));
    const QString instId = rS(o, "instrumentId");
    if (!instId.isEmpty()) {
        auto it = instById.find(instId);
        if (it != instById.end())
            p->setInstrument(it->second);
    }
    p->setTime(timeFromJson(o.value("time").toObject()));
    return p;
}
QJsonObject rvCurveToJson(RadialVelocityCurve &c) {
    QJsonObject o;
    o["id"]     = c.getId();
    o["starId"] = c.getStarId();
    pD(o, "logP", c.getLogP());
    QJsonArray pts;
    for (const auto &p : c.getRVPoints())
        if (p)
            pts.append(rvPointToJson(*p));
    o["points"] = pts;
    QJsonArray fits;
    for (const auto &f : c.getRVFits())
        if (f)
            fits.append(rvFitToJson(*f));
    o["fits"] = fits;
    return o;
}
std::shared_ptr<RadialVelocityCurve> rvCurveFromJson(
    const QJsonObject                                    &o,
    const std::map<QString, std::shared_ptr<Instrument>> &instById) {
    auto c = std::make_shared<RadialVelocityCurve>();
    c->setId(rS(o, "id"));
    c->setStarId(rS(o, "starId"));
    c->setLogP(rD(o, "logP"));
    for (const QJsonValue &v : o.value("points").toArray())
        c->addRVPoint(rvPointFromJson(v.toObject(), instById));
    QString bestId;
    for (const QJsonValue &v : o.value("fits").toArray()) {
        auto f = rvFitFromJson(v.toObject());
        if (f->isBestFit())
            bestId = f->getId();
        c->addRVFit(f);
    }
    if (!bestId.isEmpty())
        c->setBestFit(bestId);
    c->updateFitReferences();
    return c;
}

// ═════════════════════════════════════════════════════════════════════════════
//  Star
// ═════════════════════════════════════════════════════════════════════════════
// The adopted evolutionary-track fit as mirrored on the star (trk_*).
QJsonObject trackSummaryToJson(const StarTrackSummary &t) {
    QJsonObject o;
    o["family"]   = t.family;
    o["plane"]    = t.plane;
    o["fitId"]    = t.fitId;
    o["stale"]    = t.stale;
    o["inRegion"] = t.inRegion;
    o["bounded"]  = t.bounded;
    o["inputs"]   = t.inputs;
    pD(o, "fracPostEhb", t.fracPostEhb);
    QJsonObject vals;
    for (int q = 0; q < astra::tracks::QtyCount; ++q) {
        QJsonArray a{jD(t.value[q]), jD(t.err[q]), jD(t.errUp[q]), jD(t.errDown[q])};
        vals[QLatin1String(astra::tracks::info(q).starKey)] = a;
    }
    o["values"] = vals;
    return o;
}

StarTrackSummary trackSummaryFromJson(const QJsonObject &o) {
    StarTrackSummary t;
    t.family      = rS(o, "family");
    t.plane       = rS(o, "plane");
    t.fitId       = rS(o, "fitId");
    t.stale       = rB(o, "stale");
    t.inRegion    = rI(o, "inRegion", -1);
    t.bounded     = rS(o, "bounded");
    t.inputs      = rS(o, "inputs");
    t.fracPostEhb = rD(o, "fracPostEhb");
    const QJsonObject vals = o.value("values").toObject();
    for (int q = 0; q < astra::tracks::QtyCount; ++q) {
        const QJsonArray a = vals.value(QLatin1String(astra::tracks::info(q).starKey)).toArray();
        auto at = [&a](int i) { return a.at(i).isDouble() ? a.at(i).toDouble() : kNaN; };
        t.value[q]   = at(0);
        t.err[q]     = at(1);
        t.errUp[q]   = at(2);
        t.errDown[q] = at(3);
    }
    return t;
}

QJsonObject starToJson(Star &s, BlobPool &bp,
                       const StarPackage::ExportOptions &opt,
                       std::set<QString>                &referencedInstIds) {
    QJsonObject o;
    // Identity
    o["id"]       = s.getId();
    o["alias"]    = s.getAlias();
    o["sourceId"] = s.getSourceId();
    o["tic"]      = s.getTic();
    o["jname"]    = s.getJName();
    o["sourceIdDr3"] = s.getSourceIdDr3();
    o["gaiaRelease"] = s.getGaiaRelease();
    // Astrometry
    pD(o, "ra", s.getRa());
    pD(o, "dec", s.getDec());
    pD(o, "pmra", s.getPmra());
    pD(o, "pmdec", s.getPmdec());
    pD(o, "e_pmra", s.getEPmra());
    pD(o, "e_pmdec", s.getEPmdec());
    pD(o, "plx", s.getPlx());
    pD(o, "e_plx", s.getEPlx());
    pD(o, "pmra_pmdec_corr", s.getPmraPmdecCorr());
    pD(o, "plx_pmdec_corr", s.getPlxPmdecCorr());
    pD(o, "plx_pmra_corr", s.getPlxPmraCorr());
    // Gaia photometry
    pD(o, "gmag", s.getGmag());
    pD(o, "e_gmag", s.getEGmag());
    pD(o, "bp", s.getBp());
    pD(o, "e_bp", s.getEBp());
    pD(o, "rp", s.getRp());
    pD(o, "e_rp", s.getERp());
    pD(o, "bp_rp", s.getBpRp());
    // Spectroscopic
    o["spec_class"] = s.getSpecClass();
    pD(o, "teff", s.getTeff());
    pD(o, "e_teff", s.getETeff());
    pD(o, "logg", s.getLogg());
    pD(o, "e_logg", s.getELogg());
    pD(o, "he", s.getHe());
    pD(o, "e_he", s.getEHe());
    pD(o, "e_teff_up", s.getETeffUp());
    pD(o, "e_teff_down", s.getETeffDown());
    pD(o, "e_logg_up", s.getELoggUp());
    pD(o, "e_logg_down", s.getELoggDown());
    pD(o, "e_he_up", s.getEHeUp());
    pD(o, "e_he_down", s.getEHeDown());
    o["teff_limit"] = s.getTeffLimit();
    o["logg_limit"] = s.getLoggLimit();
    o["he_limit"]   = s.getHeLimit();
    // Element abundances, keyed like the database columns. Only elements the
    // star actually has a value for are written; reading them all would
    // allocate the star's lazy per-element storage for nothing.
    if (s.hasAbundances()) {
        const auto &elements = astra::elements::all();
        for (int i = 0; i < elements.size(); ++i) {
            const double v = s.getAbundance(i);
            if (std::isnan(v))
                continue;
            const QString &suffix     = elements[i].dbSuffix;
            o["abund_" + suffix]      = jD(v);
            o["e_abund_" + suffix]    = jD(s.getEAbundance(i));
            o["abund_" + suffix + "_limit"] = s.getAbundanceLimit(i);
        }
    }
    // RV scalar
    pD(o, "logp", s.getLogP());
    pD(o, "deltaRV", s.getDeltaRV());
    pD(o, "e_deltaRV", s.getEDeltaRV());
    pD(o, "rv_avg", s.getRVAvg());
    pD(o, "e_rv_avg", s.getERVAvg());
    pD(o, "rv_med", s.getRVMed());
    pD(o, "e_rv_med", s.getERVMed());
    // counts
    o["nSpectra"]    = s.getNSpectra();
    o["nFitSpectra"] = s.getNFitSpectra();
    // RV summary
    pD(o, "rvTimespan", s.getRVTimespan());
    o["rvNPoints"] = s.getRVNPoints();
    pD(o, "rvK", s.getRVK());
    pD(o, "rvEK", s.getRVEK());
    pD(o, "rvEKUp", s.getRVEKUp());
    pD(o, "rvEKDown", s.getRVEKDown());
    pD(o, "rvPeriod", s.getRVPeriod());
    pD(o, "rvEPeriod", s.getRVEPeriod());
    pD(o, "rvEPeriodUp", s.getRVEPeriodUp());
    pD(o, "rvEPeriodDown", s.getRVEPeriodDown());
    pD(o, "rvGamma", s.getRVGamma());
    pD(o, "rvEGamma", s.getRVEGamma());
    pD(o, "rvEGammaUp", s.getRVEGammaUp());
    pD(o, "rvEGammaDown", s.getRVEGammaDown());
    pD(o, "rvEcc", s.getRVEcc());
    pD(o, "rvPhi", s.getRVPhi());
    pD(o, "rvT0", s.getRVT0());
    pD(o, "rvChi2", s.getRVChi2());
    pD(o, "rvRms", s.getRVRms());
    // SED
    pD(o, "sedMass1", s.getSedMass1());
    pD(o, "sedEMass1", s.getSedEMass1());
    pD(o, "sedRadius1", s.getSedRadius1());
    pD(o, "sedERadius1", s.getSedERadius1());
    pD(o, "sedLum1", s.getSedLum1());
    pD(o, "sedELum1", s.getSedELum1());
    pD(o, "sedMass2", s.getSedMass2());
    pD(o, "sedEMass2", s.getSedEMass2());
    pD(o, "sedRadius2", s.getSedRadius2());
    pD(o, "sedERadius2", s.getSedERadius2());
    pD(o, "sedLum2", s.getSedLum2());
    pD(o, "sedELum2", s.getSedELum2());
    pD(o, "sedEMass1Up", s.getSedEMass1Up());
    pD(o, "sedEMass1Down", s.getSedEMass1Down());
    pD(o, "sedERadius1Up", s.getSedERadius1Up());
    pD(o, "sedERadius1Down", s.getSedERadius1Down());
    pD(o, "sedELum1Up", s.getSedELum1Up());
    pD(o, "sedELum1Down", s.getSedELum1Down());
    pD(o, "sedEMass2Up", s.getSedEMass2Up());
    pD(o, "sedEMass2Down", s.getSedEMass2Down());
    pD(o, "sedERadius2Up", s.getSedERadius2Up());
    pD(o, "sedERadius2Down", s.getSedERadius2Down());
    pD(o, "sedELum2Up", s.getSedELum2Up());
    pD(o, "sedELum2Down", s.getSedELum2Down());
    // Companion mass
    pD(o, "compMassMin", s.getCompMassMin());
    pD(o, "eCompMassMin", s.getECompMassMin());
    pD(o, "eCompMassMinUp", s.getECompMassMinUp());
    pD(o, "eCompMassMinDown", s.getECompMassMinDown());
    pD(o, "compMassTrue", s.getCompMassTrue());
    pD(o, "eCompMassTrue", s.getECompMassTrue());
    pD(o, "eCompMassTrueUp", s.getECompMassTrueUp());
    pD(o, "eCompMassTrueDown", s.getECompMassTrueDown());
    // Photometric LC params
    pD(o, "photPeriod", s.getPhotPeriod());
    pD(o, "photEPeriod", s.getPhotEPeriod());
    pD(o, "photEPeriodUp", s.getPhotEPeriodUp());
    pD(o, "photEPeriodDown", s.getPhotEPeriodDown());
    pD(o, "photIncl", s.getPhotIncl());
    pD(o, "photEIncl", s.getPhotEIncl());
    pD(o, "photEInclUp", s.getPhotEInclUp());
    pD(o, "photEInclDown", s.getPhotEInclDown());
    pD(o, "photQ", s.getPhotQ());
    pD(o, "photEQ", s.getPhotEQ());
    pD(o, "photEQUp", s.getPhotEQUp());
    pD(o, "photEQDown", s.getPhotEQDown());
    // Galactic kinematics
    pD(o, "galU", s.getGalU());
    pD(o, "galEU", s.getGalEU());
    pD(o, "galEUUp", s.getGalEUUp());
    pD(o, "galEUDown", s.getGalEUDown());
    pD(o, "galV", s.getGalV());
    pD(o, "galEV", s.getGalEV());
    pD(o, "galEVUp", s.getGalEVUp());
    pD(o, "galEVDown", s.getGalEVDown());
    pD(o, "galW", s.getGalW());
    pD(o, "galEW", s.getGalEW());
    pD(o, "galEWUp", s.getGalEWUp());
    pD(o, "galEWDown", s.getGalEWDown());
    pD(o, "galX", s.getGalX());
    pD(o, "galEX", s.getGalEX());
    pD(o, "galEXUp", s.getGalEXUp());
    pD(o, "galEXDown", s.getGalEXDown());
    pD(o, "galY", s.getGalY());
    pD(o, "galEY", s.getGalEY());
    pD(o, "galEYUp", s.getGalEYUp());
    pD(o, "galEYDown", s.getGalEYDown());
    pD(o, "galZ", s.getGalZ());
    pD(o, "galEZ", s.getGalEZ());
    pD(o, "galEZUp", s.getGalEZUp());
    pD(o, "galEZDown", s.getGalEZDown());
    pD(o, "galPThin", s.getGalPThin());
    pD(o, "galEPThin", s.getGalEPThin());
    pD(o, "galPThick", s.getGalPThick());
    pD(o, "galEPThick", s.getGalEPThick());
    pD(o, "galPHalo", s.getGalPHalo());
    pD(o, "galEPHalo", s.getGalEPHalo());
    // Availability flags + crowding
    o["hasTess"]     = s.getHasTess();
    o["hasGaia"]     = s.getHasGaia();
    o["hasZtf"]      = s.getHasZtf();
    o["hasAtlas"]    = s.getHasAtlas();
    o["hasBlackgem"] = s.getHasBlackgem();
    pD(o, "tessCrowdsap", s.getTessCrowdsap());
    // Bibcodes
    QJsonArray bibs;
    for (const QString &b : s.getBibcodes())
        bibs.append(b);
    o["bibcodes"] = bibs;

    // ── Associated data (triggers lazy loaders) ────────────────────────────
    if (opt.includeSpectra) {
        QJsonArray specs;
        for (const auto &sp : s.getSpectra()) {
            if (!sp)
                continue;
            if (!sp->getInstrumentId().isEmpty())
                referencedInstIds.insert(sp->getInstrumentId());
            specs.append(spectrumToJson(*sp, bp, opt));
        }
        o["spectra"] = specs;
    }
    if (opt.includePhotometry) {
        if (auto ph = s.getPhotometry())
            o["photometry"] = photometryToJson(*ph, bp, opt);
    }
    if (opt.includeRV) {
        if (auto c = s.getRVCurve()) {
            for (const auto &p : c->getRVPoints())
                if (p && p->getInstrument())
                    referencedInstIds.insert(p->getInstrument()->getId());
            o["rv"] = rvCurveToJson(*c);
        }
    }
    if (s.getTrackSummary().hasFit())
        o["trk"] = trackSummaryToJson(s.getTrackSummary());
    return o;
}
std::shared_ptr<Star>
starFromJson(const QJsonObject &o, BlobReader &br,
             const std::map<QString, std::shared_ptr<Instrument>> &instById) {
    auto s = std::make_shared<Star>();
    s->setId(rS(o, "id"));
    s->setAlias(rS(o, "alias"));
    s->setSourceId(rS(o, "sourceId"));
    s->setTic(rS(o, "tic"));
    s->setJName(rS(o, "jname"));
    s->setSourceIdDr3(rS(o, "sourceIdDr3"));
    s->setGaiaRelease(rS(o, "gaiaRelease"));
    s->setRa(rD(o, "ra", 0));
    s->setDec(rD(o, "dec", 0));
    s->setPmra(rD(o, "pmra", 0));
    s->setPmdec(rD(o, "pmdec", 0));
    s->setEPmra(rD(o, "e_pmra", 0));
    s->setEPmdec(rD(o, "e_pmdec", 0));
    s->setPlx(rD(o, "plx", 0));
    s->setEPlx(rD(o, "e_plx", 0));
    s->setPmraPmdecCorr(rD(o, "pmra_pmdec_corr", 0));
    s->setPlxPmdecCorr(rD(o, "plx_pmdec_corr", 0));
    s->setPlxPmraCorr(rD(o, "plx_pmra_corr", 0));
    s->setGmag(rD(o, "gmag", 0));
    s->setEGmag(rD(o, "e_gmag", 0));
    s->setBp(rD(o, "bp", 0));
    s->setEBp(rD(o, "e_bp", 0));
    s->setRp(rD(o, "rp", 0));
    s->setERp(rD(o, "e_rp", 0));
    s->setBpRp(rD(o, "bp_rp", 0));
    s->setSpecClass(rS(o, "spec_class"));
    s->setTeff(rD(o, "teff"));
    s->setETeff(rD(o, "e_teff"));
    s->setLogg(rD(o, "logg"));
    s->setELogg(rD(o, "e_logg"));
    s->setHe(rD(o, "he"));
    s->setEHe(rD(o, "e_he"));
    s->setETeffUp(rD(o, "e_teff_up"));
    s->setETeffDown(rD(o, "e_teff_down"));
    s->setELoggUp(rD(o, "e_logg_up"));
    s->setELoggDown(rD(o, "e_logg_down"));
    s->setEHeUp(rD(o, "e_he_up"));
    s->setEHeDown(rD(o, "e_he_down"));
    s->setTeffLimit(o.value("teff_limit").toInt(0));
    s->setLoggLimit(o.value("logg_limit").toInt(0));
    s->setHeLimit(o.value("he_limit").toInt(0));
    {
        const auto &elements = astra::elements::all();
        for (int i = 0; i < elements.size(); ++i) {
            const QString &suffix = elements[i].dbSuffix;
            const double   v = o.value("abund_" + suffix).toDouble(kNaN);
            if (std::isnan(v))
                continue;
            s->setAbundance(i, v);
            s->setEAbundance(i, o.value("e_abund_" + suffix).toDouble(kNaN));
            s->setAbundanceLimit(
                i, o.value("abund_" + suffix + "_limit").toInt(0));
        }
    }
    s->setLogP(rD(o, "logp"));
    s->setDeltaRV(rD(o, "deltaRV"));
    s->setEDeltaRV(rD(o, "e_deltaRV"));
    s->setRVAvg(rD(o, "rv_avg"));
    s->setERVAvg(rD(o, "e_rv_avg"));
    s->setRVMed(rD(o, "rv_med"));
    s->setERVMed(rD(o, "e_rv_med"));
    s->setNSpectra(rI(o, "nSpectra"));
    s->setNFitSpectra(rI(o, "nFitSpectra"));
    s->setRVTimespan(rD(o, "rvTimespan"));
    s->setRVNPoints(rI(o, "rvNPoints"));
    s->setRVK(rD(o, "rvK"));
    s->setRVEK(rD(o, "rvEK"));
    s->setRVEKUp(rD(o, "rvEKUp"));
    s->setRVEKDown(rD(o, "rvEKDown"));
    s->setRVPeriod(rD(o, "rvPeriod"));
    s->setRVEPeriod(rD(o, "rvEPeriod"));
    s->setRVEPeriodUp(rD(o, "rvEPeriodUp"));
    s->setRVEPeriodDown(rD(o, "rvEPeriodDown"));
    s->setRVGamma(rD(o, "rvGamma"));
    s->setRVEGamma(rD(o, "rvEGamma"));
    s->setRVEGammaUp(rD(o, "rvEGammaUp"));
    s->setRVEGammaDown(rD(o, "rvEGammaDown"));
    s->setRVEcc(rD(o, "rvEcc"));
    s->setRVPhi(rD(o, "rvPhi"));
    s->setRVT0(rD(o, "rvT0"));
    s->setRVChi2(rD(o, "rvChi2"));
    s->setRVRms(rD(o, "rvRms"));
    s->setSedMass1(rD(o, "sedMass1"));
    s->setSedEMass1(rD(o, "sedEMass1"));
    s->setSedRadius1(rD(o, "sedRadius1"));
    s->setSedERadius1(rD(o, "sedERadius1"));
    s->setSedLum1(rD(o, "sedLum1"));
    s->setSedELum1(rD(o, "sedELum1"));
    s->setSedMass2(rD(o, "sedMass2"));
    s->setSedEMass2(rD(o, "sedEMass2"));
    s->setSedRadius2(rD(o, "sedRadius2"));
    s->setSedERadius2(rD(o, "sedERadius2"));
    s->setSedLum2(rD(o, "sedLum2"));
    s->setSedELum2(rD(o, "sedELum2"));
    s->setSedEMass1Up(rD(o, "sedEMass1Up"));
    s->setSedEMass1Down(rD(o, "sedEMass1Down"));
    s->setSedERadius1Up(rD(o, "sedERadius1Up"));
    s->setSedERadius1Down(rD(o, "sedERadius1Down"));
    s->setSedELum1Up(rD(o, "sedELum1Up"));
    s->setSedELum1Down(rD(o, "sedELum1Down"));
    s->setSedEMass2Up(rD(o, "sedEMass2Up"));
    s->setSedEMass2Down(rD(o, "sedEMass2Down"));
    s->setSedERadius2Up(rD(o, "sedERadius2Up"));
    s->setSedERadius2Down(rD(o, "sedERadius2Down"));
    s->setSedELum2Up(rD(o, "sedELum2Up"));
    s->setSedELum2Down(rD(o, "sedELum2Down"));
    s->setCompMassMin(rD(o, "compMassMin"));
    s->setECompMassMin(rD(o, "eCompMassMin"));
    s->setECompMassMinUp(rD(o, "eCompMassMinUp"));
    s->setECompMassMinDown(rD(o, "eCompMassMinDown"));
    s->setCompMassTrue(rD(o, "compMassTrue"));
    s->setECompMassTrue(rD(o, "eCompMassTrue"));
    s->setECompMassTrueUp(rD(o, "eCompMassTrueUp"));
    s->setECompMassTrueDown(rD(o, "eCompMassTrueDown"));
    s->setPhotPeriod(rD(o, "photPeriod"));
    s->setPhotEPeriod(rD(o, "photEPeriod"));
    s->setPhotEPeriodUp(rD(o, "photEPeriodUp"));
    s->setPhotEPeriodDown(rD(o, "photEPeriodDown"));
    s->setPhotIncl(rD(o, "photIncl"));
    s->setPhotEIncl(rD(o, "photEIncl"));
    s->setPhotEInclUp(rD(o, "photEInclUp"));
    s->setPhotEInclDown(rD(o, "photEInclDown"));
    s->setPhotQ(rD(o, "photQ"));
    s->setPhotEQ(rD(o, "photEQ"));
    s->setPhotEQUp(rD(o, "photEQUp"));
    s->setPhotEQDown(rD(o, "photEQDown"));
    s->setGalU(rD(o, "galU"));
    s->setGalEU(rD(o, "galEU"));
    s->setGalEUUp(rD(o, "galEUUp"));
    s->setGalEUDown(rD(o, "galEUDown"));
    s->setGalV(rD(o, "galV"));
    s->setGalEV(rD(o, "galEV"));
    s->setGalEVUp(rD(o, "galEVUp"));
    s->setGalEVDown(rD(o, "galEVDown"));
    s->setGalW(rD(o, "galW"));
    s->setGalEW(rD(o, "galEW"));
    s->setGalEWUp(rD(o, "galEWUp"));
    s->setGalEWDown(rD(o, "galEWDown"));
    s->setGalX(rD(o, "galX"));
    s->setGalEX(rD(o, "galEX"));
    s->setGalEXUp(rD(o, "galEXUp"));
    s->setGalEXDown(rD(o, "galEXDown"));
    s->setGalY(rD(o, "galY"));
    s->setGalEY(rD(o, "galEY"));
    s->setGalEYUp(rD(o, "galEYUp"));
    s->setGalEYDown(rD(o, "galEYDown"));
    s->setGalZ(rD(o, "galZ"));
    s->setGalEZ(rD(o, "galEZ"));
    s->setGalEZUp(rD(o, "galEZUp"));
    s->setGalEZDown(rD(o, "galEZDown"));
    s->setGalPThin(rD(o, "galPThin"));
    s->setGalEPThin(rD(o, "galEPThin"));
    s->setGalPThick(rD(o, "galPThick"));
    s->setGalEPThick(rD(o, "galEPThick"));
    s->setGalPHalo(rD(o, "galPHalo"));
    s->setGalEPHalo(rD(o, "galEPHalo"));
    s->setHasTess(rB(o, "hasTess"));
    s->setHasGaia(rB(o, "hasGaia"));
    s->setHasZtf(rB(o, "hasZtf"));
    s->setHasAtlas(rB(o, "hasAtlas"));
    s->setHasBlackgem(rB(o, "hasBlackgem"));
    s->setTessCrowdsap(rD(o, "tessCrowdsap"));

    std::vector<QString> bibs;
    for (const QJsonValue &v : o.value("bibcodes").toArray())
        bibs.push_back(v.toString());
    s->setBibcodes(bibs);

    // Spectra (set directly → marks loaded, no DB loader needed)
    if (o.contains("spectra")) {
        std::vector<std::shared_ptr<Spectrum>> specs;
        for (const QJsonValue &v : o.value("spectra").toArray())
            specs.push_back(spectrumFromJson(v.toObject(), br));
        s->setSpectra(specs);
    }
    if (o.contains("photometry"))
        s->setPhotometry(
            photometryFromJson(o.value("photometry").toObject(), br));
    if (o.contains("rv"))
        s->setRVCurve(rvCurveFromJson(o.value("rv").toObject(), instById));
    // Evolutionary tracks (package 1.2): the adopted summary and every fit
    if (o.contains("trk"))
        s->setTrackSummary(trackSummaryFromJson(o.value("trk").toObject()));
    if (o.contains("trackFits")) {
        auto fits = std::make_shared<std::vector<astra::evolution::TrackFitRecord>>();
        for (const QJsonValue &v : o.value("trackFits").toArray())
            fits->push_back(astra::evolution::TrackFitRecord::fromJson(v.toObject()));
        s->setPendingTrackFits(fits);
    }
    return s;
}

// ═════════════════════════════════════════════════════════════════════════════
//  Container
// ═════════════════════════════════════════════════════════════════════════════
//
//  [header][u32 BE inner size][zlib stream of inner]
//  inner = [u32 LE manifest length][manifest JSON][blob pool]
//
//  The size word and the zlib stream are exactly what qCompress produces, so
//  every package, old or new, opens with qUncompress. The writer and reader
//  here stream that block instead: the blob pool goes through a temporary
//  file, and the writer compresses it in parallel chunks that still form one
//  ordinary zlib stream (each chunk a raw deflate run ended by a sync flush,
//  the last one by the final block, as pigz does). A package used to be built
//  and compressed whole in memory, several copies of it at once, on one core.

constexpr qint64 kZChunk = qint64(4) << 20;

// Pools larger than this are kept in a temporary file while a package is
// read; smaller ones stay in memory.
constexpr qint64 kPoolInMemory = qint64(256) << 20;

QByteArray headerBytes() {
    QByteArray  out;
    QDataStream ds(&out, QIODevice::WriteOnly);
    ds.setByteOrder(QDataStream::LittleEndian);
    ds.writeRawData(MAGIC, 8);
    ds << quint16(StarPackage::VERSION_MAJOR) << quint16(StarPackage::VERSION_MINOR);
    ds << quint8(hostByteOrderCode()) << quint8(0) << quint16(0) << quint32(0);
    return out;
}

/// Checks a package header; fills the version fields of `r` and returns the
/// writer's byte-order code, or -1 with r.error set.
int parseHeader(const QByteArray &h, StarPackage::ImportResult &r) {
    if (h.size() < HEADER_SIZE || std::memcmp(h.constData(), MAGIC, 8) != 0) {
        r.error = "Not an ASTRA package (bad magic).";
        return -1;
    }
    QDataStream ds(h);
    ds.setByteOrder(QDataStream::LittleEndian);
    ds.skipRawData(8);
    quint16 vMaj, vMin;
    quint8  bo, rsv0;
    quint16 rsv1;
    quint32 flags;
    ds >> vMaj >> vMin >> bo >> rsv0 >> rsv1 >> flags;
    r.fileVersionMajor = vMaj;
    r.fileVersionMinor = vMin;
    if (vMaj > StarPackage::VERSION_MAJOR) {
        r.error =
            QStringLiteral("File format v%1.%2 is newer than supported v%3.%4. "
                           "Please update ASTRA.")
                .arg(vMaj)
                .arg(vMin)
                .arg(StarPackage::VERSION_MAJOR)
                .arg(StarPackage::VERSION_MINOR);
        return -1;
    }
    if (vMaj < StarPackage::VERSION_MAJOR)
        r.warnings << QStringLiteral("Reading older package format v%1.%2.")
                          .arg(vMaj)
                          .arg(vMin);
    return bo;
}

struct DeflateChunk {
    QByteArray in, out;
    uLong      adler = 1;
    bool       last  = false;
    bool       ok    = false;
};

void deflateChunk(DeflateChunk &c) {
    c.adler = adler32(1L, reinterpret_cast<const Bytef *>(c.in.constData()),
                      uInt(c.in.size()));
    z_stream zs{};
    if (deflateInit2(&zs, COMPRESS_LVL, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK)
        return;
    c.out.resize(qsizetype(deflateBound(&zs, uLong(c.in.size())) + 64));
    zs.next_in  = reinterpret_cast<Bytef *>(c.in.data());
    zs.avail_in = uInt(c.in.size());
    const int flush = c.last ? Z_FINISH : Z_SYNC_FLUSH;
    for (;;) {
        zs.next_out  = reinterpret_cast<Bytef *>(c.out.data()) + zs.total_out;
        zs.avail_out = uInt(c.out.size() - qsizetype(zs.total_out));
        const int ret = deflate(&zs, flush);
        if (ret == Z_STREAM_ERROR)
            break;
        if (c.last ? ret == Z_STREAM_END : (zs.avail_in == 0 && zs.avail_out > 0)) {
            c.ok = true;
            break;
        }
        c.out.resize(c.out.size() * 2);   // out of room: give it more and go on
    }
    c.out.resize(qsizetype(zs.total_out));
    deflateEnd(&zs);
}

/// A zlib stream body written in independently compressed chunks: write()
/// collects input and hands each full chunk to the thread pool, and the
/// compressed chunks reach `out` in order. finish() ends the stream with the
/// final block (or, for a run that something else will follow, a sync flush).
class ChunkedDeflater {
  public:
    explicit ChunkedDeflater(QIODevice *out)
        : _out(out),
          _maxInFlight(std::max(2, QThreadPool::globalInstance()->maxThreadCount())) {}
    ~ChunkedDeflater() { drain(0); }

    bool write(const char *p, qint64 n) {
        while (n > 0 && !_failed) {
            const qint64 k = std::min(n, kZChunk - _stage.size());
            _stage.append(p, qsizetype(k));
            p += k;
            n -= k;
            if (_stage.size() == kZChunk)
                dispatch(false);
        }
        return !_failed;
    }
    bool finish(bool last) {
        if (last || !_stage.isEmpty())
            dispatch(last);
        drain(0);
        return !_failed;
    }
    uLong   adler() const { return _adler; }
    qint64  rawSize() const { return _raw; }
    QString error() const { return _error; }

  private:
    void dispatch(bool last) {
        DeflateChunk c;
        c.in   = std::move(_stage);
        c.last = last;
        _stage = QByteArray();
        _stage.reserve(qsizetype(kZChunk));
        _inFlight.push_back(QtConcurrent::run([c = std::move(c)]() mutable {
            deflateChunk(c);
            return c;
        }));
        drain(_maxInFlight);
    }
    // Writes finished chunks, in order, until at most `keep` are pending.
    void drain(int keep) {
        while (int(_inFlight.size()) > keep) {
            const DeflateChunk c = _inFlight.front().result();
            _inFlight.pop_front();
            if (_failed)
                continue;
            if (!c.ok) {
                _failed = true;
                _error  = QStringLiteral("compression failed");
            } else if (_out->write(c.out) != c.out.size()) {
                _failed = true;
                _error  = _out->errorString();
            }
            _adler = adler32_combine(_adler, c.adler, z_off_t(c.in.size()));
            _raw += c.in.size();
        }
    }

    QIODevice                      *_out;
    const int                       _maxInFlight;
    QByteArray                      _stage;
    std::deque<QFuture<DeflateChunk>> _inFlight;
    uLong                           _adler  = 1;
    qint64                          _raw    = 0;
    bool                            _failed = false;
    QString                         _error;
};

/// Adds `base` to every blob index in a star's JSON (keys starting "b_",
/// holding an index or an array of them; -1 means "no blob" and stays).
void rebaseBlobRefs(QJsonObject &o, int base);
void rebaseBlobRefs(QJsonArray &a, int base, bool indices) {
    for (auto v = a.begin(); v != a.end(); ++v) {
        if (indices && v->isDouble()) {
            if (const int i = v->toInt(); i >= 0)
                *v = i + base;
        } else if (v->isObject()) {
            QJsonObject c = v->toObject();
            rebaseBlobRefs(c, base);
            *v = c;
        } else if (v->isArray()) {
            QJsonArray c = v->toArray();
            rebaseBlobRefs(c, base, indices);
            *v = c;
        }
    }
}
void rebaseBlobRefs(QJsonObject &o, int base) {
    for (auto it = o.begin(); it != o.end(); ++it) {
        const bool blob = it.key().startsWith(QLatin1String("b_"));
        if (blob && it->isDouble()) {
            if (const int i = it->toInt(); i >= 0)
                *it = i + base;
        } else if (it->isArray()) {
            QJsonArray c = it->toArray();
            rebaseBlobRefs(c, base, blob);
            *it = c;
        } else if (it->isObject()) {
            QJsonObject c = it->toObject();
            rebaseBlobRefs(c, base);
            *it = c;
        }
    }
}

struct PreparedStar {
    QJsonObject       json;
    BlobPool          blobs;
    std::set<QString> instIds;
};

/// Serialises the stars into `out`. The blob pool is compressed as the stars
/// are serialised and staged, compressed, in `pool` (an empty, open
/// read-write device); the manifest, which has to come first in the stream
/// but is only complete at the end, is compressed last and written ahead of
/// it.
bool writePackage(QIODevice &out, QIODevice &pool,
                  const std::vector<std::shared_ptr<Star>> &stars,
                  const StarPackage::ExportOptions &opts, QString *error,
                  const StarPackage::InstrumentResolver &resolver,
                  const StarPackage::ProgressFn &progress) {
    auto fail = [error](const QString &why) {
        if (error)
            *error = why;
        return false;
    };

    ChunkedDeflater   poolZ(&pool);
    QJsonArray        dir;
    qint64            poolSize = 0;
    std::set<QString> referencedInstIds;
    QJsonArray        starArr;

    // Stars go in rounds. Loading what a star lazily loads (its spectra,
    // photometry and RV curve objects) changes the star, so that happens
    // here, one star after the other as it always has; serialising, which
    // reads the data files into temporaries and builds the JSON, only reads
    // the star and runs in parallel.
    const int nStars = int(stars.size());
    const int round  = 2 * std::max(1, QThreadPool::globalInstance()->maxThreadCount());
    for (int from = 0; from < nStars; from += round) {
        const int to = std::min(nStars, from + round);
        std::vector<std::shared_ptr<Star>> batch(stars.begin() + from, stars.begin() + to);
        // Track fits are read from the database here, on this thread, like the
        // lazy loads below; serialising then only reads memory.
        std::vector<QJsonArray> trackFits(batch.size());
        for (size_t k = 0; k < batch.size(); ++k)
            if (batch[k])
                for (const auto &f : batch[k]->loadTrackFits())
                    trackFits[k].append(f.toJson());
        for (const auto &s : batch) {
            if (!s)
                continue;
            if (opts.includeSpectra)
                (void)s->getSpectra();
            if (opts.includePhotometry)
                (void)s->getPhotometry();
            if (opts.includeRV)
                (void)s->getRVCurve();
        }
        const std::vector<PreparedStar> prepared = QtConcurrent::blockingMapped(
            batch, [&opts](const std::shared_ptr<Star> &s) {
                PreparedStar p;
                if (s)
                    p.json = starToJson(*s, p.blobs, opts, p.instIds);
                return p;
            });

        for (size_t k = 0; k < prepared.size(); ++k) {
            const PreparedStar &p = prepared[k];
            if (!batch[k])
                continue;
            QJsonObject json = p.json;
            if (!trackFits[k].isEmpty())
                json["trackFits"] = trackFits[k];
            rebaseBlobRefs(json, dir.size());
            for (const QJsonValue &v : p.blobs.dir) {
                QJsonObject e = v.toObject();
                e["o"]        = double(poolSize + qint64(e.value("o").toDouble()));
                dir.append(e);
            }
            poolSize += p.blobs.data.size();
            if (!poolZ.write(p.blobs.data.constData(), p.blobs.data.size()))
                return fail(QStringLiteral("Could not write temporary package data: %1")
                                .arg(poolZ.error()));
            starArr.append(json);
            referencedInstIds.insert(p.instIds.begin(), p.instIds.end());
        }
        if (progress)
            progress(int(95.0 * to / nStars),
                     QStringLiteral("Serializing star %1 of %2").arg(to).arg(nStars));
    }
    if (!poolZ.finish(true))
        return fail(QStringLiteral("Could not write temporary package data: %1")
                        .arg(poolZ.error()));

    // Instruments - from RV-point objects directly + resolver for the rest.
    QJsonArray instArr;
    if (opts.includeInstruments) {
        std::map<QString, QJsonObject> byId;
        for (const auto &s : stars) {
            if (!s)
                continue;
            if (auto c = s->getRVCurve())
                for (const auto &p : c->getRVPoints())
                    if (p && p->getInstrument())
                        byId[p->getInstrument()->getId()] =
                            p->getInstrument()->toJson();
        }
        if (resolver) {
            for (const QString &id : referencedInstIds) {
                if (byId.count(id))
                    continue;
                if (auto inst = resolver(id))
                    byId[id] = inst->toJson();
            }
        }
        for (auto &kv : byId)
            instArr.append(kv.second);
    }

    if (progress)
        progress(96, QStringLiteral("Compressing…"));
    QJsonObject manifest;
    manifest["format"]       = "astra-package";
    manifest["versionMajor"] = StarPackage::VERSION_MAJOR;
    manifest["versionMinor"] = StarPackage::VERSION_MINOR;
    manifest["createdBy"]    = "ASTRA";
    manifest["createdAt"] =
        QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
    if (!opts.creatorNote.isEmpty())
        manifest["note"] = opts.creatorNote;
    manifest["stars"]       = starArr;
    manifest["instruments"] = instArr;
    manifest["blobs"]       = dir;

    const QByteArray manifestBytes =
        QJsonDocument(manifest).toJson(QJsonDocument::Compact);
    QByteArray    prefix(4, '\0');
    const quint32 mlen = quint32(manifestBytes.size());
    for (int i = 0; i < 4; ++i)
        prefix[i] = char((mlen >> (8 * i)) & 0xff);
    prefix.append(manifestBytes);

    QByteArray prefixZ;
    {
        QBuffer         b(&prefixZ);
        b.open(QIODevice::WriteOnly);
        ChunkedDeflater z(&b);
        if (!z.write(prefix.constData(), prefix.size()) || !z.finish(false))
            return fail(QStringLiteral("compression failed"));
        // inner = prefix then pool; one adler32 over both
        const uLong   adler    = adler32_combine(z.adler(), poolZ.adler(), z_off_t(poolSize));
        const qint64  total    = prefix.size() + poolSize;
        const quint32 sizeWord = quint32(std::min<qint64>(total, 0xFFFFFFFFLL));
        const char    pre[6]   = {char(sizeWord >> 24), char(sizeWord >> 16),
                                  char(sizeWord >> 8),  char(sizeWord),
                                  char(0x78), char(0x9C)};   // zlib header, level 6
        const char    post[4]  = {char(adler >> 24), char(adler >> 16),
                                  char(adler >> 8),  char(adler)};

        if (out.write(headerBytes()) != HEADER_SIZE || out.write(pre, 6) != 6 ||
            out.write(prefixZ) != prefixZ.size())
            return fail(out.errorString());
        if (!pool.seek(0))
            return fail(pool.errorString());
        QByteArray buf(qsizetype(4) << 20, Qt::Uninitialized);
        for (qint64 n; (n = pool.read(buf.data(), buf.size())) > 0;)
            if (out.write(buf.constData(), n) != n)
                return fail(out.errorString());
        if (out.write(post, 4) != 4)
            return fail(out.errorString());
    }
    return true;
}

/// Where a large package's blob pool is staged while it is read.
std::unique_ptr<QIODevice> makePoolDevice(qint64 expectedSize) {
    if (expectedSize > kPoolInMemory) {
        QString dir = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
        if (dir.isEmpty() || !QDir().mkpath(dir))
            dir = QDir::tempPath();
        auto f = std::make_unique<QTemporaryFile>(dir + "/astra-package-XXXXXX.pool");
        if (f->open())
            return f;
    }
    auto b = std::make_unique<QBuffer>();
    b->open(QIODevice::ReadWrite);
    return b;
}

/// Reads a package from `in`, handing each star to `onStar` (or collecting
/// them in r.stars without one). The manifest is parsed whole; the blob
/// pool, the package's bulk, is inflated into a pool device and read from
/// there star by star.
StarPackage::ImportResult readPackage(QIODevice &in, const StarPackage::StarSink &onStar,
                                      const StarPackage::ProgressFn &progress) {
    StarPackage::ImportResult r;
    const int bo = parseHeader(in.read(HEADER_SIZE), r);
    if (bo < 0)
        return r;

    const QByteArray sizeWord = in.read(4);
    if (sizeWord.size() != 4) {
        r.error = "Corrupt or empty package body.";
        return r;
    }
    const qint64 innerHint = qFromBigEndian<quint32>(sizeWord.constData());
    const qint64 inSize    = std::max<qint64>(1, in.size());

    if (progress)
        progress(5, QStringLiteral("Decompressing…"));

    z_stream zs{};
    if (inflateInit(&zs) != Z_OK) {
        r.error = "Could not start decompression.";
        return r;
    }
    QByteArray                 head;           // length word + manifest
    qint64                     mlen = -1;
    std::unique_ptr<QIODevice> pool;
    QByteArray                 inBuf(qsizetype(1) << 20, Qt::Uninitialized);
    QByteArray                 outBuf(qsizetype(4) << 20, Qt::Uninitialized);
    int                        ret = Z_OK;
    bool                       ok  = true;

    // Splits inflated bytes into the head and the pool.
    auto take = [&](const char *p, qint64 n) {
        while (n > 0) {
            if (!pool) {
                const qint64 want = (mlen < 0 ? 4 : 4 + mlen) - head.size();
                const qint64 k    = std::min(n, want);
                head.append(p, qsizetype(k));
                p += k;
                n -= k;
                if (mlen < 0 && head.size() == 4) {
                    const uchar *h = reinterpret_cast<const uchar *>(head.constData());
                    mlen = qint64(h[0]) | (qint64(h[1]) << 8) | (qint64(h[2]) << 16) |
                           (qint64(h[3]) << 24);
                }
                if (mlen >= 0 && head.size() == 4 + mlen)
                    pool = makePoolDevice(innerHint - 4 - mlen);
                continue;
            }
            if (pool->write(p, n) != n)
                return false;
            n = 0;
        }
        return true;
    };

    while (ok && ret != Z_STREAM_END) {
        if (zs.avail_in == 0) {
            const qint64 n = in.read(inBuf.data(), inBuf.size());
            if (n <= 0) {
                ok = false;
                break;
            }
            zs.next_in  = reinterpret_cast<Bytef *>(inBuf.data());
            zs.avail_in = uInt(n);
        }
        zs.next_out  = reinterpret_cast<Bytef *>(outBuf.data());
        zs.avail_out = uInt(outBuf.size());
        ret = inflate(&zs, Z_NO_FLUSH);
        if (ret != Z_OK && ret != Z_STREAM_END) {
            ok = false;
            break;
        }
        if (!take(outBuf.constData(), outBuf.size() - qint64(zs.avail_out)))
            ok = false;
        if (progress)
            progress(5 + int(25.0 * double(in.pos()) / double(inSize)),
                     QStringLiteral("Decompressing…"));
    }
    inflateEnd(&zs);
    if (!ok || mlen < 0) {
        r.error = "Corrupt or truncated package body.";
        return r;
    }
    if (!pool)   // an empty pool still needs a device to read nothing from
        pool = makePoolDevice(0);

    QJsonParseError     perr;
    const QJsonDocument doc = QJsonDocument::fromJson(head.mid(4), &perr);
    if (perr.error != QJsonParseError::NoError || !doc.isObject()) {
        r.error =
            QStringLiteral("Manifest JSON error: %1").arg(perr.errorString());
        return r;
    }
    head.clear();
    const QJsonObject manifest = doc.object();
    r.creatorApp               = manifest.value("createdBy").toString();
    r.createdAtIso             = manifest.value("createdAt").toString();
    r.creatorNote              = manifest.value("note").toString();

    BlobReader br;
    br.pool     = pool.get();
    br.dir      = manifest.value("blobs").toArray();
    br.swap     = (bo != hostByteOrderCode());
    br.warnings = &r.warnings;

    if (progress)
        progress(30, QStringLiteral("Reading instruments…"));
    // Instruments first (RV points link to them by id)
    std::map<QString, std::shared_ptr<Instrument>> instById;
    for (const QJsonValue &v : manifest.value("instruments").toArray()) {
        auto inst =
            std::make_shared<Instrument>(Instrument::fromJson(v.toObject()));
        instById[inst->getId()] = inst;
        r.instruments.push_back(inst);
    }

    const QJsonArray starsArr = manifest.value("stars").toArray();
    const int        nStars   = starsArr.size();
    int              si       = 0;
    for (const QJsonValue &v : starsArr) {
        auto star = starFromJson(v.toObject(), br, instById);
        ++si;
        if (onStar) {
            if (!onStar(std::move(star))) {
                r.error = QStringLiteral("Stopped at star %1 of %2.").arg(si).arg(nStars);
                return r;
            }
        } else {
            r.stars.push_back(std::move(star));
        }
        if (progress)
            progress(nStars > 0 ? 30 + int(70.0 * si / nStars) : 100,
                     QStringLiteral("Reading star %1 of %2").arg(si).arg(nStars));
    }

    if (progress)
        progress(100, QStringLiteral("Done"));
    r.success = true;
    return r;
}

} // anonymous namespace

// ═════════════════════════════════════════════════════════════════════════════
//  Public API
// ═════════════════════════════════════════════════════════════════════════════
QByteArray
StarPackage::writeToBuffer(const std::vector<std::shared_ptr<Star>> &stars,
                           const ExportOptions &opts, QString *error,
                           const InstrumentResolver &resolver,
                           const ProgressFn         &progress) {
    QByteArray bytes;
    QBuffer    out(&bytes);
    QBuffer    pool;
    out.open(QIODevice::WriteOnly);
    pool.open(QIODevice::ReadWrite);
    if (!writePackage(out, pool, stars, opts, error, resolver, progress))
        return {};
    if (error)
        error->clear();
    return bytes;
}

bool StarPackage::writeToFile(const QString &filepath,
                              const std::vector<std::shared_ptr<Star>> &stars,
                              const ExportOptions &opts, QString *error,
                              const InstrumentResolver &resolver,
                              const ProgressFn         &progress) {
    // The pool is staged next to the package, on the disk it is going to
    // anyway; the system temp directory may be memory.
    QTemporaryFile pool(QFileInfo(filepath).absolutePath() + "/.astra-package-XXXXXX.pool");
    if (!pool.open()) {
        pool.setFileTemplate(QDir::tempPath() + "/astra-package-XXXXXX.pool");
        if (!pool.open()) {
            if (error)
                *error = QStringLiteral("Cannot create a temporary file: %1")
                             .arg(pool.errorString());
            return false;
        }
    }

    QSaveFile f(filepath);
    if (!f.open(QIODevice::WriteOnly)) {
        if (error)
            *error = QStringLiteral("Cannot open '%1' for writing: %2")
                         .arg(filepath, f.errorString());
        return false;
    }
    if (!writePackage(f, pool, stars, opts, error, resolver, progress)) {
        f.cancelWriting();
        return false;
    }
    if (!f.commit()) {
        if (error)
            *error = QStringLiteral("Failed to commit '%1': %2")
                         .arg(filepath, f.errorString());
        return false;
    }
    if (error)
        error->clear();
    if (progress)
        progress(100, QStringLiteral("Done"));
    return true;
}

StarPackage::ImportResult StarPackage::readFromBuffer(const QByteArray &data,
                                                      const ProgressFn &progress) {
    QBuffer in;
    in.setData(data);
    in.open(QIODevice::ReadOnly);
    return readPackage(in, {}, progress);
}

StarPackage::ImportResult StarPackage::readFromFile(const QString    &filepath,
                                                    const ProgressFn &progress) {
    return readFromFile(filepath, {}, progress);
}

StarPackage::ImportResult StarPackage::readFromFile(const QString    &filepath,
                                                    const StarSink   &onStar,
                                                    const ProgressFn &progress) {
    QFile f(filepath);
    if (!f.open(QIODevice::ReadOnly)) {
        ImportResult r;
        r.error = QStringLiteral("Cannot open '%1': %2")
                      .arg(filepath, f.errorString());
        return r;
    }
    return readPackage(f, onStar, progress);
}
