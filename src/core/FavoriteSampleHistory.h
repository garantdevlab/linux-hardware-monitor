#pragma once

#include "core/AcceptedSensorReading.h"
#include "core/FavoriteSensors.h"

#include <deque>

namespace lhm {
enum class FavoriteHistoryKind { Sample, Gap, StatisticsReset };

// The unsigned integer alternative comes from a numeric StorageValue.
using FavoriteHistoryValue = std::variant<double, MemoryBytes, quint64>;

struct FavoriteHistoryEntry {
    FavoriteHistoryKind kind;
    std::chrono::steady_clock::time_point time;
    QDateTime receivedAt = {};
    std::optional<FavoriteHistoryValue> value = std::nullopt;
    QString unit = {};
};

// Owned and consumed on the model's thread. No model or display-role reads.
class FavoriteSampleHistory final {
public:
    using Clock = std::chrono::steady_clock;
    inline static constexpr auto retention = std::chrono::minutes(10);
    inline static constexpr std::size_t recordLimit = 2048;

    FavoriteSampleHistory() = default;

    void setFavorites(const FavoriteSensors& favorites);
    void observe(const QList<AcceptedSensorReading>& readings, Clock::time_point now = Clock::now());
    void resetStatistics(Clock::time_point at);
    // Age eviction follows the reader's window. This revision tracks new or replaced entries.
    [[nodiscard]] quint64 revision(const SensorId& id) const;
    [[nodiscard]] QList<FavoriteHistoryEntry> records(const SensorId& id, Clock::time_point now = Clock::now()) const;
    // May include the single expired sample needed to clip a continuous chart at the left edge.
    [[nodiscard]] QList<FavoriteHistoryEntry> recordsForChart(const SensorId& id, Clock::time_point now) const;
    // Restrict the snapshot, while keeping the full history available for a later wider chart.
    [[nodiscard]] QList<FavoriteHistoryEntry> recordsForChart(const SensorId& id, Clock::time_point now,
                                                              std::chrono::minutes window) const;

private:
    Q_DISABLE_COPY_MOVE(FavoriteSampleHistory)

    struct Series {
        // Age-based eviction is also done on read, even if the source went idle.
        mutable std::deque<FavoriteHistoryEntry> entries;
        mutable std::optional<FavoriteHistoryEntry> clipPredecessor;
        std::optional<Clock::time_point> lastSample;
        std::optional<Clock::time_point> pendingGap;
        quint64 generation = 0;
        quint64 revision = 0;
        QString unit;
        std::size_t valueType = 0;
    };

    static void prune(const Series& series, Clock::time_point cutoff);
    static void insert(Series& series, FavoriteHistoryEntry entry);
    static void markGap(Series& series, Clock::time_point at);
    static void closeGap(Series& series, Clock::time_point at);
    [[nodiscard]] QList<FavoriteHistoryEntry> snapshot(const SensorId& id, Clock::time_point now,
                                                       std::chrono::minutes window, bool includePredecessor) const;

    QHash<SensorId, Series> m_series;
};
}
