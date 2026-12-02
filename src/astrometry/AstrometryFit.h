#pragma once

// A stored astrometric orbit solution (table astrometry_fits): one period mode
// of an MCMC run. The run's solutions share run_id; is_best_fit marks the one
// adopted for the star (at most one per star).

#include "astrometry/AstrometryMCMC.h"

#include <QDateTime>
#include <QJsonObject>
#include <QString>

#include <map>
#include <vector>

namespace astra::astrometry {

struct AstrometryFitRecord {
    QString id;
    QString starId;
    QString runId;
    QDateTime createdAt;
    bool isBest = false;
    QString method = QStringLiteral("mcmc");
    int rank = 0;                      ///< 1 = most probable solution of its run
    double probability = 0.0;
    double deltaBic = 0.0;
    double chi2 = 0.0;
    double chi2NoJitter = 0.0;
    double rms = 0.0;
    double lnLike = 0.0;
    double acceptance = 0.0;
    int nUsed = 0;
    bool periodExceedsBaseline = false;
    QJsonObject config;
    /// best (shape, linear parameters, jitter), draws, periodogram, single-star fit.
    QJsonObject results;
    std::map<QString, Estimate> q;     ///< keyed by solutionQuantities()

    double value(const QString& name) const;
    /// Maximum-posterior orbit.
    KeplerShape bestShape() const;
    std::array<double, kNumLin> bestX() const;
    double bestJitter() const;
    std::vector<std::array<double, kNumDrawCols>> draws() const;

    QJsonObject toJson() const;   ///< for tools and packages
    static AstrometryFitRecord fromJson(const QJsonObject& o);
};

/// One record per solution of `r`, ranked by probability, with fresh ids.
std::vector<AstrometryFitRecord> recordsFromResult(const McmcResult& r, const QString& starId);

/// Human-readable verdict on a solution ("Significant orbit", ...).
QString significanceText(const AstrometryFitRecord& f);

}  // namespace astra::astrometry
