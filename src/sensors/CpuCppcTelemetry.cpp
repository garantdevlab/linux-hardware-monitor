#include "sensors/CpuCppcTelemetry.h"
#include "sensors/SysfsInput.h"

namespace lhm {
std::optional<CppcFeedback> parseCppcFeedback(const QByteArray& data)
{
    const auto fields = data.simplified().split(' ');
    if (fields.size() != 2 || !fields[0].startsWith("ref:") || !fields[1].startsWith("del:")) {
        return std::nullopt;
    }
    const auto ref = sysfsInput::unsignedNumber<quint64>(QByteArrayView(fields[0]).sliced(4));
    const auto del = sysfsInput::unsignedNumber<quint64>(QByteArrayView(fields[1]).sliced(4));
    return ref && del ? std::optional{CppcFeedback{*ref, *del}} : std::nullopt;
}

namespace {
using sysfsInput::PolicyDirectory;
using sysfsInput::unsignedNumber;

const auto sourceId = QStringLiteral("system-telemetry");
const auto unit = QStringLiteral("CPPC");
const auto cppcName = QStringLiteral("acpi_cppc");
const auto feedbackName = QStringLiteral("feedback_ctrs");

SensorMetadata metadata(const LogicalCpuTopology& cpu, const SensorComponent& group)
{
    const auto number = QString::number(cpu.number);
    return {{sourceId, QStringLiteral("cpu/") + number, feedbackName, QStringLiteral("cppc-performance")},
        {}, group.name, sourceId, QStringLiteral("cpu%1/acpi_cppc/feedback_ctrs").arg(number), unit, unit, group,
        false, {"SystemTelemetrySource", QT_TRANSLATE_NOOP("SystemTelemetrySource", "CPU %1"), number},
        cpu, std::nullopt, std::nullopt,
        {"SystemTelemetrySource", QT_TRANSLATE_NOOP("SystemTelemetrySource",
            "Average delivered performance for this logical CPU on the abstract CPPC scale, calculated from ACPI feedback counter deltas.")}};
}

SensorReading readCounters(const PolicyDirectory& cppc)
{
    SensorReading reading{std::nullopt, unit, {}, SensorStatus::Unavailable};
    const auto reference = cppc.read(QStringLiteral("reference_perf"));
    if (reference.status != SensorStatus::Fresh) {
        reading.status = reference.status;
        return reading;
    }
    const auto referencePerf = unsignedNumber<quint64>(reference.data);
    if (!referencePerf || *referencePerf == 0) {
        reading.status = SensorStatus::Error;
        return reading;
    }

    const auto nominal = cppc.read(QStringLiteral("nominal_freq"));
    auto nominalMHz = unsignedNumber<quint64>(nominal.data);
    // Linux returns zero when the optional nominal frequency register is unsupported.
    if (nominalMHz == 0) {
        nominalMHz.reset();
    }

    const auto feedback = cppc.read(feedbackName);
    const auto sampledAt = std::chrono::steady_clock::now();
    const auto receivedAt = QDateTime::currentDateTimeUtc();
    if (feedback.status != SensorStatus::Fresh) {
        reading.status = feedback.status;
        return reading;
    }
    const auto counters = parseCppcFeedback(feedback.data);
    if (!counters) {
        reading.status = SensorStatus::Error;
        return reading;
    }
    reading.raw = CpuCppcCounters{counters->reference, counters->delivered, *referencePerf, nominalMHz};
    reading.sampledAt = sampledAt;
    reading.receivedAt = receivedAt;
    return reading;
}
}

QList<SensorSample> CpuCppcTelemetry::read(const QString& cpuRoot, const QMap<int, LogicalCpuTopology>& topology,
                                         const QMap<int, SensorComponent>& components, bool sample,
                                         bool& catalogUpdated)
{
    const PolicyDirectory root(cpuRoot);
    const auto baselines = std::exchange(m_baselines, {});
    QList<SensorMetadata> next;
    QList<SensorSample> samples;
    auto previous = m_catalog.cbegin();
    for (const auto& cpu : topology) {
        const auto cpuDirectory = root.child(QStringLiteral("cpu%1").arg(cpu.number));
        const bool verified = cpu.directoryIdentity && cpuDirectory.identity == cpu.directoryIdentity;
        const auto cppc = cpuDirectory.child(cppcName);
        while (previous != m_catalog.cend() && previous->logicalCpu->number < cpu.number) {
            ++previous;
        }
        const bool known = previous != m_catalog.cend() && previous->logicalCpu->number == cpu.number;
        if (!known && !(verified && cppc.identity)) {
            continue;
        }
        const auto group = components.value(cpu.physicalPackage.value_or(-1));
        if (known && previous->logicalCpu == cpu && previous->physicalComponent == group) {
            next.append(*previous);
        } else {
            next.append(metadata(cpu, group));
            catalogUpdated = true;
        }
        if (!sample) {
            continue;
        }

        SensorReading reading{std::nullopt, unit, {}, SensorStatus::Unavailable};
        if (verified && cpu.online != false) {
            reading = readCounters(cppc);
        } else if (cpu.online != false && cpuDirectory.status == SensorStatus::Error) {
            reading.status = SensorStatus::Error;
        }
        if (reading.raw && cpuDirectory.child(cppcName).identity != cppc.identity) {
            reading = {std::nullopt, unit, {}, SensorStatus::Unavailable};
        }
        if (reading.raw) {
            const auto& after = std::get<CpuCppcCounters>(*reading.raw);
            const auto baseline = baselines.constFind(cpu.number);
            const bool continuous = baseline != baselines.cend() && baseline->cpu == cpu
                && baseline->cppcDirectory == cppc.identity;
            // The wrap interval is an interface property. Reading it on every poll
            // would trigger another feedback-counter read in the Linux driver.
            std::optional<quint64> wrapSeconds;
            if (continuous) {
                wrapSeconds = baseline->wrapSeconds;
            } else {
                const auto wrap = cppc.read(QStringLiteral("wraparound_time"));
                wrapSeconds = unsignedNumber<quint64>(wrap.data);
                if (wrap.status == SensorStatus::Error || (wrap.status == SensorStatus::Fresh && !wrapSeconds)) {
                    samples.append({next.last().id, {std::nullopt, unit, {}, SensorStatus::Error}});
                    continue;
                }
            }
            const auto time = *reading.sampledAt;
            m_baselines.insert(cpu.number, {cpu, *cppc.identity, after, time, wrapSeconds});
            if (continuous) {
                const auto& before = baseline->counters;
                const auto elapsed = std::chrono::duration<long double>(time - baseline->time).count();
                const bool safeWindow = elapsed > 0 && (!wrapSeconds || *wrapSeconds == 0
                    || elapsed < static_cast<long double>(*wrapSeconds));
                if (safeWindow && after.referencePerf == before.referencePerf && after.nominalMHz == before.nominalMHz
                    && after.reference > before.reference && after.delivered >= before.delivered) {
                    const auto deltaRef = after.reference - before.reference;
                    const auto deltaDel = after.delivered - before.delivered;
                    const auto value = static_cast<double>(static_cast<long double>(after.referencePerf)
                                                           * deltaDel / deltaRef);
                    if (std::isfinite(value)) {
                        reading.value = value;
                        reading.status = SensorStatus::Fresh;
                    }
                }
            }
        }
        samples.append({next.last().id, std::move(reading)});
    }
    catalogUpdated |= m_catalog.size() != next.size();
    m_catalog = std::move(next);
    return samples;
}

QList<SensorSample> CpuCppcTelemetry::unavailable()
{
    m_baselines.clear();
    QList<SensorSample> samples;
    samples.reserve(m_catalog.size());
    for (const auto& entry : std::as_const(m_catalog)) {
        samples.append({entry.id, {std::nullopt, entry.unit, {}, SensorStatus::Unavailable}});
    }
    return samples;
}
}
