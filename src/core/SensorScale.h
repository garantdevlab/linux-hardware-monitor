#pragma once

#include "core/ApplicationSettings.h"
#include "core/SensorTypes.h"

class QLocale;

namespace lhm {
enum class SensorScaleSource { Manual, Hardware, Fallback, Adaptive };
enum class ScaleOverflow { None, Below, Above };

struct SensorScale {
    long double minimum;
    long double maximum;
    QString unit;
    SensorScaleSource source;
    SensorScaleOrigin origin = SensorScaleOrigin::Unspecified;

    [[nodiscard]] std::optional<double> normalize(long double value) const;
    [[nodiscard]] ScaleOverflow overflow(long double value) const;

    friend bool operator==(const SensorScale&, const SensorScale&) = default;
};

struct DataRateScale {
    long double divisor;
    QStringView unit;
};

[[nodiscard]] DataRateScale dataRateScale(long double bytesPerSecond, MemoryVolumeUnit preference);

[[nodiscard]] bool validManualSensorScale(const SensorScaleCandidate& candidate);
[[nodiscard]] bool isRaplPackagePower(const SensorId& id);
[[nodiscard]] long double scaleDisplayDivisor(QStringView unit, MemoryVolumeUnit memoryUnit);
[[nodiscard]] QString scaleDisplayUnit(QStringView unit, MemoryVolumeUnit memoryUnit);
[[nodiscard]] QString formatScaleBound(long double bound, QStringView unit, MemoryVolumeUnit memoryUnit,
                                       const QLocale& locale, int significantDigits);
[[nodiscard]] QString describeSensorScale(const std::optional<SensorScale>& scale, MemoryVolumeUnit memoryUnit,
                                          const QLocale& locale);
[[nodiscard]] std::optional<double> normalizedScalePosition(long double value, long double minimum, long double maximum);
[[nodiscard]] std::optional<long double> sensorScaleValue(const SensorReading& reading);
}
