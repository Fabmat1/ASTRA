#ifndef DATABASEMANAGER_H
#define DATABASEMANAGER_H

#include <QObject>
#include <functional>
#include <memory>
#include <optional>
#include <vector>
#include <QSet>
#include <QString>
#include "db/MassFitRepository.h"
#include "db/RemoteFitRepository.h"
#include "db/RemoteBatchRepository.h"
#include "db/PeriodogramRepository.h"
#include "db/SpectrumRepository.h"
#include "db/StarRepository.h"
#include "core/Instrument.h"
#include "core/InstrumentMode.h"
#include <QHash>

class DBAccess;
class ProjectRepository;
class StarRepository;
class PhotometryRepository;
class SpectrumRepository;
class RadialVelocityRepository;
class InstrumentRepository;
class PeriodogramRepository;
class MassFitRepository;
class RemoteFitRepository;
class TrackFitRepository;
class AstrometryRepository;

class Project;
class Star;
class Photometry;
class Spectrum;
class SpectrumIndexRow;
class SpectralFit;
class SEDModel;
class LightcurveModel;
class RadialVelocityCurve;
class RadialVelocityPoint;
class RVFit;
class PeriodogramRecord;
class LCFit;

class DatabaseManager : public QObject
{
    Q_OBJECT

public:
    explicit DatabaseManager(QObject *parent = nullptr);
    ~DatabaseManager();

    bool openDatabase(const QString& path = "");
    void closeDatabase();

    /// Brings the schema of the database file at `path` up to date (tables,
    /// columns, indexes, default instruments), as opening it in the
    /// application does, and closes it again. For command-line modes that
    /// then work on the file through a connection of their own.
    static bool bringSchemaUpToDate(const QString& path);
    bool isOpen() const;

    // Empty when the last integrity check passed; otherwise the SQLite
    // complaint (e.g. "database disk image is malformed").
    QString integrityError() const { return _integrityError; }
    bool    isHealthy() const { return _integrityError.isEmpty(); }
    void    checkIntegrity();
    QString getDataDirectory() const;
    std::vector<std::shared_ptr<Project>> loadProjects();
    bool saveProject(std::shared_ptr<Project> project);
    bool updateProject(std::shared_ptr<Project> project);
    bool deleteProject(const QString& projectId);
    bool saveStar(const QString& projectId, std::shared_ptr<Star> star);
    bool saveStars(const QString& projectId, const std::vector<std::shared_ptr<Star>>& stars);
    bool moveStarsToProject(const std::vector<QString>& starIds, const QString& targetProjectId);
    /// See StarRepository::copyStarsToProject. Returns the copies' ids, parallel
    /// to @p starIds; ok is false (and nothing was copied) on failure.
    struct StarCopyResult {
        bool                 ok = false;
        std::vector<QString> newStarIds;
        QString              error;
    };
    StarCopyResult copyStarsToProject(
        const std::vector<QString>& starIds, const QString& targetProjectId,
        const std::function<void(int percent, const QString& phase)>& progress = {});
    std::vector<std::shared_ptr<Star>> loadStars(const QString& projectId);
    /// One star by id, from whichever project holds it; null when there is
    /// none. projectId (optional) receives that project's id.
    std::shared_ptr<Star> loadStar(const QString& starId, QString* projectId = nullptr);
    /// Reads the star's row again into the object the caller already holds,
    /// and drops its loaded photometry, spectra and RV curve so they are read
    /// again on next use. For rows changed by something other than this
    /// object (another process, an incoming sync): views keep their pointer
    /// and see the new values. False when the star no longer exists; the
    /// object is then left untouched. projectId (optional) receives the
    /// project that holds the star now.
    bool refreshStar(const std::shared_ptr<Star>& star, QString* projectId = nullptr);
    bool updateStar(const QString& projectId, std::shared_ptr<Star> star);
    bool deleteStar(const QString& projectId, const QString& starId);
    size_t getStarCountForProject(const QString& projectId);
    bool importCSV(const QString& filepath, std::shared_ptr<Project> project);
    std::shared_ptr<Photometry> loadPhotometry(const QString& starId);
    bool savePhotometry(const QString              &starId, std::shared_ptr<Photometry> photometry);
    std::vector<std::shared_ptr<Spectrum>> loadSpectra(const QString& starId);
    std::vector<SpectrumIndexRow> loadSpectraIndex(const QString &projectId);
    bool saveSpectrum(const QString &starId, std::shared_ptr<Spectrum> spectrum,
                      bool cascadeFits = true);
    bool deleteSpectrum(const QString& spectrumId);
    bool deleteSpectralFit(const QString& fitId);
    bool saveSpectralFit(const QString& starId, const QString& spectrumId, std::shared_ptr<SpectralFit> fit);
    std::vector<std::shared_ptr<SpectralFit>> loadSpectralFits(const QString& spectrumId);
    bool updateSpectrumFlag(const QString& spectrumId, bool flagged);
    bool updateSpectrumInstrument(const QString& spectrumId,
                                  const QString& instrument,
                                  const QString& instrumentId,
                                  const QString& modeKey);
    bool updateSpectralFitFlag(const QString& fitId, bool flagged);
    /// Marks a fit as one the star's parameters may be taken from; see
    /// fitting/AdoptedFit.h for how the star's fit is chosen among them.
    bool updateSpectralFitAdopted(const QString& fitId, bool adopted);
    bool updateBestFit(const QString& spectrumId, const QString& bestFitId);
    QSet<QString> spectrumOriginIdsForProject(const QString& projectId);
    /// Spectrum counts per instrument mode over a star sample, and the ids /
    /// rows needed to show one of those modes. See SpectrumRepository.
    std::vector<ModeSpectrumStat> spectraModeStats(const QStringList& starIds);
    QStringList spectrumIdsForMode(const QStringList& starIds,
                                   const QString& instrumentId,
                                   const QString& modeKey, int limit);
    std::vector<std::shared_ptr<Spectrum>>
    loadSpectraByIds(const QStringList& spectrumIds);
    bool deleteSpectraByOriginId(const QString& starId, const QString& originId);
    /// Spectrum counts for one star, straight from the database. See
    /// SpectrumRepository::spectraCounts.
    bool spectraCounts(const QString& starId, int* nSpectra,
                       int* nFitSpectra) const;
    /// See SpectrumRepository::hasAdoptedCoaddFit.
    bool hasAdoptedCoaddFit(const QString& starId) const;
    bool saveRadialVelocityCurve(std::shared_ptr<RadialVelocityCurve> curve, const QString& starId);
    bool saveRadialVelocityPoint(std::shared_ptr<RadialVelocityPoint> point, const QString& curveId);
    bool saveRVFit(std::shared_ptr<RVFit> fit, const QString& curveId);
    std::shared_ptr<RadialVelocityCurve> loadRadialVelocityCurve( const QString& starId);
    std::vector<std::shared_ptr<RadialVelocityPoint>> loadRadialVelocityPoints( const QString& curveId);
    std::shared_ptr<RVFit> loadRVFit(const QString& curveId);
    std::vector<std::shared_ptr<RVFit>> loadRVFits(const QString& curveId);
    bool deleteRadialVelocityCurve(const QString& curveId);
    bool beginTransaction();
    bool commitTransaction();
    bool rollbackTransaction();
    bool updateStarRow(const QString& projectId, std::shared_ptr<Star> star);
    /// See StarRepository::loadGaiaRows / updateGaiaColumns.
    std::vector<StarRepository::GaiaRow> loadGaiaRows(const QString& projectId,
                                                      bool pendingOnly);
    bool updateGaiaColumns(const std::vector<std::shared_ptr<Star>>& stars);
    /// Writes only n_spectra / n_fit_spectra for one star. See
    /// StarRepository::updateSpectraCounts.
    bool updateSpectraCounts(const QString& starId, int nSpectra,
                             int nFitSpectra);
    QString findMatchingStarId(const QString& projectId, const QString& sourceId, const QString& alias, const QString& tic, const QString& jname, double ra, double dec, double toleranceArcsec = 2.0);
    bool saveSEDModelForStar(const QString& starId, std::shared_ptr<SEDModel> model);
    bool saveSedPhotometryPointsForStar(const QString& starId,
                                        std::shared_ptr<Photometry> photometry);
    bool deleteSEDModel(const QString& modelId);
    bool saveLightcurveForStar(const QString& starId, const QString& source, Photometry* photometry);
    bool removeLightcurve(const QString& starId, const QString& source);
    void initializeInstruments();
    /// Reads the instruments again after their rows were changed by something
    /// other than this object (an incoming sync).
    void reloadInstruments();
    std::shared_ptr<Instrument> getInstrumentById(const QString& id) const;
    std::shared_ptr<Instrument> getInstrumentByName(const QString& name) const;
    std::vector<std::shared_ptr<Instrument>> getAllInstruments() const;
    bool saveInstrument(std::shared_ptr<Instrument> instrument);
    bool updateInstrument(std::shared_ptr<Instrument> instrument);
    bool deleteInstrument(const QString& id);
    std::shared_ptr<Instrument> resolveInstrumentString( const QString& input, QString* modeKey = nullptr) const;
    void restoreDefaultInstruments();
    bool deleteRVFit(const QString& fitId);
    bool deleteRadialVelocityPoint(const QString& pointId);
    /// Saves and then applies the periodogram store limits from the settings
    /// (see enforcePeriodogramStore). `settingsJson`: PeriodogramSettings.
    bool saveStarPeriodograms(const QString& starId, const std::vector<std::shared_ptr<PeriodogramRecord>>& records,
                              const QString& settingsJson = {});
    std::vector<std::shared_ptr<PeriodogramRecord>> loadStarPeriodograms(const QString& starId);
    std::shared_ptr<PeriodogramRecord> loadPeriodogram(const QString& starId, const QString& source, const QString& filter = {});
    bool deleteStarPeriodograms(const QString& starId);
    bool saveCurveRVPeriodograms(const QString& starId, const QString& curveId,
        const std::vector<std::shared_ptr<PeriodogramRecord>>& records,
        const QString& settingsJson = {});
    std::vector<std::shared_ptr<PeriodogramRecord>> loadCurveRVPeriodograms(const QString& curveId);
    bool deleteCurveRVPeriodograms(const QString& curveId);

    // Periodogram store (PeriodogramRepository): kind is
    // PeriodogramStoreEntry::kLightcurve (owner = star) or kRV (owner = RV curve).
    std::optional<PeriodogramStoreEntry> periodogramStoreEntry(const QString& kind,
                                                               const QString& ownerId);
    void markPeriodogramViewed(const QString& kind, const QString& ownerId);
    /// Deletes the data of periodograms outside the store; returns how many.
    int  enforcePeriodogramStore(int keepViewed, int keepRecent);
    /// The same with the limits from AppSettings.
    int  enforcePeriodogramStore();
    bool    saveStarPhotPeaks(const QString& starId, const QString& peaksJson);
    QString loadStarPhotPeaks(const QString& starId);
    bool   saveStarTessCrowdsap(const QString& starId, double value);
    double loadStarTessCrowdsap(const QString& starId);
    bool    saveLCFitForStar(const QString &starId, const QString &source,
                             std::shared_ptr<LCFit> fit);

    std::vector<std::shared_ptr<LCFit>>
    loadLCFitsForSource(const QString &starId, const QString &source);

    std::vector<std::shared_ptr<LCFit>>
    loadLCFitsForSource(const QString &starId, const QString &source,
                        const QString &filter);

    bool deleteLCFit(const QString &fitId);

    bool setBestLCFit(const QString &starId, const QString &source,
                      const QString &filter, const QString &fitId);

    // ── Mass spectrum fitting ────────────────────────────────────────────
    // Plans, runs and their per-star progress. See MassFitRepository; the
    // row structs stay in that header rather than being mirrored here.
    bool saveMassFitPlan(MassFitPlanRow& plan);
    std::vector<MassFitPlanRow> loadMassFitPlans(const QString& projectId);
    bool deleteMassFitPlan(const QString& planId);

    bool saveMassFitRun(MassFitRunRow& run);
    std::vector<MassFitRunRow> loadMassFitRuns(const QString& projectId);
    std::optional<MassFitRunRow> loadMassFitRun(const QString& runId);
    bool updateMassFitRunState(const QString& runId, const QString& state,
                               int done, int failed,
                               const QString& finishedAt = {});
    bool deleteMassFitRun(const QString& runId);

    bool upsertMassFitRunStar(const MassFitRunStarRow& row);
    std::vector<MassFitRunStarRow> loadMassFitRunStars(const QString& runId);

    // ── Remote fitting ───────────────────────────────────────────────────
    // Fits running on other machines; see RemoteFitRepository.
    bool saveRemoteFitRun(const RemoteFitRunRow& row);
    bool updateRemoteFitRunState(const QString& id, const QString& state,
                                 const QString& error = {});
    std::optional<RemoteFitRunRow> loadRemoteFitRun(const QString& id);
    std::vector<RemoteFitRunRow> loadActiveRemoteFitRuns();

    // Batched remote fitting; see RemoteBatchRepository. Handed out whole
    // rather than wrapped method by method: only the batch service uses it.
    RemoteBatchRepository& remoteBatches();

    // Evolutionary-track fits; see TrackFitRepository.
    TrackFitRepository& trackFits();

    // Gaia epoch astrometry and astrometric orbit fits; see AstrometryRepository.
    AstrometryRepository& astrometry();

    bool saveMassFitAttempt(const MassFitAttemptRow& row);
    std::vector<MassFitAttemptRow> loadMassFitAttempts(
        const QString& runId, const QString& starId = {});

  private:
    /// Sets everything up but opens nothing; see bringSchemaUpToDate().
    struct Closed {};
    DatabaseManager(Closed, QObject* parent);
    std::vector<std::shared_ptr<Star>> loadStarsWhere(const QString& column,
                                                      const QString& value,
                                                      QString* firstProjectId,
                                                      const std::shared_ptr<Star>& into = nullptr);
    //void backfillSpectrumInstrumentIds();
    bool createTables();
    bool createIndexes();
    bool runMigrations();
    void prefetchDatabaseFile();

    QString _integrityError;

    std::unique_ptr<DBAccess> _db;
    std::unique_ptr<ProjectRepository> _projects;
    std::unique_ptr<StarRepository> _stars;
    std::unique_ptr<PhotometryRepository> _photometry;
    std::unique_ptr<SpectrumRepository> _spectra;
    std::unique_ptr<RadialVelocityRepository> _rv;
    std::unique_ptr<InstrumentRepository> _instruments;
    std::unique_ptr<PeriodogramRepository> _periodograms;
    std::unique_ptr<MassFitRepository> _massFit;
    std::unique_ptr<RemoteFitRepository> _remoteFit;
    std::unique_ptr<RemoteBatchRepository> _remoteBatch;
    std::unique_ptr<TrackFitRepository> _trackFits;
    std::unique_ptr<AstrometryRepository> _astrometry;
};

#endif // DATABASEMANAGER_H
