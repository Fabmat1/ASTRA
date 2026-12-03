#pragma once

// Analysis > Calculate Astrometric Solutions: download Gaia DR4 epoch
// astrometry for a set of stars and search each for an astrometric orbit
// (see astrometry/AstrometryBulk.h). Results are stored as they arrive, so a
// cancelled run keeps what it finished.

#include "astrometry/AstrometryBulk.h"

#include <QDialog>
#include <QHash>
#include <QMap>
#include <QStringList>

#include <atomic>
#include <memory>
#include <vector>

class DatabaseManager;
class QCheckBox;
class QComboBox;
class QLabel;
class QProgressBar;
class QPushButton;
class QTextBrowser;
class Star;

namespace astra::astrometry::ui {

class AstrometryBulkDialog : public QDialog {
    Q_OBJECT
public:
    enum class Scope { All = 0, Filtered = 1, Selected = 2 };

    AstrometryBulkDialog(DatabaseManager* dbm, QString projectId, std::vector<std::shared_ptr<Star>> all,
                         std::vector<std::shared_ptr<Star>> filtered, std::vector<std::shared_ptr<Star>> selected,
                         QWidget* parent = nullptr);
    ~AstrometryBulkDialog() override;

    /// Which group a stored result belongs to in the report.
    static QString verdict(const BulkStarResult& r, const BulkStoreOutcome& stored);

signals:
    /// Results were stored (the project table should refresh).
    void solutionsStored();

protected:
    void reject() override;

private:
    const std::vector<std::shared_ptr<Star>>& sample() const;
    void updateCount();
    void run();
    void onStarDone(const BulkStarResult& r);
    void onProgress(const BulkProgress& p);
    void onFinished();
    void showReport();
    void setRunning(bool on);

    DatabaseManager* _dbm = nullptr;
    QString _projectId;
    std::vector<std::shared_ptr<Star>> _all, _filtered, _selected;
    QHash<QString, std::shared_ptr<Star>> _byId;

    QComboBox* _scope = nullptr;
    QComboBox* _effort = nullptr;
    QCheckBox* _skipSearched = nullptr;
    QCheckBox* _refetch = nullptr;
    QCheckBox* _adopt = nullptr;
    QLabel* _count = nullptr;
    QPushButton* _runButton = nullptr;
    QPushButton* _cancelButton = nullptr;
    QPushButton* _closeButton = nullptr;
    QProgressBar* _progress = nullptr;
    QLabel* _status = nullptr;
    QTextBrowser* _report = nullptr;

    std::shared_ptr<std::atomic<bool>> _cancel;
    bool _running = false;
    bool _closeWhenDone = false;
    int _stored = 0;
    QMap<QString, QStringList> _groups;   ///< verdict -> star labels
};

}  // namespace astra::astrometry::ui
