#include "sensors/SensorSourceManager.h"

#include <QPointer>
#include <QSet>
#include <QThread>
#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <iterator>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <variant>

namespace lhm {
namespace {
using Interval = std::chrono::milliseconds;
using Clock = std::chrono::steady_clock;
struct ReadResult {
    SensorReadingBatch batch;
    std::optional<SensorDiscovery> discovery;
};
using Result = std::variant<SensorDiscovery, ReadResult, SensorSourceError>;
constexpr int freshnessIntervals = 3;

void clearDriverFlags(SensorReading& reading)
{
    reading.hardwareAlarms.clear();
    reading.hardwareFaults.clear();
}

bool validInterval(Interval interval)
{
    return interval.count() > 0 && interval.count() <= std::numeric_limits<int>::max();
}

void markExpired(SensorReading& reading)
{
    reading.status = SensorStatus::Stale;
    if (reading.discardValueWhenStale) {
        reading.status = SensorStatus::Unavailable;
        reading.availabilityReason = AvailabilityReason::Stale;
        reading.value.reset();
        reading.raw.reset();
        reading.receivedAt = {};
    }
}

Interval configuredInterval(PollIntervalPolicy policy, const MonitoringSettings& settings, Interval requested)
{
    switch (policy) {
    case PollIntervalPolicy::Main:
        return settings.mainInterval;
    case PollIntervalPolicy::Slow:
        return settings.slowInterval;
    case PollIntervalPolicy::Source:
        return requested;
    }
    return requested;
}

template<typename Sensor>
void validateSource(const QList<Sensor>& sensors, const QString& id)
{
    if (std::ranges::any_of(sensors, [&](const Sensor& sensor) { return sensor.id.source != id; })) {
        throw std::runtime_error(QT_TRANSLATE_NOOP("SensorDiagnostics", "SensorId belongs to a different source"));
    }
}

Result poll(ISensorSource& source, const SensorSourceRun& run, SensorOperation operation, bool experimentalEnabled)
{
    try {
        if (operation == SensorOperation::Discover) {
            auto sensors = source.discover();
            validateSource(sensors, run.id);
            return SensorDiscovery{run, std::move(sensors), source.diagnostic()};
        }
        auto samples = source.readForMode(experimentalEnabled);
        validateSource(samples, run.id);
        ReadResult result{{run, std::move(samples), 0, source.telemetryObservation()}, std::nullopt};
        if (auto catalog = source.takeUpdatedCatalog()) {
            validateSource(*catalog, run.id);
            result.discovery = SensorDiscovery{run, std::move(*catalog), source.diagnostic()};
        }
        return result;
    } catch (const std::exception& error) {
        return SensorSourceError{run, operation, QString::fromUtf8(error.what())};
    } catch (...) {
        return SensorSourceError{run, operation, QString::fromLatin1(QT_TRANSLATE_NOOP("SensorDiagnostics", "Unknown sensor source exception"))};
    }
}
}

struct SensorSourceManager::Lane {
    std::mutex mutex;
    std::condition_variable changed;
    bool occupied = false;
    bool deliveryPending = false;
};

struct SensorSourceManager::Worker {
    Worker(QString id, std::shared_ptr<Lane> lane, SensorSourceManager* target,
           PollIntervalPolicy policy, Interval interval, telemetry::SensorEligibility eligibility,
           quint64 experimentalRevision, bool experimentalEnabled)
        : lane(std::move(lane)), source{std::move(id), 0}, policy(policy), eligibility(eligibility),
          target(target), interval(interval), experimentalRevision(experimentalRevision), experimentalEnabled(experimentalEnabled)
    {
    }

    static void run(std::shared_ptr<Worker> worker, std::unique_ptr<ISensorSource> backend);
    void deliver(SensorSourceManager& manager, const SensorSourceRun& run, Result& result,
                 Clock::time_point completedAt, quint64 experimentalRevision);
    void rememberCatalog(SensorDiscovery discovery);
    void publishCatalog(SensorSourceManager& manager, bool preserveReadings) const;
    void retire()
    {
        std::lock_guard lock(lane->mutex);
        target = nullptr;
        lane->changed.notify_all();
    }

    const std::shared_ptr<Lane> lane;
    // Control and publication on the owner thread only.
    SensorSourceRun source;
    PollIntervalPolicy policy;
    const telemetry::SensorEligibility eligibility;
    SensorSourceState state = SensorSourceState::Stopped;
    bool paused = false;
    QHash<SensorId, SensorReading> expiring;
    std::optional<SensorDiscovery> catalog;
    // Remember restricted IDs even after a catalog drops them. Later samples
    // for those IDs must still pass the experimental publication checks.
    QSet<SensorId> restrictedSensors;
    QSet<SensorId> qualifiedExperimental;
    QSet<SensorId> experimentalSnapshots;
    QSet<SensorId> visibleExperimental;
    // Guarded by lane->mutex, including access to the queued invocation's context.
    SensorSourceManager* target;
    Interval interval;
    quint64 activeGeneration = 0;
    quint64 experimentalRevision = 0;
    bool experimentalEnabled = false;
    bool suspended = true;
    int initialReads = 0;
};

void SensorSourceManager::Worker::run(std::shared_ptr<Worker> worker, std::unique_ptr<ISensorSource> backend)
{
    auto& lane = *worker->lane;
    const QString id = worker->source.id; // The ID is immutable throughout registration.
    bool ownsLane = false;
    bool discovered = false;
    quint64 generation = 0;
    std::optional<Clock::time_point> lastStart;
    std::unique_lock lock(lane.mutex);
    while (worker->target) {
        if (generation != 0 && generation != worker->activeGeneration) {
            generation = 0;
            discovered = false;
            lastStart.reset();
            lock.unlock();
            backend->suspend();
            lock.lock();
            worker->suspended = true;
            lane.changed.notify_all();
            continue;
        }
        if (worker->activeGeneration == 0 || lane.deliveryPending || (!ownsLane && lane.occupied)) {
            lane.changed.wait(lock);
            continue;
        }
        ownsLane = lane.occupied = true;
        if (generation == 0) {
            generation = worker->activeGeneration;
            worker->suspended = false;
        }
        const auto now = Clock::now();
        if (lastStart && now < *lastStart + worker->interval) {
            lane.changed.wait_until(lock, *lastStart + worker->interval);
            continue;
        }

        const SensorSourceRun run{id, generation};
        const auto experimentalRevision = worker->experimentalRevision;
        const auto experimentalEnabled = worker->experimentalEnabled;
        const auto operation = discovered ? SensorOperation::Read : SensorOperation::Discover;
        lock.unlock();
        auto result = poll(*backend, run, operation, experimentalEnabled);
        const auto completedAt = Clock::now();
        lock.lock();
        if (!worker->target || worker->activeGeneration != generation) {
            continue;
        }
        lastStart = now;
        if (std::holds_alternative<SensorDiscovery>(result)) {
            discovered = true;
            lastStart.reset(); // Read immediately after the discovery has been delivered.
        }

        auto* const target = worker->target;
        lane.deliveryPending = QMetaObject::invokeMethod(target,
            [target, worker, run, result = std::move(result), completedAt, experimentalRevision]() mutable {
                worker->deliver(*target, run, result, completedAt, experimentalRevision);
                std::lock_guard delivered(worker->lane->mutex);
                worker->lane->deliveryPending = false;
                worker->lane->changed.notify_all();
            }, Qt::QueuedConnection);
    }

    // A replacement with this ID can enter the lane after the old backend has been destroyed.
    lock.unlock();
    backend.reset();
    if (ownsLane) {
        lock.lock();
        lane.occupied = false;
        lane.changed.notify_all();
    }
}

void SensorSourceManager::Worker::rememberCatalog(SensorDiscovery discovery)
{
    using enum telemetry::SensorQualification;
    qualifiedExperimental.clear();
    experimentalSnapshots.clear();
    for (auto& sensor : discovery.sensors) {
        if (sensor.eligibility.qualification == Standard && eligibility.qualification != Standard) {
            sensor.eligibility = eligibility;
        }
        if (sensor.eligibility.permitsPolling(false)) {
            restrictedSensors.remove(sensor.id);
        } else {
            restrictedSensors.insert(sensor.id);
            if (sensor.eligibility.permitsPolling(true)) {
                qualifiedExperimental.insert(sensor.id);
                if (sensor.cachedSnapshot)
                    experimentalSnapshots.insert(sensor.id);
            }
        }
    }
    visibleExperimental.intersect(qualifiedExperimental);
    catalog = std::move(discovery);
}

void SensorSourceManager::Worker::publishCatalog(SensorSourceManager& manager, bool preserveReadings) const
{
    auto discovery = *catalog;
    discovery.preserveReadings = preserveReadings;
    discovery.experimentalGeneration = std::max(source.generation, manager.m_experimentalRevision);
    discovery.sensors.removeIf([this](const SensorMetadata& sensor) {
        return !sensor.eligibility.permitsPolling(false) && !visibleExperimental.contains(sensor.id);
    });
    emit manager.sensorsDiscovered(discovery);
}

void SensorSourceManager::Worker::deliver(SensorSourceManager& manager, const SensorSourceRun& run,
                                          Result& result, Clock::time_point completedAt,
                                          quint64 sampledExperimentalRevision)
{
    if (!manager.isCurrent(run)) {
        return;
    }
    const auto next = std::holds_alternative<SensorSourceError>(result)
        ? SensorSourceState::Error : SensorSourceState::Polling;
    const QPointer<SensorSourceManager> alive(&manager);
    if (state != next) {
        state = next;
        emit manager.sourceStateChanged({run, state});
    }
    if (!alive || !manager.isCurrent(run)) {
        return; // A state observer may have stopped or removed the source.
    }
    const bool publishExperimental = manager.m_experimentalEnabled
        && sampledExperimentalRevision == manager.m_experimentalRevision;
    const auto updateCatalog = [&](SensorDiscovery discovery) {
        rememberCatalog(std::move(discovery));
        if (publishExperimental) {
            for (const auto& sensor : catalog->sensors) {
                if (qualifiedExperimental.contains(sensor.id)
                    && sensor.staticReading && sensor.staticReading->isFresh() && !sensor.cachedSnapshot
                    && sensor.staticReading->sampledAt.value_or(completedAt) >= manager.m_experimentalEnabledAt) {
                    visibleExperimental.insert(sensor.id);
                }
            }
        }
    };
    if (auto* discovery = std::get_if<SensorDiscovery>(&result)) {
        updateCatalog(std::move(*discovery));
        publishCatalog(manager, false);
    } else if (auto* update = std::get_if<ReadResult>(&result)) {
        if (update->discovery) {
            expiring.clear();
            updateCatalog(std::move(*update->discovery));
        }
        auto* batch = &update->batch;
        const auto cutoff = Clock::now() - freshnessIntervals * interval;
        const auto oldVisibleSize = visibleExperimental.size();
        if (!restrictedSensors.isEmpty()) {
            batch->samples.removeIf([&](const SensorSample& sample) {
                return restrictedSensors.contains(sample.id)
                    && (!publishExperimental || !qualifiedExperimental.contains(sample.id));
            });
        }
        for (auto& sample : batch->samples) {
            auto& reading = sample.reading;
            if (reading.status == SensorStatus::Fresh || reading.status == SensorStatus::Stale) {
                if (!reading.value && !reading.raw) {
                    reading.status = SensorStatus::Unavailable;
                    reading.receivedAt = {};
                } else if (reading.value && !std::isfinite(*reading.value)) {
                    reading.status = SensorStatus::Error;
                    reading.value.reset();
                    reading.receivedAt = {};
                }
            }
            if (reading.status != SensorStatus::Fresh) {
                reading.sampledAt.reset();
                expiring.remove(sample.id);
                // A saved measurement may be displayed with its stale status from the first poll.
                if (reading.status == SensorStatus::Stale && reading.receivedAt.isValid()
                    && experimentalSnapshots.contains(sample.id) && completedAt > cutoff
                    && completedAt >= manager.m_experimentalEnabledAt) {
                    visibleExperimental.insert(sample.id);
                }
                if (reading.status == SensorStatus::Stale || completedAt <= cutoff) {
                    clearDriverFlags(reading);
                } else if (hasActiveSensorFlag(reading.hardwareAlarms) || hasActiveSensorFlag(reading.hardwareFaults)) {
                    // The flags were read even when the scalar failed. Age them using
                    // the same timer, without publishing a scalar measurement timestamp.
                    auto cached = reading;
                    cached.sampledAt = completedAt;
                    expiring.insert(sample.id, std::move(cached));
                }
                continue;
            }
            reading.sampledAt = reading.sampledAt.value_or(completedAt);
            const bool experimental = qualifiedExperimental.contains(sample.id);
            if (*reading.sampledAt <= cutoff
                || (experimental && *reading.sampledAt < manager.m_experimentalEnabledAt)) {
                markExpired(reading);
                clearDriverFlags(reading);
                expiring.remove(sample.id);
            } else {
                expiring.insert(sample.id, reading);
                if (experimental && reading.isFresh()) {
                    visibleExperimental.insert(sample.id);
                }
            }
        }
        if (!restrictedSensors.isEmpty()) {
            batch->samples.removeIf([this](const SensorSample& sample) {
                return restrictedSensors.contains(sample.id) && !visibleExperimental.contains(sample.id);
            });
        }
        if (update->discovery || oldVisibleSize != visibleExperimental.size()) {
            publishCatalog(manager, !update->discovery);
            if (!alive || !manager.isCurrent(run)) {
                return;
            }
            if (sampledExperimentalRevision != manager.m_experimentalRevision) {
                batch->samples.removeIf([this](const SensorSample& sample) {
                    return restrictedSensors.contains(sample.id);
                });
            }
        }
        batch->sequence = ++manager.m_publicationSequence;
        batch->experimentalGeneration = std::max(run.generation, sampledExperimentalRevision);
        if (batch->telemetry) {
            batch->telemetry->publishedAtNs =
                std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
        }
        emit manager.readingsReady(*batch);
        if (alive && manager.isCurrent(run))
            initialReads = std::min(initialReads + 1, 2);
    } else {
        expiring.clear();
        auto& error = std::get<SensorSourceError>(result);
        error.sequence = ++manager.m_publicationSequence;
        emit manager.sourceError(error);
    }
    if (alive) {
        manager.scheduleExpiry();
        manager.checkInitialSamplingComplete();
    }
}

SensorSourceManager::SensorSourceManager(QObject* parent)
    : QObject(parent), m_expiryTimer(this)
{
    m_expiryTimer.setSingleShot(true);
    m_expiryTimer.setTimerType(Qt::PreciseTimer);
    connect(&m_expiryTimer, &QTimer::timeout, this, &SensorSourceManager::expireReadings);
}

void SensorSourceManager::scheduleExpiry()
{
    // This deadline only changes the presentation of cached data. Worker waits
    // continue to control all hardware access.
    auto nearest = Clock::time_point::max();
    for (const auto& worker : std::as_const(m_sources)) {
        for (const auto& record : std::as_const(worker->expiring)) {
            nearest = std::min(nearest, *record.sampledAt + freshnessIntervals * worker->interval);
        }
    }
    if (nearest == Clock::time_point::max()) {
        m_expiryTimer.stop();
    } else {
        const auto delay = std::chrono::ceil<Interval>(nearest - Clock::now());
        const auto maxDelay = Interval(std::numeric_limits<int>::max());
        m_expiryTimer.start(std::clamp(delay, Interval::zero(), maxDelay));
    }
}

void SensorSourceManager::expireReadings()
{
    const QPointer<SensorSourceManager> alive(this);
    const auto workers = m_sources.values();
    for (const auto& worker : workers) {
        if (!alive) {
            return;
        }
        if (m_sources.value(worker->source.id) != worker || !isCurrent(worker->source)) {
            continue;
        }
        const auto cutoff = Clock::now() - freshnessIntervals * worker->interval;
        SensorReadingBatch batch{worker->source, {}};
        for (auto it = worker->expiring.begin(); it != worker->expiring.end();) {
            if (*it->sampledAt > cutoff) {
                ++it;
                continue;
            }
            if (it->status == SensorStatus::Fresh) {
                markExpired(it.value());
            } else {
                it->inputFault = false;
            }
            it->sampledAt.reset();
            clearDriverFlags(it.value());
            batch.samples.append({it.key(), std::move(it.value())});
            it = worker->expiring.erase(it);
        }
        if (!batch.samples.isEmpty()) {
            batch.sequence = ++m_publicationSequence;
            batch.experimentalGeneration = std::max(worker->source.generation, m_experimentalRevision);
            emit readingsExpired(batch);
        }
    }
    if (alive) {
        scheduleExpiry();
    }
}

SensorSourceManager::~SensorSourceManager()
{
    for (const auto& worker : std::as_const(m_sources)) {
        worker->retire();
    }
}

bool SensorSourceManager::registerSource(std::unique_ptr<ISensorSource> source, PollIntervalPolicy policy,
                                         telemetry::SensorEligibility eligibility)
{
    Q_ASSERT(QThread::currentThread() == thread());
    if (!source || policy < PollIntervalPolicy::Source || policy > PollIntervalPolicy::Slow) {
        return false;
    }

    QString id;
    Interval requested;
    try {
        id = source->sourceId();
        requested = source->pollInterval();
    } catch (...) {
        return false;
    }
    if (id.trimmed().isEmpty() || m_sources.contains(id) || !validInterval(requested)) {
        return false;
    }

    for (auto it = m_lanes.begin(); it != m_lanes.end();) {
        it = it.value().expired() ? m_lanes.erase(it) : std::next(it);
    }
    auto lane = m_lanes.value(id).lock();
    if (!lane) {
        lane = std::make_shared<Lane>();
        m_lanes.insert(id, lane);
    }
    const auto worker = std::make_shared<Worker>(id, lane, this, policy,
                                                 configuredInterval(policy, m_monitoring, requested),
                                                 eligibility, m_experimentalRevision, m_experimentalEnabled);
    m_sources.insert(id, worker);
    try {
        std::thread(&Worker::run, worker, std::move(source)).detach();
    } catch (const std::system_error&) {
        m_sources.remove(id);
        return false;
    }
    if (m_running && eligibility.permitsPolling(m_experimentalEnabled)) {
        activate(*worker);
        emit sourceStateChanged({worker->source, worker->state});
    }
    return true;
}

bool SensorSourceManager::removeSource(const QString& id)
{
    Q_ASSERT(QThread::currentThread() == thread());
    const auto worker = m_sources.take(id);
    if (!worker) {
        return false;
    }
    worker->retire();
    scheduleExpiry();
    const QPointer<SensorSourceManager> alive(this);
    emit sourceStateChanged({worker->source, SensorSourceState::Removed});
    if (alive) checkInitialSamplingComplete();
    return true;
}

void SensorSourceManager::setSourcePaused(const QString& id, bool paused)
{
    Q_ASSERT(QThread::currentThread() == thread());
    const auto worker = m_sources.value(id);
    if (!worker || worker->paused == paused)
        return;

    worker->paused = paused;
    if (!m_running || !worker->eligibility.permitsPolling(m_experimentalEnabled))
        return;
    if (paused) {
        deactivate(*worker, SensorSourceState::Stopped);
        scheduleExpiry();
    } else {
        activate(*worker);
    }
    const QPointer<SensorSourceManager> alive(this);
    emit sourceStateChanged({worker->source, worker->state});
    if (alive) checkInitialSamplingComplete();
}

void SensorSourceManager::activate(Worker& worker)
{
    std::lock_guard lock(worker.lane->mutex);
    worker.source.generation = worker.activeGeneration = ++m_generation;
    worker.state = SensorSourceState::Discovering;
    worker.catalog.reset();
    worker.initialReads = 0;
    worker.restrictedSensors.clear();
    worker.qualifiedExperimental.clear();
    worker.visibleExperimental.clear();
    worker.lane->changed.notify_all();
}

void SensorSourceManager::deactivate(Worker& worker, SensorSourceState state)
{
    std::lock_guard lock(worker.lane->mutex);
    worker.activeGeneration = 0;
    worker.state = state;
    worker.expiring.clear();
    worker.visibleExperimental.clear();
    worker.lane->changed.notify_all();
}

void SensorSourceManager::start()
{
    Q_ASSERT(QThread::currentThread() == thread());
    if (m_running) {
        return;
    }
    m_running = true;
    m_initialSamplingComplete = false;
    QList<SensorSourceRun> runs;
    for (const auto& worker : std::as_const(m_sources)) {
        if (!worker->paused && worker->eligibility.permitsPolling(m_experimentalEnabled)) {
            activate(*worker);
            runs.append(worker->source);
        }
    }
    const QPointer<SensorSourceManager> alive(this);
    for (const auto& run : runs) {
        if (alive && isCurrent(run) && m_sources.value(run.id)->state == SensorSourceState::Discovering) {
            emit sourceStateChanged({run, SensorSourceState::Discovering});
        }
    }
    if (alive) checkInitialSamplingComplete();
}

void SensorSourceManager::checkInitialSamplingComplete()
{
    if (!m_running || m_initialSamplingComplete)
        return;
    for (const auto& worker : std::as_const(m_sources)) {
        if (worker->paused || !worker->eligibility.permitsPolling(m_experimentalEnabled)
            || worker->state == SensorSourceState::Error || worker->state == SensorSourceState::Disabled
            || worker->state == SensorSourceState::Removed || worker->state == SensorSourceState::Stopped)
            continue;
        // Main readers derive CPU utilization and I/O rates from a pair of counters.
        const int reads = worker->policy == PollIntervalPolicy::Main ? 2 : 1;
        if (worker->state == SensorSourceState::Discovering || worker->initialReads < reads)
            return;
    }
    m_initialSamplingComplete = true;
    emit initialSamplingCompleted();
}

void SensorSourceManager::stop()
{
    Q_ASSERT(QThread::currentThread() == thread());
    if (!m_running) {
        return;
    }
    m_running = false;
    QList<SensorSourceRun> runs;
    for (const auto& worker : std::as_const(m_sources)) {
        if (worker->activeGeneration != 0) {
            deactivate(*worker, SensorSourceState::Stopped);
            runs.append(worker->source);
        }
    }
    m_expiryTimer.stop();
    const QPointer<SensorSourceManager> alive(this);
    for (const auto& run : runs) {
        if (!alive) {
            return;
        }
        const auto worker = m_sources.value(run.id);
        if (worker && worker->source.generation == run.generation) {
            emit sourceStateChanged({run, SensorSourceState::Stopped});
        }
    }
}

bool SensorSourceManager::waitForSuspended(const QString& id, Interval timeout) const
{
    Q_ASSERT(QThread::currentThread() == thread());
    const auto worker = m_sources.value(id);
    if (!worker) {
        return true;
    }
    auto& lane = *worker->lane;
    std::unique_lock lock(lane.mutex);
    return lane.changed.wait_for(lock, timeout, [&worker] {
        return worker->activeGeneration == 0 && worker->suspended;
    });
}

bool SensorSourceManager::applySettings(const ApplicationSettings& settings)
{
    Q_ASSERT(QThread::currentThread() == thread());
    if (!settings.isValid()) {
        return false;
    }
    if (m_monitoring != settings.monitoring) {
        m_monitoring = settings.monitoring;
        for (const auto& worker : std::as_const(m_sources)) {
            std::lock_guard lock(worker->lane->mutex);
            worker->interval = configuredInterval(worker->policy, m_monitoring, worker->interval);
            worker->lane->changed.notify_all();
        }
        scheduleExpiry();
    }
    if (m_experimentalEnabled != settings.experimentalSensorsEnabled || m_applyingExperimentalMode) {
        applyExperimentalMode(settings.experimentalSensorsEnabled);
    }
    return true;
}

void SensorSourceManager::applyExperimentalMode(bool enabled)
{
    if (m_applyingExperimentalMode) {
        m_pendingExperimentalMode = enabled;
        return;
    }
    // Complete notifications for the current transition before a synchronous
    // model or state observer can start the next one.
    m_applyingExperimentalMode = true;
    const QPointer<SensorSourceManager> alive(this);
    while (m_experimentalEnabled != enabled) {
        changeExperimentalMode(enabled);
        if (!alive) {
            return;
        }
        enabled = std::exchange(m_pendingExperimentalMode, std::nullopt).value_or(enabled);
    }
    m_applyingExperimentalMode = false;
}

void SensorSourceManager::changeExperimentalMode(bool enabled)
{
    m_experimentalEnabled = enabled;
    if (enabled) {
        m_experimentalEnabledAt = Clock::now();
    }
    const auto revision = m_experimentalRevision = ++m_generation;
    QList<SensorSourceStateChange> changes;
    QList<std::shared_ptr<Worker>> changedCatalogs;
    for (const auto& worker : std::as_const(m_sources)) {
        {
            std::lock_guard lock(worker->lane->mutex);
            worker->experimentalRevision = revision;
            worker->experimentalEnabled = enabled;
        }
        if (!m_running) {
            continue;
        }
        if (!worker->eligibility.permitsPolling(enabled)
            && (worker->activeGeneration != 0 || (worker->paused && worker->state == SensorSourceState::Stopped))) {
            deactivate(*worker, SensorSourceState::Disabled);
            changes.append({worker->source, SensorSourceState::Disabled});
        } else if (!worker->paused && worker->eligibility.permitsPolling(enabled) && worker->activeGeneration == 0) {
            activate(*worker);
            changes.append({worker->source, SensorSourceState::Discovering});
        } else if (!enabled && !worker->visibleExperimental.isEmpty()) {
            for (const auto& id : std::as_const(worker->visibleExperimental)) {
                worker->expiring.remove(id);
            }
            worker->visibleExperimental.clear();
            changedCatalogs.append(worker);
        }
    }
    scheduleExpiry();

    const QPointer<SensorSourceManager> alive(this);
    for (const auto& change : changes) {
        if (!alive) {
            return;
        }
        const auto worker = m_sources.value(change.source.id);
        if (worker && worker->source.generation == change.source.generation && worker->state == change.state) {
            emit sourceStateChanged(change);
        }
    }
    for (const auto& worker : changedCatalogs) {
        if (!alive) {
            return;
        }
        if (m_sources.value(worker->source.id) == worker && isCurrent(worker->source)) {
            worker->publishCatalog(*this, true);
        }
    }
}

bool SensorSourceManager::setInterval(const QString& id, Interval interval)
{
    Q_ASSERT(QThread::currentThread() == thread());
    const auto worker = m_sources.value(id);
    if (!worker || !validInterval(interval)) {
        return false;
    }
    {
        std::lock_guard lock(worker->lane->mutex);
        worker->policy = PollIntervalPolicy::Source;
        worker->interval = interval;
        worker->lane->changed.notify_all();
    }
    scheduleExpiry();
    return true;
}

std::optional<Interval> SensorSourceManager::interval(const QString& id) const
{
    Q_ASSERT(QThread::currentThread() == thread());
    const auto worker = m_sources.value(id);
    if (!worker) {
        return std::nullopt;
    }
    std::lock_guard lock(worker->lane->mutex);
    return worker->interval;
}

bool SensorSourceManager::isCurrent(const SensorSourceRun& run) const
{
    Q_ASSERT(QThread::currentThread() == thread());
    const auto worker = m_sources.value(run.id);
    return m_running && worker && run.generation != 0 && run.generation == worker->activeGeneration;
}

bool SensorSourceManager::isCurrent(const SensorDiscovery& discovery) const
{
    if (!isCurrent(discovery.source)) {
        return false;
    }
    if (discovery.experimentalGeneration == std::max(discovery.source.generation, m_experimentalRevision)) {
        return true;
    }
    // A mixed discovery can outlive its experimental epoch when a catalog observer
    // synchronously changes the setting. Non-experimental catalogs remain valid.
    return std::ranges::none_of(discovery.sensors, [](const SensorMetadata& sensor) {
        return !sensor.eligibility.permitsPolling(false);
    });
}

QList<SensorEligibilityStatus> SensorSourceManager::experimentalSensorStatuses() const
{
    Q_ASSERT(QThread::currentThread() == thread());
    QList<SensorEligibilityStatus> statuses;
    const auto now = Clock::now();
    for (const auto& worker : std::as_const(m_sources)) {
        const auto cutoff = now - freshnessIntervals * worker->interval;
        bool hasFreshReading = false;
        if (worker->catalog) {
            for (const auto& metadata : worker->catalog->sensors) {
                if (metadata.eligibility.qualification == telemetry::SensorQualification::Standard) {
                    continue;
                }
                const auto reading = worker->expiring.constFind(metadata.id);
                const bool fresh = (metadata.eligibility.permitsPolling(false) || worker->visibleExperimental.contains(metadata.id))
                    && ((reading != worker->expiring.cend() && reading->isFresh() && *reading->sampledAt > cutoff)
                        || (metadata.staticReading && metadata.staticReading->isFresh()));
                statuses.append({worker->source.id, metadata.id, metadata.eligibility, m_experimentalEnabled, fresh});
                hasFreshReading |= fresh;
            }
        }
        if (worker->eligibility.qualification != telemetry::SensorQualification::Standard) {
            statuses.append({worker->source.id, std::nullopt, worker->eligibility, m_experimentalEnabled, hasFreshReading});
        }
    }
    return statuses;
}
}
