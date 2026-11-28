#include "models/SensorTreeModel.h"

#include "core/SpeedometerScale.h"

#include <QCoreApplication>
#include <QLocale>
#include <algorithm>
#include <cmath>
#include <limits>

namespace lhm {
namespace {
bool validBounds(long double low, long double high)
{
    return std::isfinite(low) && std::isfinite(high) && low < high;
}

std::optional<ScalarRange> frequencyRange(quint64 low, quint64 high)
{
    if (low == 0 || low >= high) {
        return std::nullopt;
    }
    return ScalarRange{static_cast<double>(low) / 1000, static_cast<double>(high) / 1000};
}

// Preserve limits already available to monitoring from the existing sources.
std::optional<ScalarRange> readingRange(const SensorId& id, const SensorReading& reading)
{
    if (id.source == u"system-telemetry" && reading.unit == u"MHz") {
        if (id.channel == u"core" && id.quantity == u"core-frequency" && reading.coreFrequencyRange) {
            const auto& range = *reading.coreFrequencyRange;
            return frequencyRange(range.minimumKHz, range.maximumKHz);
        }
        if (id.channel == u"scaling_cur_freq" && id.quantity == u"frequency" && reading.frequencyDetails) {
            const auto& limits = *reading.frequencyDetails;
            if (const auto range = frequencyRange(limits.scalingMinKHz.value_or(0), limits.scalingMaxKHz.value_or(0))) {
                return range;
            }
            return frequencyRange(limits.driverMinKHz.value_or(0), limits.driverMaxKHz.value_or(0));
        }
    }
    return std::nullopt;
}

std::optional<SpeedometerRoundingStep> adaptiveStep(const SensorId& id, QStringView unit)
{
    using Step = SpeedometerRoundingStep;
    if (unit == u"V" && id.source == u"cpu-vid" && id.quantity == u"voltage" && id.channel.startsWith(u"core/")) {
        return Step::Tenths;
    }
    if (unit == u"RPM" && id.quantity == u"fan"
        && (id.source == u"libsensors" || (id.source == u"nvidia-nvml" && id.channel.endsWith(u"/rpm")))) {
        return Step::Hundreds;
    }
    if (unit == u"MHz"
        && ((id.source == u"nvidia-nvml" && id.quantity == u"frequency" && id.channel == u"graphics")
            || (id.source == u"system-telemetry"
                && ((id.quantity == u"core-frequency" && id.channel == u"core")
                    || (id.quantity == u"frequency" && id.channel == u"scaling_cur_freq")
                    || (id.quantity == u"effective-frequency" && id.channel == u"aperf-window")
                    || (id.quantity == u"busy-frequency" && id.channel == u"aperf-mperf-window"))))) {
        return Step::Hundreds;
    }
    return std::nullopt;
}
}

QString describeSensorScale(const std::optional<SensorScale>& scale, MemoryVolumeUnit memoryUnit, const QLocale& locale)
{
    if (!scale) {
        return QCoreApplication::translate("SensorScale", "Scale unavailable");
    }
    const char* source = "";
    switch (scale->source) {
    case SensorScaleSource::Manual: source = QT_TRANSLATE_NOOP("SensorScale", "Manual scale"); break;
    case SensorScaleSource::Adaptive: source = QT_TRANSLATE_NOOP("SensorScale", "Session readings"); break;
    case SensorScaleSource::Fallback: source = QT_TRANSLATE_NOOP("SensorScale", "Fallback scale"); break;
    case SensorScaleSource::Hardware:
        switch (scale->origin) {
        case SensorScaleOrigin::NvmlEnforcedLimit: source = QT_TRANSLATE_NOOP("SensorScale", "Enforced GPU limit"); break;
        case SensorScaleOrigin::NvmlConfiguredLimit: source = QT_TRANSLATE_NOOP("SensorScale", "Configured GPU limit"); break;
        case SensorScaleOrigin::CpuPptReference: source = QT_TRANSLATE_NOOP("SensorScale", "Active CPU PPT reference"); break;
        case SensorScaleOrigin::RamCapacity: source = QT_TRANSLATE_NOOP("SensorScale", "RAM capacity"); break;
        case SensorScaleOrigin::VramCapacity: source = QT_TRANSLATE_NOOP("SensorScale", "VRAM capacity"); break;
        case SensorScaleOrigin::SwapCapacity: source = QT_TRANSLATE_NOOP("SensorScale", "Swap capacity"); break;
        default: source = QT_TRANSLATE_NOOP("SensorScale", "Hardware range"); break;
        }
        break;
    }
    const auto rate = scale->unit == u"B/s"
        ? std::optional{dataRateScale(std::max(std::abs(scale->minimum), std::abs(scale->maximum)), memoryUnit)}
        : std::nullopt;
    const auto unit = rate ? rate->unit.toString() : scaleDisplayUnit(scale->unit, memoryUnit);
    const auto format = [&](long double bound, int significantDigits) {
        return rate ? locale.toString(static_cast<double>(bound / rate->divisor), 'g', significantDigits)
                    : formatScaleBound(bound, scale->unit, memoryUnit, locale, significantDigits);
    };
    auto lower = format(scale->minimum, 10);
    auto upper = format(scale->maximum, 10);
    if (lower == upper && scale->unit != u"MHz") {
        lower = format(scale->minimum, QLocale::FloatingPointShortest);
        upper = format(scale->maximum, QLocale::FloatingPointShortest);
    }
    return QStringLiteral("%1–%2%3 · %4").arg(lower, upper, unit.isEmpty() ? QString{} : u' ' + unit,
                                                 QCoreApplication::translate("SensorScale", source));
}

std::optional<double> SensorScale::normalize(long double value) const
{
    return normalizedScalePosition(value, minimum, maximum);
}

ScaleOverflow SensorScale::overflow(long double value) const
{
    if (value < minimum) {
        return ScaleOverflow::Below;
    }
    return value > maximum ? ScaleOverflow::Above : ScaleOverflow::None;
}

bool validManualSensorScale(const SensorScaleCandidate& candidate)
{
    return validBounds(static_cast<double>(candidate.minimum), static_cast<double>(candidate.maximum));
}

bool isRaplPackagePower(const SensorId& id)
{
    constexpr QStringView prefix = u"cpu-package/";
    return id.source == u"rapl-power" && id.channel == u"rapl-energy-window"
        && id.quantity == u"power" && id.component.startsWith(prefix)
        && !QStringView(id.component).sliced(prefix.size()).contains(u'/');
}

long double scaleDisplayDivisor(QStringView unit, MemoryVolumeUnit memoryUnit)
{
    return unit == u"B" ? (memoryUnit == MemoryVolumeUnit::Mebibytes ? 1'048'576.0L : 1'000'000.0L) : 1.0L;
}

DataRateScale dataRateScale(long double bytesPerSecond, MemoryVolumeUnit preference)
{
    constexpr std::array decimal{u"B/s", u"kB/s", u"MB/s", u"GB/s", u"TB/s", u"PB/s", u"EB/s"};
    constexpr std::array binary{u"B/s", u"KiB/s", u"MiB/s", u"GiB/s", u"TiB/s", u"PiB/s", u"EiB/s"};
    const auto useBinary = preference == MemoryVolumeUnit::Mebibytes;
    const auto& units = useBinary ? binary : decimal;
    const auto base = useBinary ? 1024.L : 1000.L;
    long double divisor = 1;
    std::size_t index = 0;
    while (index + 1 < units.size() && std::abs(bytesPerSecond) / divisor >= base) {
        divisor *= base;
        ++index;
    }
    return {divisor, QStringView(units[index])};
}

QString scaleDisplayUnit(QStringView unit, MemoryVolumeUnit memoryUnit)
{
    return unit == u"B" ? (memoryUnit == MemoryVolumeUnit::Mebibytes ? QStringLiteral("MiB") : QStringLiteral("MB"))
                        : unit.toString();
}

QString formatScaleBound(long double bound, QStringView unit, MemoryVolumeUnit memoryUnit,
                         const QLocale& locale, int significantDigits)
{
    const auto value = static_cast<double>(bound / scaleDisplayDivisor(unit, memoryUnit));
    return unit == u"MHz" ? SensorTreeModel::formatValue(value, {}, locale, 2)
                          : locale.toString(value, 'g', significantDigits);
}

void SensorTreeModel::setManualSensorScales(const QHash<SensorId, SensorScaleCandidate>& scales)
{
    if (m_manualSensorScales == scales) {
        return;
    }
    const auto previous = std::exchange(m_manualSensorScales, scales);
    auto changed = QSet<SensorId>(previous.keyBegin(), previous.keyEnd());
    changed.unite(QSet<SensorId>(scales.keyBegin(), scales.keyEnd()));
    for (const auto& id : std::as_const(changed)) {
        const auto old = previous.constFind(id);
        const auto current = scales.constFind(id);
        if (old != previous.cend() && current != scales.cend() && *old == *current) {
            continue;
        }
        const auto rows = match(index(0, Sensor), SensorIdRole, QVariant::fromValue(id), 1,
                                Qt::MatchExactly | Qt::MatchRecursive);
        if (!rows.isEmpty()) {
            emit dataChanged(rows.first(), rows.first(), {ManualScaleRole});
        }
    }
}

std::optional<double> normalizedScalePosition(long double value, long double minimum, long double maximum)
{
    if (!std::isfinite(value) || !validBounds(minimum, maximum)) {
        return std::nullopt;
    }
    const auto clipped = std::clamp(value, minimum, maximum);
    if (std::isfinite(maximum - minimum)) {
        return static_cast<double>((clipped - minimum) / (maximum - minimum));
    }
    return static_cast<double>((clipped / 2 - minimum / 2) / (maximum / 2 - minimum / 2));
}

std::optional<long double> sensorScaleValue(const SensorReading& reading)
{
    if (const auto bytes = reading.memoryBytes()) {
        return *bytes;
    }
    if (reading.value && std::isfinite(*reading.value)) {
        return *reading.value;
    }
    if (const auto* storage = reading.storageValue()) {
        if (const auto* counter = std::get_if<quint64>(&storage->value)) {
            return *counter;
        }
    }
    return std::nullopt;
}

std::optional<SensorScale> SensorTreeModel::sensorScale(const QModelIndex& sensor, bool includeManual) const
{
    auto id = sensor.data(SensorIdRole).value<SensorId>();
    if (!validUserSensorId(id))
        id = sensor.data(GroupSummaryIdRole).value<SensorId>();
    if (sensor.model() != this || sensor.column() != Sensor || !validUserSensorId(id)
        || sensor.data(ReadingStatisticsRole).toInt() == static_cast<int>(ReadingStatistics::Snapshot)) {
        return std::nullopt;
    }
    const auto numeric = sensor.data(NumericHistoryRole);
    if (numeric.isValid() && !numeric.toBool()
        && !(id.source == u"storage-smart" && id.channel == u"percent_remaining" && id.quantity == u"storage-smart")) {
        return std::nullopt;
    }
    const auto* reading = currentReading(sensor);
    const auto catalogUnit = sensor.data(SensorUnitRole);
    const auto unit = catalogUnit.isValid() ? catalogUnit.toString() : reading ? reading->unit : QString{};
    const auto make = [&](long double low, long double high, SensorScaleSource source,
                          SensorScaleOrigin origin = SensorScaleOrigin::Unspecified) -> std::optional<SensorScale> {
        return validBounds(low, high) ? std::optional{SensorScale{low, high, unit, source, origin}} : std::nullopt;
    };
    const auto input = m_summaryInputs.constFind(sensor);
    const auto observedRange = input != m_summaryInputs.cend() && input->observedScaleUnit == unit
        ? input->observedScaleRange : std::nullopt;
    const auto current = reading && reading->isFresh() && reading->unit == unit ? sensorScaleValue(*reading) : std::nullopt;
    const auto candidate = [&](int role, SensorScaleSource source) -> std::optional<SensorScale> {
        const auto data = sensor.data(role);
        if (data.metaType() == QMetaType::fromType<SensorScaleCandidate>()) {
            const auto entry = data.value<SensorScaleCandidate>();
            if (entry.unit != unit || !validBounds(entry.minimum, entry.maximum)) {
                return std::nullopt;
            }
            if (entry.origin == SensorScaleOrigin::Temperature
                && ((observedRange && observedRange->first < 0) || (current && *current < 0))) {
                return std::nullopt;
            }
            auto high = entry.maximum;
            if (entry.origin == SensorScaleOrigin::CaseFan && observedRange && observedRange->second > high) {
                const auto peak = observedRange->second;
                high = std::max((std::floor(peak / 100) + 1) * 100,
                                std::nextafter(peak, std::numeric_limits<long double>::infinity()));
            }
            return make(entry.minimum, high, source, entry.origin);
        }
        return std::nullopt;
    };
    if (includeManual) {
        if (const auto scale = candidate(ManualScaleRole, SensorScaleSource::Manual)) {
            return scale;
        }
    }
    if (const auto scale = candidate(HardwareScaleRole, SensorScaleSource::Hardware)) {
        return scale;
    }
    const auto confirmed = sensor.data(ConfirmedRangeRole);
    if (catalogUnit.isValid() && confirmed.metaType() == QMetaType::fromType<ScalarRange>()) {
        const auto bounds = confirmed.value<ScalarRange>();
        if (const auto scale = make(bounds.minimum, bounds.maximum, SensorScaleSource::Hardware,
                                    SensorScaleOrigin::ConfirmedChannel)) {
            return scale;
        }
    }
    if (reading && reading->isFresh() && reading->unit == unit) {
        if (const auto bounds = readingRange(id, *reading)) {
            if (const auto scale = make(bounds->minimum, bounds->maximum, SensorScaleSource::Hardware)) {
                return scale;
            }
        }
    }
    if (unit == u"W" && isRaplPackagePower(id)) {
        if (const auto scale = candidate(PackagePptScaleRole, SensorScaleSource::Hardware)) {
            return scale;
        }
    }
    if (const auto scale = candidate(FallbackScaleRole, SensorScaleSource::Fallback)) {
        return scale;
    }
    if (unit == u"%") {
        return make(0, 100, SensorScaleSource::Fallback, SensorScaleOrigin::Percent);
    }

    if (numericHistorySupport(sensor) == false) {
        return std::nullopt;
    }
    const auto extrema = sessionExtrema(sensor, unit);
    if (const auto step = adaptiveStep(id, unit)) {
        const auto rounded = makeAdaptiveSpeedometerScale(
            current ? std::optional{static_cast<double>(*current)} : std::nullopt,
            extrema ? std::optional{extrema->maximum} : std::nullopt, *step);
        if (rounded) {
            return make(rounded->minimum, rounded->maximum, SensorScaleSource::Adaptive);
        }
    }
    std::optional<std::pair<long double, long double>> observed;
    if (const auto memory = sessionMemoryVolumes(sensor, unit)) {
        observed.emplace(memory->minimum, memory->maximum);
    } else if (extrema && std::isfinite(extrema->minimum) && std::isfinite(extrema->maximum)
               && extrema->minimum <= extrema->maximum) {
        observed.emplace(extrema->minimum, extrema->maximum);
    } else {
        observed = observedRange;
    }
    if (!observed && current) {
        observed.emplace(*current, *current);
    }
    if (!observed) {
        return std::nullopt;
    }
    auto [low, high] = *observed;
    if (unit == u"W" && isRaplPackagePower(id)) {
        low = 0;
    } else if (isTemperatureUnit(unit)) {
        low = std::min({0.0L, low, observedRange ? observedRange->first : 0.0L});
        high = high > 0 ? high : 1;
    } else if (low == high) {
        // A first sample starts at zero fill. Keep the scale usable until it gains a span.
        const auto expanded = high + std::max(1.0L, std::abs(high) * std::numeric_limits<double>::epsilon());
        high = std::min(expanded, static_cast<long double>(std::numeric_limits<double>::max()));
        if (low == high) {
            low = std::nextafter(static_cast<double>(high), 0.0);
        }
    }
    return make(low, high, SensorScaleSource::Adaptive);
}
}
