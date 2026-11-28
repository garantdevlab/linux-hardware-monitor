#pragma once

#include "core/ApplicationSettings.h"

#include <QElapsedTimer>
#include <QHash>
#include <QPersistentModelIndex>
#include <QTimer>
#include <QTreeView>

namespace lhm {
class SensorItemDelegate;
class SensorOverlayScrollBar;
class SensorPanelFrame;
struct UiTheme;

class SensorTreeView final : public QTreeView {
public:
    explicit SensorTreeView(QAbstractItemModel* model, QWidget* parent = nullptr);
    [[nodiscard]] int flowRowHeight() const;
    void finishProjectionLayout();
    void setTheme(const UiTheme& theme);
    void setOverlayScrollBarEnabled(bool enabled);
    bool applyInterfaceSettings(const InterfaceSettings& settings);
    [[nodiscard]] QList<int> customizedColumnWidths() const;
    void restoreColumnWidths(const QList<int>& widths);
    void resetColumnWidths();
    [[nodiscard]] QRect visualRect(const QModelIndex& index) const override;

protected:
    void dataChanged(const QModelIndex& first, const QModelIndex& last, const QList<int>& roles) override;
    void drawRow(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const override;
    void drawBranches(QPainter* painter, const QRect& rect, const QModelIndex& index) const override;
    void changeEvent(QEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void updateGeometries() override;
    bool viewportEvent(QEvent* event) override;
    void scrollContentsBy(int dx, int dy) override;

private:
    friend class SensorItemDelegate;

    struct ValueFlash {
        QString text;
        qint64 changedAt = -1;
        int paintedAmount = 0;
    };

    int valueFlashAmount(const QModelIndex& index, const QString& text, bool selected);
    void repaintValueFlashes();
    void pruneValueFlashes();
    void clearValueFlashes();
    void updateAppearance();
    void updatePanelInsets();
    void updateInitialColumns();
    void fitNameColumn();
    void updateHoveredRow(const QModelIndex& index);
    void repaintRow(const QModelIndex& index);

    QHash<QModelIndex, ValueFlash> m_valueFlashes;
    QElapsedTimer m_valueClock;
    QTimer m_valueTimer;
    MemoryVolumeUnit m_memoryVolumeUnit = MemoryVolumeUnit::Megabytes;
    TableDensity m_density = TableDensity::Compact;
    SensorItemDelegate* m_delegate = nullptr;
    SensorPanelFrame* m_panelFrame = nullptr;
    SensorOverlayScrollBar* m_overlayScrollBar = nullptr;
    bool m_overlayScrollBarEnabled = false;
    const UiTheme* m_theme = nullptr;
    QPersistentModelIndex m_hovered;
    std::array<int, InterfaceSettings::tableColumnIds.size()> m_hiddenColumnWidths{};
    int m_nameColumnWidth = 0;
    int m_fittedViewportWidth = 0;
    bool m_columnsCustomized = false;
    bool m_adjustingColumns = false;
};
}
