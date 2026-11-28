#pragma once

#include "core/ApplicationSettings.h"
#include "core/CircularIndicatorData.h"
#include "core/FavoriteSampleHistory.h"
#include "core/SensorScale.h"
#include "models/HeatMapData.h"
#include "ui/FavoriteTileLayout.h"

#include <QHash>
#include <QPersistentModelIndex>
#include <QSet>
#include <QTimer>
#include <QWidget>

class QAction;
class QGridLayout;
class QHBoxLayout;
class QLabel;
class QPushButton;
class QStackedWidget;
class QToolButton;
class QVBoxLayout;

namespace lhm {
struct FavoriteCardLayoutMetrics;
class FavoriteChart;
class FavoriteIndicatorBar;
class FavoriteSpeedometer;
class HeatMapWidget;
class HeatMapFrameScheduler;
class SensorTreeModel;
struct UiTheme;

class FavoritesMonitorPage final : public QWidget {
    Q_OBJECT

public:
    FavoritesMonitorPage(SensorTreeModel& model, QWidget* parent);
    void setFavorites(const FavoriteSensors& favorites,
                      const QHash<SensorId, QPersistentModelIndex>& sourceRows);
    [[nodiscard]] std::optional<CircularIndicatorData> circularIndicatorData(const SensorId& id) const;
    void setFavoriteLayout(const FavoriteLayoutSettings& settings);
    void requestTileAutoLayout(bool enabled);
    void setFavoriteChartSettings(const FavoriteChartSettings& settings);
    void setFavoriteColors(const FavoriteColorSettings& colors);
    void setThresholdRules(const UserSensorThresholds& rules);
    void setChartHistory(const FavoriteSampleHistory* history);
    void historyChanged(const QList<AcceptedSensorReading>& readings);
    void historyReset();
    void applyInterfaceSettings(const InterfaceSettings& settings);
    void setTheme(const UiTheme& theme);

signals:
    void chooseFavoritesRequested();
    void favoriteTileLayoutRequested(const lhm::FavoriteLayoutSettings& layout);
    void favoriteVisualizationRequested(const lhm::FavoriteLayoutSettings& layout);
    void favoriteAccentRequested(const lhm::SensorId& id, int accent);
    void configureLimitsRequested(const lhm::SensorId& id);
    void configureScaleRequested(const lhm::SensorId& id);
    void removeFavoriteRequested(const lhm::SensorId& id);

protected:
    void changeEvent(QEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;
    void showEvent(QShowEvent* event) override;

private:
    class CardFrame;
    class CardIcon;
    class ReadingLabel;
    class CardStatistics;
    class CircularIndicatorPanel;
    class TileResizeHandle;
    enum class SpeedometerKind { Utilization, Frequency, Vid, Fan, BoardPower };

    struct Card {
        FavoriteSensor favorite;
        QPersistentModelIndex row;
        QPersistentModelIndex componentRow;
        CardFrame* frame = nullptr;
        CardIcon* icon = nullptr;
        QLabel* abbreviation = nullptr;
        QLabel* name = nullptr;
        QLabel* component = nullptr;
        ReadingLabel* value = nullptr;
        QLabel* status = nullptr;
        QVBoxLayout* body = nullptr;
        QGridLayout* readings = nullptr;
        CardStatistics* statistics = nullptr;
        ReadingLabel* minimum = nullptr;
        ReadingLabel* maximum = nullptr;
        QWidget* header = nullptr;
        QHBoxLayout* headerLayout = nullptr;
        TileResizeHandle* resizeHandle = nullptr;
        QAction* resetSize = nullptr;
        FavoriteChart* chart = nullptr;
        FavoriteIndicatorBar* indicatorBar = nullptr;
        CircularIndicatorPanel* circularPanel = nullptr;
        FavoriteSpeedometer* speedometer = nullptr;
        HeatMapWidget* heatMap = nullptr;
        QString heatMapTitle;
        QPersistentModelIndex heatMapRow;
        QList<QPersistentModelIndex> heatMapComponents;
        QPersistentModelIndex heatMapIconRow;
        quint64 heatMapRevision = 0;
        bool heatMapTextDirty = true;
        std::optional<SpeedometerKind> speedometerKind;
        quint64 chartRevision = 0;
        MemoryVolumeUnit chartUnit = MemoryVolumeUnit::Megabytes;
        QSize tileSpan;
        bool chartFits = false;
        bool compact = false;
        bool statusEssential = false;
        SensorWarningLevel warning = SensorWarningLevel::Unknown;
    };

    struct HeatMapSnapshot {
        std::optional<HeatMapData> data;
        QSet<SensorId> members;
        QList<QPersistentModelIndex> components;
        QPersistentModelIndex iconRow;
        quint64 revision = 0;
        bool dirty = true;
        bool catalogDirty = true;
    };

    struct TileDrag {
        qsizetype index;
        QPointF start;
        QPoint growthDirection;
        QSize lastRequested;
        QList<QRect> preview;
    };

    [[nodiscard]] Card createCard(const FavoriteSensor& favorite);
    [[nodiscard]] int chartHistoryMinutes(const SensorId& id) const;
    void showCardMenu(const SensorId& id, const QPoint& globalPosition);
    [[nodiscard]] static std::optional<SpeedometerKind> speedometerKind(const SensorId& id, const QModelIndex& row);
    void refreshSpeedometer(Card& card, const SensorReading* reading);
    void refreshIndicatorBar(Card& card);
    [[nodiscard]] std::optional<double> indicatorFill(const Card& card, bool& adaptive) const;
    [[nodiscard]] std::optional<CircularIndicatorData> circularIndicatorData(const Card& card, bool& adaptive) const;
    bool refreshRingData(Card& card);
    [[nodiscard]] bool placeIndicatorBar(Card& card, QSize size, int headerHeight);
    void placeInlineIndicatorBar(Card& card, bool inlineBar, int tileWidth);
    void placeIndicatorBarStatistics(Card& card, bool below, int tileWidth);
    void setCompactVerticalBar(Card& card, bool enabled);
    [[nodiscard]] bool usesCircularIndicator(const Card& card) const;
    void refreshCircularIndicator(Card& card);
    void scheduleHeatMapRefresh();
    void refreshHeatMaps();
    void hideHeatMap(Card& card);
    void invalidateHeatMaps();
    void invalidateHeatMapSensor(const SensorId& id, bool catalogChange);
    void heatMapCatalogRowsChanged(const QModelIndex& parent, int first, int last);
    [[nodiscard]] std::optional<HeatMapData> buildHeatMap(const HeatMapSource& source);
    [[nodiscard]] bool heatMapsVisible() const;
    [[nodiscard]] static QString heatMapGroupTitle(HeatMapSourceKind kind);
    [[nodiscard]] HeatMapSource heatMapSource(const SensorId& cardId) const;
    [[nodiscard]] bool usesHeatMap(const Card& card) const;
    [[nodiscard]] bool usesFavoriteStatus(const Card& card) const;
    void setVisualizationWindowSuspended(bool suspended);
    void refreshIdentity(Card& card);
    void refreshIdentityTooltips(const Card& card) const;
    void refreshValue(Card& card);
    void setCardStatus(Card& card, const QString& text, const QString& tooltip = {}, bool essential = true);
    void refreshStatistics(Card& card);
    void placeReadingStatistics(Card& card, int tileWidth, bool onRight, bool vertical);
    void refreshIcon(Card& card);
    void applyCardTheme(Card& card) const;
    void refreshMissingRows();
    void refreshChangedRows(const QModelIndex& first, const QModelIndex& last, const QList<int>& roles);
    [[nodiscard]] FavoriteCardLayoutMetrics cardLayoutMetrics() const;
    [[nodiscard]] QSize compactTileMinimum() const;
    [[nodiscard]] QSize preferredTileSize(const SensorId& id) const;
    [[nodiscard]] FavoriteLayoutSettings manualTileLayout(const QList<QRect>& positions) const;
    void applyCardGeometry(Card& card, const QRect& geometry, const FavoriteCardLayoutMetrics& metrics,
                           QSize tileSpan = {});
    void updateVisualizationFit(Card& card, QSize size);
    [[nodiscard]] bool chartsActive() const;
    void hideChart(Card& card);
    void suspendCharts(bool releaseBuffers = false);
    void scheduleChartRefresh();
    void refreshCharts(bool force = false, bool animationFrame = false);
    bool smoothAnimation(const SensorId& id) const;
    void applyAnimation(Card& card) const;
    int tileAccentIndex(const SensorId& id) const;
    QColor tileAccent(const SensorId& id) const;
    void advanceChartFrame();
    void applyTilePositions(const QList<QRect>& positions);
    void selectTile(const SensorId& id);
    void updateResizeHandle(Card& card);
    void updateTileResize(const QPointF& globalPosition);
    void finishTileResize();
    void cancelTileResize();
    void scheduleRelayout();
    void relayoutCards();
    void retranslateUi();

    SensorTreeModel& m_model;
    const FavoriteSampleHistory* m_chartHistory = nullptr;
    QTimer m_chartTimer;
    HeatMapFrameScheduler* const m_heatMapFrames;
    QTimer m_chartResizeTimer;
    MemoryVolumeUnit m_chartUnit = MemoryVolumeUnit::Megabytes;
    bool m_chartRefreshPending = false;
    bool m_hasAnimatedCharts = false;
    bool m_chartFrameRequested = false;
    bool m_heatMapRefreshPending = false;
    bool m_heatMapsNeedSync = false;
    bool m_visualizationWindowSuspended = false;
    bool m_awaitingExposure = false;
    QList<SensorId> m_order;
    QHash<SensorId, QPersistentModelIndex> m_sourceRows;
    QHash<SensorId, Card> m_cards;
    FavoriteLayoutSettings m_layout;
    QHash<HeatMapSource, HeatMapSnapshot> m_heatMapSnapshots;
    quint64 m_heatMapRevision = 0;
    QHash<CpuHeatMapGroup, std::optional<ScalarRange>> m_heatMapSessionExtrema;
    FavoriteChartSettings m_chartSettings;
    FavoriteColorSettings m_colors;
    UserSensorThresholds m_thresholdRules;
    FavoriteTileGrid m_tileGrid;
    QList<QRect> m_tilePositions;
    std::optional<TileDrag> m_drag;
    SensorId m_selectedTile;
    bool m_applyingTilePositions = false;
    bool m_layoutPending = false;
    SensorIconSet m_iconSet = SensorIconSet::Standard;
    bool m_sensorIcons = true;
    const UiTheme* m_theme = nullptr;
    QLabel* m_emptyHeading = nullptr;
    QLabel* m_emptyText = nullptr;
    QPushButton* m_choose = nullptr;
    QStackedWidget* m_body = nullptr;
    QWidget* m_empty = nullptr;
    QWidget* m_insufficientSpace = nullptr;
    QLabel* m_spaceHeading = nullptr;
    QLabel* m_spaceText = nullptr;
    QPushButton* m_editFavorites = nullptr;
    QWidget* m_cardContainer = nullptr;
};
}
