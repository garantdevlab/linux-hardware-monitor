#include "app/DiagnosticTelemetry.h"

#include "app/DiagnosticInventory.h"
#include "app/DiagnosticIntelInterfaces.h"
#include "sensors/DeclarativeHardwareProfiles.h"
#include "sensors/HardwareProfileRegistry.h"
#include "sensors/RenoirPmVersion.h"
#include "sensors/SensorSourceManager.h"
#include "sensors/TelemetryProfiles.h"

#include <QDateTime>
#include <QFileInfo>
#include <QHash>
#include <QSysInfo>
#include <algorithm>
#include <limits>

namespace lhm::diagnostics {
namespace {
using namespace Qt::StringLiterals;
using namespace telemetry;

QString code(CpuVendor value)
{
    switch (value) {
    case CpuVendor::Amd: return u"amd"_s;
    case CpuVendor::Intel: return u"intel"_s;
    case CpuVendor::Hygon: return u"hygon"_s;
    case CpuVendor::Other: return u"other"_s;
    case CpuVendor::Unknown: return u"unknown"_s;
    }
    return u"unknown"_s;
}

QString code(Transport value)
{
    using enum Transport;
    switch (value) {
    case RaplIpc: return u"ipc"_s;
    case Powercap: return u"powercap"_s;
    case Perf: return u"perf"_s;
    case Hwmon: return u"hwmon"_s;
    case RsmuFrame: return u"rsmu_frame"_s;
    case IntelPmt: return u"intel_pmt"_s;
    case IntelTpmi: return u"intel_tpmi"_s;
    case AmdGpuMetrics: return u"amdgpu_metrics"_s;
    }
    return u"unknown"_s;
}

QString code(Abi value)
{
    using enum Abi;
    switch (value) {
    case RaplIpcV1: return u"rapl_ipc_v1"_s;
    case LinuxPowercap: return u"linux_powercap"_s;
    case LinuxPerfRapl: return u"linux_perf_rapl"_s;
    case LinuxHwmon: return u"linux_hwmon"_s;
    case RsmuFrameV1: return u"rsmu_frame_v1"_s;
    case RsmuFrameV2: return u"rsmu_frame_v2"_s;
    case IntelPmtTelemetry: return u"intel_pmt_telemetry"_s;
    case IntelTpmiFeature: return u"intel_tpmi_feature"_s;
    case AmdGpuMetrics: return u"amdgpu_metrics"_s;
    }
    return u"unknown"_s;
}

QString code(Scope value)
{
    using enum Scope;
    switch (value) {
    case Package: return u"package"_s;
    case Die: return u"die"_s;
    case Core: return u"core"_s;
    case CorePlane: return u"core_plane"_s;
    case Uncore: return u"uncore"_s;
    case Dram: return u"dram"_s;
    case Platform: return u"platform"_s;
    case SoC: return u"soc"_s;
    case Device: return u"device"_s;
    case Unknown: return u"unknown"_s;
    }
    return u"unknown"_s;
}

QString code(Quantity value)
{
    using enum Quantity;
    switch (value) {
    case AverageEnergyPower: return u"average_energy_power"_s;
    case EnergyCounter: return u"energy_counter"_s;
    case Ppt: return u"ppt"_s;
    case PptFast: return u"ppt_fast"_s;
    case PptSlow: return u"ppt_slow"_s;
    case Pl1: return u"pl1"_s;
    case Pl2: return u"pl2"_s;
    case Temperature: return u"temperature"_s;
    case Current: return u"current"_s;
    case TdcCurrent: return u"tdc_current"_s;
    case Frequency: return u"frequency"_s;
    case Ratio: return u"ratio"_s;
    case Other: return u"other"_s;
    }
    return u"unknown"_s;
}

QString code(Unit value)
{
    using enum Unit;
    switch (value) {
    case Watts: return u"W"_s;
    case Joules: return u"J"_s;
    case Celsius: return u"°C"_s;
    case Amperes: return u"A"_s;
    case Megahertz: return u"MHz"_s;
    case Percent: return u"%"_s;
    case Unitless: return u"unitless"_s;
    case Volts: return u"V"_s;
    case GigabytesPerSecond: return u"GB/s"_s;
    case Bytes: return u"B"_s;
    }
    return u"unknown"_s;
}

QString code(Window value)
{
    using enum Window;
    switch (value) {
    case Instant: return u"instant"_s;
    case CounterInterval: return u"counter_interval"_s;
    case FirmwareWindow: return u"firmware_window"_s;
    case ConfiguredLimit: return u"configured_limit"_s;
    case CounterValue: return u"counter_value"_s;
    case Unknown: return u"unknown"_s;
    }
    return u"unknown"_s;
}

QString code(Presence value)
{
    switch (value) {
    case Presence::Unknown: return u"unknown"_s;
    case Presence::Absent: return u"absent"_s;
    case Presence::Present: return u"present"_s;
    }
    return u"unknown"_s;
}

QString code(Access value)
{
    using enum Access;
    switch (value) {
    case NotProbed: return u"not_probed"_s;
    case Available: return u"available"_s;
    case Denied: return u"access_denied"_s;
    case Busy: return u"busy"_s;
    case Timeout: return u"timeout"_s;
    case Unavailable: return u"unavailable"_s;
    case Error: return u"read_error"_s;
    }
    return u"unknown"_s;
}

QString code(Result value)
{
    switch (value) {
    case Result::NotRead: return u"not_read"_s;
    case Result::Valid: return u"valid"_s;
    case Result::Invalid: return u"invalid"_s;
    }
    return u"unknown"_s;
}

QString code(Origin value)
{
    using enum Origin;
    switch (value) {
    case KernelAbi: return u"kernel_abi"_s;
    case HardwareProfile: return u"hardware_profile"_s;
    case Derived: return u"derived"_s;
    case Candidate: return u"candidate"_s;
    case UnknownProfile: return u"unknown_profile"_s;
    case Unavailable: return u"unavailable"_s;
    }
    return u"unknown"_s;
}

QString code(Requirement value)
{
    switch (value) {
    case Requirement::Ordinary: return u"ordinary"_s;
    case Requirement::AuthorizedIpc: return u"authorized_ipc"_s;
    case Requirement::QualifiedService: return u"qualified_service"_s;
    case Requirement::KernelPerfPolicy: return u"kernel_perf_policy"_s;
    }
    return u"unknown"_s;
}

QString code(RequiredProfile value)
{
    switch (value) {
    case RequiredProfile::None: return u"none"_s;
    case RequiredProfile::AmdPm: return u"amd_pm"_s;
    case RequiredProfile::IntelPmt: return u"intel_pmt"_s;
    case RequiredProfile::IntelTpmi: return u"intel_tpmi"_s;
    }
    return u"unknown"_s;
}

QString code(Decision value)
{
    using enum Decision;
    switch (value) {
    case Selected: return u"selected"_s;
    case LowerPriority: return u"lower_priority"_s;
    case AmbiguousPriority: return u"ambiguous_priority"_s;
    case UnsupportedTransport: return u"unsupported_transport"_s;
    case IncompatibleAbi: return u"incompatible_abi"_s;
    case DifferentDomain: return u"different_domain"_s;
    case UnconfirmedIdentity: return u"unconfirmed_identity"_s;
    case DifferentSemantics: return u"different_semantics"_s;
    case DifferentUnit: return u"different_unit"_s;
    case DifferentWindow: return u"different_window"_s;
    case EndpointAbsent: return u"endpoint_absent"_s;
    case EndpointUnknown: return u"endpoint_unknown"_s;
    case AccessNotProbed: return u"access_not_probed"_s;
    case AccessDenied: return u"access_denied"_s;
    case Busy: return u"busy"_s;
    case Timeout: return u"timeout"_s;
    case Unavailable: return u"unavailable"_s;
    case ReadError: return u"read_error"_s;
    case InvalidScale: return u"invalid_scale"_s;
    case UnknownProfile: return u"unknown_profile"_s;
    case NoResult: return u"no_result"_s;
    case InvalidResult: return u"invalid_result"_s;
    case UnqualifiedSemantics: return u"unqualified_semantics"_s;
    }
    return u"unknown"_s;
}

QString code(Lifecycle value)
{
    using enum Lifecycle;
    switch (value) {
    case Detected: return u"detected"_s;
    case WaitingForPair: return u"waiting_for_pair"_s;
    case Fresh: return u"fresh"_s;
    case Unavailable: return u"unavailable"_s;
    case TransportChanged: return u"transport_changed"_s;
    case TopologyChanged: return u"topology_changed"_s;
    case Resumed: return u"resumed"_s;
    case CounterChanged: return u"counter_changed"_s;
    case InvalidInterval: return u"invalid_interval"_s;
    case Error: return u"error"_s;
    case Timeout: return u"timeout"_s;
    case Recovered: return u"recovered"_s;
    case Stopped: return u"stopped"_s;
    }
    return u"unknown"_s;
}

QString code(Baseline value)
{
    switch (value) {
    case Baseline::Empty: return u"empty"_s;
    case Baseline::Primed: return u"primed"_s;
    case Baseline::Paired: return u"paired"_s;
    }
    return u"unknown"_s;
}

QString code(ContinuityReason value)
{
    using enum ContinuityReason;
    switch (value) {
    case None: return u"none"_s;
    case FirstCounter: return u"first_counter"_s;
    case SequenceGap: return u"sequence_gap"_s;
    case ProviderChanged: return u"provider_changed"_s;
    case IpcSessionChanged: return u"ipc_session_changed"_s;
    case Resume: return u"resume"_s;
    case Topology: return u"topology_changed"_s;
    case ReadUnavailable: return u"read_unavailable"_s;
    case Busy: return u"busy"_s;
    case Timeout: return u"timeout"_s;
    case InvalidInterval: return u"invalid_interval"_s;
    case DuplicateOrLate: return u"duplicate_or_late"_s;
    case Recovered: return u"recovered"_s;
    }
    return u"unknown"_s;
}

QString code(ProfileStatus value)
{
    using enum ProfileStatus;
    switch (value) {
    case Qualified: return u"qualified"_s;
    case PlatformUnknown: return u"platform_unknown"_s;
    case PlatformMismatch: return u"platform_mismatch"_s;
    case UnqualifiedFirmware: return u"unqualified_firmware"_s;
    case UnknownSchema: return u"unknown_schema"_s;
    case AmbiguousSchema: return u"ambiguous_schema"_s;
    case AmbiguousProfile: return u"ambiguous_profile"_s;
    case SchemaMismatch: return u"schema_mismatch"_s;
    case FormatUnknown: return u"format_unknown"_s;
    case FormatMismatch: return u"format_mismatch"_s;
    case SizeUnknown: return u"size_unknown"_s;
    case SizeMismatch: return u"size_mismatch"_s;
    case UnsupportedAbi: return u"unsupported_abi"_s;
    }
    return u"unknown"_s;
}

QJsonValue number(std::optional<int> value)
{
    return value ? QJsonValue(*value) : QJsonValue::Null;
}

QJsonValue monotonicNs(std::optional<qint64> value)
{
    return value && *value >= 0 ? unsignedValue(static_cast<quint64>(*value)) : QJsonValue::Null;
}

QJsonValue transport(std::optional<Transport> value)
{
    return value ? QJsonValue(code(*value)) : QJsonValue::Null;
}

QJsonObject platformJson(const Platform& platform)
{
    return {{u"vendor"_s, code(platform.vendor)}, {u"family"_s, number(platform.family)},
        {u"model"_s, number(platform.model)}, {u"stepping"_s, number(platform.stepping)}};
}

QJsonObject metricJson(const Metric& metric)
{
    const auto& domain = metric.domain;
    // Internal component keys do not cross the report boundary.
    return {{u"scope"_s, code(domain.scope)}, {u"package"_s, number(domain.package)}, {u"die"_s, number(domain.die)},
        {u"core"_s, number(domain.core)}, {u"quantity"_s, code(metric.quantity)}, {u"unit"_s, code(metric.unit)},
        {u"window"_s, code(metric.window)}};
}

QJsonObject candidateJson(const Candidate& candidate)
{
    return {{u"transport"_s, code(candidate.transport)}, {u"abi"_s, code(candidate.abi)},
        {u"platform"_s, platformJson(candidate.platform)}, {u"metric"_s, metricJson(candidate.metric)},
        {u"presence"_s, code(candidate.presence)}, {u"access"_s, code(candidate.access)},
        {u"result"_s, code(candidate.result)}, {u"qualification"_s, candidate.qualification == Qualification::Confirmed
            ? u"confirmed"_s : u"candidate"_s}, {u"requirement"_s, code(candidate.requirement)},
        {u"origin"_s, code(candidate.origin)}, {u"identity_confirmed"_s, candidate.identityConfirmed},
        {u"scale_valid"_s, candidate.scaleValid}, {u"required_profile"_s, code(candidate.profile)},
        {u"profile_qualified"_s, candidate.profileQualified}};
}

QString inventoryValue(const QJsonObject& object, QStringView key)
{
    const auto field = object.value(key).toObject();
    return field.value(u"availability"_s) == u"available"_s ? field.value(u"value"_s).toString() : QString{};
}

std::optional<quint32> pciNumber(const QJsonObject& device, QStringView field)
{
    bool ok = false;
    const auto value = inventoryValue(device, field).toUInt(&ok, 16);
    return ok ? std::optional{value} : std::nullopt;
}

QString pmCode(quint32 value)
{
    return u"0x%1"_s.arg(value, 8, 16, u'0');
}

QString code(SensorQualification value)
{
    switch (value) {
    case SensorQualification::Standard: return u"standard"_s;
    case SensorQualification::ExperimentalApproved: return u"experimental_approved"_s;
    case SensorQualification::ResearchCandidate: return u"research_candidate"_s;
    case SensorQualification::Blocked: return u"blocked"_s;
    }
    return u"blocked"_s;
}

QString code(IdentityMatch value)
{
    switch (value) {
    case IdentityMatch::Matched: return u"matched"_s;
    case IdentityMatch::Missing: return u"missing"_s;
    case IdentityMatch::Mismatched: return u"mismatched"_s;
    case IdentityMatch::Ambiguous: return u"ambiguous"_s;
    }
    return u"missing"_s;
}

QJsonArray catalogIssues(const QList<ProfileCatalogIssue>& issues)
{
    QJsonArray output;
    for (const auto& issue : issues)
        output.append(QJsonObject{{u"path"_s, issue.relativePath}, {u"reason"_s, issue.message}});
    return output;
}

bool observedProfileSensor(const QJsonObject& sensor, const Inventory& inventory, const QSet<QString>& freshHwmonRows,
                          const QList<MonitoringStatus::SourceSnapshot>& sources)
{
    const auto id = sensor.value(u"id"_s).toString();
    const auto route = sensor.value(u"transport"_s).toString();
    if (route == u"linux_hwmon") {
        QSet<QString> devices;
        for (const auto& item : inventory.devices) {
            const auto device = item.toObject();
            const auto chip = inventoryValue(device, u"chip");
            if ((id == u"cpu_temperature" && (chip == u"coretemp" || chip == u"k10temp" || chip == u"zenpower"))
                || (id == u"gpu_temperature" && chip == u"amdgpu")) {
                devices.insert(device.value(u"id"_s).toString());
            }
        }
        return std::ranges::any_of(inventory.channels, [&](const auto& item) {
            const auto channel = item.toObject();
            if (!devices.contains(channel.value(u"device_id"_s).toString()) || channel.value(u"field"_s) != u"temp1_input"_s)
                return false;
            if (channel.value(u"sample"_s).toObject().value(u"status"_s) == u"read"_s)
                return true;
            return std::ranges::any_of(channel.value(u"row_ids"_s).toArray(), [&](const auto& row) {
                return freshHwmonRows.contains(row.toString());
            });
        });
    }
    if (id == u"rapl_power") {
        return std::ranges::any_of(sources, [&](const auto& source) {
            if (source.id != u"rapl-power" || !source.telemetry)
                return false;
            return std::ranges::any_of(source.telemetry->domains, [&](const auto& domain) {
                const auto expected = route == u"rapl_ipc" ? Transport::RaplIpc
                    : route == u"powercap" ? Transport::Powercap : Transport::Perf;
                return domain.actual == expected && domain.metric.domain.scope == Scope::Package
                    && domain.measurement.state == Lifecycle::Fresh;
            });
        });
    }
    if (route == u"amdgpu_metrics") {
        return std::ranges::any_of(sources, [&](const auto& source) {
            return source.id == u"amdgpu-renoir-metrics" && std::ranges::any_of(source.channels, [&](const auto& channel) {
                return channel.fresh && channel.id.channel == id;
            });
        });
    }
    const auto sourceName = route == u"rsmu_frame" ? u"rsmu-pm" : route == u"cpu_vid_cache" ? u"cpu-vid"
        : route == u"umc_snapshot" ? u"system-telemetry" : u"nvidia-nvml";
    return std::ranges::any_of(sources, [&](const auto& source) {
        if (source.id != sourceName)
            return false;
        return std::ranges::any_of(source.channels, [&](const auto& channel) {
            if (!channel.fresh)
                return false;
            if (route == u"umc_snapshot")
                return channel.staticReading && channel.id.channel == u"tCAS";
            if (route == u"nvapi_power_monitor")
                return channel.id.channel == id && channel.id.quantity == u"current";
            return route != u"rsmu_frame" || channel.id.channel != u"clock/bclk";
        });
    });
}

QJsonArray experimentalSensorEntries(const QList<SensorEligibilityStatus>& statuses, bool enabled,
                                    bool matchesNvidiaPci, bool nvidiaDriverMismatch, bool& nvidiaApplied)
{
    const auto& nvidia = nvidiaPowerRailProfile();
    const auto& catalog = applicationProfileCatalog();
    const auto registered = std::ranges::find_if(catalog.accepted, [&](const auto& entry) {
        return entry.data.value(u"profile_id"_s).toString() == nvidia.id;
    });
    const auto evidence = registered == catalog.accepted.end() ? QJsonObject{}
        : registered->data.value(u"evidence"_s).toArray().first().toObject();
    QSet<QString> reportedNvidia;
    QJsonArray entries;
    for (const auto& status : statuses) {
        const auto& eligibility = status.eligibility;
        const bool transport = eligibility.transportQualification == Qualification::Confirmed;
        const bool allowed = eligibility.permitsPolling(status.enabled);
        const bool nvidiaRail = status.sourceId == u"nvidia-nvml" && status.id && status.id->quantity == u"current";
        if (nvidiaRail) {
            reportedNvidia.insert(status.id->channel);
            nvidiaApplied |= eligibility.profileMatches && transport;
        }
        const auto reason = eligibility.qualification == SensorQualification::Blocked ? u"blocked"_s
            : eligibility.qualification == SensorQualification::ResearchCandidate ? u"research_only"_s
            : !eligibility.profileMatches ? u"profile_not_matched"_s
            : !transport ? u"transport_unqualified"_s : !allowed ? u"mode_disabled"_s
            : !status.sourceAvailable ? u"no_fresh_value"_s : u"none"_s;
        QJsonObject entry{{u"source"_s, status.sourceId}, {u"qualification"_s, code(eligibility.qualification)},
            {u"profile_matches"_s, eligibility.profileMatches}, {u"transport_qualified"_s, transport},
            {u"enabled_by_default"_s, eligibility.enabledByDefault},
            {u"source_available"_s, status.sourceAvailable}, {u"allowed"_s, allowed},
            {u"measured"_s, allowed && status.sourceAvailable}, {u"reason"_s, reason}};
        if (status.id) {
            entry.insert(u"channel"_s, status.id->channel);
            entry.insert(u"quantity"_s, status.id->quantity);
        }
        if (nvidiaRail) {
            entry.insert(u"profile"_s, nvidia.id.toString());
            entry.insert(u"evidence"_s, evidence.value(u"kind"_s));
            entry.insert(u"reference"_s, evidence.value(u"reference"_s));
        }
        entries.append(entry);
    }
    if (!matchesNvidiaPci)
        return entries;
    for (const int rail : nvidia.experimentalCurrentRails) {
        const auto channel = u"rail/%1"_s.arg(rail);
        if (reportedNvidia.contains(channel) || !certifiedCatalogSensor(nvidia.id, u"nvapi_power_monitor", channel))
            continue;
        entries.append(QJsonObject{{u"source"_s, u"nvidia-nvml"_s}, {u"channel"_s, channel},
            {u"quantity"_s, u"current"_s}, {u"profile"_s, nvidia.id.toString()},
            {u"qualification"_s, code(SensorQualification::ExperimentalApproved)},
            {u"profile_matches"_s, nvidiaDriverMismatch ? QJsonValue(false) : QJsonValue(QJsonValue::Null)},
            {u"pci_identity_matches"_s, true},
            {u"transport_qualified"_s, false}, {u"source_available"_s, false},
            {u"allowed"_s, false}, {u"measured"_s, false},
            {u"reason"_s, nvidiaDriverMismatch ? u"profile_not_matched"_s
                : enabled ? u"transport_unverified"_s : u"mode_disabled"_s},
            {u"evidence"_s, evidence.value(u"kind"_s)}, {u"reference"_s, evidence.value(u"reference"_s)}});
    }
    return entries;
}

QJsonObject hardwareRegistry(const Platform& platform, const Inventory& inventory, const DiagnosticRoots& roots,
                             const QList<RowBinding>& bindings,
                             const QList<MonitoringStatus::SourceSnapshot>& sources, bool experimentalEnabled,
                             const QList<SensorEligibilityStatus>& experimentalSensors)
{
    const auto boardVendor = inventoryValue(inventory.platform, u"board_vendor");
    const auto boardName = inventoryValue(inventory.platform, u"board_name");
    const auto biosVersion = inventoryValue(inventory.platform, u"bios_version");
    HardwareIdentity identity{platform, {boardVendor, boardName, biosVersion}};
    const auto& nvidia = nvidiaPowerRailProfile();
    const auto& catalog = applicationProfileCatalog();
    QJsonObject supplementary{{u"architecture"_s, QSysInfo::buildCpuArchitecture()}};
    if (roots.proc == u"/proc")
        supplementary.insert(u"kernel_release"_s, QSysInfo::kernelVersion());
    for (const auto& [catalogKey, inventoryKey] : {std::pair{u"system_vendor"_s, u"sys_vendor"_s},
             {u"product_name"_s, u"product_name"_s}}) {
        const auto observed = inventoryValue(inventory.platform, inventoryKey);
        if (!observed.isEmpty())
            supplementary.insert(catalogKey, observed);
    }
    QJsonArray componentAssessments;
    bool matchesNvidiaPci = false;
    bool nvidiaDriverMismatch = false;
    qsizetype smcObservations = 0;
    for (const auto& entry : inventory.devices) {
        const auto device = entry.toObject();
        const auto kind = device.value(u"kind"_s);
        if (kind != u"gpu"_s && kind != u"pci"_s)
            continue;
        const auto vendor = pciNumber(device, u"vendor");
        const auto product = pciNumber(device, u"device");
        if (!vendor || !product || *vendor > std::numeric_limits<quint16>::max()
            || *product > std::numeric_limits<quint16>::max())
            continue;
        const auto narrow = []<class T>(std::optional<quint32> raw, T) {
            return raw && *raw <= std::numeric_limits<T>::max()
                ? std::optional{static_cast<T>(*raw)} : std::nullopt;
        };
        identity.pci.append({static_cast<quint16>(*vendor), static_cast<quint16>(*product),
            narrow(pciNumber(device, u"subsystem_vendor"), quint16{}),
            narrow(pciNumber(device, u"subsystem_device"), quint16{}),
            narrow(pciNumber(device, u"revision"), quint8{}), inventoryValue(device, u"driver"),
            pciNumber(device, u"class"), inventoryValue(device, u"kernel_driver_version"),
            pciNumber(device, u"smc_fw_version")});
        if (kind == u"gpu"_s) {
            if (const auto smc = pciNumber(device, u"smc_fw_version")) {
                ++smcObservations;
                identity.smcVersion = smc;
            }
            const auto driverVersion = inventoryValue(device, u"kernel_driver_version");
            if (!driverVersion.isEmpty())
                supplementary.insert(u"driver_version"_s, driverVersion);
        }
        if (kind == u"gpu"_s && ((*product << 16) | *vendor) == nvidia.device) {
            const auto fieldMatch = [](const auto& observed, auto expected) {
                return !observed ? IdentityMatch::Missing
                    : *observed == expected ? IdentityMatch::Matched : IdentityMatch::Mismatched;
            };
            const auto subVendor = fieldMatch(identity.pci.back().subsystemVendor, nvidia.subsystem & 0xffff);
            const auto subDevice = fieldMatch(identity.pci.back().subsystemDevice, nvidia.subsystem >> 16);
            const auto revision = fieldMatch(identity.pci.back().revision, nvidia.revision);
            const auto version = inventoryValue(device, u"kernel_driver_version");
            const auto driver = inventoryValue(device, u"driver");
            const auto driverVersion = version.isEmpty() ? IdentityMatch::Missing
                : version == nvidia.driver ? IdentityMatch::Matched : IdentityMatch::Mismatched;
            const auto kernelDriver = driver.isEmpty() ? IdentityMatch::Missing
                : driver == u"nvidia" ? IdentityMatch::Matched : IdentityMatch::Mismatched;
            componentAssessments.append(QJsonObject{{u"profile"_s, nvidia.id.toString()},
                {u"device_id"_s, device.value(u"id"_s)}, {u"fields"_s, QJsonObject{
                    {u"pci_vendor"_s, code(IdentityMatch::Matched)}, {u"pci_device"_s, code(IdentityMatch::Matched)},
                    {u"pci_subsystem_vendor"_s, code(subVendor)}, {u"pci_subsystem_device"_s, code(subDevice)},
                    {u"pci_revision"_s, code(revision)}, {u"kernel_driver"_s, code(kernelDriver)},
                    {u"kernel_driver_version"_s, code(driverVersion)}}}});
            if (subVendor == IdentityMatch::Matched && subDevice == IdentityMatch::Matched
                && revision == IdentityMatch::Matched) {
                matchesNvidiaPci = true;
                nvidiaDriverMismatch |= kernelDriver == IdentityMatch::Mismatched
                    || driverVersion == IdentityMatch::Mismatched;
            }
        }
    }
    if (smcObservations != 1)
        identity.smcVersion.reset();

    const auto resolved = resolveCatalogProfiles(catalog, identity, supplementary);
    QJsonArray assessments;
    QJsonArray components;
    QJsonArray researchProfiles;
    const ProfileCatalogEntry* renoirResearch = nullptr;
    for (const auto& assessment : resolved.assessments) {
        QJsonObject fields;
        for (const auto& [field, match] : assessment.required)
            fields.insert(field, code(match));
        QJsonObject optional;
        for (const auto& [field, match] : assessment.optional)
            optional.insert(field, code(match));
        const auto& profile = *assessment.profile;
        const auto id = profile.data.value(u"profile_id"_s);
        if (profile.data.contains(u"research"_s)) {
            const auto research = profile.data.value(u"research"_s).toObject();
            researchProfiles.append(QJsonObject{{u"profile"_s, id}, {u"path"_s, profile.relativePath},
                {u"matched"_s, assessment.matches()}, {u"status"_s, research.value(u"status"_s)},
                {u"reason"_s, research.value(u"reason"_s)}});
        }
        if (profile.data.contains(u"research"_s)
            && id == u"asus-g713ic-329-renoir"_s && fields.value(u"board_name"_s) == u"matched"_s
            && fields.value(u"board_vendor"_s) == u"matched"_s && fields.value(u"cpu_model"_s) == u"matched"_s) {
            renoirResearch = &profile;
        }
        assessments.append(QJsonObject{{u"profile"_s, id}, {u"type"_s, profile.data.value(u"type"_s)},
            {u"path"_s, profile.relativePath}, {u"fields"_s, fields}, {u"optional_fields"_s, optional},
                                       {u"matched"_s, assessment.matches()}});
    }
    bool nvidiaApplied = false;
    const auto experimental = experimentalSensorEntries(experimentalSensors, experimentalEnabled, matchesNvidiaPci,
                                                        nvidiaDriverMismatch, nvidiaApplied);
    for (const auto* entry : resolved.components)
        components.append(entry->data.value(u"profile_id"_s));
    if (nvidiaApplied && !components.contains(nvidia.id.toString()))
        components.append(nvidia.id.toString());
    QJsonArray catalogSensors;
    QJsonArray transportIds;
    QSet<SensorId> freshHwmon;
    for (const auto& source : sources) {
        if (source.id != u"libsensors")
            continue;
        for (const auto& channel : source.channels) {
            if (channel.fresh)
                freshHwmon.insert(channel.id);
        }
    }
    QSet<QString> freshHwmonRows;
    for (const auto& binding : bindings) {
        if (freshHwmon.contains(binding.sensor))
            freshHwmonRows.insert(binding.reportId);
    }
    const auto appendBindings = [&](const ProfileCatalogEntry& entry) {
        for (const auto& value : entry.data.value(u"routes"_s).toArray()) {
            const auto transportId = value.toObject().value(u"transport"_s);
            if (!transportIds.contains(transportId))
                transportIds.append(transportId);
        }
        for (const auto& value : entry.data.value(u"sensors"_s).toArray()) {
            auto sensor = value.toObject();
            sensor.insert(u"profile"_s, entry.data.value(u"profile_id"_s));
            sensor.insert(u"source_available"_s, observedProfileSensor(sensor, inventory, freshHwmonRows, sources));
            catalogSensors.append(sensor);
        }
    };
    if (resolved.assembly)
        appendBindings(*resolved.assembly);
    for (const auto* component : resolved.components)
        appendBindings(*component);
    QJsonObject section{{u"schema_version"_s, hardwareRegistrySchemaVersion},
        {u"catalog_schema_version"_s, hardwareRegistrySchemaVersion},
        {u"catalog_source"_s, catalog.trust == CatalogTrust::SystemInstalled ? u"system_installed"_s : u"validation_only"_s},
        {u"catalog_available"_s, catalog.available}, {u"found_profiles"_s, catalog.found},
        {u"accepted_profiles"_s, catalog.accepted.size()}, {u"rejected_profiles"_s, catalog.found - catalog.accepted.size()},
        {u"issues"_s, catalogIssues(catalog.issues)}, {u"conflicts"_s, catalogIssues(catalog.conflicts)},
        {u"conflicting_assemblies"_s, QJsonArray::fromStringList(resolved.conflictingAssemblies)},
        {u"assembly_profile"_s, resolved.assembly ? resolved.assembly->data.value(u"profile_id"_s) : QJsonValue(QJsonValue::Null)},
        {u"selected_profile_path"_s, resolved.assembly ? QJsonValue(resolved.assembly->relativePath) : QJsonValue(QJsonValue::Null)},
        {u"conflict"_s, !resolved.conflictingAssemblies.isEmpty()}, {u"component_profiles"_s, components},
        {u"assessments"_s, assessments}, {u"profile_sensors"_s, catalogSensors}, {u"supported_transports"_s, transportIds},
        {u"component_assessments"_s, componentAssessments},
        {u"experimental_enabled"_s, experimentalEnabled}, {u"experimental_sensors"_s, experimental}};
    if (renoirResearch) {
        const auto research = renoirResearch->data.value(u"research"_s).toObject();
        QJsonArray fields;
        const QHash<QString, QString> units{{u"watts"_s, u"W"_s}, {u"amperes"_s, u"A"_s},
            {u"celsius"_s, u"°C"_s}, {u"volts"_s, u"V"_s}, {u"megahertz"_s, u"MHz"_s}, {u"percent"_s, u"%"_s}};
        for (const auto& item : research.value(u"fields"_s).toArray()) {
            const auto field = item.toObject();
            fields.append(QJsonObject{{u"field"_s, field.value(u"id"_s)}, {u"offset_bytes"_s, field.value(u"offset_bytes"_s)},
                {u"unit"_s, units.value(field.value(u"unit"_s).toString())},
                {u"count"_s, field.value(u"count"_s).toInt(1)}, {u"encoding"_s, u"float32_le"_s}});
        }
        const auto evidence = renoirResearch->data.value(u"evidence"_s).toArray().first().toObject();
        section.insert(u"renoir_pm_table"_s, QJsonObject{
            {u"profile_candidate_pm_id"_s, research.value(u"candidate_pm_id"_s)}, {u"observed_pm_id"_s, QJsonValue::Null},
            {u"expected_smc_version"_s, renoirResearch->data.value(u"match"_s).toObject()
                .value(u"required"_s).toObject().value(u"smc_version"_s)},
            {u"observed_smc_version"_s, identity.smcVersion ? QJsonValue(pmCode(*identity.smcVersion)) : QJsonValue(QJsonValue::Null)},
            {u"confirmed_payload_bytes"_s, QJsonValue::Null},
            {u"offline_decoder"_s, research.contains(u"offline_decoder"_s) ? research.value(u"offline_decoder"_s)
                : QJsonValue(QJsonValue::Null)},
            {u"sensor_qualification"_s, code(SensorQualification::ResearchCandidate)},
            {u"active_access"_s, u"blocked"_s}, {u"evidence"_s, evidence.value(u"kind"_s)},
            {u"reference"_s, evidence.value(u"reference"_s)}, {u"reason"_s, u"NO_SAFE_ROUTE"_s},
            {u"transport_qualified"_s, false}, {u"source_available"_s, false},
            {u"risks"_s, research.value(u"risks"_s)}, {u"fields"_s, fields}});
    }
    section.insert(u"research_profiles"_s, researchProfiles);
    return section;
}

QJsonObject renoirVersionQualification(const Platform& platform, const Inventory& inventory, const DiagnosticRoots& roots)
{
    using namespace telemetry::renoir;
    const auto& profile = renoirAssemblyProfile();
    const auto& cpu = profile.applicability.cpu;
    if (platform.vendor != cpu.vendor || platform.family != cpu.family || platform.model != cpu.model) {
        return {};
    }
    qsizetype matchedGpus = 0;
    qsizetype matchedBridges = 0;
    bool revisionMatches = false;
    bool bound = false;
    for (const auto& entry : inventory.devices) {
        const auto device = entry.toObject();
        const auto kind = device.value(u"kind"_s);
        if (kind == u"gpu"_s && pciNumber(device, u"vendor") == profile.gpu->vendor
            && pciNumber(device, u"device") == profile.gpu->device
            && pciNumber(device, u"subsystem_vendor") == profile.gpu->subsystemVendor
            && pciNumber(device, u"subsystem_device") == profile.gpu->subsystemDevice) {
            ++matchedGpus;
            bound = inventoryValue(device, u"driver") == profile.gpu->driver;
            revisionMatches = pciNumber(device, u"revision") == profile.gpu->revision;
        } else if (kind == u"pci"_s && pciNumber(device, u"vendor") == profile.rootBridge->vendor
                   && pciNumber(device, u"device") == profile.rootBridge->device
                   && pciNumber(device, u"class") == profile.rootBridge->classCode) {
            ++matchedBridges;
        }
    }
    const auto vendor = inventoryValue(inventory.platform, u"board_vendor");
    const auto board = inventoryValue(inventory.platform, u"board_name");
    const auto bios = inventoryValue(inventory.platform, u"bios_version");
    const bool recognized = matchesTarget(platform, {vendor, board, bios},
        matchedGpus == 1 && revisionMatches && matchedBridges == 1);
    // Stat the legacy attribute. Its contents (and any other endpoint) are never read here.
    const bool found = recognized && !roots.sys.isEmpty()
        && QFileInfo(roots.sys + u"/kernel/ryzen_smu_drv/pm_table_version"_s).isFile();
    const auto reason = assess({recognized, found ? EndpointAbi::Unverified : EndpointAbi::Absent});
    const auto reasonCode = reason == Status::PlatformMismatch ? u"platform_mismatch"_s
        : reason == Status::TransportMissing ? u"transport_missing"_s : u"amdgpu_coordination_unverified"_s;
    return {{u"schema_version"_s, 1}, {u"operation"_s, u"get_pm_table_version"_s},
        {u"first_blocked_step"_s, recognized ? QJsonValue(u"read_initial_rsp"_s) : QJsonValue(QJsonValue::Null)},
        {u"platform_recognized"_s, recognized}, {u"amdgpu_bound"_s, matchedGpus == 1 && bound},
        {u"transport_found"_s, found}, {u"transport_qualified"_s, false},
        {u"amdgpu_coordination"_s, u"unverified"_s}, {u"status"_s, u"no_safe_route"_s},
        {u"reason"_s, reasonCode}, {u"attempt"_s, u"not_run"_s}, {u"pm_id"_s, QJsonValue::Null}};
}

void addProfileEntries(const Platform& platform, const Inventory& inventory,
                       const QList<MonitoringStatus::SourceSnapshot>& sources, QJsonArray& candidates, QJsonArray& profiles)
{
    const auto boardVendor = inventoryValue(inventory.platform, u"board_vendor");
    const auto boardName = inventoryValue(inventory.platform, u"board_name");
    const auto biosVersion = inventoryValue(inventory.platform, u"bios_version");
    const BoardFirmware firmware{boardVendor, boardName, biosVersion};
    const auto rsmuSource = std::ranges::find(sources, u"rsmu-pm"_s, &MonitoringStatus::SourceSnapshot::id);
    const auto* rsmu = rsmuSource != sources.end() && rsmuSource->telemetry && rsmuSource->telemetry->rsmu
        ? &*rsmuSource->telemetry->rsmu : nullptr;

    const auto add = [&](Candidate candidate) {
        candidate.platform = platform;
        const auto transportState = resolveTransportProfile(platform, candidate.abi, firmware);
        const auto& renoirCpu = renoirAssemblyProfile().applicability.cpu;
        const bool renoir = platform.vendor == renoirCpu.vendor && platform.family == renoirCpu.family
            && platform.model == renoirCpu.model;
        auto reason = code(transportState.status);
        PayloadObservation observation;
        QJsonObject expected;
        QJsonValue pmId = QJsonValue::Null;
        const bool rsmuTransport = candidate.transport == Transport::RsmuFrame;
        if (transportState.profile && rsmuTransport) {
            const auto& definition = vermeerPmPayloadProfile();
            const auto expectedId = std::get<AmdPmTableId>(definition.schema).id;
            expected = {{u"pm_id"_s, pmCode(expectedId)},
                {u"format_revision"_s, static_cast<qint64>(definition.formatRevision)},
                {u"payload_bytes"_s, definition.payloadBytes}, {u"evidence"_s, u"archived_vermeer_pm_frames"_s}};
            reason = u"no_fresh_metric"_s;
            if (rsmu && rsmu->observedPmId && rsmu->observedPmId != expectedId) {
                observation.schema = AmdPmTableId{*rsmu->observedPmId};
                candidate.presence = Presence::Present;
                candidate.access = Access::Error;
                candidate.result = Result::Invalid;
                reason = u"unsupported_pm_id"_s;
            } else if (rsmu && rsmu->formatRevision) {
                const auto freshPmReading = [](const auto& channel) {
                    return channel.fresh && !channel.staticReading && channel.id.channel != u"clock/bclk";
                };
                const bool tableAccepted = std::ranges::any_of(rsmuSource->channels, freshPmReading);
                const bool pptAccepted = std::ranges::any_of(rsmuSource->channels, [](const auto& channel) {
                    return channel.fresh && !channel.staticReading && channel.id.channel == u"limit/ppt";
                });
                const auto id = rsmu->observedPmId ? rsmu->observedPmId : rsmu->legacyTableId;
                if (tableAccepted && id) {
                    observation = {AmdPmTableId{*id}, rsmu->formatRevision, rsmu->payloadBytes};
                    pmId = pmCode(*id);
                    candidate.presence = Presence::Present;
                    candidate.access = Access::Available;
                    if (pptAccepted) {
                        candidate.result = Result::Valid;
                        candidate.qualification = Qualification::Confirmed;
                        candidate.origin = Origin::HardwareProfile;
                        candidate.metric.domain = {Scope::Package, {}, 0};
                        candidate.identityConfirmed = true;
                        candidate.scaleValid = true;
                        reason = u"none"_s;
                    }
                }
            }
        } else if (renoir && rsmuTransport) {
            reason = u"no_qualified_renoir_pm_table_transport"_s;
        }
        const auto payload = resolvePayloadProfile(platform, candidate.abi, firmware, observation);
        candidate.profileQualified = payload.status == ProfileStatus::Qualified;
        auto entry = candidateJson(candidate);
        entry.insert(u"evidence"_s, candidate.result == Result::Valid ? u"accepted_rsmu_pm_reading"_s : u"profile_registry"_s);
        entry.insert(u"reason"_s, reason);
        candidates.append(entry);

        QJsonObject profile{{u"transport"_s, code(candidate.transport)}, {u"abi"_s, code(candidate.abi)},
            {u"platform"_s, platformJson(platform)}, {u"transport_status"_s, code(transportState.status)},
            {u"payload_status"_s, code(payload.status)},
            {u"schema_evidence"_s, observation.formatRevision ? QJsonValue(u"accepted_rsmu_pm_reading"_s) : QJsonValue::Null}};
        if (rsmuTransport) {
            const auto idOrNull = [](std::optional<quint32> id) {
                return id ? QJsonValue(pmCode(*id)) : QJsonValue(QJsonValue::Null);
            };
            profile.insert(u"pm_id"_s, pmId);
            profile.insert(u"observed_pm_id"_s, idOrNull(rsmu ? rsmu->observedPmId : std::nullopt));
            profile.insert(u"legacy_table_id"_s, idOrNull(rsmu ? rsmu->legacyTableId : std::nullopt));
            QJsonValue provenance = QJsonValue::Null;
            if (rsmu && rsmu->observedPmId)
                provenance = u"firmware_rsmu_0x08_arg0"_s;
            else if (rsmu && rsmu->legacyTableId)
                provenance = u"legacy_service_table_id"_s;
            profile.insert(u"pm_id_provenance"_s, provenance);
            profile.insert(u"actual_payload_bytes"_s, rsmu && rsmu->payloadBytes
                ? QJsonValue(static_cast<qint64>(*rsmu->payloadBytes)) : QJsonValue(QJsonValue::Null));
            profile.insert(u"decoded_format_revision"_s, rsmu && rsmu->formatRevision
                ? QJsonValue(static_cast<qint64>(*rsmu->formatRevision)) : QJsonValue(QJsonValue::Null));
            profile.insert(u"publication_session_id"_s, rsmu ? QJsonValue(rsmu->sessionId) : QJsonValue(QJsonValue::Null));
        }
        if (!expected.isEmpty()) {
            profile.insert(u"qualified_definition"_s, expected);
            profile.insert(u"transport_evidence"_s, u"audited_vermeer_rsmu_transport"_s);
        }
        profiles.append(profile);
    };

    if (platform.vendor != CpuVendor::Intel) {
        add({.metric = {{Scope::Unknown, {}}, Quantity::Ppt, Unit::Watts, Window::FirmwareWindow},
            .transport = Transport::RsmuFrame, .abi = rsmu ? rsmu->abi : Abi::RsmuFrameV1, .requirement = Requirement::QualifiedService,
            .origin = Origin::UnknownProfile, .profile = RequiredProfile::AmdPm});
    }
    if (platform.vendor != CpuVendor::Amd) {
        add({.metric = {{Scope::Unknown, {}}, Quantity::Other, Unit::Unitless, Window::Instant},
            .transport = Transport::IntelPmt, .abi = Abi::IntelPmtTelemetry, .origin = Origin::UnknownProfile,
            .profile = RequiredProfile::IntelPmt});
        add({.metric = {{Scope::Unknown, {}}, Quantity::Other, Unit::Unitless, Window::Instant},
            .transport = Transport::IntelTpmi, .abi = Abi::IntelTpmiFeature, .origin = Origin::UnknownProfile,
            .profile = RequiredProfile::IntelTpmi});
    }
}

Scope inventoryScope(const QJsonValue& value)
{
    if (value == u"package"_s) return Scope::Package;
    if (value == u"die"_s) return Scope::Die;
    if (value == u"core"_s) return Scope::Core;
    if (value == u"core_plane"_s) return Scope::CorePlane;
    if (value == u"uncore"_s) return Scope::Uncore;
    if (value == u"dram"_s) return Scope::Dram;
    if (value == u"platform"_s) return Scope::Platform;
    return Scope::Unknown;
}

std::optional<int> coordinate(const QJsonObject& entry, const QString& key)
{
    const int value = entry.value(key).toInt(-1);
    return value < 0 ? std::nullopt : std::optional{value};
}

void useInventorySample(Candidate& candidate, const QJsonObject& sample)
{
    const auto status = sample.value(u"status"_s);
    if (status == u"read"_s) {
        candidate.access = Access::Available;
        candidate.result = Result::Valid;
    } else if (status == u"unrecognized_format"_s) {
        candidate.access = Access::Available;
        candidate.result = Result::Invalid;
    } else if (status == u"access_denied"_s) {
        candidate.access = Access::Denied;
    } else if (status == u"read_error"_s) {
        candidate.access = Access::Error;
    } else if (status == u"missing"_s) {
        candidate.access = Access::Unavailable;
    }
}

QString inventoryReason(const Candidate& candidate)
{
    if (candidate.result == Result::Valid) return u"none"_s;
    if (candidate.result == Result::Invalid) return u"invalid_result"_s;
    return code(candidate.access);
}

struct TemperatureInputs {
    qsizetype valid = 0;
    qsizetype invalid = 0;
    qsizetype denied = 0;
    qsizetype failed = 0;
    qsizetype unavailable = 0;

    void add(const Candidate& candidate)
    {
        if (candidate.result == Result::Valid) ++valid;
        else if (candidate.result == Result::Invalid) ++invalid;
        else if (candidate.access == Access::Denied) ++denied;
        else if (candidate.access == Access::Error) ++failed;
        else if (candidate.access == Access::Unavailable) ++unavailable;
    }
};

bool addInventoryEntries(const Platform& platform, const Inventory& inventory, QJsonArray& candidates,
                         const std::function<bool()>& cancelled)
{
    QHash<QString, int> packages;
    QMap<QString, QString> temperatureDevices;
    for (const auto& item : inventory.devices) {
        if (cancelled && cancelled()) {
            return false;
        }
        const auto device = item.toObject();
        const auto id = device.value(u"id"_s).toString();
        if (device.value(u"kind"_s) == u"cpu_package"_s) {
            if (const auto package = coordinate(device, u"package"_s)) {
                packages.insert(id, *package);
            }
        } else if (device.value(u"kind"_s) == u"hwmon"_s) {
            const auto chip = device.value(u"chip"_s).toObject().value(u"value"_s).toString();
            if (chip == u"coretemp"_s || chip == u"k10temp"_s || chip == u"zenpower"_s) {
                temperatureDevices.insert(id, chip);
            }
        }
    }

    QHash<QString, TemperatureInputs> temperatures;
    bool powercapObserved = false;
    bool perfObserved = false;
    for (const auto& item : inventory.channels) {
        if (cancelled && cancelled()) {
            return false;
        }
        const auto channel = item.toObject();
        const auto family = channel.value(u"family"_s);
        const auto id = channel.value(u"device_id"_s).toString();
        const auto sample = channel.value(u"sample"_s).toObject();
        if (family == u"powercap"_s || family == u"rapl_perf"_s) {
            const bool powercap = family == u"powercap"_s;
            (powercap ? powercapObserved : perfObserved) = true;
            const auto package = packages.constFind(id);
            const auto scope = inventoryScope(channel.value(u"scope"_s));
            const auto field = channel.value(u"field"_s);
            const bool constraint = powercap && (field == u"pl1"_s || field == u"pl2"_s);
            const auto quantity = constraint ? (field == u"pl1"_s ? Quantity::Pl1 : Quantity::Pl2)
                : Quantity::EnergyCounter;
            const auto platformZone = coordinate(channel, u"platform_zone"_s);
            const auto identity = scope != Scope::Platform ? QString{}
                : platformZone ? u"rapl-platform/%1"_s.arg(*platformZone) : u"rapl-platform"_s;
            Candidate candidate{{{scope, identity, package == packages.cend() ? std::nullopt : std::optional{*package},
                coordinate(channel, u"die"_s), coordinate(channel, u"core"_s)}, quantity,
                constraint ? Unit::Watts : Unit::Joules, constraint ? Window::ConfiguredLimit : Window::CounterValue},
                powercap ? Transport::Powercap : Transport::Perf,
                powercap ? Abi::LinuxPowercap : Abi::LinuxPerfRapl, platform};
            candidate.presence = Presence::Present;
            candidate.identityConfirmed = scope == Scope::Platform || (scope != Scope::Unknown && package != packages.cend());
            candidate.scaleValid = true;
            candidate.qualification = Qualification::Confirmed;
            candidate.origin = Origin::KernelAbi;
            if (!powercap) {
                candidate.requirement = Requirement::KernelPerfPolicy;
            }
            useInventorySample(candidate, sample);
            auto entry = candidateJson(candidate);
            entry.insert(u"device_id"_s, id);
            entry.insert(u"evidence"_s, u"baseline_inventory"_s);
            entry.insert(u"reason"_s, inventoryReason(candidate));
            if (constraint) {
                const auto window = channel.value(u"window_us"_s);
                entry.insert(u"window_us"_s, window.isUndefined() ? QJsonValue::Null : window);
            }
            candidates.append(entry);
        } else if (family == u"hwmon"_s && temperatureDevices.contains(id)) {
            const auto field = channel.value(u"field"_s).toString();
            if (field.startsWith(u"temp") && field.endsWith(u"_input")) {
                Candidate state{{{Scope::Device, {}}, Quantity::Temperature, Unit::Celsius, Window::Instant},
                    Transport::Hwmon, Abi::LinuxHwmon};
                useInventorySample(state, sample);
                temperatures[id].add(state);
            }
        }
    }

    for (auto it = temperatureDevices.cbegin(); it != temperatureDevices.cend(); ++it) {
        const auto inputs = temperatures.value(it.key());
        Candidate candidate{{{Scope::Unknown, {}}, Quantity::Temperature, Unit::Celsius, Window::Instant},
            Transport::Hwmon, Abi::LinuxHwmon, platform};
        candidate.presence = Presence::Present;
        candidate.scaleValid = true;
        candidate.qualification = Qualification::Confirmed;
        candidate.origin = Origin::KernelAbi;
        if (inputs.valid > 0 || inputs.invalid > 0) {
            candidate.access = Access::Available;
            candidate.result = inputs.valid > 0 ? Result::Valid : Result::Invalid;
        } else if (inputs.denied > 0) {
            candidate.access = Access::Denied;
        } else if (inputs.failed > 0) {
            candidate.access = Access::Error;
        } else if (inputs.unavailable > 0) {
            candidate.access = Access::Unavailable;
        }
        auto entry = candidateJson(candidate);
        entry.insert(u"device_id"_s, it.key());
        entry.insert(u"driver"_s, it.value());
        entry.insert(u"evidence"_s, u"baseline_inventory"_s);
        entry.insert(u"reason"_s, inventoryReason(candidate));
        entry.insert(u"temperature_inputs"_s, QJsonObject{{u"valid"_s, inputs.valid}, {u"invalid"_s, inputs.invalid},
            {u"access_denied"_s, inputs.denied}, {u"read_error"_s, inputs.failed}, {u"unavailable"_s, inputs.unavailable}});
        candidates.append(entry);
    }

    const auto addUndetected = [&](Transport route, Abi abi, const QString& section) {
        const auto availability = inventory.sections.value(section).toObject().value(u"availability"_s);
        Candidate candidate{.metric = {{Scope::Unknown, {}}, Quantity::EnergyCounter, Unit::Joules, Window::CounterValue},
            .transport = route, .abi = abi, .platform = platform, .origin = Origin::Unavailable};
        if (route == Transport::Perf) {
            candidate.requirement = Requirement::KernelPerfPolicy;
        }
        if (availability == u"missing"_s) {
            candidate.presence = Presence::Absent;
        } else if (availability == u"access_denied"_s) {
            candidate.access = Access::Denied;
        }
        auto entry = candidateJson(candidate);
        entry.insert(u"evidence"_s, u"baseline_inventory"_s);
        entry.insert(u"reason"_s, candidate.presence == Presence::Absent ? u"no_recognized_endpoint"_s
            : inventoryReason(candidate));
        candidates.append(entry);
    };
    if (!powercapObserved) addUndetected(Transport::Powercap, Abi::LinuxPowercap, u"powercap"_s);
    if (!perfObserved) addUndetected(Transport::Perf, Abi::LinuxPerfRapl, u"rapl_perf"_s);
    return true;
}
}

QJsonArray renoirQ0MappingJson(bool liveTransportConfirmed)
{
    QJsonArray result;
    for (const auto& mapping : renoirQ0Profile().tdcMappings) {
        const Metric metric{{mapping.sensor.scope, mapping.domain.toString(), 0},
                            Quantity::TdcCurrent, mapping.sensor.unit, Window::Unknown};
        const SensorEligibility eligibility{mapping.qualification, true,
            liveTransportConfirmed ? Qualification::Confirmed : Qualification::Candidate};
        auto entry = metricJson(metric);
        entry.insert(u"id"_s, mapping.field.toString());
        entry.insert(u"domain"_s, metric.domain.device);
        entry.insert(u"raw_unit"_s, u"mA"_s);
        entry.insert(u"scale"_s, RenoirQ0Profile::amperesPerWord);
        entry.insert(u"qualification"_s, code(eligibility.qualification));
        entry.insert(u"live_polling"_s, eligibility.permitsPolling(true));
        result.append(entry);
    }
    return result;
}

std::optional<TelemetrySections> serializeTelemetryReport(const CpuPlatformSnapshot& snapshot,
    const QDateTime& platformCollectedAt, const Inventory& inventory, const DiagnosticRoots& roots,
    const QList<RowBinding>& bindings,
    const QList<MonitoringStatus::SourceSnapshot>& sources, bool experimentalEnabled,
    const QList<SensorEligibilityStatus>& experimentalSensors, const std::function<bool()>& cancelled)
{
    const auto platform = observedPlatform(snapshot);
    QJsonArray capabilities;
    QJsonArray selections;
    QJsonArray profiles;
    QJsonArray lifecycle;
    if (!addInventoryEntries(platform, inventory, capabilities, cancelled)) {
        return std::nullopt;
    }
    addProfileEntries(platform, inventory, sources, capabilities, profiles);

    bool raplObserved = false;
    for (const auto& source : sources) {
        if (source.id != u"rapl-power" || !source.telemetry) {
            continue;
        }
        for (const auto& domain : source.telemetry->domains) {
            if (cancelled && cancelled()) {
                return std::nullopt;
            }
            const QString id = u"rapl-%1"_s.arg(selections.size() + 1);
            raplObserved = true;
            const auto metric = metricJson(domain.metric);
            QJsonArray choices;
            for (qsizetype i = 0; i < domain.candidates.size(); ++i) {
                const auto& candidate = domain.candidates.at(i);
                auto observed = candidateJson(candidate);
                observed.insert(u"domain_id"_s, id);
                observed.insert(u"evidence"_s, u"monitoring_source"_s);
                observed.insert(u"result_quantity"_s, code(domain.metric.window == Window::ConfiguredLimit
                    ? domain.metric.quantity : Quantity::EnergyCounter));
                const QJsonValue reason = i < domain.proposed.decisions.size()
                    ? QJsonValue(code(domain.proposed.decisions.at(i))) : QJsonValue::Null;
                observed.insert(u"reason"_s, reason);
                capabilities.append(observed);
                choices.append(QJsonObject{{u"transport"_s, code(candidate.transport)}, {u"decision"_s, reason}});
            }
            const auto proposed = domain.proposed.selected;
            const auto proposedRoute = proposed && *proposed >= 0 && *proposed < domain.candidates.size()
                ? std::optional{domain.candidates.at(*proposed).transport} : std::nullopt;
            selections.append(QJsonObject{{u"source"_s, source.id}, {u"domain_id"_s, id}, {u"metric"_s, metric},
                {u"selected_transport"_s, transport(domain.actual)}, {u"proposed_transport"_s, transport(proposedRoute)},
                {u"candidates"_s, choices}});

            const auto& measurement = domain.measurement;
            const bool derivedPower = measurement.formula == Formula::EnergyDeltaOverTime;
            lifecycle.append(QJsonObject{{u"domain_id"_s, id}, {u"transport"_s, transport(domain.actual)},
                {u"state"_s, code(measurement.state)}, {u"baseline"_s, code(measurement.baseline)},
                {u"continuity_reason"_s, code(measurement.reason)}, {u"generation"_s, unsignedValue(measurement.generation)},
                {u"origin"_s, code(measurement.origin)}, {u"formula"_s, derivedPower ? QJsonValue(u"energy_delta_over_time"_s)
                    : QJsonValue::Null}, {u"input_quantity"_s, derivedPower ? QJsonValue(u"energy_counter"_s) : QJsonValue::Null},
                {u"input_scope"_s, derivedPower ? QJsonValue(code(domain.metric.domain.scope)) : QJsonValue::Null},
                {u"measured_at_monotonic_ns"_s, monotonicNs(measurement.measuredAtNs)},
                {u"window_ns"_s, monotonicNs(measurement.windowNs)},
                {u"published_at_monotonic_ns"_s, monotonicNs(source.telemetry->publishedAtNs)}});
        }
    }
    if (!raplObserved) {
        const Candidate ipc{.metric = {{Scope::Unknown, {}}, Quantity::AverageEnergyPower,
                Unit::Watts, Window::CounterInterval}, .transport = Transport::RaplIpc, .abi = Abi::RaplIpcV1,
            .platform = platform, .requirement = Requirement::AuthorizedIpc};
        auto entry = candidateJson(ipc);
        entry.insert(u"evidence"_s, u"monitoring_source"_s);
        entry.insert(u"reason"_s, u"no_runtime_observation"_s);
        capabilities.append(entry);
    }

    if (cancelled && cancelled()) {
        return std::nullopt;
    }
    QJsonObject profileSection{{u"schema_version"_s, 1}, {u"entries"_s, profiles},
        {u"intel_interfaces"_s, intelInterfaceMetadata(roots.sys)},
        {u"hardware_registry"_s, hardwareRegistry(platform, inventory, roots, bindings, sources, experimentalEnabled,
                                                   experimentalSensors)}};
    const auto qualification = renoirVersionQualification(platform, inventory, roots);
    if (!qualification.isEmpty()) {
        profileSection.insert(u"renoir_pm_version_query"_s, qualification);
    }
    return TelemetrySections{
        {{u"schema_version"_s, 1}, {u"platform_snapshot_at"_s, platformCollectedAt.toString(Qt::ISODateWithMs)},
            {u"candidates"_s, capabilities}},
        {{u"schema_version"_s, 1}, {u"mode"_s, u"observe_only"_s}, {u"domains"_s, selections}},
        std::move(profileSection),
        {{u"schema_version"_s, 1}, {u"clock"_s, u"steady_monotonic"_s}, {u"domains"_s, lifecycle}}};
}
}
