#include "ui/FavoriteChartGeometry.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <iterator>
#include <limits>
#include <numeric>
#include <type_traits>
#include <utility>

namespace lhm {
namespace {
struct PlotSample {
    qreal x;
    long double value;
    qsizetype recordIndex;
};

bool isSample(const FavoriteHistoryEntry& record)
{
    if (record.kind != FavoriteHistoryKind::Sample || !record.value) {
        return false;
    }
    const auto* scalar = std::get_if<double>(&*record.value);
    return !scalar || std::isfinite(*scalar);
}

long double numericValue(const FavoriteHistoryValue& value)
{
    return std::visit([](const auto& number) -> long double {
        if constexpr (std::is_same_v<std::decay_t<decltype(number)>, MemoryBytes>) {
            return static_cast<long double>(number.value);
        } else {
            return static_cast<long double>(number);
        }
    }, value);
}

long double niceStep(long double desired)
{
    const auto decade = std::pow(10.0L, std::floor(std::log10(desired)));
    for (const auto factor : {1.0L, 2.0L, 2.5L, 5.0L, 10.0L}) {
        const auto step = factor * decade;
        if (step >= desired && std::isfinite(step)) {
            return step;
        }
    }
    return desired;
}

void prepareAxis(FavoriteChartGeometry& geometry, long double rawLowest, long double rawHighest,
                 long double divisor, int maximumTicks)
{
    const auto lowest = rawLowest / divisor;
    const auto highest = rawHighest / divisor;
    const auto span = (rawHighest - rawLowest) / divisor;
    const auto padding = span > 0 ? span * 0.08L : lowest == 0 ? 0.5L : std::abs(lowest) * 0.05L;
    const auto infinite = std::numeric_limits<long double>::infinity();
    const auto lower = std::min(lowest - padding, std::nextafter(lowest, -infinite));
    const auto upper = std::max(highest + padding, std::nextafter(highest, infinite));
    const bool temperature = isTemperatureUnit(geometry.unit);
    geometry.minimum = temperature ? 0.0L : (std::isfinite(lower) ? lower : lowest);
    geometry.maximum = std::isfinite(upper) ? upper : highest;
    if (temperature && highest <= 0) {
        geometry.maximum = 1.0L;
    }
    const bool percent = geometry.unit == u"%";
    if (percent) {
        geometry.minimum = std::floor(geometry.minimum);
        geometry.maximum = std::ceil(geometry.maximum);
    }

    if (maximumTicks <= 0) {
        return;
    }
    if (maximumTicks == 1) {
        const auto midpoint = std::midpoint(geometry.minimum, geometry.maximum);
        geometry.yTicks.append(temperature ? 0.0L : (percent ? std::round(midpoint) : midpoint));
        return;
    }

    const auto range = geometry.maximum - geometry.minimum;
    const auto desiredStep = range / (maximumTicks - 1);
    if (std::isfinite(desiredStep) && desiredStep > 0) {
        const auto step = percent ? std::max(1.0L, std::ceil(niceStep(desiredStep))) : niceStep(desiredStep);
        const auto first = std::ceil(geometry.minimum / step) * step;
        for (int i = 0; i < maximumTicks; ++i) {
            const auto tick = first + i * step;
            if (tick >= geometry.minimum && tick <= geometry.maximum
                && (geometry.yTicks.isEmpty() || tick > geometry.yTicks.last())) {
                geometry.yTicks.append(tick == 0 ? 0 : tick);
            }
        }
    }
    if (geometry.yTicks.size() < 2) {
        geometry.yTicks = {geometry.minimum, geometry.maximum};
    }
}

QList<FavoriteChartVertex> verticesFor(const QList<PlotSample>& samples, int plotPixelWidth,
                                      const FavoriteChartGeometry& geometry, long double rawLowest,
                                      long double divisor, const std::optional<SensorScale>& sensorRange)
{
    const int columns = std::max(1, plotPixelWidth);
    const auto columnFor = [columns](qreal x) {
        return std::min(columns - 1, static_cast<int>(x * columns));
    };
    // Halving the terms also covers an axis spanning the full finite range
    // on platforms where long double and double have the same exponent range.
    const auto span = geometry.maximum - geometry.minimum;
    const bool splitRange = !std::isfinite(span);
    const auto high = splitRange ? geometry.maximum / 2 : geometry.maximum;
    const auto range = splitRange ? high - geometry.minimum / 2 : span;
    const auto highFromLowest = high - rawLowest / divisor;
    QList<FavoriteChartVertex> vertices;
    const bool hasIntersection = samples.first().recordIndex < 0;
    vertices.reserve(std::min(samples.size(), static_cast<qsizetype>(columns) * 4 + (hasIntersection ? 1 : 0)));
    const auto appendVertex = [&](const PlotSample& sample) {
        if (sensorRange) {
            const auto y = 1.0 - sensorRange->normalize(sample.value).value_or(0.0);
            const auto overflow = sample.recordIndex >= 0 ? sensorRange->overflow(sample.value) : ScaleOverflow::None;
            vertices.append({QPointF(sample.x, y), sample.recordIndex, overflow});
            return;
        }
        // Scale byte differences from the low sample to preserve adjacent counters.
        const auto offset = divisor == 1 ? high - (splitRange ? sample.value / 2 : sample.value)
            : highFromLowest - (sample.value - rawLowest) / divisor;
        const auto y = static_cast<qreal>(std::clamp(offset / range, 0.0L, 1.0L));
        vertices.append({QPointF(sample.x, y), sample.recordIndex});
    };
    if (hasIntersection) {
        appendVertex(samples.first());
    }
    for (qsizetype begin = hasIntersection ? 1 : 0; begin < samples.size();) {
        const int column = columnFor(samples.at(begin).x);
        qsizetype minimum = begin;
        qsizetype maximum = begin;
        auto end = begin + 1;
        while (end < samples.size() && columnFor(samples.at(end).x) == column) {
            if (samples.at(end).value < samples.at(minimum).value) {
                minimum = end;
            }
            if (samples.at(end).value > samples.at(maximum).value) {
                maximum = end;
            }
            ++end;
        }

        std::array retained{begin, minimum, maximum, end - 1};
        std::ranges::sort(retained);
        const auto uniqueEnd = std::unique(retained.begin(), retained.end());
        for (auto it = retained.begin(); it != uniqueEnd; ++it) {
            appendVertex(samples.at(*it));
        }
        begin = end;
    }
    return vertices;
}
}

FavoriteChartGeometry buildFavoriteChartGeometry(const QList<FavoriteHistoryEntry>& records,
    FavoriteSampleHistory::Clock::time_point now, int plotPixelWidth, int maximumYTicks, MemoryVolumeUnit memoryUnit,
    std::chrono::minutes windowDuration, std::optional<SensorScale> sensorRange)
{
    windowDuration = std::clamp(windowDuration, std::chrono::minutes{1}, FavoriteSampleHistory::retention);
    const auto cutoff = now - windowDuration;
    const auto first = std::ranges::lower_bound(records, cutoff, {}, &FavoriteHistoryEntry::time);
    const auto end = std::ranges::upper_bound(first, records.cend(), now, {}, &FavoriteHistoryEntry::time);
    const auto reverseEnd = std::make_reverse_iterator(first);
    const auto newest = std::find_if(std::make_reverse_iterator(end), reverseEnd, isSample);
    FavoriteChartGeometry geometry;
    if (newest == reverseEnd) {
        return geometry;
    }

    const auto valueType = newest->value->index();
    const auto& originalUnit = newest->unit;
    const auto compatible = [&](const FavoriteHistoryEntry& record) {
        return isSample(record) && record.unit == originalUnit && record.value->index() == valueType;
    };
    const auto previous = std::find_if(reverseEnd, records.crend(), [](const FavoriteHistoryEntry& record) {
        return record.kind != FavoriteHistoryKind::StatisticsReset;
    });
    const auto* predecessor = previous != records.crend() && compatible(*previous) ? &*previous : nullptr;
    const bool displayBytes = std::holds_alternative<MemoryBytes>(*newest->value)
        || (std::holds_alternative<quint64>(*newest->value) && originalUnit == u"B");
    const auto divisor = displayBytes ? scaleDisplayDivisor(u"B", memoryUnit) : 1.0L;
    geometry.unit = displayBytes ? scaleDisplayUnit(u"B", memoryUnit) : originalUnit;

    using Duration = std::chrono::duration<long double>;
    const auto windowSeconds = Duration(windowDuration).count();
    const auto normalizedTime = [cutoff, windowSeconds](FavoriteSampleHistory::Clock::time_point at) {
        return static_cast<qreal>(Duration(at - cutoff).count() / windowSeconds);
    };

    auto lowest = std::numeric_limits<long double>::infinity();
    auto highest = -lowest;
    QList<QList<PlotSample>> segments;
    bool startsSegment = true;
    for (auto it = first; it != end; ++it) {
        const auto& record = *it;
        if (record.kind == FavoriteHistoryKind::StatisticsReset) {
            geometry.resetPositions.append(normalizedTime(record.time));
            continue;
        }
        if (!compatible(record)) {
            predecessor = nullptr;
            startsSegment = true;
            continue;
        }
        const auto value = numericValue(*record.value);
        if (startsSegment) {
            segments.append(QList<PlotSample>{});
            startsSegment = false;
            if (predecessor && record.time > cutoff) {
                const auto ratio = Duration(cutoff - predecessor->time) / Duration(record.time - predecessor->time);
                const auto intersection = std::lerp(numericValue(*predecessor->value), value, ratio);
                lowest = highest = intersection;
                segments.last().append({0, intersection, -1});
            }
            predecessor = nullptr;
        }
        lowest = std::min(lowest, value);
        highest = std::max(highest, value);
        segments.last().append({normalizedTime(record.time), value, it - records.cbegin()});
    }
    if (sensorRange && sensorRange->unit == originalUnit && sensorRange->normalize(sensorRange->minimum)
        && sensorRange->minimum / divisor < sensorRange->maximum / divisor) {
        geometry.fixedRange = true;
        geometry.minimum = sensorRange->minimum / divisor;
        geometry.maximum = sensorRange->maximum / divisor;
        if (maximumYTicks == 1) {
            geometry.yTicks.append(std::midpoint(geometry.minimum, geometry.maximum));
        } else if (maximumYTicks >= 2) {
            geometry.yTicks.append(geometry.minimum);
            const auto desired = (geometry.maximum - geometry.minimum) / (maximumYTicks - 1);
            if (std::isfinite(desired) && desired > 0) {
                const auto step = niceStep(desired);
                const auto firstTick = std::ceil(geometry.minimum / step) * step;
                for (int i = 0; i < maximumYTicks && geometry.yTicks.size() < maximumYTicks - 1; ++i) {
                    const auto tick = firstTick + i * step;
                    if (tick - geometry.yTicks.last() >= desired / 2 && geometry.maximum - tick >= desired / 2
                        && tick > geometry.yTicks.last() && tick < geometry.maximum) {
                        geometry.yTicks.append(tick);
                    }
                }
            }
            geometry.yTicks.append(geometry.maximum);
        }
    } else {
        sensorRange.reset();
        prepareAxis(geometry, lowest, highest, divisor, maximumYTicks);
    }
    geometry.segments.reserve(segments.size());
    for (const auto& segment : std::as_const(segments)) {
        geometry.segments.append(verticesFor(segment, plotPixelWidth, geometry, lowest, divisor, sensorRange));
    }
    return geometry;
}
}
