#include "sensors/RenoirQ0Snapshot.h"

#include "sensors/HardwareProfileRegistry.h"

#include <algorithm>
#include <limits>

namespace lhm::telemetry {
namespace {
template<class T>
std::optional<T> decimal(const QByteArray& text)
{
    if (text.isEmpty() || !std::ranges::all_of(text, [](char ch) { return ch >= '0' && ch <= '9'; }))
        return std::nullopt;
    bool valid = false;
    const auto value = text.toULongLong(&valid, 10);
    return valid && value <= std::numeric_limits<T>::max()
        ? std::optional{static_cast<T>(value)} : std::nullopt;
}
}

std::optional<double> RenoirStapmWords::currentWatts() const
{
    if (currentLimit == 0 || currentLimit == std::numeric_limits<quint16>::max())
        return std::nullopt;
    return currentLimit;
}

RenoirStapmObservation inspectRenoirStapm(const QByteArray& bytes, const RenoirQ0Snapshot& tdc)
{
    using enum RenoirQ0State;
    if (!bytes.endsWith('\n') || bytes.indexOf('\n') != bytes.size() - 1)
        return {Invalid};
    const auto tokens = bytes.first(bytes.size() - 1).split(' ');
    const auto version = decimal<quint32>(tokens.first());
    if (!version)
        return {Invalid};
    if (*version != 1)
        return {UnsupportedAbi};
    if (tokens.size() != 7)
        return {Invalid};
    const auto current = decimal<quint16>(tokens.at(5));
    const auto original = decimal<quint16>(tokens.at(6));
    if (!current || !original)
        return {Invalid};
    if (decimal<quint64>(tokens.at(1)) != tdc.generation || decimal<quint64>(tokens.at(2)) != tdc.sequence
        || decimal<quint64>(tokens.at(3)) != tdc.monotonicNs || decimal<quint64>(tokens.at(4)) != tdc.gpuMetricsBoottimeNs)
        return {ProjectionMismatch};
    return {Fresh, RenoirStapmWords{*version, *current, *original}};
}

RenoirQ0Observation RenoirQ0Reader::invalidate(RenoirQ0State state,
                                                std::optional<RenoirQ0Snapshot> snapshot)
{
    m_repeatAllowed = false;
    return {state, snapshot};
}

void RenoirQ0Reader::requireNewGeneration()
{
    m_repeatAllowed = false;
    m_waitForGeneration = m_previous.has_value();
}

RenoirQ0Observation RenoirQ0Reader::inspect(const QByteArray& bytes, quint64 monotonicNow,
                                          std::optional<quint64> gpuMetricsClock)
{
    using enum RenoirQ0State;
    if (!bytes.endsWith('\n') || bytes.indexOf('\n') != bytes.size() - 1)
        return invalidate(Invalid);
    const auto tokens = bytes.first(bytes.size() - 1).split(' ');
    const auto version = decimal<quint32>(tokens.first());
    if (!version)
        return invalidate(Invalid);
    if (*version != 1)
        return invalidate(UnsupportedAbi);
    if (tokens.size() != 7)
        return invalidate(Invalid);

    const auto generation = decimal<quint64>(tokens.at(1));
    const auto sequence = decimal<quint64>(tokens.at(2));
    const auto monotonic = decimal<quint64>(tokens.at(3));
    const auto boottime = decimal<quint64>(tokens.at(4));
    const auto vddTdc = decimal<quint16>(tokens.at(5));
    const auto socTdc = decimal<quint16>(tokens.at(6));
    if (!generation.value_or(0) || !sequence.value_or(0) || !monotonic.value_or(0) || !boottime.value_or(0)
        || !vddTdc || !socTdc || *monotonic > monotonicNow || *boottime < *generation) {
        return invalidate(Invalid);
    }
    const RenoirQ0Snapshot snapshot{*version, renoirQ0Profile().smcVersion, *generation, *sequence,
        *monotonic, *boottime, *vddTdc, *socTdc};
    constexpr auto maxAge = std::chrono::duration_cast<std::chrono::nanoseconds>(renoirQ0MaxAge).count();
    if (monotonicNow - snapshot.monotonicNs >= static_cast<quint64>(maxAge))
        return invalidate(Stale, snapshot);
    if (snapshot.gpuMetricsBoottimeNs != gpuMetricsClock)
        return invalidate(ProjectionMismatch, snapshot);

    if (m_previous) {
        const bool sameSession = snapshot.generation == m_previous->generation;
        if (m_waitForGeneration && sameSession)
            return invalidate(SessionChanged, snapshot);
        if (sameSession && snapshot.sequence == m_previous->sequence) {
            if (snapshot != *m_previous)
                return invalidate(Invalid, snapshot);
            return {m_repeatAllowed ? Duplicate : WaitingForFresh, snapshot};
        }
        if (snapshot.generation < m_previous->generation || snapshot.monotonicNs <= m_previous->monotonicNs
            || snapshot.gpuMetricsBoottimeNs <= m_previous->gpuMetricsBoottimeNs
            || (sameSession && snapshot.sequence < m_previous->sequence)) {
            return invalidate(Invalid, snapshot);
        }
    }
    m_previous = snapshot;
    m_repeatAllowed = true;
    m_waitForGeneration = false;
    return {Fresh, snapshot};
}
}
