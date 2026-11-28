#pragma once

#include "ui/MonitoringStatus.h"

#include <QJsonArray>
#include <QJsonObject>
#include <functional>
#include <optional>

namespace lhm {
struct CpuPlatformSnapshot;
struct DiagnosticRoots;
struct SensorEligibilityStatus;

namespace diagnostics {
struct Inventory;
struct RowBinding;

[[nodiscard]] QJsonArray renoirQ0MappingJson(bool liveTransportConfirmed = false);

struct TelemetrySections {
    QJsonObject capabilities;
    QJsonObject selection;
    QJsonObject profiles;
    QJsonObject lifecycle;
};

[[nodiscard]] std::optional<TelemetrySections> serializeTelemetryReport(const CpuPlatformSnapshot& snapshot,
    const QDateTime& platformCollectedAt, const Inventory& inventory, const DiagnosticRoots& roots,
    const QList<RowBinding>& bindings,
    const QList<MonitoringStatus::SourceSnapshot>& sources, bool experimentalEnabled,
    const QList<SensorEligibilityStatus>& experimentalSensors, const std::function<bool()>& cancelled);
}
}
