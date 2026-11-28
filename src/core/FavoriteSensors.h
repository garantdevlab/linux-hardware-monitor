#pragma once

#include "core/UserSensorThreshold.h"

#include <QCryptographicHash>
#include <QHash>
#include <QSet>
#include <QSize>
#include <algorithm>
#include <array>

namespace lhm {
struct FavoriteSensor {
    SensorId id;
    QString name;
    QString component;

    friend bool operator==(const FavoriteSensor&, const FavoriteSensor&) = default;
};

using FavoriteSensors = QList<FavoriteSensor>;
inline constexpr int favoriteSensorLimit = 36;
inline constexpr int defaultFavoriteSensorLimit = 10;
inline constexpr int favoriteAccentCount = 10;
enum class FavoriteColorMode { Classic, Manual };

struct FavoriteColorSettings {
    bool enabled = false;
    QHash<SensorId, int> accents;
    // Palette indices are shared by all themes. Manual choices bypass automatic balancing.
    QHash<SensorId, int> manualAccents = {};

    bool random = false;
    quint32 randomSeed = 0;

    [[nodiscard]] int randomAccent(const SensorId& id) const
    {
        // Keep the chosen colors independent of Qt's process-specific hash seed.
        QCryptographicHash hash(QCryptographicHash::Sha256);
        hash.addData(QByteArray::number(randomSeed));
        for (const auto* field : {&id.source, &id.component, &id.channel, &id.quantity}) {
            const auto bytes = field->toUtf8();
            hash.addData(QByteArray::number(bytes.size()) + ':');
            hash.addData(bytes);
        }
        const auto bytes = hash.resultView();
        const auto value = 256 * static_cast<unsigned char>(bytes[0])
            + static_cast<unsigned char>(bytes[1]);
        return value % favoriteAccentCount;
    }

    friend bool operator==(const FavoriteColorSettings&, const FavoriteColorSettings&) = default;

    [[nodiscard]] int baseAccentIndex(const SensorId& id) const
    {
        return manualAccents.value(id, random ? randomAccent(id) : accents.value(id, -1));
    }
};

struct FavoriteChartSettings {
    static constexpr int minimumHistoryMinutes = 1;
    static constexpr int maximumHistoryMinutes = 10;

    int historyMinutes = maximumHistoryMinutes;
    bool smoothScrolling = false;

    [[nodiscard]] static constexpr bool validHistoryMinutes(int minutes)
    {
        return minutes >= minimumHistoryMinutes && minutes <= maximumHistoryMinutes;
    }

    [[nodiscard]] bool isValid() const
    {
        return validHistoryMinutes(historyMinutes);
    }

    friend bool operator==(const FavoriteChartSettings&, const FavoriteChartSettings&) = default;
};

enum class FavoriteLayoutMode { Grid, Tiles };
enum class FavoriteVisualizationMode { None, Chart, Speedometer, CircularIndicator, HeatMap, IndicatorBar };
enum class IndicatorBarOrientation { Auto, Horizontal, Vertical };

enum class HeatMapSourceKind {
    PhysicalCores, LogicalThreads, Sensor, GpuUtilization, StorageBusy, CoreFrequency,
    CoreTemperature, CcdTemperature, CorePower, EffectiveClock, BusyClock, L3Clock, CpuGroup
};

inline bool isCpuGroupFavorite(const SensorId& id)
{
    return id.source == u"cpu-heat-map" && id.channel == u"group" && id.quantity == u"heat-map";
}

struct HeatMapSource {
    HeatMapSourceKind kind = HeatMapSourceKind::Sensor;
    SensorId sensor;
    QString metric = {};

    friend bool operator==(const HeatMapSource&, const HeatMapSource&) = default;
};

inline size_t qHash(const HeatMapSource& source, size_t seed = 0) noexcept
{
    return qHashMulti(seed, source.kind, source.sensor, source.metric);
}

inline constexpr std::array manualColorComponents{FavoriteVisualizationMode::Chart,
    FavoriteVisualizationMode::CircularIndicator, FavoriteVisualizationMode::IndicatorBar,
    FavoriteVisualizationMode::Speedometer};

struct FavoriteLayoutSettings {
    FavoriteLayoutMode mode = FavoriteLayoutMode::Grid;
    QHash<SensorId, QSize> tileSizes;
    FavoriteVisualizationMode visualization = FavoriteVisualizationMode::Chart;
    bool tileAutoLayout = false;
    QHash<SensorId, HeatMapSource> heatMapSources = {};
    QHash<SensorId, FavoriteVisualizationMode> cardVisualizations = {};
    QHash<SensorId, IndicatorBarOrientation> indicatorBarOrientations = {};

    QHash<SensorId, bool> smoothAnimations = {};
    QHash<SensorId, FavoriteColorMode> colorModes = {};
    QHash<SensorId, QHash<FavoriteVisualizationMode, int>> manualSamples = {};
    QSet<SensorId> thickChartLines = {};
    QHash<SensorId, int> cardHistoryMinutes = {};
    QHash<SensorId, SensorScaleCandidate> manualScales = {};
    QSet<SensorId> chartSensorRanges = {};

    [[nodiscard]] FavoriteVisualizationMode visualizationFor(const SensorId& id) const
    {
        return isCpuGroupFavorite(id) ? FavoriteVisualizationMode::HeatMap : cardVisualizations.value(id, visualization);
    }

    void initializeManualSamples(const SensorId& id, int baseAccent)
    {
        auto& samples = manualSamples[id];
        for (const auto component : manualColorComponents) {
            samples.tryInsert(component, std::max(0, baseAccent));
        }
    }

    friend bool operator==(const FavoriteLayoutSettings&, const FavoriteLayoutSettings&) = default;
};

inline bool addFavorite(FavoriteSensors& favorites, const FavoriteSensor& sensor)
{
    if (!validUserSensorId(sensor.id)) {
        return false;
    }
    if (std::ranges::find(favorites, sensor.id, &FavoriteSensor::id) != favorites.end()) {
        return true;
    }
    if (favorites.size() >= favoriteSensorLimit) {
        return false;
    }
    favorites.append(sensor);
    return true;
}
}
