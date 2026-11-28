#include "ui/MonitoringStatus.h"
#include "sensors/SensorSourceManager.h"

#include <QCoreApplication>
#include <QMap>
#include <QStringList>
#include <algorithm>
#include <tuple>

namespace lhm {
namespace {
QString countText(int detected, int available)
{
    return QStringLiteral("%1 · %2").arg(
        QCoreApplication::translate("MonitoringStatus", "%n sensor(s)", nullptr, detected),
        QCoreApplication::translate("MonitoringStatus", "%n available", nullptr, available));
}

using Reason = AvailabilityReason;

struct ReasonText {
    const char* code;
    const char* label;
};

ReasonText describe(Reason reason)
{
    switch (reason) {
    case Reason::Unknown: return {"unknown", QT_TRANSLATE_NOOP("MonitoringStatus", "Reason undetermined")};
    case Reason::Waiting: return {"waiting", QT_TRANSLATE_NOOP("MonitoringStatus", "Waiting for the first measurement")};
    case Reason::WaitingForPair: return {"waiting_for_pair", QT_TRANSLATE_NOOP("MonitoringStatus", "Waiting for a complete measurement interval")};
    case Reason::NotApplicable: return {"not_applicable", QT_TRANSLATE_NOOP("MonitoringStatus", "Not supported by this hardware")};
    case Reason::IdleIntervalSkipped: return {"idle_interval_skipped", QT_TRANSLATE_NOOP("MonitoringStatus", "Linux reported idle time outside the measurement interval")};
    case Reason::CounterReset: return {"counter_reset", QT_TRANSLATE_NOOP("MonitoringStatus", "Waiting for a new interval after a counter reset")};
    case Reason::Stale: return {"stale", QT_TRANSLATE_NOOP("MonitoringStatus", "Measurement expired")};
    case Reason::AccessDenied: return {"access_denied", QT_TRANSLATE_NOOP("MonitoringStatus", "Access denied")};
    case Reason::ReadError: return {"read_error", QT_TRANSLATE_NOOP("MonitoringStatus", "Read error")};
    case Reason::FieldMissing: return {"field_missing", QT_TRANSLATE_NOOP("MonitoringStatus", "Field missing from the source data")};
    case Reason::SmartSectorCountersMissing: return {"smart_sector_counters_missing", QT_TRANSLATE_NOOP("MonitoringStatus", "SMART cache lacks both sector counters")};
    case Reason::SmartDisabled: return {"smart_disabled", QT_TRANSLATE_NOOP("MonitoringStatus", "SMART is disabled")};
    case Reason::CacheEmpty: return {"cache_empty", QT_TRANSLATE_NOOP("MonitoringStatus", "SMART cache is empty")};
    case Reason::InterfaceUnavailable: return {"interface_unavailable", QT_TRANSLATE_NOOP("MonitoringStatus", "SMART data interface unavailable")};
    case Reason::SmartServiceUnavailable: return {"udisks2_unavailable", QT_TRANSLATE_NOOP("MonitoringStatus", "UDisks2 service unavailable")};
    case Reason::SnapshotChanged: return {"snapshot_changed", QT_TRANSLATE_NOOP("MonitoringStatus", "SMART snapshot changed during reading")};
    case Reason::IdentityUnverified: return {"device_identity_unverified", QT_TRANSLATE_NOOP("MonitoringStatus", "Drive identity could not be verified")};
    case Reason::FirmwareUnverified: return {"firmware_unverified", QT_TRANSLATE_NOOP("MonitoringStatus", "Drive firmware could not be verified")};
    case Reason::InvalidSample: return {"invalid_sample", QT_TRANSLATE_NOOP("MonitoringStatus", "Invalid reading")};
    case Reason::AtaHelperUnavailable: return {"ata_helper_unavailable", QT_TRANSLATE_NOOP("MonitoringStatus", "ATA helper unavailable")};
    case Reason::AtaHelperDenied: return {"ata_helper_access_denied", QT_TRANSLATE_NOOP("MonitoringStatus", "ATA helper denied access")};
    case Reason::AtaHelperReadError: return {"ata_helper_read_error", QT_TRANSLATE_NOOP("MonitoringStatus", "ATA helper request failed")};
    case Reason::AtaHelperUpgradeRequired: return {"ata_helper_upgrade_required", QT_TRANSLATE_NOOP("MonitoringStatus", "Update the ATA helper to read NAND block counts")};
    case Reason::AtaSnapshotMissing: return {"ata_snapshot_missing", QT_TRANSLATE_NOOP("MonitoringStatus", "ATA helper returned no snapshot for this drive")};
    case Reason::RaplIpcBusy: return {"rapl_ipc_busy", QT_TRANSLATE_NOOP("MonitoringStatus", "RAPL helper busy")};
    case Reason::SourceReadError: return {"source_read_error", QT_TRANSLATE_NOOP("MonitoringStatus", "Source read failed")};
    case Reason::SourceDiscoveryError: return {"source_discovery_error", QT_TRANSLATE_NOOP("MonitoringStatus", "Source discovery failed")};
    case Reason::SourceStopped: return {"source_stopped", QT_TRANSLATE_NOOP("MonitoringStatus", "Source stopped")};
    case Reason::GpuRuntimeInactive: return {"gpu_runtime_inactive", QT_TRANSLATE_NOOP("MonitoringStatus", "AMDGPU metrics skipped by runtime power management")};
    case Reason::UnsupportedAbi: return {"unsupported_abi", QT_TRANSLATE_NOOP("MonitoringStatus", "Unsupported AMDGPU metrics format")};
    case Reason::UnknownPmFormat: return {"unknown_pm_format", QT_TRANSLATE_NOOP("MonitoringStatus", "Unknown AMD PM Table format")};
    case Reason::AmbiguousPmFormat: return {"ambiguous_pm_format", QT_TRANSLATE_NOOP("MonitoringStatus", "Ambiguous AMD PM Table format")};
    }
    Q_UNREACHABLE_RETURN(ReasonText{});
}

QString sourceLabel(QStringView id)
{
    using Labels = std::pair<QStringView, const char*>;
    static constexpr Labels labels[]{
        {u"libsensors", QT_TRANSLATE_NOOP("MonitoringStatus", "Hardware sensors")},
        {u"nvidia-nvml", QT_TRANSLATE_NOOP("MonitoringStatus", "NVIDIA graphics")},
        {u"storage-smart", QT_TRANSLATE_NOOP("MonitoringStatus", "Drive health (SMART)")},
        {u"storage-ata", QT_TRANSLATE_NOOP("MonitoringStatus", "SATA drive counters")},
        {u"storage-activity", QT_TRANSLATE_NOOP("MonitoringStatus", "Drive activity")},
        {u"network-activity", QT_TRANSLATE_NOOP("MonitoringStatus", "Network activity")},
        {u"system-telemetry", QT_TRANSLATE_NOOP("MonitoringStatus", "Processor and memory")},
        {u"rapl-power", QT_TRANSLATE_NOOP("MonitoringStatus", "CPU energy (RAPL)")},
        {u"rsmu-pm", QT_TRANSLATE_NOOP("MonitoringStatus", "AMD power management")},
        {u"amdgpu-renoir-metrics", QT_TRANSLATE_NOOP("MonitoringStatus", "AMD Renoir metrics")},
        {u"cpu-vid", QT_TRANSLATE_NOOP("MonitoringStatus", "CPU voltage requests (VID)")}
    };
    const auto it = std::ranges::find(labels, id, &Labels::first);
    return it != std::end(labels) ? QCoreApplication::translate("MonitoringStatus", it->second) : id.toString();
}
}

bool MonitoringStatus::ChannelSnapshot::affectsStatus() const
{
    return !fresh && reason != Reason::Waiting && reason != Reason::WaitingForPair && reason != Reason::NotApplicable
        && reason != Reason::IdleIntervalSkipped && reason != Reason::CounterReset && reason != Reason::RaplIpcBusy
        && reason != Reason::GpuRuntimeInactive;
}

QString MonitoringStatus::ChannelSnapshot::displayName() const
{
    const auto label = localizedName.isEmpty() ? name : localizedName.translated();
    return label.isEmpty() ? id.channel : label;
}

QString MonitoringStatus::reasonCode(Reason reason)
{
    return QString::fromLatin1(describe(reason).code);
}

bool MonitoringStatus::sourceLevel(Reason reason)
{
    return reason == Reason::SmartServiceUnavailable || reason == Reason::AtaHelperUnavailable || reason == Reason::AtaHelperDenied
        || reason == Reason::AtaHelperReadError || reason == Reason::AtaHelperUpgradeRequired
        || reason == Reason::RaplIpcBusy || reason == Reason::SourceReadError
        || reason == Reason::SourceDiscoveryError || reason == Reason::SourceStopped;
}

void MonitoringStatus::Channel::setReading(const SensorReading& reading)
{
    fresh = reading.isFresh();
    status = reading.status;
    reason = reading.availabilityReason;
    lastReading = reading;
    if (!fresh && reason == Reason::Unknown) {
        switch (reading.status) {
        case SensorStatus::Fresh: reason = Reason::InvalidSample; break;
        case SensorStatus::Stale: reason = Reason::Stale; break;
        case SensorStatus::Error: reason = Reason::ReadError; break;
        case SensorStatus::Unavailable: break;
        }
    }
}

bool MonitoringStatus::Source::clearAvailability(Reason reason, quint64 sequence)
{
    bool affected = false;
    for (auto& channel : channels) {
        if (channel.staticReading || (sequence != 0 && sequence <= channel.lastSequence)) {
            continue;
        }
        affected = true;
        availableCount -= channel.fresh ? 1 : 0;
        channel.fresh = false;
        channel.status = reason == Reason::Waiting ? std::nullopt : std::optional{
            reason == Reason::SourceStopped ? SensorStatus::Unavailable : SensorStatus::Error};
        channel.reason = reason;
        channel.lastReading.reset();
        channel.lastSequence = std::max(channel.lastSequence, sequence);
    }
    return affected;
}

void MonitoringStatus::Source::updateAvailabilityState()
{
    if (channels.isEmpty()) {
        state = hasCatalogEntries ? State::CatalogOnly : State::NoSensors;
    } else if (std::ranges::any_of(channels, &Channel::affectsStatus)) {
        state = State::Degraded;
    } else if (availableCount == 0 && std::ranges::any_of(channels, [](const Channel& channel) {
        return channel.reason == Reason::Waiting || channel.reason == Reason::WaitingForPair
            || channel.reason == Reason::RaplIpcBusy;
    })) {
        state = State::Waiting;
    } else {
        state = State::Active;
    }
}

bool MonitoringStatus::applyState(const SensorSourceStateChange& change)
{
    const auto previous = m_sources.constFind(change.source.id);
    if (previous != m_sources.cend() && previous->generation > change.source.generation) {
        return false;
    }
    switch (change.state) {
    case SensorSourceState::Discovering:
    case SensorSourceState::Stopped: {
        auto& source = m_sources[change.source.id];
        source.generation = change.source.generation;
        source.state = change.state == SensorSourceState::Discovering ? State::Discovering : State::Stopped;
        source.error.clear();
        source.failedOperation.reset();
        source.diagnostic = {};
        source.telemetry.reset();
        source.clearAvailability(source.state == State::Stopped ? Reason::SourceStopped : Reason::Waiting);
        return true;
    }
    case SensorSourceState::Removed:
    case SensorSourceState::Disabled:
        return m_sources.remove(change.source.id);
    case SensorSourceState::Polling:
    case SensorSourceState::Error:
        return false; // The following discovery, batch or error carries the outcome.
    }
    return false;
}

void MonitoringStatus::discover(const SensorDiscovery& discovery)
{
    auto& source = m_sources[discovery.source.id];
    QHash<SensorId, Channel> previous;
    if (discovery.preserveReadings && source.generation == discovery.source.generation) {
        previous.swap(source.channels);
    } else {
        source = {};
    }
    source.generation = discovery.source.generation;
    source.diagnostic = discovery.diagnostic;
    source.hasCatalogEntries = false;
    for (const auto& sensor : discovery.sensors) {
        if (sensor.catalogOnly) {
            source.hasCatalogEntries = true;
        } else {
            auto channel = previous.take(sensor.id);
            channel.id = sensor.id;
            channel.name = sensor.name;
            channel.localizedName = sensor.localizedName;
            channel.component = sensor.physicalComponent ? sensor.physicalComponent->name : sensor.componentName;
            channel.unit = sensor.unit;
            if (sensor.logicalCpu) {
                channel.logicalCpu = sensor.logicalCpu->number;
            }
            channel.staticReading = sensor.staticReading.has_value();
            channel.cachedSnapshot = sensor.cachedSnapshot;
            if (sensor.staticReading) {
                channel.setReading(*sensor.staticReading);
            }
            source.channels.insert(sensor.id, std::move(channel));
        }
    }
    source.availableCount = static_cast<int>(std::ranges::count_if(source.channels, &Channel::fresh));
    source.updateAvailabilityState();
}

void MonitoringStatus::applyBatch(const SensorReadingBatch& batch)
{
    auto& source = m_sources[batch.source.id];
    if (batch.source.generation < source.generation || source.state == State::Stopped) {
        return;
    }
    const bool newest = batch.sequence > source.lastSequence;
    if (newest) {
        source.lastSequence = batch.sequence;
        source.error.clear();
        source.failedOperation.reset();
        // Expiry batches carry no hardware observation and leave this snapshot intact.
        if (batch.telemetry && source.generation == batch.source.generation) {
            source.telemetry = batch.telemetry;
            if (auto& q0 = source.telemetry->renoirQ0; q0 && q0->snapshot) {
                // The batch has passed the manager's run, mode and freshness checks.
                const bool published = q0->state == telemetry::RenoirQ0State::Fresh
                    && std::ranges::count_if(batch.samples, [](const SensorSample& sample) {
                        return sample.id.channel.startsWith(u"renoir_q0/") && sample.id.quantity == u"current"
                            && sample.reading.isFresh();
                    }) == 2;
                const auto generation = q0->snapshot->generation;
                auto& first = source.firstQ0InGeneration;
                if (published && (!first || first->generation != generation))
                    first = q0->snapshot;
                if (first && first->generation == generation)
                    q0->firstInGeneration = first;
            }
        }
    }
    // SMART cache reads have their own measurement timestamp in the drive group.
    const bool liveSource = batch.source.id != u"storage-smart";
    bool applied = false;
    for (const auto& sample : batch.samples) {
        const auto entry = source.channels.find(sample.id);
        if (entry == source.channels.end() || entry->staticReading) {
            continue;
        }
        const auto& reading = sample.reading;
        const bool fresh = reading.isFresh();
        if (liveSource && (fresh || reading.sampledAt) && reading.receivedAt.isValid()) {
            noteSuccess(reading);
        }
        if (batch.sequence <= entry->lastSequence) {
            continue;
        }
        entry->lastSequence = batch.sequence;
        applied = true;
        source.availableCount += static_cast<int>(fresh) - static_cast<int>(entry->fresh);
        entry->setReading(reading);
    }
    if (newest || (applied && source.state != State::Error)) {
        source.updateAvailabilityState();
    }
}

void MonitoringStatus::noteSuccess(const SensorReading& reading)
{
    // Queued batches can complete out of sample order across workers.
    const bool newer = reading.sampledAt && m_lastSuccessSampledAt && reading.sampledAt != m_lastSuccessSampledAt
        ? reading.sampledAt > m_lastSuccessSampledAt
        : !m_lastSuccess.isValid() || reading.receivedAt > m_lastSuccess;
    if (newer) {
        m_lastSuccess = reading.receivedAt;
        m_lastSuccessSampledAt = reading.sampledAt;
    }
}

void MonitoringStatus::applyError(const SensorSourceError& error)
{
    auto& source = m_sources[error.source.id];
    const bool affected = source.clearAvailability(error.operation == SensorOperation::Read
        ? Reason::SourceReadError : Reason::SourceDiscoveryError, error.sequence);
    if (error.sequence > source.lastSequence) {
        source.lastSequence = error.sequence;
        source.state = State::Error;
        source.error = error.message;
        source.failedOperation = error.operation;
        source.telemetry.reset();
    } else if (affected && source.state != State::Error) {
        source.updateAvailabilityState();
    }
}

QString MonitoringStatus::stateText(State state)
{
    switch (state) {
    case State::Discovering: return QCoreApplication::translate("MonitoringStatus", "Discovering");
    case State::Waiting: return QCoreApplication::translate("MonitoringStatus", "Waiting for readings");
    case State::Active: return QCoreApplication::translate("MonitoringStatus", "Active");
    case State::Degraded: return QCoreApplication::translate("MonitoringStatus", "Degraded");
    case State::NoSensors: return QCoreApplication::translate("MonitoringStatus", "No sensors found");
    case State::CatalogOnly: return QCoreApplication::translate("MonitoringStatus", "Catalog only");
    case State::Error: return QCoreApplication::translate("MonitoringStatus", "Error");
    case State::Stopped: return QCoreApplication::translate("MonitoringStatus", "Stopped");
    }
    return {};
}

QString MonitoringStatus::summary(std::chrono::milliseconds interval, bool connectionFailed) const
{
    int detected = 0;
    int available = 0;
    bool discovering = false;
    bool waiting = false;
    bool active = false;
    bool degraded = false;
    bool error = connectionFailed;
    bool stopped = !m_sources.isEmpty();
    for (const auto& source : m_sources) {
        detected += static_cast<int>(source.channels.size());
        available += source.availableCount;
        discovering |= source.state == State::Discovering;
        waiting |= source.state == State::Waiting;
        active |= source.state == State::Active;
        degraded |= source.state == State::Degraded || source.state == State::Stopped;
        error |= source.state == State::Error;
        stopped &= source.state == State::Stopped;
    }
    QString state;
    if (stopped) {
        state = stateText(State::Stopped);
    } else if (available > 0 || active) {
        state = stateText(degraded || error ? State::Degraded : State::Active);
    } else if (error) {
        state = stateText(State::Error);
    } else if (degraded) {
        state = stateText(State::Degraded);
    } else if (discovering || waiting) {
        state = stateText(discovering ? State::Discovering : State::Waiting);
    } else if (detected > 0) {
        state = stateText(State::Degraded);
    } else {
        state = m_sources.isEmpty() ? QCoreApplication::translate("MonitoringStatus", "No sensor sources connected")
                                    : stateText(State::NoSensors);
    }
    const auto time = m_lastSuccess.isValid() ? m_lastSuccess.toLocalTime().time().toString(QStringLiteral("HH:mm:ss"))
                                             : QStringLiteral("—");
    return QStringLiteral("%1 · %2 · %3 · %4").arg(state, countText(detected, available), time,
        QCoreApplication::translate("MonitoringStatus", "%1 ms").arg(interval.count()));
}

QString MonitoringStatus::details() const
{
    struct Group {
        QString source;
        QString reason;
        QStringList examples;
        int count = 0;
        bool affectsStatus = false;
    };
    QList<Group> groups;
    int detected = 0;
    int available = 0;
    for (auto it = m_sources.cbegin(); it != m_sources.cend(); ++it) {
        const auto& source = it.value();
        detected += static_cast<int>(source.channels.size());
        available += source.availableCount;
        const auto label = sourceLabel(it.key());
        if (!source.error.isEmpty()) {
            groups.append({label, QCoreApplication::translate("SensorDiagnostics", source.error.toUtf8().constData()),
                {}, 0, true});
        }
        if (!source.diagnostic.isEmpty()) {
            groups.append({label, source.diagnostic.translated(), {}, 0, false});
        }
        QMap<Reason, Group> reasons;
        for (const auto& channel : source.channels) {
            if (channel.fresh || (channel.reason == Reason::SourceStopped && source.state == State::Stopped)
                || (source.state == State::Error
                    && (channel.reason == Reason::SourceReadError || channel.reason == Reason::SourceDiscoveryError))
                || (channel.reason == Reason::RaplIpcBusy && !source.diagnostic.isEmpty())) {
                continue;
            }
            auto& group = reasons[channel.reason];
            group.source = label;
            group.reason = QCoreApplication::translate("MonitoringStatus", describe(channel.reason).label);
            group.affectsStatus = channel.affectsStatus();
            if (sourceLevel(channel.reason)) {
                continue;
            }
            ++group.count;
            auto example = channel.displayName();
            if (channel.logicalCpu) {
                example = QCoreApplication::translate("MonitoringStatus", "CPU %1 · %2")
                    .arg(*channel.logicalCpu).arg(example);
            } else if (!channel.component.isEmpty() && example.size() + channel.component.size() < 65) {
                example += QStringLiteral(" (%1)").arg(channel.component);
            }
            if (example.size() > 64) {
                example = example.left(63) + QChar(0x2026);
            }
            // Keep the same two examples as batches arrive in a different order.
            const auto pos = std::lower_bound(group.examples.begin(), group.examples.end(), example);
            if (pos == group.examples.end() || *pos != example) {
                group.examples.insert(pos, example);
            }
            if (group.examples.size() > 2) {
                group.examples.removeLast();
            }
        }
        if (source.state == State::Stopped || (source.state == State::Error && source.error.isEmpty())) {
            const auto reason = source.state == State::Stopped ? Reason::SourceStopped
                : source.failedOperation == SensorOperation::Discover ? Reason::SourceDiscoveryError : Reason::SourceReadError;
            groups.append({label, QCoreApplication::translate("MonitoringStatus", describe(reason).label),
                {}, 0, true});
        }
        for (auto& group : reasons) {
            groups.append(std::move(group));
        }
    }
    std::ranges::sort(groups, [](const Group& left, const Group& right) {
        return std::tuple{!left.affectsStatus, left.source, left.reason}
            < std::tuple{!right.affectsStatus, right.source, right.reason};
    });
    const auto title = QCoreApplication::translate("MonitoringStatus", "%1 of %2 sensors available")
        .arg(available).arg(detected);
    QStringList lines{QStringLiteral("<b>%1</b>").arg(title.toHtmlEscaped())};
    constexpr qsizetype groupLimit = 6;
    for (const auto& group : groups.first(qMin(groupLimit, groups.size()))) {
        auto line = QStringLiteral("%1 · %2").arg(group.source.toHtmlEscaped(), group.reason.toHtmlEscaped());
        if (!group.examples.isEmpty()) {
            auto examples = group.examples.join(QStringLiteral(", "));
            const auto remaining = group.count - static_cast<int>(group.examples.size());
            if (remaining > 0) {
                examples += QCoreApplication::translate("MonitoringStatus", " and %n more", nullptr, remaining);
            }
            line += QStringLiteral("<br>&nbsp;&nbsp;%1").arg(examples.toHtmlEscaped());
        }
        lines.append(line);
    }
    if (groups.size() > groupLimit) {
        lines.append(QCoreApplication::translate("MonitoringStatus", "%n more cause(s) in the diagnostic report",
            nullptr, static_cast<int>(groups.size() - groupLimit)).toHtmlEscaped());
    }
    return lines.join(QStringLiteral("<br>"));
}

QList<MonitoringStatus::SourceSnapshot> MonitoringStatus::snapshot() const
{
    QList<SourceSnapshot> result;
    result.reserve(m_sources.size());
    for (auto it = m_sources.cbegin(); it != m_sources.cend(); ++it) {
        const auto& source = it.value();
        SourceSnapshot copy{it.key(), source.state, source.channels.size(), source.availableCount,
                            source.failedOperation, source.diagnostic, {}, source.telemetry};
        copy.channels.reserve(source.channels.size());
        for (const auto& channel : source.channels) {
            copy.channels.append(channel);
            copy.channels.last().name = channel.displayName();
            copy.channels.last().localizedName = {};
        }
        std::ranges::sort(copy.channels, [](const ChannelSnapshot& left, const ChannelSnapshot& right) {
            return std::tie(left.id.component, left.id.channel, left.id.quantity)
                < std::tie(right.id.component, right.id.channel, right.id.quantity);
        });
        result.append(std::move(copy));
    }
    std::ranges::sort(result, {}, &SourceSnapshot::id);
    return result;
}
}
