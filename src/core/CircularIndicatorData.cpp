#include "core/CircularIndicatorData.h"
#include "core/SensorTypes.h"

#include <algorithm>

namespace lhm {
double percentageFill(double percent)
{
    return std::clamp(percent, 0.0, 100.0) / 100.0;
}

std::optional<CircularIndicatorData> makeCircularIndicatorData(const SensorReading& reading)
{
    if (reading.unit != u"%" || !reading.value || !reading.isFresh() || *reading.value < 0.0) {
        return std::nullopt;
    }
    const double percent = *reading.value;
    return CircularIndicatorData{percent, percentageFill(percent)};
}

std::optional<CircularIndicatorData> makeEnduranceIndicatorData(const SensorReading& reading)
{
    const auto* storage = reading.storageValue();
    const auto* percent = storage ? std::get_if<quint64>(&storage->value) : nullptr;
    if (reading.unit != u"%" || reading.status != SensorStatus::Fresh || !percent) {
        return std::nullopt;
    }
    return CircularIndicatorData{*percent, static_cast<double>(std::min(*percent, quint64{100})) / 100.0};
}
}
