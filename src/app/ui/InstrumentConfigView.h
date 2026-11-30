#ifndef INSTRUMENTCONFIGVIEW_H
#define INSTRUMENTCONFIGVIEW_H

#include <QWidget>
#include <QTreeWidget>
#include <QLineEdit>
#include <QDoubleSpinBox>
#include <QCheckBox>
#include <QTableWidget>
#include <QPushButton>
#include <QLabel>
#include <QPainterPath>
#include "core/Instrument.h"
#include "core/InstrumentMode.h"

class DatabaseManager;

class WorldMapWidget : public QWidget
{
    Q_OBJECT
public:
    explicit WorldMapWidget(QWidget* parent = nullptr);

    void setInstruments(const std::vector<std::shared_ptr<Instrument>>& instruments);
    void setSelectedInstrumentId(const QString& id);
    void resetView();

signals:
    void instrumentClicked(const QString& instrumentId);

protected:
    void paintEvent(QPaintEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void mouseDoubleClickEvent(QMouseEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void leaveEvent(QEvent* event) override;

private:
    // The map wraps in longitude: it repeats left and right without end.
    double  pixelsPerDegree() const;
    double  tileOriginX() const;          // x of lon = -180 for the tile nearest the centre
    QPointF geoToWidget(double lat, double lon) const;
    QString instrumentAt(const QPointF& pos) const;
    void    panBy(double dxPx, double dyPx);
    void    zoomAt(const QPointF& pos, double factor);
    void    clampView();
    void    ensureVisible(double lat, double lon);
    void    drawGrid(QPainter& p);
    void    drawCoastlines(QPainter& p);
    void    drawInstruments(QPainter& p);

    std::vector<std::shared_ptr<Instrument>> _instruments;
    QString _selectedId;
    QString _hoveredId;

    double  _centerLon = 0.0;
    double  _centerLat = 0.0;
    double  _zoom      = 1.0;
    bool    _dragging  = false;
    bool    _dragMoved = false;
    QPointF _dragLast;
    QPointF _pressPos;

    static const QPainterPath& coastlinePath();
};

class InstrumentConfigView : public QWidget
{
    Q_OBJECT
public:
    explicit InstrumentConfigView(DatabaseManager* dbManager, QWidget* parent = nullptr);

private slots:
    void onTreeSelectionChanged();
    void onMapClicked(const QString& instrumentId);
    void onAddInstrument();
    void onRemoveInstrument();
    void onAddMode();
    void onEditMode();
    void onRemoveMode();
    void onSave();
    void onRevert();
    void onRestoreDefaults();

private:
    void setupUi();
    void refreshList();
    void selectInstrument(const QString& id);
    void populateDetails(std::shared_ptr<Instrument> inst);
    void populateModeTable(std::shared_ptr<Instrument> inst);
    void clearDetails();
    void setDetailsEnabled(bool enabled);
    bool editModeDialog(InstrumentMode& mode, bool isNew);
    static QString modeSummary(const InstrumentMode& mode);

    DatabaseManager* _db;

    QTreeWidget*    _tree;
    WorldMapWidget* _map;

    QLineEdit*      _nameEdit;
    QLineEdit*      _fullNameEdit;
    QDoubleSpinBox* _latSpin;
    QDoubleSpinBox* _lonSpin;
    QDoubleSpinBox* _altSpin;
    QCheckBox*      _spaceCheck;
    QLabel*         _builtinLabel;
    QTableWidget*   _modeTable;

    QPushButton* _addBtn;
    QPushButton* _removeBtn;
    QPushButton* _addModeBtn;
    QPushButton* _editModeBtn;
    QPushButton* _removeModeBtn;
    QPushButton* _saveBtn;
    QPushButton* _revertBtn;
    QPushButton* _restoreBtn;

    QString _selectedId;
    std::shared_ptr<Instrument> _editingInstrument;
};

#endif // INSTRUMENTCONFIGVIEW_H