#pragma once

#include "core/SensorTypes.h"
#include "sensors/TelemetryContracts.h"

#include <QHash>
#include <QList>
#include <chrono>

namespace lhm {
struct SensorDiscovery;
struct SensorReadingBatch;
struct SensorSourceError;
struct SensorSourceStateChange;
enum class SensorOperation;

class MonitoringStatus {
public:
    enum class State { Discovering, Waiting, Active, Degraded, NoSensors, CatalogOnly, Error, Stopped };
    struct ChannelSnapshot {
        SensorId id;
        QString name;
        LocalizedText localizedName;
        QString component;
        std::optional<int> logicalCpu;
        bool fresh = false;
        bool staticReading = false;
        bool cachedSnapshot = false;
        std::optional<SensorStatus> status;
        AvailabilityReason reason = AvailabilityReason::Waiting;
        QString unit;
        std::optional<SensorReading> lastReading;

        [[nodiscard]] bool affectsStatus() const;
        [[nodiscard]] QString displayName() const;
    };
    struct SourceSnapshot {
        QString id;
        State state;
        qsizetype detected;
        int available;
        std::optional<SensorOperation> failedOperation;
        LocalizedText diagnostic;
        QList<ChannelSnapshot> channels;
        std::optional<telemetry::SourceObservation> telemetry = std::nullopt;
    };

    bool applyState(const SensorSourceStateChange& change);
    void discover(const SensorDiscovery& discovery);
    void applyBatch(const SensorReadingBatch& batch);
    void applyError(const SensorSourceError& error);

    [[nodiscard]] QString summary(std::chrono::milliseconds interval, bool connectionFailed) const;
    [[nodiscard]] QString details() const;
    [[nodiscard]] QList<SourceSnapshot> snapshot() const;
    [[nodiscard]] static QString reasonCode(AvailabilityReason reason);
    [[nodiscard]] static bool sourceLevel(AvailabilityReason reason);

private:
    struct Channel : ChannelSnapshot {
        quint64 lastSequence = 0;
        void setReading(const SensorReading& reading);
    };
    struct Source {
        quint64 generation = 0;
        quint64 lastSequence = 0;
        State state = State::Discovering;
        QHash<SensorId, Channel> channels;
        int availableCount = 0;
        bool hasCatalogEntries = false;
        QString error;
        std::optional<SensorOperation> failedOperation;
        LocalizedText diagnostic;
        std::optional<telemetry::SourceObservation> telemetry;
        std::optional<telemetry::RenoirQ0Snapshot> firstQ0InGeneration;

        bool clearAvailability(AvailabilityReason reason, quint64 sequence = 0);
        void updateAvailabilityState();
    };

    [[nodiscard]] static QString stateText(State state);
    void noteSuccess(const SensorReading& reading);

    QHash<QString, Source> m_sources;
    QDateTime m_lastSuccess;
    std::optional<std::chrono::steady_clock::time_point> m_lastSuccessSampledAt;
};
}
