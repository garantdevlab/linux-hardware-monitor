#pragma once

#include "core/FavoriteSensors.h"
#include "core/SensorTypes.h"
#include <QModelIndex>

namespace lhm {
class SensorTreeModel;
struct HeatMapData;

enum class CpuHeatMapGroup {
    PhysicalCores, LogicalThreads, CoreFrequency, CoreTemperature, CcdTemperature, CorePower,
    EffectiveClock, BusyClock, L3Clock
};
enum class DeviceHeatMapGroup { GpuUtilization, StorageBusy };

struct HeatMapCell {
    SensorId id;
    QString name;
    std::optional<int> number;   // CPU topology index, when applicable.
    std::optional<double> value; // Current scalar in the map's unit. Zero is a measurement.
    SensorStatus status;
    std::optional<double> staleValue = std::nullopt; // Last reading, for the tooltip.
    std::optional<int> cpuPackage = std::nullopt; // Disambiguates equally named cores.
    QString deviceIdentity = {}; // Stable component key for equally named devices.
    std::optional<quint64> rawValue = std::nullopt; // Integer readings retain their precision for normalization.
    bool exactToolTip = false;
    friend bool operator==(const HeatMapCell&, const HeatMapCell&) = default;
};

struct CpuGroupHeatMapMetric {
    enum class Layout { FirmwareSlots, CpuTopology, CatalogOrder };
    QString key;
    QString name;
    QString unit;
    QList<QModelIndex> rows;
    Layout layout = Layout::CpuTopology;
};

[[nodiscard]] SensorId cpuGroupFavoriteId(const QModelIndex& group);
[[nodiscard]] bool canTrackCpuGroup(const SensorTreeModel& model, const QModelIndex& group);
[[nodiscard]] QList<CpuGroupHeatMapMetric> cpuGroupHeatMapMetrics(const SensorTreeModel& model, const QModelIndex& group);
[[nodiscard]] HeatMapData cpuGroupHeatMapData(const SensorTreeModel& model, const CpuGroupHeatMapMetric& metric);

struct HeatMapData {
    QList<HeatMapCell> cells;
    long double minimum = 0.0;
    long double maximum = 100.0;
    QString unit = QStringLiteral("%");
    bool scaleConfirmed = true;
    bool adaptiveScale = false;
    std::optional<int> decimalPlaces = std::nullopt;
    int fixedColumns = 0;
    friend bool operator==(const HeatMapData&, const HeatMapData&) = default;
};

// Read snapshots on the source model's thread, for example after readingsAccepted.
// Group membership comes from the model's catalog rows and includes unavailable sensors.
// The optional session accumulator retains fresh fallback values across the first statistics update.
[[nodiscard]] HeatMapData cpuHeatMapData(const SensorTreeModel& model, CpuHeatMapGroup group,
                                        std::optional<ScalarRange>* session = nullptr);
[[nodiscard]] HeatMapData deviceHeatMapData(const SensorTreeModel& model, DeviceHeatMapGroup group);
// Returns nullopt when the catalog has no matching sensor with a supported numeric reading.
[[nodiscard]] std::optional<HeatMapData> sensorHeatMapData(const SensorTreeModel& model, const SensorId& id);
[[nodiscard]] std::optional<HeatMapSourceKind> heatMapGroupForSensor(const SensorId& id);
}
