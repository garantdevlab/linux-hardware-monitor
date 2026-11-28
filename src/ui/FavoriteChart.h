#pragma once

#include "core/ApplicationSettings.h"
#include "core/FavoriteSampleHistory.h"
#include "core/SensorScale.h"

#include <QBrush>
#include <QPainterPath>
#include <QPixmap>
#include <QWidget>

class QFontMetrics;
class QHelpEvent;
class QPainter;

namespace lhm {
struct UiTheme;

class FavoriteChart final : public QWidget {
    Q_OBJECT

public:
    void setThickLine(bool thick);
    explicit FavoriteChart(QWidget* parent = nullptr, bool usePreferredRateUnits = false);
    [[nodiscard]] static QSize minimumSizeForFont(const QFont& font);
    [[nodiscard]] QSize minimumSizeHint() const override { return {0, 0}; }
    [[nodiscard]] std::optional<FavoriteSampleHistory::Clock::time_point> windowEnd() const { return m_windowEnd; }

    void setTheme(const UiTheme& theme, const QColor& accent = {});
    void setLatestFresh(bool fresh);
    void setSmoothScrolling(bool enabled);
    void setWindowDuration(std::chrono::minutes duration);
    void setRecords(QList<FavoriteHistoryEntry> records);
    bool setSensorRange(std::optional<SensorScale> range);
    void refresh(FavoriteSampleHistory::Clock::time_point now, MemoryVolumeUnit unit);
    bool advanceFrame(FavoriteSampleHistory::Clock::time_point now);
    void finishResizePreview();
    void clear();
    void releaseBuffers();

signals:
    void resizePreviewRequested();

protected:
    void paintEvent(QPaintEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void changeEvent(QEvent* event) override;
    bool event(QEvent* event) override;

private:
    struct Segment {
        QPainterPath line;
        QPainterPath fill;
    };

    struct AxisLabel {
        QRectF rectangle;
        Qt::Alignment alignment;
        QString text;
    };

    struct HoverPoint {
        QPointF position;
        qsizetype recordIndex;
        ScaleOverflow overflow;
    };

    struct LiveEndpoint {
        std::optional<QPointF> predecessor;
        qreal from;
        qreal target;
        FavoriteSampleHistory::Clock::time_point start;

        [[nodiscard]] qreal heightAt(FavoriteSampleHistory::Clock::time_point now) const;
    };

    void requestPreparation();
    void scheduleUpdate();
    void prepare();
    void layoutAxes(const QRectF& plot, const QFontMetrics& metrics);
    void clearDrawing();
    void updateFill();
    void updateGlow();
    void updateDataLayer();
    void paintData(QPainter& painter) const;
    void paintLiveEndpoint(QPainter& painter) const;
    [[nodiscard]] QPointF liveEndpointPosition() const;
    void showPointTooltip(QHelpEvent& event);

    QList<FavoriteHistoryEntry> m_records;
    std::optional<QList<FavoriteHistoryEntry>> m_pendingRecords;
    QList<Segment> m_segments;
    QList<AxisLabel> m_labels;
    QList<HoverPoint> m_hoverPoints;
    QList<QPointF> m_markers;
    QList<std::pair<QPointF, ScaleOverflow>> m_overflowMarkers;
    QList<qreal> m_gridY;
    QStringList m_tickLabels;
    QList<qreal> m_resets;
    QRectF m_plot;
    QRectF m_viewPlot;
    QFont m_axisFont;
    QBrush m_fill;
    QBrush m_glow;
    QPixmap m_dataLayer;
    std::optional<QPointF> m_latestMarker;
    std::optional<LiveEndpoint> m_liveEndpoint;
    ScaleOverflow m_liveOverflow = ScaleOverflow::None;
    std::optional<SensorScale> m_sensorRange;
    QColor m_lineColor;
    bool m_thickLine = false;
    QColor m_gridColor;
    QColor m_labelColor;
    const bool m_usePreferredRateUnits;
    QString m_noDataText;
    QString m_axisCaption;
    QString m_leftTime;
    QString m_middleTime;
    QString m_rightTime;
    std::optional<FavoriteSampleHistory::Clock::time_point> m_windowEnd;
    FavoriteSampleHistory::Clock::time_point m_preparedEnd;
    FavoriteSampleHistory::Clock::time_point m_displayedEnd;
    std::optional<FavoriteSampleHistory::Clock::time_point> m_firstVisibleExpiry;
    std::optional<FavoriteSampleHistory::Clock::time_point> m_nextVisibleArrival;
    std::chrono::minutes m_windowDuration = FavoriteSampleHistory::retention;
    qreal m_scrollOffset = 0;
    MemoryVolumeUnit m_memoryUnit = MemoryVolumeUnit::Megabytes;
    bool m_needsPreparation = false;
    bool m_needsRaster = false;
    bool m_updateQueued = false;
    bool m_latestFresh = false;
    bool m_smoothScrolling = false;
};
}
