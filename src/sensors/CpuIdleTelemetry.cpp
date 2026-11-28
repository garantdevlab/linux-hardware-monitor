#include "sensors/CpuIdleTelemetry.h"
#include "sensors/SysfsInput.h"

namespace lhm {
namespace {
const auto unit = QStringLiteral("%");

SensorReading noReading(SensorStatus status = SensorStatus::Unavailable)
{
    return {std::nullopt, unit, {}, status};
}

SensorMetadata metadataFor(int state, const QString& name, const LogicalCpuTopology& cpu,
                           const SensorComponent& component)
{
    const auto source = QStringLiteral("system-telemetry");
    const auto statePath = QStringLiteral("state%1").arg(state);
    SensorMetadata metadata{
        {source, QStringLiteral("cpu/%1").arg(cpu.number), statePath + u'/' + name, QStringLiteral("cpu-idle")},
        name, component.name, source, QStringLiteral("cpuidle/") + statePath + QStringLiteral("/{time,usage}"),
        unit, QStringLiteral("µs"), component,
    };
    metadata.logicalCpu = cpu;
    metadata.displayOrder = state;
    metadata.detail = {"SystemTelemetrySource", QT_TRANSLATE_NOOP("SystemTelemetrySource",
        "Share of the observation interval credited by Linux to this idle state of the logical CPU. "
        "The kernel measures idle requests and wakeups. Hardware residency can differ.")};
    return metadata;
}

QString stateName(QByteArray data)
{
    if (data.endsWith('\n')) {
        data.chop(1);
    }
    if (data.trimmed().isEmpty() || data.contains('\n') || data.contains('\r') || data.contains('\0')) {
        return {};
    }
    const auto name = QString::fromUtf8(data);
    return name.toUtf8() == data ? name : QString{};
}
}

SensorReading CpuIdleTelemetry::measure(const sysfsInput::PolicyDirectory& directory,
                                       std::optional<Baseline>& baseline) const
{
    const auto previous = std::exchange(baseline, std::nullopt);
    const auto timeFile = directory.read(QStringLiteral("time"));
    const auto now = m_now();
    const auto usageFile = directory.read(QStringLiteral("usage"));
    const auto timeUs = sysfsInput::unsignedNumber<quint64>(timeFile.data);
    const auto usage = sysfsInput::unsignedNumber<quint64>(usageFile.data);
    const auto malformed = [](const sysfsInput::Input& file, const std::optional<quint64>& value) {
        return file.status == SensorStatus::Error || (file.status == SensorStatus::Fresh && !value);
    };
    if (malformed(timeFile, timeUs) || malformed(usageFile, usage)) {
        return noReading(SensorStatus::Error);
    }
    auto reading = noReading();
    if (!timeUs || !usage) {
        reading.availabilityReason = AvailabilityReason::FieldMissing;
        return reading;
    }

    const CpuIdleCounters counters{*timeUs, *usage};
    baseline = Baseline{counters, now};
    reading.raw = counters;
    if (!previous || now <= previous->time || *timeUs < previous->counters.timeUs || *usage < previous->counters.usage) {
        reading.availabilityReason = previous ? AvailabilityReason::CounterReset : AvailabilityReason::Waiting;
        return reading;
    }
    const auto elapsedUs = std::chrono::duration<long double, std::micro>(now - previous->time).count();
    const auto deltaUs = static_cast<long double>(*timeUs - previous->counters.timeUs);
    // Linux credits the whole idle episode on wakeup, so it can exceed this window.
    if (deltaUs <= elapsedUs) {
        reading.value = static_cast<double>(100.0L * (deltaUs / elapsedUs));
        reading.status = SensorStatus::Fresh;
        reading.sampledAt = now;
        reading.receivedAt = QDateTime::currentDateTimeUtc();
    } else {
        reading.availabilityReason = AvailabilityReason::IdleIntervalSkipped;
        reading.detail = {"CpuPresentation", QT_TRANSLATE_NOOP("CpuPresentation", "Linux credited idle time that extends beyond this measurement interval.")};
    }
    return reading;
}

QList<SensorSample> CpuIdleTelemetry::read(const QString& cpuRoot, const QMap<int, LogicalCpuTopology>& topology,
                                         const QMap<int, SensorComponent>& components, bool sample, bool& catalogUpdated)
{
    const sysfsInput::PolicyDirectory root(cpuRoot);
    const States noPreviousStates;
    QMap<int, States> next;
    QList<SensorSample> samples;
    samples.reserve(sample ? m_catalog.size() : 0);
    qsizetype count = 0;
    bool changed = false;
    for (const auto& cpu : topology) {
        if (!cpu.directoryIdentity) {
            continue;
        }
        const auto component = components.value(cpu.physicalPackage.value_or(-1));
        const auto previous = m_states.constFind(cpu.number);
        const auto& oldStates = previous == m_states.cend() ? noPreviousStates : *previous;
        const bool sameCpuDirectory = !oldStates.isEmpty()
            && oldStates.first().metadata.logicalCpu->directoryIdentity == cpu.directoryIdentity;
        States states;
        const auto record = [&](int state, State entry, SensorReading reading) {
            const auto& metadata = entry.metadata;
            const auto old = oldStates.constFind(state);
            changed |= old == oldStates.cend() || old->metadata.id != metadata.id
                || old->metadata.logicalCpu != metadata.logicalCpu
                || old->metadata.physicalComponent != component;
            if (sample) {
                samples.append({metadata.id, std::move(reading)});
            }
            states.insert(state, std::move(entry));
        };
        const auto retain = [&](int state, const State& old, SensorStatus status) {
            record(state, {metadataFor(state, old.metadata.name, cpu, component), old.idleDirectory, old.stateDirectory},
                   noReading(status));
        };

        const auto cpuDirectory = root.child(QStringLiteral("cpu%1").arg(cpu.number));
        const auto idleDirectory = cpuDirectory.child(QStringLiteral("cpuidle"));
        const bool verifiedCpu = cpuDirectory.identity == cpu.directoryIdentity;
        const auto names = verifiedCpu ? idleDirectory.entries() : std::nullopt;
        if (names) {
            for (const auto& entry : *names) {
                const auto state = sysfsInput::numbered(entry.toLatin1(), "state");
                if (!state) {
                    continue;
                }
                const auto old = oldStates.constFind(*state);
                const bool sameIdleDirectory = sameCpuDirectory && old != oldStates.cend()
                    && idleDirectory.identity == old->idleDirectory;
                const auto directory = idleDirectory.child(entry);
                if (!directory.identity) {
                    if (sameIdleDirectory && directory.status == SensorStatus::Error) {
                        retain(*state, *old, directory.status);
                    }
                    continue;
                }
                const bool sameStateDirectory = sameIdleDirectory && directory.identity == old->stateDirectory;
                const auto nameFile = directory.read(QStringLiteral("name"));
                const auto name = stateName(nameFile.data);
                if (name.isEmpty()) {
                    if (sameStateDirectory) {
                        retain(*state, *old, nameFile.status == SensorStatus::Unavailable
                            ? SensorStatus::Unavailable : SensorStatus::Error);
                    }
                    continue;
                }

                State current{metadataFor(*state, name, cpu, component), *idleDirectory.identity, *directory.identity};
                if (sameStateDirectory && old->metadata.id == current.metadata.id && old->metadata.logicalCpu == cpu) {
                    current.baseline = old->baseline;
                }
                auto reading = sample && cpu.online != false ? measure(directory, current.baseline) : noReading();
                record(*state, std::move(current), std::move(reading));
            }
        }

        const bool unreadable = !names && idleDirectory.status != SensorStatus::Unavailable;
        if (sameCpuDirectory && (!verifiedCpu || cpu.online == false || unreadable)) {
            for (auto old = oldStates.cbegin(); old != oldStates.cend(); ++old) {
                if (!states.contains(old.key())) {
                    retain(old.key(), *old, verifiedCpu && cpu.online != false
                        ? SensorStatus::Error : SensorStatus::Unavailable);
                }
            }
        }
        if (!states.isEmpty()) {
            count += states.size();
            next.insert(cpu.number, std::move(states));
        }
    }
    m_states = std::move(next);
    if (changed || count != m_catalog.size()) {
        m_catalog.clear();
        m_catalog.reserve(count);
        for (const auto& states : std::as_const(m_states)) {
            for (const auto& state : states) {
                m_catalog.append(state.metadata);
            }
        }
        catalogUpdated = true;
    }
    return samples;
}

QList<SensorSample> CpuIdleTelemetry::unavailable()
{
    for (auto& states : m_states) {
        for (auto& state : states) {
            state.baseline.reset();
        }
    }
    QList<SensorSample> samples;
    samples.reserve(m_catalog.size());
    for (const auto& metadata : std::as_const(m_catalog)) {
        samples.append({metadata.id, noReading()});
    }
    return samples;
}
}
