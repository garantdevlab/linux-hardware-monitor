#pragma once

#include "core/ApplicationSettings.h"
#include "sensors/ISensorSource.h"

#include <QHash>
#include <QObject>
#include <QTimer>
#include <memory>
#include <optional>

namespace lhm {
enum class PollIntervalPolicy { Source, Main, Slow };
enum class SensorOperation { Discover, Read };
enum class SensorSourceState { Discovering, Polling, Error, Stopped, Removed, Disabled };

struct SensorSourceRun {
    QString id;
    quint64 generation = 0;
};

struct SensorDiscovery {
    SensorSourceRun source;
    QList<SensorMetadata> sensors;
    LocalizedText diagnostic = {};
    bool preserveReadings = false; // Only experimental visibility changed.
    quint64 experimentalGeneration = 0;
};

struct SensorReadingBatch {
    SensorSourceRun source;
    QList<SensorSample> samples;
    quint64 sequence = 0; // Assigned before publication, including freshness expiry.
    std::optional<telemetry::SourceObservation> telemetry = std::nullopt;
    quint64 experimentalGeneration = 0;
};

struct SensorSourceError {
    SensorSourceRun source;
    SensorOperation operation;
    QString message;
    quint64 sequence = 0;
};

struct SensorSourceStateChange {
    SensorSourceRun source;
    SensorSourceState state;
};

struct SensorEligibilityStatus {
    QString sourceId;
    std::optional<SensorId> id;
    telemetry::SensorEligibility eligibility;
    bool enabled; // The user's mode, independent of the qualification checks.
    bool sourceAvailable; // A current, fresh value has been received.
};

// Public operations and signals belong to the manager's owning thread.
// Worker results cross that boundary through one queued delivery per source ID.
class SensorSourceManager final : public QObject {
    Q_OBJECT

public:
    explicit SensorSourceManager(QObject* parent = nullptr);
    ~SensorSourceManager() override;

    bool registerSource(std::unique_ptr<ISensorSource> source,
                        PollIntervalPolicy policy = PollIntervalPolicy::Source,
                        telemetry::SensorEligibility eligibility = {});
    bool removeSource(const QString& id);
    // Pausing invalidates the current run and its queued deliveries.
    void setSourcePaused(const QString& id, bool paused);
    void start();
    void stop();
    // Initial catalogs and rate-counter pairs have reached the owning model thread.
    [[nodiscard]] bool initialSamplingComplete() const { return m_running && m_initialSamplingComplete; }
    // Use after stop() when an exiting process must allow a specific worker to finish suspend().
    [[nodiscard]] bool waitForSuspended(const QString& id, std::chrono::milliseconds timeout) const;
    bool applySettings(const ApplicationSettings& settings);
    bool setInterval(const QString& id, std::chrono::milliseconds interval);
    [[nodiscard]] std::optional<std::chrono::milliseconds> interval(const QString& id) const;
    // Consumers that enqueue their own delivery should recheck the run before applying it.
    [[nodiscard]] bool isCurrent(const SensorSourceRun& run) const;
    [[nodiscard]] bool isCurrent(const SensorDiscovery& discovery) const;
    [[nodiscard]] QList<SensorEligibilityStatus> experimentalSensorStatuses() const;

signals:
    void initialSamplingCompleted();
    void sensorsDiscovered(const lhm::SensorDiscovery& discovery);
    void readingsReady(const lhm::SensorReadingBatch& batch);
    void readingsExpired(const lhm::SensorReadingBatch& batch);
    void sourceError(const lhm::SensorSourceError& error);
    void sourceStateChanged(const lhm::SensorSourceStateChange& change);

private:
    struct Lane;
    struct Worker;

    void checkInitialSamplingComplete();
    void activate(Worker& worker);
    void deactivate(Worker& worker, SensorSourceState state);
    void applyExperimentalMode(bool enabled);
    void changeExperimentalMode(bool enabled);
    void scheduleExpiry();
    void expireReadings();

    QHash<QString, std::shared_ptr<Worker>> m_sources;
    QHash<QString, std::weak_ptr<Lane>> m_lanes;
    MonitoringSettings m_monitoring;
    QTimer m_expiryTimer;
    quint64 m_generation = 0;
    quint64 m_publicationSequence = 0;
    quint64 m_experimentalRevision = 0;
    std::chrono::steady_clock::time_point m_experimentalEnabledAt;
    bool m_experimentalEnabled = false;
    bool m_applyingExperimentalMode = false;
    std::optional<bool> m_pendingExperimentalMode;
    bool m_running = false;
    bool m_initialSamplingComplete = false;
};
}

Q_DECLARE_METATYPE(lhm::SensorDiscovery)
Q_DECLARE_METATYPE(lhm::SensorReadingBatch)
Q_DECLARE_METATYPE(lhm::SensorSourceError)
Q_DECLARE_METATYPE(lhm::SensorSourceStateChange)
