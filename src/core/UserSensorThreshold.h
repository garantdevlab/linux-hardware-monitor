#pragma once

#include "core/SensorTypes.h"

#include <QHash>
#include <array>

namespace lhm {
struct UserSensorThreshold {
    QString unit;
    bool enabled = false;
    std::optional<double> warningLow = std::nullopt;
    std::optional<double> warningHigh = std::nullopt;
    std::optional<double> criticalLow = std::nullopt;
    std::optional<double> criticalHigh = std::nullopt;

    [[nodiscard]] bool isValid() const
    {
        const auto bounds = std::array{warningLow, warningHigh, criticalLow, criticalHigh};
        const auto ordered = [](const auto& low, const auto& high) { return !low || !high || *low < *high; };
        return !unit.isEmpty() && unit == unit.trimmed()
            && std::ranges::all_of(unit, [](QChar character) { return character.isPrint(); })
            && std::ranges::all_of(bounds, [](const auto& bound) { return !bound || std::isfinite(*bound); })
            && ordered(criticalLow, warningLow) && ordered(warningHigh, criticalHigh)
            && ordered(warningLow ? warningLow : criticalLow, warningHigh ? warningHigh : criticalHigh);
    }

    friend bool operator==(const UserSensorThreshold&, const UserSensorThreshold&) = default;
};

using UserSensorThresholds = QHash<SensorId, UserSensorThreshold>;

inline bool validUserSensorId(const SensorId& id)
{
    return !id.source.isEmpty() && !id.component.isEmpty() && !id.channel.isEmpty() && !id.quantity.isEmpty();
}

inline SensorWarningState compareUserThresholds(const UserSensorThreshold& rule, long double value, QStringView unit,
                                                SensorLimitSide side = SensorLimitSide::Both)
{
    if (!rule.enabled || rule.unit != unit) {
        return {};
    }
    const auto bound = [&](const std::optional<double>& limit) -> std::optional<SensorThreshold> {
        if (!limit) {
            return std::nullopt;
        }
        return SensorThreshold{{}, rule.unit, rule.unit, *limit, true, true};
    };
    return compareSensorThresholds({{}, bound(rule.warningLow), bound(rule.warningHigh),
                                    bound(rule.criticalLow), bound(rule.criticalHigh)}, value, unit, side);
}

inline bool comparableThresholdReading(const SensorReading& reading)
{
    return reading.isFresh() && reading.thresholdComparable && !reading.inputFault
        && !hasActiveSensorFlag(reading.hardwareFaults);
}

inline SensorWarningState compareUserReading(const UserSensorThreshold& rule, const SensorReading& reading)
{
    if (!comparableThresholdReading(reading)) {
        return {};
    }
    if (const auto bytes = reading.memoryBytes()) {
        return compareUserThresholds(rule, static_cast<long double>(*bytes), reading.unit);
    }
    return reading.value ? compareUserThresholds(rule, *reading.value, reading.unit) : SensorWarningState{};
}
}
