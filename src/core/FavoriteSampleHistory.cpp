#include "core/FavoriteSampleHistory.h"

#include <QSet>
#include <algorithm>
#include <iterator>
#include <utility>

namespace {
std::optional<lhm::FavoriteHistoryValue> numericValue(const lhm::SensorReading& reading)
{
    if (const auto bytes = reading.memoryBytes()) {
        return lhm::MemoryBytes{*bytes};
    }
    if (reading.value) {
        return *reading.value;
    }
    if (const auto* storage = reading.storageValue()) {
        if (const auto* value = std::get_if<quint64>(&storage->value)) {
            return *value;
        }
    }
    return std::nullopt;
}
}

namespace lhm {
void FavoriteSampleHistory::setFavorites(const FavoriteSensors& favorites)
{
    QSet<SensorId> selected;
    for (const auto& favorite : favorites) {
        if (selected.size() >= favoriteSensorLimit) {
            break;
        }
        if (validUserSensorId(favorite.id)) {
            selected.insert(favorite.id);
        }
    }
    for (auto it = m_series.begin(); it != m_series.end();) {
        if (selected.contains(it.key())) {
            ++it;
        } else {
            it = m_series.erase(it);
        }
    }
    for (const auto& id : selected) {
        if (!m_series.contains(id)) {
            m_series.insert(id, Series{});
        }
    }
}

void FavoriteSampleHistory::observe(const QList<AcceptedSensorReading>& readings, Clock::time_point now)
{
    const auto cutoff = now - retention;
    for (const auto& series : std::as_const(m_series)) {
        prune(series, cutoff);
    }
    for (const auto& event : readings) {
        auto series = m_series.find(event.id);
        if (series == m_series.end()) {
            continue;
        }
        if (series->lastSample && series->generation != event.generation) {
            markGap(*series, now);
        }

        const auto& reading = event.reading;
        if (event.kind != AcceptedReadingKind::Live || !reading.isFresh() || !reading.sampledAt) {
            markGap(*series, now);
            continue;
        }
        const auto at = *reading.sampledAt;
        if (at < cutoff || at > now
            || (series->lastSample && (at < *series->lastSample
                || (at == *series->lastSample && event.generation == series->generation)))) {
            continue;
        }
        const auto value = numericValue(reading);
        if (!value) {
            markGap(*series, now);
            continue;
        }
        if (series->lastSample && (series->unit != reading.unit || series->valueType != value->index())) {
            markGap(*series, at);
        }

        closeGap(*series, at);
        insert(*series, {FavoriteHistoryKind::Sample, at, reading.receivedAt, value, reading.unit});
        series->lastSample = at;
        series->generation = event.generation;
        series->unit = reading.unit;
        series->valueType = value->index();
    }
}

void FavoriteSampleHistory::resetStatistics(Clock::time_point at)
{
    for (auto& series : m_series) {
        prune(series, at - retention);
        if (!series.entries.empty()) {
            insert(series, {FavoriteHistoryKind::StatisticsReset, at});
        }
    }
}

quint64 FavoriteSampleHistory::revision(const SensorId& id) const
{
    const auto series = m_series.constFind(id);
    return series == m_series.cend() ? 0 : series->revision;
}

QList<FavoriteHistoryEntry> FavoriteSampleHistory::records(const SensorId& id, Clock::time_point now) const
{
    return snapshot(id, now, retention, false);
}

QList<FavoriteHistoryEntry> FavoriteSampleHistory::recordsForChart(const SensorId& id, Clock::time_point now) const
{
    return recordsForChart(id, now, retention);
}

QList<FavoriteHistoryEntry> FavoriteSampleHistory::recordsForChart(const SensorId& id, Clock::time_point now,
                                                                 std::chrono::minutes window) const
{
    return snapshot(id, now, std::clamp(window, std::chrono::minutes(1), retention), true);
}

QList<FavoriteHistoryEntry> FavoriteSampleHistory::snapshot(const SensorId& id, Clock::time_point now,
                                                            std::chrono::minutes window, bool includePredecessor) const
{
    const auto series = m_series.constFind(id);
    if (series == m_series.cend()) {
        return {};
    }
    prune(*series, now - retention);
    const auto& entries = series->entries;
    const auto first = std::ranges::lower_bound(entries, now - window, {}, &FavoriteHistoryEntry::time);
    const auto last = std::ranges::upper_bound(first, entries.end(), now, {}, &FavoriteHistoryEntry::time);
    const FavoriteHistoryEntry* predecessor = nullptr;
    if (includePredecessor && first != last) {
        const auto affectsContinuity = [](const FavoriteHistoryEntry& record) {
            return record.kind != FavoriteHistoryKind::StatisticsReset;
        };
        const auto before = std::ranges::find_if(std::make_reverse_iterator(first), entries.rend(),
                                                 affectsContinuity);
        const auto after = std::ranges::find_if(first, last, affectsContinuity);
        const auto* previous = before != entries.rend() ? &*before
            : series->clipPredecessor ? &*series->clipPredecessor : nullptr;
        if (previous && previous->kind == FavoriteHistoryKind::Sample && previous->value
            && after != last && after->kind == FavoriteHistoryKind::Sample && after->value
            && previous->unit == after->unit && previous->value->index() == after->value->index()) {
            predecessor = previous;
        }
    }
    QList<FavoriteHistoryEntry> result;
    result.reserve(last - first + (predecessor ? 1 : 0));
    if (predecessor) {
        result.append(*predecessor);
    }
    for (auto it = first; it != last; ++it) {
        result.append(*it);
    }
    return result;
}

void FavoriteSampleHistory::prune(const Series& series, Clock::time_point cutoff)
{
    while (!series.entries.empty() && series.entries.front().time < cutoff) {
        auto& record = series.entries.front();
        if (record.kind == FavoriteHistoryKind::Sample) {
            series.clipPredecessor = std::move(record);
        } else if (record.kind == FavoriteHistoryKind::Gap) {
            series.clipPredecessor.reset();
        }
        series.entries.pop_front();
    }
    if (series.clipPredecessor) {
        const auto next = std::ranges::find_if(series.entries, [](const FavoriteHistoryEntry& record) {
            return record.kind != FavoriteHistoryKind::StatisticsReset;
        });
        if (next == series.entries.cend() || next->kind != FavoriteHistoryKind::Sample || !next->value
            || next->unit != series.clipPredecessor->unit || next->value->index() != series.clipPredecessor->value->index()) {
            series.clipPredecessor.reset();
        }
    }
}

void FavoriteSampleHistory::insert(Series& series, FavoriteHistoryEntry entry)
{
    ++series.revision;
    auto& entries = series.entries;
    if (entries.empty() || entries.back().time <= entry.time) {
        entries.push_back(std::move(entry));
    } else {
        const auto position = std::ranges::upper_bound(entries, entry.time, {}, &FavoriteHistoryEntry::time);
        entries.insert(position, std::move(entry));
    }
    if (entries.size() > recordLimit) {
        entries.pop_front();
    }
    if (entries.size() == recordLimit) {
        series.clipPredecessor.reset();
    }
}

void FavoriteSampleHistory::markGap(Series& series, Clock::time_point at)
{
    if (!series.entries.empty() && !series.pendingGap) {
        insert(series, {FavoriteHistoryKind::Gap, at});
        series.pendingGap = at;
    }
}

void FavoriteSampleHistory::closeGap(Series& series, Clock::time_point at)
{
    const auto observedGap = std::exchange(series.pendingGap, std::nullopt);
    if (!observedGap || *observedGap <= at) {
        return;
    }
    // A resumed sample may already have been in transit when the gap was
    // observed. Keep its true timestamp, with the marker before the sample.
    auto& entries = series.entries;
    const auto marker = std::find_if(entries.rbegin(), entries.rend(), [observedGap](const FavoriteHistoryEntry& entry) {
        return entry.kind == FavoriteHistoryKind::Gap && entry.time == *observedGap;
    });
    if (marker != entries.rend()) {
        entries.erase(std::prev(marker.base()));
        insert(series, {FavoriteHistoryKind::Gap, at});
    }
}
}
