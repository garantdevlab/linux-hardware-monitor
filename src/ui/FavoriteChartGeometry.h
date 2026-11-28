#pragma once

#include "core/ApplicationSettings.h"
#include "core/FavoriteSampleHistory.h"
#include "core/SensorScale.h"

#include <QPointF>

namespace lhm {
struct FavoriteChartVertex {
    QPointF position;
    qsizetype recordIndex; // -1 for the drawing-only intersection with the left axis.
    ScaleOverflow overflow = ScaleOverflow::None;
};

struct FavoriteChartGeometry {
    QList<QList<FavoriteChartVertex>> segments;
    QList<long double> yTicks;
    QList<qreal> resetPositions;
    long double minimum = 0;
    long double maximum = 1;
    QString unit;
    bool fixedRange = false;
};

// History is in chronological order. Positions are relative to the plot, with
// (0, 0) at the top left. Record indices refer to the input history snapshot.
[[nodiscard]] FavoriteChartGeometry buildFavoriteChartGeometry(const QList<FavoriteHistoryEntry>& records,
    FavoriteSampleHistory::Clock::time_point now, int plotPixelWidth, int maximumYTicks, MemoryVolumeUnit memoryUnit,
    std::chrono::minutes windowDuration = FavoriteSampleHistory::retention,
    std::optional<SensorScale> sensorRange = std::nullopt);
}
