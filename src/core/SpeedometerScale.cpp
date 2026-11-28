#include "core/SpeedometerScale.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace lhm {
namespace {
bool isNonnegative(std::optional<double> value)
{
    return value && std::isfinite(*value) && *value >= 0;
}

SpeedometerScale makeScale(std::optional<double> current, double maximum)
{
    SpeedometerScale scale{0.0, maximum, {0.0, maximum / 4, maximum / 2, maximum * 0.75, maximum},
                           std::nullopt, std::nullopt};
    if (current && std::isfinite(*current)) {
        scale.reading = current;
        scale.needlePosition = std::clamp(*current, 0.0, maximum) / maximum;
    }
    return scale;
}

std::optional<double> nextMark(double value, SpeedometerRoundingStep step)
{
    const bool tenths = step == SpeedometerRoundingStep::Tenths;
    const auto inSteps = tenths ? static_cast<long double>(value) * 10 : static_cast<long double>(value) / 100;
    const auto nearestIndex = std::round(inSteps);
    const auto mark = [tenths](long double index) -> std::optional<double> {
        const auto limit = tenths ? index / 10 : index * 100;
        if (limit > std::numeric_limits<double>::max()) {
            return std::nullopt;
        }
        return static_cast<double>(limit);
    };

    // Compare against the mark in the same representation as the reading.
    // Dividing by the double 0.1 can place an exact decimal mark below its step index.
    auto upper = mark(nearestIndex);
    if (upper && *upper <= value) {
        upper = mark(nearestIndex + 1);
    }
    return upper && *upper > value ? upper : std::nullopt;
}
}

SpeedometerScale makeGpuUtilizationScale(std::optional<double> current)
{
    return makeScale(current, 100.0);
}

std::optional<SpeedometerScale> makeAdaptiveSpeedometerScale(
    std::optional<double> current, std::optional<double> sessionMaximum, SpeedometerRoundingStep step)
{
    const auto basis = isNonnegative(sessionMaximum) ? sessionMaximum : current;
    if (!isNonnegative(basis)) {
        return std::nullopt;
    }
    const auto maximum = nextMark(*basis, step);
    return maximum ? std::optional{makeScale(current, *maximum)} : std::nullopt;
}

std::optional<SpeedometerScale> makeReferenceSpeedometerScale(std::optional<double> current, double reference)
{
    // A quarter of the reference must be representable as a positive tick.
    if (!std::isfinite(reference) || reference < 4 * std::numeric_limits<double>::denorm_min()) {
        return std::nullopt;
    }
    return makeScale(current, reference);
}
}
