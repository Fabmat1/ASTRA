#pragma once

// The adopted astrometric orbit of a star, as the star row carries it in its
// astrom_* columns, and the table of quantities those columns are generated
// from. Like core/StarTrackSummary.h, one table drives the star columns, the
// loaders, the field map, the column registry and the sync, so a quantity is
// added in exactly one place.
//
// Star columns per quantity X (starKey):  astrom_X, astrom_e_X, astrom_e_X_up,
//   astrom_e_X_down (median; symmetric error, or up/down when asymmetric:
//   AsymErr::toStorage)
// astrometry_fits columns per quantity (fitColumn):  X, X_error_up, X_error_down

#include <QList>
#include <QPair>
#include <QString>

#include <array>
#include <cmath>
#include <limits>

namespace astra::astrom {

enum Qty : int {
    Period = 0,
    Ecc,
    TPeri,
    A0,
    Incl,
    Omega,
    BigOmega,
    Parallax,
    MassFunction,
    QtyCount
};

struct QtyInfo {
    const char* fitColumn;  ///< column in astrometry_fits
    const char* starKey;    ///< astrom_<starKey> on the star
    const char* label;      ///< column header
    const char* unit;       ///< display unit ("" if none)
    const char* fieldUnit;  ///< unit as StarFieldRegistry spells it
    int precision;          ///< decimals for display
    const char* description;
};

inline const QtyInfo& info(int q)
{
    static const std::array<QtyInfo, QtyCount> table = {{
        {"period", "period", "P (astrom.)", "d", "d", 2, "Orbital period of the adopted astrometric orbit"},
        {"ecc", "ecc", "e (astrom.)", "", "", 3, "Eccentricity of the adopted astrometric orbit"},
        {"t_peri", "t_peri", "T_peri (astrom.)", "JD", "JD (TCB)", 2, "Time of periastron of the adopted astrometric orbit"},
        {"a0", "a0", "a₀", "mas", "mas", 3, "Semi-major axis of the photocentre orbit"},
        {"inc", "incl", "i (astrom.)", "°", "deg", 1, "Orbital inclination from the astrometric orbit"},
        {"omega", "omega", "ω (astrom.)", "°", "deg", 1, "Argument of periastron of the photocentre orbit"},
        {"big_omega", "big_omega", "Ω (astrom.)", "°", "deg", 1, "Position angle of the ascending node (0-180°; astrometry alone cannot tell Ω from Ω+180°)"},
        {"parallax", "plx", "ϖ (orbit fit)", "mas", "mas", 3, "Parallax fitted together with the astrometric orbit"},
        {"mass_function", "mass_function", "f(M) astrom.", "M☉", "Msun", 4, "Astrometric mass function (a0/ϖ)³/P², a lower limit on M₂³/(M₁+M₂)² for a dark companion"},
    }};
    return table[static_cast<std::size_t>(q)];
}

/// astrom_<key>, astrom_e_<key>, astrom_e_<key>_up, astrom_e_<key>_down
inline QString starValueColumn(int q) { return QStringLiteral("astrom_") + QLatin1String(info(q).starKey); }
inline QString starErrorColumn(int q) { return QStringLiteral("astrom_e_") + QLatin1String(info(q).starKey); }
inline QString starErrorUpColumn(int q) { return starErrorColumn(q) + QStringLiteral("_up"); }
inline QString starErrorDownColumn(int q) { return starErrorColumn(q) + QStringLiteral("_down"); }

/// Non-quantity columns of the star block, with their SQL types.
inline const QList<QPair<QString, QString>>& starExtraColumns()
{
    static const QList<QPair<QString, QString>> cols = {
        {QStringLiteral("astrom_fit_id"), QStringLiteral("TEXT")},
        {QStringLiteral("astrom_delta_bic"), QStringLiteral("REAL")},
        {QStringLiteral("astrom_probability"), QStringLiteral("REAL")},
        {QStringLiteral("astrom_n_transits"), QStringLiteral("INTEGER")},
        {QStringLiteral("astrom_best_delta_bic"), QStringLiteral("REAL")},
    };
    return cols;
}

/// Every astrom_* column of the star row, in a fixed order, with its SQL type.
inline const QList<QPair<QString, QString>>& starColumns()
{
    static const QList<QPair<QString, QString>> cols = [] {
        QList<QPair<QString, QString>> c = starExtraColumns();
        for (int q = 0; q < QtyCount; ++q) {
            c.append({starValueColumn(q), QStringLiteral("REAL")});
            c.append({starErrorColumn(q), QStringLiteral("REAL")});
            c.append({starErrorUpColumn(q), QStringLiteral("REAL")});
            c.append({starErrorDownColumn(q), QStringLiteral("REAL")});
        }
        return c;
    }();
    return cols;
}

}  // namespace astra::astrom

/// The star's epoch astrometry and adopted astrometric orbit as mirrored on the
/// star. nTransits is set whenever the star has epoch astrometry (-1 = none);
/// the orbit values only when a fit is adopted (fitId non-empty). bestDeltaBic
/// is the largest ΔBIC (single star − orbit) of the newest orbit search
/// (method "mcmc"), adopted or not: < 0 means the single-star model is preferred.
struct StarAstrometrySummary {
    static constexpr double nan = std::numeric_limits<double>::quiet_NaN();

    int nTransits = -1;
    double bestDeltaBic = nan;
    QString fitId;
    double deltaBic = nan;
    double probability = nan;

    std::array<double, astra::astrom::QtyCount> value{};
    std::array<double, astra::astrom::QtyCount> err{};
    std::array<double, astra::astrom::QtyCount> errUp{};
    std::array<double, astra::astrom::QtyCount> errDown{};

    StarAstrometrySummary() { clearFit(); }
    void clearFit()
    {
        fitId.clear();
        deltaBic = probability = nan;
        value.fill(nan);
        err.fill(nan);
        errUp.fill(nan);
        errDown.fill(nan);
    }
    bool hasFit() const { return !fitId.isEmpty(); }
    bool hasData() const { return nTransits >= 0; }
    bool operator==(const StarAstrometrySummary& o) const
    {
        auto same = [](double a, double b) { return (std::isnan(a) && std::isnan(b)) || a == b; };
        if (nTransits != o.nTransits || fitId != o.fitId || !same(deltaBic, o.deltaBic) ||
            !same(bestDeltaBic, o.bestDeltaBic) ||
            !same(probability, o.probability))
            return false;
        for (int q = 0; q < astra::astrom::QtyCount; ++q)
            if (!same(value[q], o.value[q]) || !same(err[q], o.err[q]) || !same(errUp[q], o.errUp[q]) ||
                !same(errDown[q], o.errDown[q]))
                return false;
        return true;
    }
    bool operator!=(const StarAstrometrySummary& o) const { return !(*this == o); }
};
