#pragma once

#include <QtTypes>
#include <QString>
#include <optional>
#include <variant>

namespace lhm {
struct SensorReading;

struct CircularIndicatorData {
    std::variant<double, quint64> percent; // Preserve the source's scalar or counter precision.
    double fill;    // Fraction of the ring to fill, from 0 to 1.
    QString text = {}; // Formatted reading for a general-purpose scale.
};

[[nodiscard]] double percentageFill(double percent);
[[nodiscard]] std::optional<CircularIndicatorData> makeCircularIndicatorData(const SensorReading& reading);
[[nodiscard]] std::optional<CircularIndicatorData> makeEnduranceIndicatorData(const SensorReading& reading);
}
