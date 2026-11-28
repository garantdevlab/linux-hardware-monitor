#pragma once

#include <array>
#include <optional>

namespace lhm {
enum class SpeedometerRoundingStep {
    Hundreds, // MHz or RPM
    Tenths,   // VID in volts
};

struct SpeedometerScale {
    long double minimum;
    long double maximum;
    std::array<long double, 5> majorTicks;
    std::optional<double> reading;        // Finite input, in its original units and unclamped.
    std::optional<double> needlePosition; // 0 = left, 0.5 = vertical, 1 = right.
};

// Callers pass nullopt when there is no usable current reading.
[[nodiscard]] SpeedometerScale makeGpuUtilizationScale(std::optional<double> current);

// If the session maximum is absent or invalid, use the current reading to set
// the upper bound. Pass nullopt for the session maximum after a statistics reset.
// Returns nullopt if there is no nonnegative basis or the next mark is not representable.
[[nodiscard]] std::optional<SpeedometerScale> makeAdaptiveSpeedometerScale(
    std::optional<double> current, std::optional<double> sessionMaximum, SpeedometerRoundingStep step);

// The reference is the value at 100%, in the same units as current.
// Returns nullopt if the reference cannot define a positive scale with distinct ticks.
[[nodiscard]] std::optional<SpeedometerScale> makeReferenceSpeedometerScale(
    std::optional<double> current, double reference);
}
