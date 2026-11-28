#include "sensors/CpuVidSource.h"

#include "sensors/RaplDiscovery.h"
#include "sensors/HardwareComponentDiscovery.h"
#include "sensors/HardwareProfileRegistry.h"
#include "sensors/SmuPmFrameReader.h"
#include "sensors/SysfsInput.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSet>
#include <algorithm>
#include <charconv>
#include <ctime>

namespace lhm {
namespace {
using namespace std::chrono;
using namespace std::chrono_literals;
constexpr auto maximumAge = 2500ms;
constexpr char context[] = "CpuVidSource";
const auto unit = QStringLiteral("V");
const auto packageKey = QStringLiteral("cpu-package/0");

std::optional<quint64> decodeWord(const QJsonValue& field, qsizetype width)
{
    const auto digits = field.toString().toLatin1();
    if (digits.size() != width) {
        return std::nullopt;
    }
    quint64 word = 0;
    const auto end = digits.constData() + digits.size();
    const auto parsed = std::from_chars(digits.constData(), end, word, 16);
    if (parsed.ec != std::errc{} || parsed.ptr != end) {
        return std::nullopt;
    }
    return word;
}

std::optional<double> decodeVid(quint64 word, unsigned shift)
{
    const auto code = (word >> shift) & 0xff;
    return code < 0xf8 ? std::optional{static_cast<double>(0xf8 - code) / 160.0} : std::nullopt;
}

bool matchesRenoir(const QString& sysRoot, const QString& procRoot)
{
    const auto& scope = telemetry::renoirAssemblyProfile().applicability;
    const auto dmi = sysRoot + QStringLiteral("/class/dmi/id/");
    const auto attribute = [&](const QString& name) {
        return QString::fromUtf8(sysfsInput::readFile(dmi + name).data.trimmed());
    };
    if (attribute(QStringLiteral("board_vendor")) != scope.firmware.boardVendor
        || attribute(QStringLiteral("board_name")) != scope.firmware.boardName
        || attribute(QStringLiteral("bios_version")) != scope.firmware.biosVersion
        || sysfsInput::readFile(procRoot + QStringLiteral("/version_signature")).data.trimmed()
            != "Ubuntu 7.0.0-43.43-generic 7.0.14") {
        return false;
    }
    const auto cpus = parseProcessorInfo(sysfsInput::readFile(procRoot + QStringLiteral("/cpuinfo"), processorInfoLimit), true);
    return !cpus.isEmpty() && std::ranges::all_of(cpus, [&](const auto& cpu) {
        return cpu.vendor == u"AuthenticAMD" && cpu.family == scope.cpu.family && cpu.modelId == scope.cpu.model
            && cpu.stepping == scope.cpu.stepping && cpu.model == u"AMD Ryzen 7 4800H with Radeon Graphics"
            && cpu.flags.contains(QStringLiteral("msr")) && !cpu.flags.contains(QStringLiteral("hypervisor"));
    });
}
}

CpuVidSource::CpuVidSource(QString framePath, QString sysRoot, QString procRoot, QString collectorPath)
    : m_framePath(std::move(framePath)), m_sysRoot(std::move(sysRoot)), m_procRoot(std::move(procRoot)),
      m_collectorPath(std::move(collectorPath))
{
}

QString CpuVidSource::sourceId() const { return Id.toString(); }

std::chrono::milliseconds CpuVidSource::pollInterval() const { return 1s; }

QList<SensorMetadata> CpuVidSource::discover()
{
    using namespace Qt::StringLiterals;
    m_lastTimestamp = 0;
    m_catalogUpdated = false;
    m_collectorProfile = CollectorProfile::Unknown;
    const auto cpus = parseProcessorInfo(sysfsInput::readFile(m_procRoot + u"/cpuinfo"_s, processorInfoLimit), true);
    if (cpus.isEmpty() || std::ranges::any_of(cpus, [](const auto& cpu) {
            return cpu.vendor.isEmpty() || !cpu.family || !cpu.modelId || !cpu.stepping;
        })) {
        return m_catalog;
    }
    const auto cpuMatches = [&](int family, int model, int stepping) {
        return std::ranges::all_of(cpus, [&](const auto& cpu) {
            return cpu.vendor == u"AuthenticAMD" && cpu.family == family && cpu.modelId == model
                && cpu.stepping == stepping && !cpu.flags.contains(u"hypervisor"_s);
        });
    };
    if (cpuMatches(0x19, 0x21, 0))
        m_collectorProfile = CollectorProfile::Vermeer;
    else if (cpuMatches(0x17, 0x60, 1))
        m_collectorProfile = CollectorProfile::Renoir;
    else
        m_collectorProfile = CollectorProfile::Unsupported;
    return m_catalog;
}

std::optional<QList<SensorMetadata>> CpuVidSource::takeUpdatedCatalog()
{
    return std::exchange(m_catalogUpdated, false) ? std::optional{m_catalog} : std::nullopt;
}

void CpuVidSource::createCatalog(bool renoir)
{
    const SensorComponent fallback{packageKey, renoir ? QStringLiteral("AMD Ryzen 7 4800H with Radeon Graphics")
                                                       : QStringLiteral("AMD Ryzen 9 5950X"), SensorComponentKind::Processor,
                                   false, QStringLiteral("system-telemetry")};
    const auto topology = rapl::discoverTopology(m_sysRoot, m_procRoot);
    const auto component = topology.packages.value(0, fallback);
    QSet<int> confirmedCores;
    for (const auto& cpu : topology.cpus) {
        if (cpu.packageFromSysfs && cpu.coreFromSysfs && cpu.logical.physicalPackage == 0 && cpu.logical.core) {
            confirmedCores.insert(*cpu.logical.core);
        }
    }
    const auto append = [&](const QString& channel, const QString& origin, LocalizedText name,
                            const char* description, int order, bool ratio = false) {
        const auto quantity = ratio ? QStringLiteral("ratio") : QStringLiteral("voltage");
        const auto rowUnit = ratio ? QStringLiteral("×") : unit;
        SensorMetadata metadata{{sourceId(), packageKey, channel, quantity}, {}, component.name,
                                sourceId(), origin, rowUnit, rowUnit, component, false, std::move(name)};
        metadata.userDescription = {context, description};
        metadata.displayOrder = order;
        metadata.decimalPlaces = 2;
        if (!ratio) {
            metadata.placement = SensorPlacement{component, SensorDisplayGroup::CoreVid, order < 0};
        }
        if (confirmedCores.contains(order)) {
            metadata.cpuLocation = CpuSensorLocation{CpuSensorLocation::Core, order, 0};
        }
        m_catalog.append(std::move(metadata));
    };
    for (int core = 0; core < (renoir ? RenoirCoreCount : CoreCount); ++core) {
        append(QStringLiteral("core/%1").arg(core), QStringLiteral("MSR 0xC0010293"),
               {context, QT_TRANSLATE_NOOP("CpuVidSource", "Core %1 VID"), QString::number(core)},
               QT_TRANSLATE_NOOP("CpuVidSource", "Voltage requested by this physical core, sampled on its first SMT thread."),
               core);
    }
    m_catalogUpdated = true;
    m_renoir = renoir;
    if (!renoir) {
        append(QStringLiteral("effective"), QStringLiteral("SMN 0x5A050"),
           {context, QT_TRANSLATE_NOOP("CpuVidSource", "CPU Core VID (Effective)")},
           QT_TRANSLATE_NOOP("CpuVidSource", "Effective voltage request reported for the whole processor."), -1);
    }
    for (int core = 0; core < (renoir ? RenoirCoreCount : CoreCount); ++core) {
        append(QStringLiteral("ratio/%1").arg(core), QStringLiteral("MSR 0xC0010293"),
               {context, QT_TRANSLATE_NOOP("CpuVidSource", "Core %1 frequency multiplier"), QString::number(core)},
               QT_TRANSLATE_NOOP("CpuVidSource", "Frequency multiplier sampled on the first SMT thread of this physical core."),
               core, true);
    }
}

QList<SensorSample> CpuVidSource::unavailable() const
{
    QList<SensorSample> samples;
    for (const auto& sensor : m_catalog) {
        samples.append({sensor.id, {.value = std::nullopt, .unit = sensor.unit, .receivedAt = {}}});
    }
    return samples;
}

QList<SensorSample> CpuVidSource::read()
{
    using namespace Qt::StringLiterals;
    const auto fail = [&](QString reason, int error = 0, QString stage = u"frame_validation"_s, bool attempted = true) {
        m_queryObservations = {{QJsonObject{{u"field"_s, u"vid_frame"_s}, {u"api"_s, u"cpu_vid_service_frame"_s},
            {u"status"_s, reason}, {u"stage"_s, stage}, {u"request_attempted"_s, attempted},
            {u"hardware_request_attempted"_s, attempted ? QJsonValue(QJsonValue::Null) : QJsonValue(false)},
            {u"errno"_s, error},
            {u"sampled_at"_s, QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs)}}}};
        return unavailable();
    };
    if (m_collectorProfile == CollectorProfile::Unsupported)
        return fail(u"profile_not_matched"_s, 0, u"cpu_profile"_s, false);
    const auto frame = sysfsInput::readFile(m_framePath, 4096);
    if (frame.status != SensorStatus::Fresh) {
        if ((frame.errorNumber == ENOENT || frame.errorNumber == ENOTDIR)
            && m_collectorProfile != CollectorProfile::Unknown) {
            const auto collector = !m_collectorPath.isEmpty() ? m_collectorPath
                : m_collectorProfile == CollectorProfile::Vermeer ? u"/usr/local/libexec/linux-hw-monitor/vid/collect.py"_s
                                                                 : u"/usr/libexec/linux-hw-monitor/vid/collect.py"_s;
            struct stat info{};
            if (::stat(QFile::encodeName(collector).constData(), &info) != 0) {
                const int error = errno;
                if (error == ENOENT || error == ENOTDIR)
                    return fail(u"helper_missing"_s, error, u"collector_path"_s);
                return fail(error == EACCES || error == EPERM ? u"access_denied"_s : u"read_error"_s,
                            error, u"collector_path"_s);
            }
            if (!S_ISREG(info.st_mode))
                return fail(u"helper_invalid"_s, 0, u"collector_path"_s);
        }
        return fail(frame.errorNumber == EACCES || frame.errorNumber == EPERM ? u"access_denied"_s
            : frame.errorNumber == ENOENT || frame.errorNumber == ENOTDIR ? u"service_publication_missing"_s : u"read_error"_s,
            frame.errorNumber, u"frame_open_or_read"_s);
    }
    const auto object = QJsonDocument::fromJson(frame.data).object();
    const auto cores = object.value(u"cores").toArray();
    const auto captured = sysfsInput::unsignedNumber<qint64>(object.value(u"monotonicNs").toString().toLatin1());
    const int version = object.value(u"version").toInt();
    const bool renoir = version == 2 && object.value(u"profile").toString() == telemetry::renoirAssemblyProfile().id;
    const int coreCount = renoir ? RenoirCoreCount : CoreCount;
    if ((version != 1 && !renoir) || cores.size() != coreCount || !captured
        || (m_collectorProfile == CollectorProfile::Renoir && !renoir)
        || (m_collectorProfile == CollectorProfile::Vermeer && renoir)
        || (!m_catalog.isEmpty() && renoir != m_renoir)
        || *captured <= 0 || *captured < m_lastTimestamp) {
        return fail(u"invalid_frame_shape_or_profile"_s);
    }
    const auto boot = sysfsInput::readFile(m_procRoot + QStringLiteral("/sys/kernel/random/boot_id"), 64).data.trimmed();
    const auto suspend = sysfsInput::readFile(m_sysRoot + QStringLiteral("/power/suspend_stats/success"), 32);
    const auto suspendCount = sysfsInput::unsignedNumber<int>(suspend.data);
    if (boot.isEmpty() || object.value(u"bootId").toString() != QString::fromLatin1(boot)
        || !suspendCount || object.value(u"suspendCount").toInt(-1) != *suspendCount) {
        return fail(u"boot_or_resume_generation_mismatch"_s);
    }
    timespec now{};
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        return fail(u"monotonic_clock_unavailable"_s);
    }
    const auto age = seconds(now.tv_sec) + nanoseconds(now.tv_nsec) - nanoseconds(*captured);
    if (age < 0ns || age > maximumAge) {
        return fail(u"stale_or_future_frame"_s);
    }
    if (*captured == m_lastTimestamp) {
        return {};
    }

    const int ratioStart = coreCount + (renoir ? 0 : 1);
    QList<std::optional<double>> values(ratioStart + coreCount);
    for (int core = 0; core < coreCount; ++core) {
        if (const auto word = decodeWord(cores.at(core), 16)) {
            values[core] = decodeVid(*word, 14);
            const auto divisor = (*word >> 8) & 0x3f;
            if (divisor != 0 && (!renoir || (*word & 0xff) != 0)) {
                values[ratioStart + core] = 2.0 * static_cast<double>(*word & 0xff)
                    / static_cast<double>(divisor);
            }
        }
    }
    if (!renoir) {
        if (const auto word = decodeWord(object.value(u"effective"), 8)) {
            values[CoreCount] = decodeVid(*word, 24);
        }
    }
    if (m_catalog.isEmpty()) {
        if (std::ranges::none_of(values, [](const auto& value) { return value.has_value(); })) {
            return fail(u"no_valid_vid_or_ratio_fields"_s);
        }
        if (renoir && !matchesRenoir(m_sysRoot, m_procRoot)) {
            return fail(u"profile_not_matched"_s);
        }
        createCatalog(renoir);
    }
    m_lastTimestamp = *captured;
    const auto sampledAt = steady_clock::now() - age;
    const auto receivedAt = QDateTime::currentDateTimeUtc().addMSecs(-duration_cast<milliseconds>(age).count());
    QList<SensorSample> samples;
    samples.reserve(m_catalog.size());
    m_queryObservations.clear();
    for (qsizetype i = 0; i < values.size(); ++i) {
        const auto& sensor = m_catalog.at(i);
        SensorReading reading{.value = values[i], .unit = sensor.unit, .receivedAt = {}};
        if (reading.value) {
            reading.status = SensorStatus::Fresh;
            reading.sampledAt = sampledAt;
            reading.receivedAt = receivedAt;
        }
        const bool effective = i == CoreCount && !renoir;
        const bool ratio = i >= ratioStart;
        const auto raw = effective ? object.value(u"effective") : cores.at(ratio ? i - ratioStart : i);
        const auto word = decodeWord(raw, effective ? 8 : 16);
        QJsonObject query{{u"field"_s, sensor.id.channel}, {u"api"_s, sensor.originalName},
            {u"request_attempted"_s, true}, {u"status"_s, reading.value ? u"read"_s : u"field_invalid_or_missing"_s},
            {u"measurement_kind"_s, ratio ? u"frequency_ratio"_s : u"voltage_request"_s},
            {u"raw_word"_s, word ? raw : QJsonValue(QJsonValue::Null)},
            {u"frame_version"_s, version}, {u"package"_s, 0},
            {u"core"_s, sensor.cpuLocation ? QJsonValue(sensor.cpuLocation->number)
                : QJsonValue(QJsonValue::Null)},
            {u"unit"_s, sensor.unit}, {u"value"_s, reading.value ? QJsonValue(*reading.value) : QJsonValue(QJsonValue::Null)},
            {u"sampled_at"_s, receivedAt.toString(Qt::ISODateWithMs)}, {u"monotonic_ns"_s, QString::number(*captured)}};
        if (!ratio && word)
            query.insert(u"vid_code"_s, static_cast<int>((*word >> (effective ? 24 : 14)) & 0xff));
        m_queryObservations.append({std::move(query), sensor.id});
        samples.append({sensor.id, std::move(reading)});
    }
    return samples;
}

std::optional<telemetry::SourceObservation> CpuVidSource::telemetryObservation() const
{
    telemetry::SourceObservation result;
    result.queries = m_queryObservations;
    return result;
}

RenoirBusClockSource::RenoirBusClockSource(QString framePath, QString sysRoot, QString procRoot)
    : m_framePath(std::move(framePath)), m_sysRoot(std::move(sysRoot)), m_procRoot(std::move(procRoot))
{
}

QString RenoirBusClockSource::sourceId() const { return QStringLiteral("renoir-bclk"); }

std::chrono::milliseconds RenoirBusClockSource::pollInterval() const { return 1s; }

QList<SensorMetadata> RenoirBusClockSource::discover()
{
    using namespace Qt::StringLiterals;
    m_id = {};
    m_lastTimestamp = 0;
    m_observation = {{u"field"_s, u"cpu_reference_clock"_s}, {u"api"_s, u"qualified_renoir_fch_snapshot"_s},
        {u"package"_s, 0}, {u"unit"_s, u"MHz"_s}, {u"request_attempted"_s, false}};
    if (!matchesRenoir(m_sysRoot, m_procRoot)) {
        const auto signature = sysfsInput::readFile(m_procRoot + u"/version_signature"_s, 128).data.trimmed();
        m_observation.insert(u"kernel_signature"_s, QString::fromLatin1(signature));
        const auto board = sysfsInput::readFile(m_sysRoot + u"/class/dmi/id/board_name"_s).data.trimmed();
        m_observation.insert(u"status"_s, board == "G713IC" && signature != "Ubuntu 7.0.0-43.43-generic 7.0.14"
            ? u"kernel_signature_not_qualified"_s : u"profile_not_matched"_s);
        return {};
    }
    const auto topology = rapl::discoverTopology(m_sysRoot, m_procRoot);
    const SensorComponent fallback{packageKey, QStringLiteral("AMD Ryzen 7 4800H with Radeon Graphics"),
        SensorComponentKind::Processor, false, QStringLiteral("system-telemetry")};
    const auto component = topology.packages.value(0, fallback);
    m_id = {sourceId(), packageKey, QStringLiteral("clock/bclk"), QStringLiteral("frequency")};
    const auto mhz = QStringLiteral("MHz");
    SensorMetadata metadata{m_id, {}, component.name, sourceId(), QStringLiteral("FCH ACPI MMIO"), mhz, mhz,
        component, false, {"SmuCoreTemperatureSource", QT_TRANSLATE_NOOP("SmuCoreTemperatureSource", "Bus clock (BCLK)")}};
    metadata.userDescription = {"CpuPresentation", QT_TRANSLATE_NOOP("CpuPresentation",
        "Configured processor reference clock read from FCH registers.")};
    metadata.decimalPlaces = 2;
    metadata.placement = SensorPlacement{component, SensorDisplayGroup::Frequency, true};
    return {metadata};
}

QList<SensorSample> RenoirBusClockSource::read()
{
    using namespace Qt::StringLiterals;
    if (m_id.source.isEmpty()) {
        return {};
    }
    SensorReading reading{std::nullopt, QStringLiteral("MHz"), {}, SensorStatus::Unavailable};
    m_observation.insert(u"request_attempted"_s, true);
    m_observation.insert(u"sampled_at"_s, QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs));
    const auto unavailable = [&](QString reason) {
        m_observation.insert(u"status"_s, reason);
        m_observation.remove(u"boottime_ns"_s);
        m_observation.remove(u"value"_s);
        return QList<SensorSample>{{m_id, reading}};
    };
    const auto frame = sysfsInput::readFile(m_framePath, 160);
    const auto fields = frame.data.trimmed().split(' ');
    if (frame.status != SensorStatus::Fresh) {
        m_observation.insert(u"errno"_s, frame.errorNumber);
        return unavailable(frame.errorNumber == EACCES || frame.errorNumber == EPERM ? u"access_denied"_s
            : frame.errorNumber == ENOENT ? u"service_publication_missing"_s : u"read_error"_s);
    }
    m_observation.remove(u"errno"_s);
    if (fields.size() != 7 || fields[0] != "LHM-FCH-1")
        return unavailable(u"invalid_fch_frame_format"_s);
    const auto timestamp = sysfsInput::unsignedNumber<qint64>(fields[1]);
    const auto resumes = sysfsInput::unsignedNumber<int>(fields[2]);
    const auto currentResumes = sysfsInput::unsignedNumber<int>(sysfsInput::readFile(
        m_sysRoot + QStringLiteral("/power/suspend_stats/success"), 32).data);
    timespec now{};
    if (!timestamp || *timestamp <= 0 || *timestamp < m_lastTimestamp || !resumes || resumes != currentResumes
        || clock_gettime(CLOCK_BOOTTIME, &now) != 0) {
        return unavailable(u"timestamp_or_resume_generation_invalid"_s);
    }
    const auto age = seconds(now.tv_sec) + nanoseconds(now.tv_nsec) - nanoseconds(*timestamp);
    if (age < 0ns || age > 5s) {
        return unavailable(u"stale_or_future_frame"_s);
    }
    if (*timestamp == m_lastTimestamp) {
        return {};
    }
    QJsonArray registers;
    for (qsizetype index = 3; index < fields.size(); ++index) {
        const auto word = decodeWord(QJsonValue(QString::fromLatin1(fields[index])), 8);
        if (!word || *word == 0xffffffffU) {
            return unavailable(u"invalid_fch_register"_s);
        }
        registers.append(static_cast<qint64>(*word));
    }
    reading.value = smu::decodeFchBaseClock(registers);
    if (reading.value) {
        reading.status = SensorStatus::Fresh;
        reading.sampledAt = steady_clock::now() - age;
        reading.receivedAt = QDateTime::currentDateTimeUtc().addMSecs(-duration_cast<milliseconds>(age).count());
    }
    m_observation.insert(u"status"_s, reading.value ? u"read"_s : u"fch_decode_rejected"_s);
    m_observation.insert(u"value"_s, reading.value ? QJsonValue(*reading.value) : QJsonValue(QJsonValue::Null));
    m_observation.insert(u"boottime_ns"_s, QString::number(*timestamp));
    m_lastTimestamp = *timestamp;
    return {{m_id, reading}};
}

std::optional<telemetry::SourceObservation> RenoirBusClockSource::telemetryObservation() const
{
    telemetry::SourceObservation result;
    result.queries.append({m_observation, m_id.source.isEmpty() ? std::nullopt : std::optional{m_id}});
    return result;
}
}
