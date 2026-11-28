#include "sensors/PinnaclePowerSource.h"

#include "core/JsonValidation.h"
#include "sensors/HardwareComponentDiscovery.h"
#include "sensors/RaplDiscovery.h"
#include "sensors/SysfsInput.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <algorithm>
#include <cmath>
#include <ctime>

namespace lhm {
namespace {
using namespace Qt::StringLiterals;
using namespace std::chrono;
using namespace std::chrono_literals;

constexpr char context[] = "PinnaclePowerSource";
constexpr QStringView profile = u"pinnacle-ridge-b350f-6203";
using Group = SensorDisplayGroup;

struct Metric {
    const char* channel;
    const char* name;
    const char* quantity;
    const char* unit;
    Group group = Group::RailPower;
};

constexpr Metric rails[]{
    {"svi2/cpu-voltage", QT_TRANSLATE_NOOP("PinnaclePowerSource", "CPU rail voltage (SVI2)"), "voltage", "V"},
    {"svi2/soc-voltage", QT_TRANSLATE_NOOP("PinnaclePowerSource", "SoC rail voltage (SVI2)"), "voltage", "V"},
    {"svi2/cpu-current", QT_TRANSLATE_NOOP("PinnaclePowerSource", "Estimated CPU rail current (SVI2)"), "current", "A"},
    {"svi2/soc-current", QT_TRANSLATE_NOOP("PinnaclePowerSource", "Estimated SoC rail current (SVI2)"), "current", "A"},
    {"svi2/cpu-power", QT_TRANSLATE_NOOP("PinnaclePowerSource", "Calculated CPU rail power (SVI2)"), "power", "W"},
    {"svi2/soc-power", QT_TRANSLATE_NOOP("PinnaclePowerSource", "Calculated SoC rail power (SVI2)"), "power", "W"},
};
constexpr Metric pmTable[]{
    {"pm/cpu-voltage", QT_TRANSLATE_NOOP("PinnaclePowerSource", "CPU telemetry voltage (SMU)"), "voltage", "V"},
    {"pm/soc-voltage", QT_TRANSLATE_NOOP("PinnaclePowerSource", "SoC telemetry voltage (SMU)"), "voltage", "V"},
    {"pm/cpu-current", QT_TRANSLATE_NOOP("PinnaclePowerSource", "CPU telemetry current (SMU)"), "current", "A"},
    {"pm/soc-current", QT_TRANSLATE_NOOP("PinnaclePowerSource", "SoC telemetry current (SMU)"), "current", "A"},
    {"pm/cpu-power", QT_TRANSLATE_NOOP("PinnaclePowerSource", "VDDCR CPU power (SMU)"), "power", "W"},
    {"pm/soc-power", QT_TRANSLATE_NOOP("PinnaclePowerSource", "VDDCR SoC power (SMU)"), "power", "W"},
    {"pm/cpu-telemetry-power", QT_TRANSLATE_NOOP("PinnaclePowerSource", "CPU telemetry power (SMU)"), "power", "W"},
    {"pm/soc-telemetry-power", QT_TRANSLATE_NOOP("PinnaclePowerSource", "SoC telemetry power (SMU)"), "power", "W"},
    {"pm/ppt", QT_TRANSLATE_NOOP("PinnaclePowerSource", "PPT (SMU)"), "power", "W"},
    {"pm/tdc", QT_TRANSLATE_NOOP("PinnaclePowerSource", "TDC (SMU)"), "current", "A"},
    {"pm/edc", QT_TRANSLATE_NOOP("PinnaclePowerSource", "EDC (SMU)"), "current", "A"},
    {"pm/ppt-limit", QT_TRANSLATE_NOOP("PinnaclePowerSource", "PPT limit (SMU)"), "power", "W"},
    {"pm/tdc-limit", QT_TRANSLATE_NOOP("PinnaclePowerSource", "TDC limit (SMU)"), "current", "A"},
    {"pm/edc-limit", QT_TRANSLATE_NOOP("PinnaclePowerSource", "EDC limit (SMU)"), "current", "A"},
    {"pm/ppt-percent", QT_TRANSLATE_NOOP("PinnaclePowerSource", "PPT limit usage (SMU)"), "load", "%"},
    {"pm/tdc-percent", QT_TRANSLATE_NOOP("PinnaclePowerSource", "TDC limit usage (SMU)"), "load", "%"},
    {"pm/edc-percent", QT_TRANSLATE_NOOP("PinnaclePowerSource", "EDC limit usage (SMU)"), "load", "%"},
    {"pm/thermal-reading", QT_TRANSLATE_NOOP("PinnaclePowerSource", "Temperature used by THM (SMU)"), "temperature", "°C", Group::Automatic},
    {"pm/thermal-limit", QT_TRANSLATE_NOOP("PinnaclePowerSource", "THM temperature limit (SMU)"), "temperature", "°C", Group::Automatic},
    {"pm/socket-power", QT_TRANSLATE_NOOP("PinnaclePowerSource", "Socket power (SMU)"), "power", "W", Group::Power},
    {"pm/vddp", QT_TRANSLATE_NOOP("PinnaclePowerSource", "cLDO VDDP voltage (SMU)"), "voltage", "V", Group::Automatic},
    {"pm/memory-fabric-clock", QT_TRANSLATE_NOOP("PinnaclePowerSource", "Coupled Fabric / memory clock (FCLK)"), "frequency", "MHz", Group::Frequency},
};

QByteArray text(const QString& path)
{
    return sysfsInput::readFile(path, 128).data.trimmed();
}

bool requiresDesktopPmId(QStringView channel)
{
    return channel.startsWith(u"pm/ppt") || channel.startsWith(u"pm/tdc") || channel.startsWith(u"pm/edc")
        || channel.startsWith(u"pm/core-") || channel.startsWith(u"pm/l3-")
        || channel == u"pm/memory-fabric-clock" || channel == u"pm/active-cores";
}

bool matchesPinnacle(const QString& sysRoot, const QString& procRoot)
{
    const auto dmi = sysRoot + u"/class/dmi/id/"_s;
    const auto kernel = text(procRoot + u"/version_signature"_s);
    if (text(dmi + u"board_vendor"_s) != "ASUSTeK COMPUTER INC."
        || text(dmi + u"board_name"_s) != "ROG STRIX B350-F GAMING"
        || text(dmi + u"bios_version"_s) != "6203"
        || (kernel != "Ubuntu 7.0.0-43.43-generic 7.0.14" && kernel != "Ubuntu 7.0.0-44.44-generic 7.0.14"))
        return false;
    const auto cpus = parseProcessorInfo(sysfsInput::readFile(procRoot + u"/cpuinfo"_s, processorInfoLimit), true);
    return cpus.size() == 16 && std::ranges::all_of(cpus, [](const auto& cpu) {
        return cpu.vendor == u"AuthenticAMD" && cpu.family == 0x17 && cpu.modelId == 8 && cpu.stepping == 2
            && cpu.model == u"AMD Ryzen 7 2700X Eight-Core Processor" && cpu.flags.contains(u"msr"_s)
            && cpu.flags.contains(u"hw_pstate"_s) && !cpu.flags.contains(u"hypervisor"_s);
    });
}

} // namespace

PinnaclePowerSource::PinnaclePowerSource(QString frame, QString sysRoot, QString procRoot)
    : m_frame(std::move(frame)), m_sysRoot(std::move(sysRoot)), m_procRoot(std::move(procRoot))
{
}

QString PinnaclePowerSource::sourceId() const { return u"pinnacle-cpu-power"_s; }

std::chrono::milliseconds PinnaclePowerSource::pollInterval() const { return 1s; }

QList<SensorMetadata> PinnaclePowerSource::discover()
{
    m_catalog.clear();
    m_queries.clear();
    m_lastTime = 0;
    if (!matchesPinnacle(m_sysRoot, m_procRoot))
        return {};

    const SensorComponent fallback{u"cpu-package/0"_s, u"AMD Ryzen 7 2700X"_s,
        SensorComponentKind::Processor, false, u"system-telemetry"_s};
    const auto topology = rapl::discoverTopology(m_sysRoot, m_procRoot);
    const auto component = topology.packages.value(0, fallback);
    const LocalizedText caveat{context, QT_TRANSLATE_NOOP("PinnaclePowerSource",
        "Experimental live reading. Its interpretation and scale have not been verified on this hardware.")};
    const auto add = [&](QString channel, LocalizedText name, QString quantity, QString unit, QString api,
                         const char* description, Group group) {
        SensorMetadata sensor{{sourceId(), component.key, std::move(channel), std::move(quantity)},
            {}, component.name, sourceId(), std::move(api), unit, unit, component, false, std::move(name)};
        sensor.eligibility = eligibility;
        sensor.readMethod = {sourceId() + u'/' + profile, u"1"_s};
        sensor.semanticCaveat = caveat;
        sensor.userDescription = {context, description};
        sensor.trackStatistics = !sensor.id.channel.endsWith(u"-limit");
        if (group != Group::Automatic) {
            sensor.placement = SensorPlacement{component, group};
        }
        m_catalog.append(std::move(sensor));
    };
    for (int core = 0; core < 8; ++core) {
        add(u"core/%1"_s.arg(core),
            {"CpuVidSource", QT_TRANSLATE_NOOP("CpuVidSource", "Core %1 VID"), QString::number(core)},
            u"voltage"_s, u"V"_s, u"MSR 0xC0010293[21:14]"_s,
            QT_TRANSLATE_NOOP("PinnaclePowerSource", "Voltage requested by the physical core, sampled on its first SMT thread."),
            Group::CoreVid);
        m_catalog.last().cpuLocation = CpuSensorLocation{CpuSensorLocation::Core, core, 0};
        m_catalog.last().displayOrder = core;
        m_catalog.last().decimalPlaces = 3;
        add(u"ratio/%1"_s.arg(core),
            {"CpuVidSource", QT_TRANSLATE_NOOP("CpuVidSource", "Core %1 frequency multiplier"), QString::number(core)},
            u"ratio"_s, u"×"_s, u"MSR 0xC0010293 CurCpuFid/CurCpuDfsId"_s,
            QT_TRANSLATE_NOOP("PinnaclePowerSource", "Current hardware P-state multiplier, calculated as twice the frequency ID divided by the divider ID."),
            Group::CoreRatio);
        m_catalog.last().cpuLocation = CpuSensorLocation{CpuSensorLocation::Core, core, 0};
        m_catalog.last().displayOrder = core;
        m_catalog.last().decimalPlaces = 2;
    }
    for (const auto& thread : topology.cpus) {
        const auto cpu = thread.logical.number;
        const LocalizedText name{"SystemTelemetrySource", QT_TRANSLATE_NOOP("SystemTelemetrySource", "CPU %1"), QString::number(cpu)};
        add(u"thread-effective/%1"_s.arg(cpu), name, u"effective-frequency"_s, u"MHz"_s, u"APERF/MPERF"_s,
            QT_TRANSLATE_NOOP("PinnaclePowerSource", "Effective frequency of this logical CPU over the full interval, including idle time."),
            Group::ThreadEffectiveClock);
        m_catalog.last().logicalCpu = thread.logical;
        m_catalog.last().displayOrder = cpu;
        add(u"thread-busy/%1"_s.arg(cpu), name, u"busy-frequency"_s, u"MHz"_s, u"APERF/MPERF/TSC"_s,
            QT_TRANSLATE_NOOP("PinnaclePowerSource", "Average frequency of this logical CPU during activity, with the reference estimated from the invariant TSC."),
            Group::ThreadBusyClock);
        m_catalog.last().logicalCpu = thread.logical;
        m_catalog.last().displayOrder = cpu;
    }
    const auto pmSlot = [&](QStringView channel, LocalizedText label, QString quantity, QString unit,
                            const char* description, int slot, Group group, SensorPhysicalDomain domain) {
        label.argument = QString::number(slot);
        add(u"pm/"_s + channel + u"/"_s + QString::number(slot), std::move(label),
            std::move(quantity), std::move(unit), u"ryzen_smu / pm_table 0x002b0000"_s, description, group);
        m_catalog.last().physicalLocation = SensorPhysicalLocation{domain, 0, std::nullopt, slot};
        m_catalog.last().displayOrder = slot;
    };
    for (int slot = 0; slot < 8; ++slot) {
        pmSlot(u"core-temperature",
            {"SmuCoreTemperatureSource", QT_TRANSLATE_NOOP("SmuCoreTemperatureSource", "Core temperature (SMU slot %1)")},
            u"temperature"_s, u"°C"_s,
            QT_TRANSLATE_NOOP("PinnaclePowerSource", "Temperature reported for this firmware slot. The mapping to a Linux physical core is unverified."),
            slot, Group::CoreTemperature, SensorPhysicalDomain::CpuCoreSlot);
        pmSlot(u"core-effective", {context, QT_TRANSLATE_NOOP("PinnaclePowerSource", "Effective core clock (SMU slot %1)")},
            u"frequency"_s, u"MHz"_s,
            QT_TRANSLATE_NOOP("PinnaclePowerSource", "Effective frequency reported for this firmware slot. The mapping to a Linux physical core is unverified."),
            slot, Group::CoreEffectiveClock, SensorPhysicalDomain::CpuCoreSlot);
    }
    for (int slot = 0; slot < 2; ++slot) {
        pmSlot(u"l3-temperature", {context, QT_TRANSLATE_NOOP("PinnaclePowerSource", "L3 temperature (SMU slot %1)")},
            u"temperature"_s, u"°C"_s,
            QT_TRANSLATE_NOOP("PinnaclePowerSource", "L3 cache temperature for this Zen+ firmware slot."),
            slot, Group::L3Temperature, SensorPhysicalDomain::CpuCache);
        pmSlot(u"l3-clock", {context, QT_TRANSLATE_NOOP("PinnaclePowerSource", "L3 CCLK (SMU slot %1)")},
            u"frequency"_s, u"MHz"_s,
            QT_TRANSLATE_NOOP("PinnaclePowerSource", "L3 CCLK using the same firmware field as HWiNFO. It is a candidate for estimating effective L3 frequency. The averaging interval is unknown."),
            slot, Group::L3CurrentClock, SensorPhysicalDomain::CpuCache);
    }
    add(u"clock/bclk"_s, {context, QT_TRANSLATE_NOOP("PinnaclePowerSource", "Bus clock estimate (BCLK)")},
        u"frequency"_s, u"MHz"_s, u"TSC / MSR 0xC0010015 / 0xC0010064"_s,
        QT_TRANSLATE_NOOP("PinnaclePowerSource", "TSC frequency divided by the hardware P0 multiplier. The estimate depends on the Linux time source."),
        Group::Frequency);
    add(u"pm/active-cores"_s, {"SmuCoreTemperatureSource",
            QT_TRANSLATE_NOOP("SmuCoreTemperatureSource", "Average active core count")},
        u"other"_s, {}, u"ryzen_smu / pm_table 0x002b0000 · C0"_s, nullptr, Group::Automatic);
    m_catalog.last().userDescription = {"CpuPresentation",
        QT_TRANSLATE_NOOP("CpuPresentation", "Average number of physical cores in the active C0 state over the SMU sampling window.")};
    m_catalog.last().placement = SensorPlacement{component, Group::Automatic, true};
    m_catalog.last().decimalPlaces = 2;
    add(u"dram/total"_s, {context, QT_TRANSLATE_NOOP("PinnaclePowerSource", "DRAM data requests (DF bandwidth)")},
        u"other"_s, u"GB/s"_s, u"perf / amd_df"_s,
        QT_TRANSLATE_NOOP("PinnaclePowerSource", "Estimated volume of 64-byte Data Fabric requests with data, summed across both memory channels per second. The event does not give separate read and write rates."),
        Group::MemoryController);
    for (const auto& metric : rails) {
        const auto channel = QString::fromLatin1(metric.channel);
        const auto* description = channel.endsWith(u"-voltage")
            ? QT_TRANSLATE_NOOP("PinnaclePowerSource", "Voltage telemetry from the SVI2 supply plane.")
            : channel.endsWith(u"-current")
            ? QT_TRANSLATE_NOOP("PinnaclePowerSource", "Estimated from the raw current code using an uncalibrated scale.")
            : QT_TRANSLATE_NOOP("PinnaclePowerSource", "Calculated from SVI2 voltage multiplied by estimated rail current.");
        add(channel, {context, metric.name}, QString::fromLatin1(metric.quantity), QString::fromLatin1(metric.unit),
            u"amd_smn_read / SVI2"_s, description, metric.group);
    }
    for (const auto& metric : pmTable) {
        const auto channel = QString::fromLatin1(metric.channel);
        const auto* description = channel == u"pm/edc" || channel == u"pm/edc-percent"
            ? QT_TRANSLATE_NOOP("PinnaclePowerSource", "The EDC reading is capped at the active EDC limit, as in HWiNFO. The diagnostic report retains the raw word.")
            : channel.endsWith(u"-percent")
            ? QT_TRANSLATE_NOOP("PinnaclePowerSource", "Calculated from a value and its positive limit in the same experimental SMU frame.")
            : channel == u"pm/memory-fabric-clock"
            ? QT_TRANSLATE_NOOP("PinnaclePowerSource", "Infinity Fabric (FCLK) and memory share this clock in the Zen+ firmware table.")
            : QT_TRANSLATE_NOOP("PinnaclePowerSource", "Read from the experimental Zen+ SMU table layout.");
        add(channel, {context, metric.name}, QString::fromLatin1(metric.quantity), QString::fromUtf8(metric.unit),
            u"ryzen_smu / pm_table"_s, description, metric.group);
    }
    return m_catalog;
}

QList<SensorSample> PinnaclePowerSource::read()
{
    if (m_catalog.isEmpty())
        return {};
    const auto missing = [&](QString status, int error = 0) {
        m_queries.clear();
        m_queries.append({QJsonObject{{u"field"_s, u"publication"_s}, {u"api"_s, u"pinnacle_power_frame"_s},
            {u"status"_s, std::move(status)}, {u"request_attempted"_s, true}, {u"errno"_s, error}}});
        QList<SensorSample> result;
        for (const auto& sensor : m_catalog)
            result.append({sensor.id, {.value = std::nullopt, .unit = sensor.unit, .receivedAt = {}}});
        return result;
    };
    const auto input = sysfsInput::readFile(m_frame, 64 * 1024);
    if (input.status != SensorStatus::Fresh) {
        const int error = input.errorNumber;
        return missing(error == ENOENT || error == ENOTDIR ? u"publication_missing"_s
            : error == EACCES || error == EPERM ? u"access_denied"_s : u"read_error"_s, error);
    }
    const auto frame = QJsonDocument::fromJson(input.data).object();
    const auto timestamp = sysfsInput::unsignedNumber<qint64>(frame.value(u"monotonicNs").toString().toLatin1());
    if (frame.value(u"version").toInt() != 1 || frame.value(u"profile").toString() != profile
        || !frame.value(u"values").isObject() || !timestamp || *timestamp <= 0
        || jsonValidation::hasDuplicateMembers(input.data)) {
        return missing(u"invalid_frame"_s);
    }
    const auto boot = text(m_procRoot + u"/sys/kernel/random/boot_id"_s);
    const auto generation = sysfsInput::unsignedNumber<int>(text(m_sysRoot + u"/power/suspend_stats/success"_s));
    if (boot.isEmpty() || frame.value(u"bootId").toString() != QString::fromLatin1(boot)
        || !generation || frame.value(u"suspendCount").toInt(-1) != *generation) {
        return missing(u"boot_or_resume_generation_mismatch"_s);
    }
    timespec now{};
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return missing(u"monotonic_clock_unavailable"_s);
    const auto age = seconds(now.tv_sec) + nanoseconds(now.tv_nsec) - nanoseconds(*timestamp);
    if (age < 0ns || age > 2500ms || *timestamp < m_lastTime)
        return missing(u"stale_future_or_regressed_frame"_s);
    if (*timestamp == m_lastTime)
        return {};
    m_lastTime = *timestamp;
    m_queries.clear();
    const auto sampled = steady_clock::now() - age;
    const auto wall = QDateTime::currentDateTimeUtc().addMSecs(-duration_cast<milliseconds>(age).count());
    const auto values = frame.value(u"values").toObject();
    QList<SensorSample> result;
    for (const auto& sensor : m_catalog) {
        auto item = values.value(sensor.id.channel).toObject();
        const auto number = item.value(u"value").toDouble(-1);
        auto status = item.value(u"status").toString(u"field_missing"_s);
        if (status == u"read" && requiresDesktopPmId(sensor.id.channel)
            && item.value(u"pm_id").toString() != u"0x002b0000") {
            status = u"pm_id_not_qualified"_s;
        }
        const bool valid = status == u"read" && std::isfinite(number) && number >= 0;
        SensorReading reading{.value = std::nullopt, .unit = sensor.unit, .receivedAt = {}};
        if (valid) {
            reading.value = number;
            reading.status = SensorStatus::Fresh;
            reading.sampledAt = sampled;
            reading.receivedAt = wall;
        }
        item.insert(u"field"_s, sensor.id.channel);
        item.insert(u"api"_s, sensor.originalName);
        item.insert(u"unit"_s, sensor.unit);
        item.insert(u"qualification"_s, u"experimental_unverified"_s);
        item.insert(u"status"_s, !valid && status == u"read" ? u"invalid_value"_s : status);
        item.insert(u"value"_s, valid ? QJsonValue(number) : QJsonValue(QJsonValue::Null));
        if (!item.contains(u"request_attempted"))
            item.insert(u"request_attempted"_s, status != u"field_missing" && status != u"transport_not_enabled");
        item.insert(u"monotonic_ns"_s, QString::number(*timestamp));
        item.insert(u"sampled_at"_s, wall.toString(Qt::ISODateWithMs));
        m_queries.append({std::move(item), sensor.id});
        result.append({sensor.id, std::move(reading)});
    }
    for (const auto& field : {u"dram/read"_s, u"dram/write"_s}) {
        auto item = values.value(field).toObject();
        if (item.isEmpty()) {
            item = {{u"status"_s, u"field_missing"_s}, {u"request_attempted"_s, false}};
        }
        item.insert(u"field"_s, field);
        item.insert(u"api"_s, u"perf / amd_df"_s);
        item.insert(u"unit"_s, u"GB/s"_s);
        item.insert(u"monotonic_ns"_s, QString::number(*timestamp));
        m_queries.append({std::move(item)});
    }
    return result;
}

std::optional<telemetry::SourceObservation> PinnaclePowerSource::telemetryObservation() const
{
    telemetry::SourceObservation result;
    result.queries = m_queries;
    if (!m_catalog.isEmpty())
        result.queries.append({QJsonObject{{u"field"_s, u"l3_effective_clock"_s}, {u"api"_s, sourceId()},
            {u"status"_s, u"l3_cclk_proxy"_s}, {u"reason"_s, u"effective_interval_not_established"_s},
            {u"candidate_channels"_s, QJsonArray{u"pm/l3-clock/0"_s, u"pm/l3-clock/1"_s}}, {u"request_attempted"_s, false}}});
    return result;
}

} // namespace lhm
