#include "sensors/CpuRdpruTelemetry.h"

#include <QJsonArray>
#include "sensors/SysfsInput.h"

#include <QCoreApplication>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <algorithm>
#include <cerrno>
#include <unistd.h>

namespace lhm {
namespace {
const auto unit = QStringLiteral("MHz");
constexpr qsizetype maxReply = 2 * 1024 * 1024;
constexpr quint64 minWindowNs = 10'000'000;
constexpr quint64 maxWindowNs = 20'000'000'000;
// A loose corruption guard for the supported Vermeer counters, not a clock reference.
constexpr quint64 maxTicksPerNs = 10;

SensorMetadata metadata(const LogicalCpuTopology& cpu, const SensorComponent& group, bool busy)
{
    const auto number = QString::number(cpu.number);
    const auto channel = busy ? QStringLiteral("aperf-mperf-window") : QStringLiteral("aperf-window");
    const auto quantity = busy ? QStringLiteral("busy-frequency") : QStringLiteral("effective-frequency");
    const char* detail = busy ? QT_TRANSLATE_NOOP("CpuRdpruTelemetry",
        "Average frequency during the active part of the observation interval as measured by AMD APERF and MPERF. The reference rate is verified on this logical CPU.")
        : QT_TRANSLATE_NOOP("CpuRdpruTelemetry",
        "Average effective frequency over the entire observation interval of this logical CPU, including idle time. Calculated from AMD APERF counter deltas.");
    return {{QStringLiteral("system-telemetry"), QStringLiteral("cpu/") + number, channel, quantity},
        {}, group.name, QStringLiteral("system-telemetry"), QStringLiteral("AMD RDPRU"), unit, unit, group,
        false, {"SystemTelemetrySource", QT_TRANSLATE_NOOP("SystemTelemetrySource", "CPU %1"), number},
        cpu, std::nullopt, std::nullopt, {"CpuRdpruTelemetry", detail}};
}

SensorReading makeReading(std::optional<double> value, const QDateTime& wall,
                          std::chrono::steady_clock::time_point sampledAt)
{
    if (!value) {
        return {std::nullopt, unit, {}};
    }
    return {value, unit, wall, SensorStatus::Fresh, false, sampledAt};
}
}

CpuRdpruTelemetry::CpuRdpruTelemetry(Reader reader, QString sysRoot)
    : m_reader(std::move(reader)), m_sysRoot(std::move(sysRoot))
{
}

QByteArray CpuRdpruTelemetry::readNative()
{
    const auto program = QCoreApplication::applicationDirPath() + QStringLiteral("/linux-hw-monitor-rdpru");
    if (::access(QFile::encodeName(program).constData(), X_OK) != 0) {
        if (errno == EACCES || errno == EPERM)
            return QByteArrayLiteral("RDPRU1 unavailable access_denied 0\n");
        if (errno == ENOENT || errno == ENOTDIR)
            return QByteArrayLiteral("RDPRU1 unavailable helper_missing 0\n");
        return QByteArrayLiteral("RDPRU1 unavailable helper_start_failed 0\n");
    }
    if (!QFileInfo(program).isFile())
        return QByteArrayLiteral("RDPRU1 unavailable helper_start_failed 0\n");
    QProcess process;
    process.setProgram(program);
    process.setStandardErrorFile(QProcess::nullDevice());
    process.setStandardInputFile(QProcess::nullDevice());
    process.start(QIODevice::ReadOnly);
    if (!process.waitForFinished(200)) {
        if (process.error() == QProcess::FailedToStart) {
            return QByteArrayLiteral("RDPRU1 unavailable helper_start_failed 0\n");
        }
        if (process.state() != QProcess::NotRunning) {
            process.kill();
            process.waitForFinished(100);
        }
        return QByteArrayLiteral("RDPRU1 unavailable helper_timeout 0\n");
    }
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
        return QByteArrayLiteral("RDPRU1 unavailable read_error 0\n");
    }
    return process.readAllStandardOutput();
}

void CpuRdpruTelemetry::reset()
{
    m_catalog.clear();
    m_baselines.clear();
    m_disabledStatus.clear();
    m_resume = rapl::ResumeTracker{};
    m_diagnostics.clear();
}

CpuRdpruTelemetry::Frequencies CpuRdpruTelemetry::frequencies(const Counters& before, const Counters& after)
{
    if (after.rawNs <= before.rawNs || after.tsc <= before.tsc)
        return {.failure = "clock_not_monotonic"};
    if (after.aperf < before.aperf || after.mperf < before.mperf)
        return {.failure = "counter_decreased"};
    const auto ns = after.rawNs - before.rawNs;
    const auto tsc = after.tsc - before.tsc;
    const auto aperf = after.aperf - before.aperf;
    const auto mperf = after.mperf - before.mperf;
    if (ns < minWindowNs || ns > maxWindowNs)
        return {.failure = "window_out_of_range"};
    if (tsc > maxTicksPerNs * ns || aperf > maxTicksPerNs * ns || mperf > maxTicksPerNs * ns)
        return {.failure = "counter_delta_out_of_range"};
    if (mperf == 0 && aperf != 0)
        return {.failure = "zero_mperf_with_aperf_activity"};
    const auto effectiveMHz = 1000.0L * aperf / ns;
    Frequencies result{.effective = static_cast<double>(effectiveMHz)};
    if (mperf == 0) {
        result.busyFailure = "zero_mperf_delta";
        return result;
    }
    const auto referenceHz = 1'000'000'000.0L * tsc / ns;
    const auto compatible = [referenceHz](quint64 verifiedHz) {
        return referenceHz >= 0.98L * verifiedHz && referenceHz <= 1.02L * verifiedHz;
    };
    if (compatible(before.verifiedReferenceHz) && compatible(after.verifiedReferenceHz)) {
        if (static_cast<long double>(mperf) > 1.01L * tsc) {
            return {.failure = "mperf_exceeds_reference"};
        }
        if (aperf == 0) {
            result.busyFailure = "zero_aperf_delta";
            return result;
        }
        const auto busyMHz = effectiveMHz * tsc / mperf;
        if (busyMHz <= 1000.0L * maxTicksPerNs) {
            result.busy = static_cast<double>(busyMHz);
            result.referenceHz = static_cast<double>(referenceHz);
        } else {
            result.busyFailure = "busy_frequency_out_of_range";
        }
    } else {
        result.busyFailure = "reference_not_verified";
    }
    return result;
}

QList<SensorSample> CpuRdpruTelemetry::read(const QMap<int, LogicalCpuTopology>& topology,
                                             const QMap<int, SensorComponent>& components,
                                             bool sample, bool& catalogUpdated)
{
    using namespace Qt::StringLiterals;
    const auto query = [](QString status, bool attempted) {
        return QJsonObject{{u"api"_s, u"linux-hw-monitor-rdpru"_s}, {u"field"_s, u"aperf_mperf"_s},
            {u"status"_s, status}, {u"request_attempted"_s, attempted},
            {u"clock"_s, u"CLOCK_MONOTONIC_RAW"_s}, {u"unit"_s, u"counter_ticks"_s}};
    };
    m_diagnostics.clear();
    if (!m_reader || !m_disabledStatus.isEmpty()) {
        m_diagnostics.append({query(m_reader ? m_disabledStatus : u"reader_disabled"_s, false)});
        return {};
    }
    const bool resumedBeforeSweep = m_resume.resumed(m_sysRoot);
    if (resumedBeforeSweep)
        m_baselines.clear();
    const auto reply = m_reader();
    if (m_resume.resumed(m_sysRoot)) {
        m_diagnostics.append({query(u"suspend_boundary"_s, true)});
        return unavailable();
    }
    const auto sampledAt = std::chrono::steady_clock::now();
    const auto wall = QDateTime::currentDateTimeUtc();
    constexpr QByteArrayView unavailableHeader("RDPRU1 unavailable ");
    const bool legacyUnsupported = reply == "RDPRU1 unsupported\n";
    if (legacyUnsupported || reply.startsWith(unavailableHeader)) {
        const auto fields = legacyUnsupported ? QList<QByteArray>{}
            : reply.sliced(unavailableHeader.size()).trimmed().split(' ');
        const auto status = legacyUnsupported ? u"unsupported_cpu_or_helper"_s : QString::fromLatin1(fields.first());
        const bool profileRejected = status == u"profile_not_matched" || status == u"cpu_capability_absent";
        const bool disabled = profileRejected || status == u"instruction_fault" || status == u"unsupported_cpu_or_helper";
        const bool helperUnavailable = status == u"helper_missing" || status == u"access_denied"
            || status == u"helper_start_failed";
        if (legacyUnsupported
            || (fields.size() == 2 && (fields.last() == "0" || fields.last() == "1")
                && (disabled || helperUnavailable || status == u"read_error" || status == u"helper_timeout"))) {
            auto diagnostic = query(status, legacyUnsupported || fields.last() == "1");
            diagnostic.insert(u"stage"_s, helperUnavailable ? u"helper_launch"_s
                : profileRejected ? u"cpu_qualification"_s : u"counter_read"_s);
            m_diagnostics.append({std::move(diagnostic)});
            if (disabled) {
                catalogUpdated |= !m_catalog.isEmpty();
                m_catalog.clear();
                m_disabledStatus = status;
            }
            return unavailable();
        }
    }

    constexpr QByteArrayView header("RDPRU1 supported\n");
    if (reply.size() > maxReply || !reply.startsWith(header) || !reply.endsWith('\n')) {
        m_diagnostics.append({query(reply.isEmpty() ? u"helper_timeout_or_read_error"_s : u"invalid_helper_reply"_s, true)});
        return unavailable();
    }
    QMap<int, Counters> counters;
    QByteArrayView rows(reply);
    rows = rows.sliced(header.size());
    using sysfsInput::unsignedNumber;
    while (!rows.isEmpty()) {
        const auto end = rows.indexOf('\n');
        const auto fields = rows.first(end).toByteArray().split(' ');
        if (fields.size() != 6) {
            m_diagnostics.append({query(u"invalid_helper_reply"_s, true)});
            return unavailable();
        }
        const auto number = unsignedNumber<int>(fields[0]);
        const auto aperf = unsignedNumber<quint64>(fields[1]);
        const auto mperf = unsignedNumber<quint64>(fields[2]);
        const auto time = unsignedNumber<quint64>(fields[3]);
        const auto tsc = unsignedNumber<quint64>(fields[4]);
        const auto verifiedHz = unsignedNumber<quint64>(fields[5]);
        if (!number || !aperf || !mperf || !time || *time == 0 || !tsc || *tsc == 0
            || !verifiedHz || *verifiedHz > maxTicksPerNs * 1'000'000'000ULL || counters.contains(*number)) {
            m_diagnostics.append({query(u"invalid_helper_reply"_s, true)});
            return unavailable();
        }
        counters.insert(*number, {*aperf, *mperf, *time, *tsc, *verifiedHz});
        rows = rows.sliced(end + 1);
    }

    QMap<int, bool> known;
    for (const auto& row : std::as_const(m_catalog)) {
        auto previous = *row.logicalCpu;
        const auto current = topology.constFind(previous.number);
        if (current != topology.cend()) {
            previous.online = current->online;
            if (previous == *current) {
                known[previous.number] |= row.id.quantity == u"busy-frequency";
            }
        }
    }
    const auto baselines = std::exchange(m_baselines, {});
    QList<SensorMetadata> next;
    QList<SensorSample> samples;
    for (const auto& cpu : topology) {
        const auto group = components.constFind(cpu.physicalPackage.value_or(-1));
        const auto current = counters.constFind(cpu.number);
        const bool present = current != counters.cend() && cpu.online != false;
        const auto previous = known.constFind(cpu.number);
        if (!cpu.directoryIdentity || group == components.cend() || (!present && previous == known.cend())) {
            continue;
        }
        const bool busyKnown = (present && current->verifiedReferenceHz != 0) || (previous != known.cend() && *previous);
        auto effectiveRow = metadata(cpu, *group, false);
        next.append(effectiveRow);
        if (busyKnown) {
            next.append(metadata(cpu, *group, true));
        }
        if (!sample) {
            continue;
        }

        Frequencies clocks;
        QJsonArray pair;
        std::optional<quint64> windowNs;
        const auto counter = [](const Counters& c) {
            return QJsonObject{{u"aperf"_s, QString::number(c.aperf)}, {u"mperf"_s, QString::number(c.mperf)},
                {u"monotonic_raw_ns"_s, QString::number(c.rawNs)}, {u"tsc"_s, QString::number(c.tsc)},
                {u"verified_reference_hz"_s, QString::number(c.verifiedReferenceHz)}};
        };
        if (present) {
            const auto old = baselines.constFind(cpu.number);
            if (old != baselines.cend() && old->cpu == cpu) {
                clocks = frequencies(old->counters, *current);
                if (current->rawNs > old->counters.rawNs)
                    windowNs = current->rawNs - old->counters.rawNs;
                pair.append(counter(old->counters));
            }
            pair.append(counter(*current));
            // An invalid window can end on a damaged sample. Wait for an independent
            // snapshot to seed the next window rather than measuring from that sample.
            if (old == baselines.cend() || old->cpu != cpu || clocks.effective) {
                m_baselines.insert(cpu.number, {cpu, *current});
            }
        }
        auto observation = query(!present ? u"logical_cpu_not_sampled"_s : pair.size() == 1 ? u"waiting_for_pair"_s
            : clocks.effective ? u"read"_s : u"invalid_counter_interval"_s, true);
        observation.insert(u"logical_cpu"_s, cpu.number);
        if (cpu.physicalPackage)
            observation.insert(u"package"_s, *cpu.physicalPackage);
        if (cpu.core)
            observation.insert(u"core"_s, *cpu.core);
        observation.insert(u"pair"_s, pair);
        if (windowNs)
            observation.insert(u"window_ns"_s, QString::number(*windowNs));
        if (clocks.failure)
            observation.insert(u"reason"_s, QString::fromLatin1(clocks.failure));
        else if (resumedBeforeSweep)
            observation.insert(u"reason"_s, u"suspend_boundary"_s);
        observation.insert(u"sampled_at"_s, wall.toString(Qt::ISODateWithMs));
        if (busyKnown) {
            auto busy = observation;
            busy.remove(u"pair"_s);
            busy.insert(u"field"_s, u"busy_frequency_from_aperf_mperf"_s);
            busy.insert(u"unit"_s, unit);
            busy.insert(u"status"_s, clocks.busy ? u"read"_s : u"no_qualified_active_counter_ratio"_s);
            if (clocks.busyFailure)
                busy.insert(u"reason"_s, QString::fromLatin1(clocks.busyFailure));
            if (clocks.referenceHz) {
                busy.insert(u"reference_hz"_s, *clocks.referenceHz);
                busy.insert(u"reference_origin"_s, u"tsc_rate_verified_against_mperf"_s);
            }
            busy.insert(u"value"_s, clocks.busy ? QJsonValue(*clocks.busy) : QJsonValue(QJsonValue::Null));
            m_diagnostics.append({std::move(busy), next.last().id});
        }
        observation.insert(u"effective_mhz"_s, clocks.effective ? QJsonValue(*clocks.effective) : QJsonValue(QJsonValue::Null));
        m_diagnostics.append({std::move(observation), effectiveRow.id});
        samples.append({effectiveRow.id, makeReading(clocks.effective, wall, sampledAt)});
        if (busyKnown) {
            samples.append({next.last().id, makeReading(clocks.busy, wall, sampledAt)});
        }
    }
    if (sample && m_diagnostics.isEmpty())
        m_diagnostics.append({query(u"no_matched_logical_cpu_counters"_s, true)});
    catalogUpdated |= !std::ranges::equal(next, m_catalog, [](const SensorMetadata& a, const SensorMetadata& b) {
        return a.id == b.id && a.logicalCpu == b.logicalCpu && a.physicalComponent == b.physicalComponent;
    });
    m_catalog = std::move(next);
    return samples;
}

QList<SensorSample> CpuRdpruTelemetry::unavailable()
{
    m_baselines.clear();
    QList<SensorSample> samples;
    samples.reserve(m_catalog.size());
    for (const auto& row : std::as_const(m_catalog)) {
        samples.append({row.id, {std::nullopt, unit, {}}});
    }
    return samples;
}
}
