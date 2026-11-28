#pragma once

#include "core/FavoriteSensors.h"

namespace lhm {
class SensorTreeModel;

struct DefaultMonitoringContext {
    QString rootDiskSensorKey;
    QString defaultNetworkComponentKey;
};

// Identifying metadata only; never starts a telemetry source or invokes a helper.
[[nodiscard]] DefaultMonitoringContext detectDefaultMonitoringContext(
    const QString& procRoot = QStringLiteral("/proc"),
    const QString& sysRoot = QStringLiteral("/sys"),
    const QString& udevData = QStringLiteral("/run/udev/data"));

struct DefaultMonitoringPlan {
    FavoriteSensors favorites;
    FavoriteLayoutSettings layout;
};

// Uses accepted model readings and stable identities. Does not acquire readings.
[[nodiscard]] DefaultMonitoringPlan defaultMonitoringPlan(
    const SensorTreeModel& model, const DefaultMonitoringContext& context);
}
