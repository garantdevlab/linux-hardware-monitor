#pragma once

#include <QList>
#include <QString>
#include <algorithm>
#include <cmath>
#include <optional>

namespace lhm {
struct SensorThreshold {
    QString attribute;
    QString originalUnit;
    QString unit;
    double value;
    bool confirmed = false;
    bool applicable = false;
    bool inclusive = true;

    friend bool operator==(const SensorThreshold&, const SensorThreshold&) = default;
};

struct SensorThresholds {
    QString source;
    std::optional<SensorThreshold> lower, upper, criticalLower, criticalUpper;

    friend bool operator==(const SensorThresholds&, const SensorThresholds&) = default;
};

struct SensorHardwareFlag {
    QString attribute;
    std::optional<bool> active;

    friend bool operator==(const SensorHardwareFlag&, const SensorHardwareFlag&) = default;
};

inline bool hasActiveSensorFlag(const QList<SensorHardwareFlag>& flags)
{
    return std::ranges::any_of(flags, [](const auto& flag) { return flag.active.value_or(false); });
}

// Ordered by indicator priority. Independent driver flags remain available in the sample.
enum class SensorWarningLevel { Unknown, Normal, Warning, Critical, HardwareAlarm, SensorFault };
enum class SensorLimitSide { Both, Lower, Upper };

struct SensorWarningState {
    SensorWarningLevel level = SensorWarningLevel::Unknown;
    std::optional<SensorThreshold> limit = std::nullopt;

    friend bool operator==(const SensorWarningState&, const SensorWarningState&) = default;
};

inline SensorWarningState compareSensorThresholds(const SensorThresholds& thresholds, long double value, QStringView unit,
                                                  SensorLimitSide side = SensorLimitSide::Both)
{
    SensorWarningState result;
    if (!std::isfinite(value) || unit.isEmpty()) {
        return result;
    }
    const auto compare = [&](const std::optional<SensorThreshold>& bound, bool lower, SensorWarningLevel level) {
        if (!bound || !bound->confirmed || !bound->applicable || bound->unit != unit || !std::isfinite(bound->value)) {
            return;
        }
        const bool crossed = lower ? value < bound->value : value > bound->value;
        if ((crossed || (bound->inclusive && value == bound->value)) && level > result.level) {
            result = {level, bound};
        } else if (result.level == SensorWarningLevel::Unknown) {
            result.level = SensorWarningLevel::Normal;
        }
    };
    if (side != SensorLimitSide::Upper) {
        compare(thresholds.lower, true, SensorWarningLevel::Warning);
        compare(thresholds.criticalLower, true, SensorWarningLevel::Critical);
    }
    if (side != SensorLimitSide::Lower) {
        compare(thresholds.upper, false, SensorWarningLevel::Warning);
        compare(thresholds.criticalUpper, false, SensorWarningLevel::Critical);
    }
    return result;
}
}
