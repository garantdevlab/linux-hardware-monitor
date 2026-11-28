#pragma once

#include "core/SensorTypes.h"

#include <algorithm>
#include <cmath>

namespace lhm {
class SensorStatistics {
public:
    struct MemoryVolumes {
        quint64 minimum;
        quint64 maximum;
        long double average;
    };

    bool add(const SensorReading& reading)
    {
        if (!reading.isFresh()) {
            return false;
        }
        if (const auto bytes = reading.memoryBytes()) {
            if (beginPeriod(reading.unit, reading.receivedAt, true)) {
                m_memory = MemoryAccumulator{*bytes, *bytes, *bytes, 0};
            } else {
                m_memory->minimum = std::min(m_memory->minimum, *bytes);
                m_memory->maximum = std::max(m_memory->maximum, *bytes);
                // A pair of 64-bit words holds the exact sum for any 64-bit sample count.
                const auto next = m_memory->sumLow + *bytes;
                m_memory->sumHigh += next < m_memory->sumLow;
                m_memory->sumLow = next;
            }
            ++m_count;
            return true;
        }
        return reading.value && add(*reading.value, reading.unit, reading.receivedAt);
    }

    bool add(double value, const QString& unit, const QDateTime& receivedAt)
    {
        if (!std::isfinite(value)) {
            return false;
        }
        if (beginPeriod(unit, receivedAt, false)) {
            m_memory.reset();
            m_minimum = m_maximum = value;
            m_sum = std::frexp(static_cast<long double>(value), &m_scaleExponent);
            m_correction = 0;
        } else {
            m_minimum = std::min(m_minimum, value);
            m_maximum = std::max(m_maximum, value);
            accumulate(value);
        }
        ++m_count;
        return true;
    }

    [[nodiscard]] std::optional<MemoryVolumes> memoryVolumes() const
    {
        if (!m_memory) {
            return std::nullopt;
        }
        const auto sum = std::ldexp(static_cast<long double>(m_memory->sumHigh), 64)
            + static_cast<long double>(m_memory->sumLow);
        const auto average = std::clamp(sum / static_cast<long double>(m_count),
            static_cast<long double>(m_memory->minimum), static_cast<long double>(m_memory->maximum));
        return MemoryVolumes{m_memory->minimum, m_memory->maximum, average};
    }

    // Use memoryVolumes() when the integer extrema must remain exact.
    [[nodiscard]] double minimum() const { return m_memory ? static_cast<double>(m_memory->minimum) : m_minimum; }
    [[nodiscard]] double maximum() const { return m_memory ? static_cast<double>(m_memory->maximum) : m_maximum; }
    [[nodiscard]] double average() const
    {
        if (const auto memory = memoryVolumes()) {
            return static_cast<double>(memory->average);
        }
        if (m_count == 0) {
            return 0;
        }
        const auto mean = (m_sum + m_correction) / static_cast<long double>(m_count);
        return std::clamp(static_cast<double>(std::scalbn(mean, m_scaleExponent)), m_minimum, m_maximum);
    }
    [[nodiscard]] quint64 count() const { return m_count; }
    [[nodiscard]] const QString& unit() const { return m_unit; }
    [[nodiscard]] const QDateTime& startedAt() const { return m_startedAt; }

private:
    struct MemoryAccumulator {
        quint64 minimum;
        quint64 maximum;
        quint64 sumLow;
        quint64 sumHigh;
    };

    bool beginPeriod(const QString& unit, const QDateTime& receivedAt, bool memory)
    {
        if (m_count != 0 && m_unit == unit && m_memory.has_value() == memory) {
            return false;
        }
        m_count = 0;
        m_unit = unit;
        m_startedAt = receivedAt.isValid() ? receivedAt : QDateTime::currentDateTimeUtc();
        return true;
    }

    void accumulate(double value)
    {
        if (value == 0.0) {
            return;
        }
        // Scale by a power of two to bound the sum even for values near DBL_MAX.
        int exponent = 0;
        const auto mantissa = std::frexp(static_cast<long double>(value), &exponent);
        if (exponent > m_scaleExponent) {
            m_sum = std::scalbn(m_sum, m_scaleExponent - exponent);
            m_correction = std::scalbn(m_correction, m_scaleExponent - exponent);
            m_scaleExponent = exponent;
        }
        const auto scaled = std::scalbn(mantissa, exponent - m_scaleExponent);
        const auto next = m_sum + scaled;
        // Neumaier compensation retains a small term when larger terms cancel.
        m_correction += std::abs(m_sum) >= std::abs(scaled)
            ? (m_sum - next) + scaled : (scaled - next) + m_sum;
        m_sum = next;
    }

    double m_minimum = 0;
    double m_maximum = 0;
    long double m_sum = 0;
    long double m_correction = 0;
    int m_scaleExponent = 0;
    std::optional<MemoryAccumulator> m_memory;
    quint64 m_count = 0;
    QString m_unit;
    QDateTime m_startedAt;
};
}
