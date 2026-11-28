#include "sensors/HardwareProfileRegistry.h"
#include "sensors/DeclarativeHardwareProfiles.h"
#include "sensors/PmFormatCatalog.h"

#include <QDir>
#include <QHash>
#include <QJsonArray>
#include <algorithm>
#include <vector>

namespace lhm::telemetry {
namespace {
using namespace Qt::StringLiterals;
namespace pm = smu::pm;

ProfileCatalogProvider catalogProvider = nullptr;

constexpr ProfileApplicability vermeerF18{
    {CpuVendor::Amd, pm::vermeerKey.family, pm::vermeerKey.model, 0},
    {u"Gigabyte Technology Co., Ltd.", u"B550 AORUS PRO V2", u"F18"},
};

constexpr ProfileApplicability renoir329{
    {CpuVendor::Amd, 0x17, 0x60, 1},
    {u"ASUSTeK COMPUTER INC.", u"G713IC", u"G713IC.329"},
};

using enum PayloadFieldKey;

bool isRsmuFrameAbi(Abi abi)
{
    return abi == Abi::RsmuFrameV1 || abi == Abi::RsmuFrameV2;
}

std::vector<PayloadField> vermeerPayloadFields(const pm::Format& format)
{
    struct FieldBinding {
        PayloadFieldKey key;
        QStringView catalogName;
    };
    constexpr FieldBinding bindings[]{
        {PptLimit, u"ppt_limit"}, {Ppt, u"ppt"}, {TdcLimit, u"tdc_limit"}, {Tdc, u"tdc"},
        {ThermalLimit, u"thermal_limit"}, {Thermal, u"thermal"}, {EdcLimit, u"edc_limit"}, {EdcFactor, u"edc_factor"},
        {CpuRailCurrent, u"cpu_rail_current"}, {CpuRailPower, u"cpu_rail_power"},
        {SocRailCurrent, u"soc_rail_current"}, {SocRailPower, u"soc_rail_power"},
        {SocRailVoltage, u"soc_rail_voltage"},
        {FabricClock, u"fabric_clock"}, {MemoryControllerClock, u"memory_controller_clock"},
        {MemoryClock, u"memory_clock"}, {GlobalLimit, u"global_limit"},
        {DramRead, u"dram_read"}, {DramWrite, u"dram_write"}, {AverageActiveCores, u"average_active_cores"},
        {CorePower, u"core_power"}, {CoreTemperature, u"core_temperature"}, {CoreEffectiveClock, u"core_effective_clock"},
        {CoreC0, u"core_c0"}, {L3Clock, u"l3_clock"}, {L3Temperature, u"l3_temperature"},
    };
    constexpr std::pair<QStringView, Unit> units[]{
        {u"watts", Unit::Watts}, {u"amperes", Unit::Amperes}, {u"celsius", Unit::Celsius},
        {u"megahertz", Unit::Megahertz}, {u"percent", Unit::Percent}, {u"count", Unit::Unitless},
        {u"gigabytes_per_second", Unit::GigabytesPerSecond}, {u"volts", Unit::Volts},
    };
    constexpr qsizetype wordBytes = sizeof(quint32);
    std::vector<PayloadField> result;
    result.reserve(std::size(bindings));
    for (const auto& [key, name] : bindings) {
        const auto* field = format.field(name);
        if (!field || field->stride != wordBytes)
            return {};
        const auto unit = std::ranges::find_if(units, [&](const auto& entry) { return entry.first == field->unit; });
        if (unit == std::end(units))
            return {};
        const auto qualification = field->qualification == pm::Qualification::Confirmed
            ? SensorQualification::Standard : SensorQualification::ResearchCandidate;
        result.push_back({key, field->offset / wordBytes, field->count, FieldEncoding::FiniteFloat32Le, unit->second,
            field->minimum, field->maximum, field->minInclusive, field->scale, name, qualification});
    }
    return result;
}

constexpr int confirmedCurrentRails[]{4, 5};
constexpr NvidiaPowerRailProfile palit4080{
    u"palit-rtx4080-595.99.02", 0x270410de, 0xf2961569, 0xa1, 0x2704,
    u"x86_64", u"595.99.02", confirmedCurrentRails,
};
constexpr NvidiaPowerRailProfile asusG713ic3050{
    u"asus-g713ic-rtx3050-595.99.02", 0x25a210de, 0x112c1043, 0xa1, std::nullopt,
    u"x86_64", u"595.99.02", {},
};

template<PayloadFieldKey... keys>
constexpr PayloadFieldKey rawFields[]{keys...};

constexpr QStringView rsmuSource{u"rsmu-pm"};
constexpr QStringView packageZero{u"cpu-package/0"};

constexpr SensorMapping vermeerMappings[]{
    {rsmuSource, packageZero, u"slot-", u"temperature", Scope::Core, Unit::Celsius,
        Origin::HardwareProfile, rawFields<CoreTemperature>, MappingCalculation::None, MappingBinding::SmuSlot, 16},
    {rsmuSource, packageZero, u"limit/ppt-ceiling", u"power", Scope::Package, Unit::Watts,
        Origin::HardwareProfile, rawFields<PptLimit>},
    {rsmuSource, packageZero, u"limit/tdc-ceiling", u"current", Scope::CorePlane, Unit::Amperes,
        Origin::HardwareProfile, rawFields<TdcLimit>},
    {rsmuSource, packageZero, u"limit/edc-ceiling", u"current", Scope::CorePlane, Unit::Amperes,
        Origin::HardwareProfile, rawFields<EdcLimit>},
    {rsmuSource, packageZero, u"limit/ppt", u"power", Scope::Package, Unit::Watts,
        Origin::HardwareProfile, rawFields<Ppt>},
    {rsmuSource, packageZero, u"limit/tdc", u"current", Scope::CorePlane, Unit::Amperes,
        Origin::HardwareProfile, rawFields<Tdc>},
    {rsmuSource, packageZero, u"limit/edc-estimate", u"current", Scope::CorePlane, Unit::Amperes,
        Origin::Derived, rawFields<Tdc, EdcFactor, CoreC0>, MappingCalculation::EstimatedEdc},
    {rsmuSource, packageZero, u"limit/ppt-percent", u"utilization", Scope::Package, Unit::Percent,
        Origin::Derived, rawFields<Ppt, PptLimit>, MappingCalculation::PercentOfLimit},
    {rsmuSource, packageZero, u"limit/tdc-percent", u"utilization", Scope::CorePlane, Unit::Percent,
        Origin::Derived, rawFields<Tdc, TdcLimit>, MappingCalculation::PercentOfLimit},
    {rsmuSource, packageZero, u"limit/edc-percent", u"utilization", Scope::CorePlane, Unit::Percent,
        Origin::Derived, rawFields<Tdc, EdcFactor, CoreC0, EdcLimit>, MappingCalculation::EstimatedEdcPercent},
    {rsmuSource, packageZero, u"limit/thermal-ceiling", u"temperature", Scope::Package, Unit::Celsius,
        Origin::HardwareProfile, rawFields<ThermalLimit>},
    {rsmuSource, packageZero, u"rail/cpu-current", u"current", Scope::CorePlane, Unit::Amperes,
        Origin::HardwareProfile, rawFields<CpuRailCurrent>},
    {rsmuSource, packageZero, u"rail/cpu-power", u"power", Scope::CorePlane, Unit::Watts,
        Origin::HardwareProfile, rawFields<CpuRailPower>},
    {rsmuSource, packageZero, u"rail/soc-current", u"current", Scope::SoC, Unit::Amperes,
        Origin::HardwareProfile, rawFields<SocRailCurrent>},
    {rsmuSource, packageZero, u"rail/soc-power", u"power", Scope::SoC, Unit::Watts,
        Origin::HardwareProfile, rawFields<SocRailPower>},
    {rsmuSource, packageZero, u"rail/soc-voltage", u"voltage", Scope::SoC, Unit::Volts,
        Origin::HardwareProfile, rawFields<SocRailVoltage>},
    {rsmuSource, packageZero, u"clock/fclk", u"frequency", Scope::Package, Unit::Megahertz,
        Origin::HardwareProfile, rawFields<FabricClock>},
    {rsmuSource, packageZero, u"clock/uclk", u"frequency", Scope::Package, Unit::Megahertz,
        Origin::HardwareProfile, rawFields<MemoryControllerClock>},
    {rsmuSource, packageZero, u"clock/global-limit", u"frequency", Scope::Package, Unit::Megahertz,
        Origin::HardwareProfile, rawFields<GlobalLimit>},
    {rsmuSource, packageZero, u"dram/read", u"other", Scope::Dram, Unit::GigabytesPerSecond,
        Origin::HardwareProfile, rawFields<DramRead>},
    {rsmuSource, packageZero, u"dram/write", u"other", Scope::Dram, Unit::GigabytesPerSecond,
        Origin::HardwareProfile, rawFields<DramWrite>},
    {rsmuSource, packageZero, u"active-cores", u"other", Scope::Package, Unit::Unitless,
        Origin::HardwareProfile, rawFields<AverageActiveCores>},
    {rsmuSource, packageZero, u"l3-clock/ccd1", u"frequency", Scope::Die, Unit::Megahertz,
        Origin::HardwareProfile, rawFields<L3Clock>},
    {rsmuSource, packageZero, u"l3-clock/ccd2", u"frequency", Scope::Die, Unit::Megahertz,
        Origin::HardwareProfile, rawFields<L3Clock>, MappingCalculation::None, MappingBinding::Scalar, 1, 1},
    {rsmuSource, packageZero, u"l3-temp/ccd1", u"temperature", Scope::Die, Unit::Celsius,
        Origin::HardwareProfile, rawFields<L3Temperature>},
    {rsmuSource, packageZero, u"l3-temp/ccd2", u"temperature", Scope::Die, Unit::Celsius,
        Origin::HardwareProfile, rawFields<L3Temperature>, MappingCalculation::None, MappingBinding::Scalar, 1, 1},
    {rsmuSource, packageZero, u"core-effective/", u"frequency", Scope::Core, Unit::Megahertz,
        Origin::HardwareProfile, rawFields<CoreEffectiveClock>, MappingCalculation::None, MappingBinding::PhysicalCore, 16},
};

// FCH reference clock is a separate record published alongside the PM payload.
constexpr SensorMapping vermeerFchClock{
    rsmuSource, packageZero, u"clock/bclk", u"frequency", Scope::Package, Unit::Megahertz, Origin::HardwareProfile, {},
    MappingCalculation::FchRefClock,
};

const HardwareAssemblyProfile& certifiedVermeer(Abi abi)
{
    static const auto* format = pm::builtinCatalog().resolve(pm::vermeerKey).format;
    static const auto fields = format && format->exactBytes ? vermeerPayloadFields(*format)
                                                           : std::vector<PayloadField>{};
    constexpr auto transport = [](Abi publicationAbi) {
        return TransportProfile{Transport::RsmuFrame, publicationAbi, Requirement::QualifiedService, vermeerF18,
            ProfileEvidence::AuditedVermeerRsmuTransport};
    };
    const auto payload = [](Abi publicationAbi) {
        return PayloadProfile{publicationAbi, vermeerF18, AmdPmTableId{pm::vermeerKey.id},
            format ? format->formatRevision : 0, format ? format->exactBytes.value_or(0) : 0, fields,
            ProfileEvidence::ArchivedVermeerPmFrames};
    };
    const auto assembly = [](const TransportProfile& service, const PayloadProfile& layout) {
        return HardwareAssemblyProfile{
            .id = u"gigabyte-b550-aorus-pro-v2-f18-vermeer", .applicability = vermeerF18,
            .transport = &service, .payload = &layout, .mappings = vermeerMappings, .transportClock = &vermeerFchClock,
        };
    };
    static constexpr auto transportV1 = transport(Abi::RsmuFrameV1);
    static constexpr auto transportV2 = transport(Abi::RsmuFrameV2);
    static const auto payloadV1 = payload(Abi::RsmuFrameV1);
    static const auto payloadV2 = payload(Abi::RsmuFrameV2);
    static const auto v1 = assembly(transportV1, payloadV1);
    static const auto v2 = assembly(transportV2, payloadV2);
    return abi == Abi::RsmuFrameV2 ? v2 : v1;
}

// Legacy qualification reporting still recognizes this exact target even
// when the archival catalog entry is missing. It never admits an endpoint.
constexpr HardwareAssemblyProfile blockedRenoirTarget{
    .id = u"asus-g713ic-329-renoir", .applicability = renoir329,
    .gpu = PciProfileIdentity{0x1002, 0x1636, 0x1043, 0x112c, 0xc6, u"amdgpu"},
    .rootBridge = PciProfileIdentity{0x1022, 0x1630, {}, {}, {}, {}, 0x060000},
};

ProfileStatus checkApplicability(const ProfileApplicability& scope, const Platform& platform, BoardFirmware firmware)
{
    const auto& expected = scope.cpu;
    if (platform.vendor != CpuVendor::Unknown && platform.vendor != expected.vendor)
        return ProfileStatus::PlatformMismatch;
    if ((platform.family && platform.family != expected.family) ||
        (platform.model && platform.model != expected.model) ||
        (platform.stepping && platform.stepping != expected.stepping)) {
        return ProfileStatus::PlatformMismatch;
    }
    if (platform.vendor == CpuVendor::Unknown || !platform.family || !platform.model || !platform.stepping)
        return ProfileStatus::PlatformUnknown;
    if (firmware != scope.firmware)
        return ProfileStatus::UnqualifiedFirmware;
    return ProfileStatus::Qualified;
}

IdentityMatch matchPci(const QList<ObservedPciIdentity>& observed, const PciProfileIdentity& expected)
{
    const auto identified = [&](const auto& candidate) {
        return candidate.vendor == expected.vendor && candidate.device == expected.device;
    };
    const auto matches = std::ranges::count_if(observed, [&](const auto& candidate) {
        return identified(candidate)
            && (!expected.subsystemVendor || candidate.subsystemVendor == expected.subsystemVendor)
            && (!expected.subsystemDevice || candidate.subsystemDevice == expected.subsystemDevice)
            && (!expected.revision || candidate.revision == expected.revision)
            && (expected.driver.isEmpty() || candidate.driver == expected.driver)
            && (!expected.classCode || candidate.classCode == expected.classCode)
            && (expected.driverVersion.isEmpty() || candidate.driverVersion == expected.driverVersion)
            && (!expected.smcVersion || candidate.smcVersion == expected.smcVersion);
    });
    if (matches > 1)
        return IdentityMatch::Ambiguous;
    if (matches == 1)
        return IdentityMatch::Matched;
    return std::ranges::any_of(observed, identified) ? IdentityMatch::Mismatched : IdentityMatch::Missing;
}

IdentityMatch compareObservation(QJsonValue observed, QJsonValue expected)
{
    if (observed.isNull() || observed.isUndefined())
        return IdentityMatch::Missing;
    return observed == expected ? IdentityMatch::Matched : IdentityMatch::Mismatched;
}

template<class Number>
std::optional<Number> hexNumber(const QJsonObject& object, const QString& field)
{
    if (!object.contains(field))
        return std::nullopt;
    return static_cast<Number>(object.value(field).toString().toUInt(nullptr, 16));
}

IdentityMatch compareCatalogField(const HardwareIdentity& identity, const QJsonObject& observations,
                                  const QJsonObject& criteria, const QString& name, const QJsonValue& criterion)
{
    const bool forSmc = name == u"smc_version";
    const bool forDriverVersion = name == u"driver_version";
    if (name == u"pci" || name == u"root_pci"
        || ((forSmc || forDriverVersion) && criteria.contains(u"pci"_s))) {
        const auto pci = name == u"root_pci" ? criterion.toObject() : criteria.value(u"pci"_s).toObject();
        const auto driver = pci.value(u"driver"_s).toString();
        const auto driverVersion = name == u"pci" || forDriverVersion ? criteria.value(u"driver_version"_s).toString() : QString{};
        const auto smcVersion = name == u"pci" || forSmc ? hexNumber<quint32>(criteria, u"smc_version"_s) : std::nullopt;
        const PciProfileIdentity expected{*hexNumber<quint16>(pci, u"vendor"_s),
            *hexNumber<quint16>(pci, u"device"_s), hexNumber<quint16>(pci, u"subsystem_vendor"_s),
            hexNumber<quint16>(pci, u"subsystem_device"_s), hexNumber<quint8>(pci, u"revision"_s),
            driver, hexNumber<quint32>(pci, u"class"_s), driverVersion, smcVersion};
        return matchPci(identity.pci, expected);
    }
    const auto observed = observations.value(name);
    if (name == u"smc_version" && observed.isString())
        return observed.toString().compare(criterion.toString(), Qt::CaseInsensitive) == 0
            ? IdentityMatch::Matched : IdentityMatch::Mismatched;
    return compareObservation(observed, criterion);
}

void addCriteria(QList<std::pair<QString, IdentityMatch>>& fields, const QJsonObject& criteria,
                 const HardwareIdentity& identity, const QJsonObject& observations)
{
    for (auto it = criteria.begin(); it != criteria.end(); ++it) {
        const auto match = compareCatalogField(identity, observations, criteria, it.key(), it.value());
        const auto existing = std::ranges::find(fields, it.key(), &std::pair<QString, IdentityMatch>::first);
        if (existing == fields.end()) {
            fields.append({it.key(), match});
        } else if (match != IdentityMatch::Matched) {
            existing->second = match;
        }
    }
}
}

const ProfileCatalog& applicationProfileCatalog()
{
    if (catalogProvider) {
        if (const auto* provided = catalogProvider())
            return *provided;
    }
    static const auto installed = [] {
        const auto vendor = u"/usr/share/garantdevlab/linux-hw-monitor/hardware-profiles"_s;
        const auto primary = loadProfileCatalog(vendor, CatalogTrust::SystemInstalled);
        if (primary.available || primary.found || !primary.issues.isEmpty())
            return primary;
        const auto configured = QStringLiteral(LHM_INSTALLED_HARDWARE_PROFILE_DIR);
        return configured == vendor ? primary : loadProfileCatalog(configured, CatalogTrust::SystemInstalled);
    }();
    return installed;
}

void setApplicationProfileCatalogProvider(ProfileCatalogProvider provider)
{
    catalogProvider = provider;
}

bool certifiedCatalogSensor(QStringView profileId, QStringView transport, QStringView sensor)
{
    const auto& catalog = applicationProfileCatalog();
    if (catalog.trust != CatalogTrust::SystemInstalled)
        return false;
    const auto found = std::ranges::find_if(catalog.accepted, [&](const auto& entry) {
        return entry.data.value(u"profile_id"_s).toString() == profileId;
    });
    if (found == catalog.accepted.end() || std::ranges::any_of(catalog.conflicts, [&](const auto& conflict) {
            return conflict.relativePath == found->relativePath;
        })) {
        return false;
    }
    const auto sensors = found->data.value(u"sensors"_s).toArray();
    return std::ranges::any_of(sensors, [&](const auto& value) {
        const auto entry = value.toObject();
        return entry.value(u"id"_s).toString() == sensor && entry.value(u"transport"_s).toString() == transport
            && entry.value(u"qualification"_s) == u"experimental_approved"_s;
    });
}

bool CatalogProfileAssessment::matches() const
{
    return std::ranges::all_of(required, [](const auto& field) { return field.second == IdentityMatch::Matched; });
}

CatalogProfileResolution resolveCatalogProfiles(const ProfileCatalog& catalog, const HardwareIdentity& identity,
                                               const QJsonObject& supplementary)
{
    auto observations = supplementary;
    const auto addNumber = [&](const QString& field, std::optional<int> value) {
        if (value)
            observations.insert(field, *value);
    };
    switch (identity.cpu.vendor) {
    case CpuVendor::Amd: observations.insert(u"cpu_vendor"_s, u"amd"_s); break;
    case CpuVendor::Intel: observations.insert(u"cpu_vendor"_s, u"intel"_s); break;
    case CpuVendor::Hygon: observations.insert(u"cpu_vendor"_s, u"hygon"_s); break;
    case CpuVendor::Other: observations.insert(u"cpu_vendor"_s, u"other"_s); break;
    case CpuVendor::Unknown: break;
    }
    addNumber(u"cpu_family"_s, identity.cpu.family);
    addNumber(u"cpu_model"_s, identity.cpu.model);
    addNumber(u"cpu_stepping"_s, identity.cpu.stepping);
    for (const auto& [name, observed] : {std::pair{u"board_vendor"_s, identity.board.boardVendor},
             {u"board_name"_s, identity.board.boardName}, {u"bios_version"_s, identity.board.biosVersion}}) {
        if (!observed.isEmpty())
            observations.insert(name, observed.toString());
    }
    if (identity.smcVersion)
        observations.insert(u"smc_version"_s, u"0x%1"_s.arg(*identity.smcVersion, 8, 16, u'0'));

    CatalogProfileResolution resolved;
    QHash<QString, const ProfileCatalogEntry*> byId;
    for (const auto& entry : catalog.accepted) {
        if (entry.data.value(u"type"_s).toString() != interfaceResearchProfileType)
            byId.insert(entry.data.value(u"profile_id"_s).toString(), &entry);
    }
    for (const auto& entry : catalog.accepted) {
        if (entry.data.value(u"type"_s).toString() == interfaceResearchProfileType)
            continue;
        CatalogProfileAssessment assessment{&entry, {}, {}};
        // Evaluate the merged required tuple so two different PCI devices
        // cannot jointly satisfy fragments of one device criterion.
        addCriteria(assessment.required, entry.effectiveRequired, identity, observations);
        const auto assessOptional = [&](const ProfileCatalogEntry& part) {
            const auto match = part.data.value(u"match"_s).toObject();
            addCriteria(assessment.optional, match.value(u"optional"_s).toObject(), identity, observations);
        };
        assessOptional(entry);
        const auto dependencies = entry.data.value(u"components"_s).toArray();
        for (const auto ref : dependencies) {
            if (const auto* part = byId.value(ref.toString()))
                assessOptional(*part);
        }
        if (assessment.matches() && entry.data.value(u"type"_s) == u"assembly"_s) {
            resolved.conflictingAssemblies.append(entry.data.value(u"profile_id"_s).toString());
            resolved.assembly = &entry;
        }
        resolved.assessments.append(std::move(assessment));
    }
    if (resolved.conflictingAssemblies.size() > 1) {
        resolved.assembly = nullptr;
    } else {
        resolved.conflictingAssemblies.clear();
    }

    const auto linked = resolved.assembly ? resolved.assembly->data.value(u"components"_s).toArray() : QJsonArray{};
    QHash<QString, qsizetype> matchingKinds;
    for (const auto& assessment : std::as_const(resolved.assessments)) {
        const auto type = assessment.profile->data.value(u"type"_s).toString();
        if (assessment.matches() && type != u"assembly" && type != u"memory")
            ++matchingKinds[type];
    }
    for (const auto& assessment : std::as_const(resolved.assessments)) {
        const auto& entry = *assessment.profile;
        const auto type = entry.data.value(u"type"_s).toString();
        if (type == u"assembly" || !assessment.matches())
            continue;
        const bool selectedByAssembly = linked.contains(entry.data.value(u"profile_id"_s));
        const bool catalogConflict = std::ranges::any_of(catalog.conflicts, [&](const auto& conflict) {
            return conflict.relativePath == entry.relativePath;
        });
        const bool independent = type != u"memory" && (matchingKinds[type] == 1 || type == u"gpu");
        if (!catalogConflict && (selectedByAssembly || independent))
            resolved.components.append(&entry);
    }
    return resolved;
}

const NvidiaPowerRailProfile& nvidiaPowerRailProfile()
{
    return palit4080;
}

const NvidiaPowerRailProfile& asusG713icNvidiaPowerRailProfile()
{
    return asusG713ic3050;
}

const HardwareAssemblyProfile& renoirAssemblyProfile()
{
    return blockedRenoirTarget;
}

const RenoirQ0Profile& renoirQ0Profile()
{
    static constexpr QStringView bdf = u"0000:06:00.0";
    static constexpr QStringView component = u"pci/0000:06:00.0";
    static constexpr QStringView source = u"amdgpu-renoir-metrics";
    static constexpr RenoirQ0Mapping mappings[]{
        {u"vdd_tdc", u"vddcr_vdd", {source, component, u"renoir_q0/vdd_tdc", u"current",
            Scope::CorePlane, Unit::Amperes, Origin::HardwareProfile, {}}, SensorQualification::ExperimentalApproved},
        {u"soc_tdc", u"vddcr_soc", {source, component, u"renoir_q0/soc_tdc", u"current",
            Scope::SoC, Unit::Amperes, Origin::HardwareProfile, {}}, SensorQualification::ExperimentalApproved},
    };
    static constexpr SensorMapping stock[]{
        {source, component, u"indep_throttle_status", u"gpu-performance", Scope::Device, Unit::Unitless, Origin::KernelAbi, {}},
        {source, component, u"mem_info_vram_total", u"gpu-memory", Scope::Device, Unit::Bytes, Origin::KernelAbi, {}},
        {source, component, u"mem_info_vram_used", u"gpu-memory", Scope::Device, Unit::Bytes, Origin::KernelAbi, {}},
        {source, component, u"mem_info_gtt_total", u"gpu-memory", Scope::Device, Unit::Bytes, Origin::KernelAbi, {}},
        {source, component, u"mem_info_gtt_used", u"gpu-memory", Scope::Device, Unit::Bytes, Origin::KernelAbi, {}},
    };
    static constexpr SensorMapping cpuDerived[]{
        {source, component, u"temperature_core/mean", u"temperature", Scope::Package, Unit::Celsius, Origin::Derived, {}},
        {source, component, u"temperature_l3/mean", u"temperature", Scope::Package, Unit::Celsius, Origin::Derived, {}},
        {source, component, u"average_core_power/mean", u"power", Scope::Package, Unit::Watts, Origin::Derived, {}},
        {source, component, u"core_soc_power", u"power", Scope::Package, Unit::Watts, Origin::Derived, {}},
        {source, component, u"current_l3clk/mean", u"frequency", Scope::Package, Unit::Megahertz, Origin::Derived, {}},
        {source, component, u"core_thermal_limit_active", u"thermal-status", Scope::Package,
            Unit::Unitless, Origin::KernelAbi, {}},
        {source, component, u"cpu_prochot_active", u"thermal-status", Scope::Package,
            Unit::Unitless, Origin::KernelAbi, {}},
    };
    static constexpr SensorMapping stapm{source, component, u"renoir_q0/stapm_current_limit", u"power",
        Scope::Package, Unit::Watts, Origin::KernelAbi, {}};
    static constexpr RenoirQ0Profile profile{blockedRenoirTarget, bdf, 0x00374b00, mappings, stapm, stock, cpuDerived};
    return profile;
}

bool matchesRenoirQ0Hardware(const HardwareIdentity& identity, QStringView bdf)
{
    const auto& target = renoirQ0Profile();
    const auto& assembly = target.assembly;
    return bdf == target.bdf && identity.smcVersion == target.smcVersion
        && checkApplicability(assembly.applicability, identity.cpu, identity.board) == ProfileStatus::Qualified
        && matchPci(identity.pci, *assembly.gpu) == IdentityMatch::Matched
        && matchPci(identity.pci, *assembly.rootBridge) == IdentityMatch::Matched;
}

const PayloadProfile& vermeerPmPayloadProfile()
{
    return *certifiedVermeer(Abi::RsmuFrameV1).payload;
}

const PayloadField* payloadField(const PayloadProfile& profile, PayloadFieldKey key)
{
    const auto field = std::ranges::find(profile.fields, key, &PayloadField::key);
    return field != profile.fields.end() ? &*field : nullptr;
}

TransportProfileState resolveTransportProfile(const Platform& platform, Abi abi, BoardFirmware firmware)
{
    if (!isRsmuFrameAbi(abi))
        return {ProfileStatus::UnsupportedAbi};
    const auto status = checkApplicability(vermeerF18, platform, firmware);
    if (status != ProfileStatus::Qualified)
        return {status};
    const auto& assembly = certifiedVermeer(abi);
    return {status, assembly.transport, &assembly};
}

PayloadProfileState resolvePayloadProfile(const Platform& platform, Abi abi, BoardFirmware firmware,
                                          const PayloadObservation& observation)
{
    const auto& schema = observation.schema;
    if (abi == Abi::IntelPmtTelemetry || abi == Abi::IntelTpmiFeature) {
        const bool correctKind = abi == Abi::IntelPmtTelemetry
            ? std::holds_alternative<IntelPmtSchema>(schema) : std::holds_alternative<IntelTpmiFeature>(schema);
        return {correctKind || std::holds_alternative<std::monostate>(schema)
            ? ProfileStatus::UnknownSchema : ProfileStatus::SchemaMismatch};
    }
    if (!isRsmuFrameAbi(abi))
        return {ProfileStatus::UnsupportedAbi};
    if (std::holds_alternative<std::monostate>(schema))
        return {ProfileStatus::UnknownSchema};
    const auto* amdPm = std::get_if<AmdPmTableId>(&schema);
    if (!amdPm)
        return {ProfileStatus::SchemaMismatch};
    if (amdPm->id == 0x00370003)
        return {ProfileStatus::AmbiguousSchema};
    if (amdPm->id != pm::vermeerKey.id)
        return {ProfileStatus::UnknownSchema};
    const auto applicability = checkApplicability(vermeerF18, platform, firmware);
    if (applicability != ProfileStatus::Qualified)
        return {applicability};
    const auto& assembly = certifiedVermeer(abi);
    const auto& vermeerPm = *assembly.payload;
    if (!observation.formatRevision || vermeerPm.fields.empty())
        return {ProfileStatus::FormatUnknown};
    if (observation.formatRevision != vermeerPm.formatRevision)
        return {ProfileStatus::FormatMismatch};
    if (!observation.payloadBytes)
        return {ProfileStatus::SizeUnknown};
    if (observation.payloadBytes != vermeerPm.payloadBytes)
        return {ProfileStatus::SizeMismatch};
    return {ProfileStatus::Qualified, &vermeerPm, &assembly};
}

std::span<const SensorMapping> payloadSensorMappings(const PayloadProfileState& profile)
{
    return profile.assembly ? profile.assembly->mappings : std::span<const SensorMapping>{};
}

const SensorMapping* fchBaseClockMapping(const TransportProfileState& profile)
{
    return profile.assembly ? profile.assembly->transportClock : nullptr;
}

std::optional<SensorId> mappedSensorId(const SensorMapping& mapping, std::optional<int> index)
{
    QString channel = mapping.channel.toString();
    if (mapping.binding == MappingBinding::Scalar) {
        if (index)
            return std::nullopt;
    } else {
        if (!index || *index < 0 || *index >= mapping.channelCount)
            return std::nullopt;
        channel += QString::number(*index);
    }
    return SensorId{mapping.source.toString(), mapping.component.toString(), std::move(channel),
                    mapping.quantity.toString()};
}
}
