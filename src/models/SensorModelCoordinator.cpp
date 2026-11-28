#include "models/SensorModelCoordinator.h"
#include "core/LocalizedText.h"
#include "sensors/CpuVidSource.h"
#include "sensors/NvidiaNvmlSource.h"
#include "sensors/SensorSourceManager.h"
#include "sensors/SmuCoreTemperatureSource.h"

#include <QFont>
#include <QSet>
#include <QScopedValueRollback>
#include <QThread>
#include <QUrl>
#include <algorithm>
#include <array>
#include <tuple>
#include <utility>

namespace lhm {
namespace {
std::array<SensorWarningState, 2> userExtrema(const UserSensorThreshold& rule, const SensorStatistics& statistics,
                                            bool minimumTrusted, bool maximumTrusted)
{
    std::array<SensorWarningState, 2> result;
    if (!rule.enabled || statistics.count() == 0 || rule.unit != statistics.unit()) {
        return result;
    }
    const auto bytes = statistics.memoryVolumes();
    if (minimumTrusted) {
        const auto minimum = bytes ? static_cast<long double>(bytes->minimum) : statistics.minimum();
        result[0] = compareUserThresholds(rule, minimum, statistics.unit(), SensorLimitSide::Lower);
    }
    if (maximumTrusted) {
        const auto maximum = bytes ? static_cast<long double>(bytes->maximum) : statistics.maximum();
        result[1] = compareUserThresholds(rule, maximum, statistics.unit(), SensorLimitSide::Upper);
    }
    return result;
}

struct QuantityGroup {
    QStringView key;
    const char* title;
    SensorKind icon = SensorKind::Information;
    const char* description = nullptr;
};

constexpr std::array quantities{
    QuantityGroup{u"temperature", QT_TRANSLATE_NOOP("SensorTreeModel", "Temperatures"), SensorKind::Temperature,
        QT_TRANSLATE_NOOP("SensorTreeModel", "Temperature readings from sensors on this device, in degrees Celsius.")},
    QuantityGroup{u"processor-temperatures", QT_TRANSLATE_NOOP("SensorTreeModel", "Temperatures"), SensorKind::Temperature,
        QT_TRANSLATE_NOOP("SensorTreeModel", "Temperatures of processor domains such as the SoC, in degrees Celsius.")},
    QuantityGroup{u"core-temperature", QT_TRANSLATE_NOOP("SensorTreeModel", "Core temperatures"), SensorKind::Temperature,
        QT_TRANSLATE_NOOP("SensorTreeModel", "Temperature readings in degrees Celsius for individual CPU cores or firmware slots, as identified by each row.")},
    QuantityGroup{u"core-vid", QT_TRANSLATE_NOOP("SensorTreeModel", "Core VIDs"), SensorKind::Voltage},
    QuantityGroup{u"voltage", QT_TRANSLATE_NOOP("SensorTreeModel", "Voltages"), SensorKind::Voltage,
        QT_TRANSLATE_NOOP("SensorTreeModel", "Voltages measured on this device’s supply rails, in volts.")},
    QuantityGroup{u"soc-voltage", QT_TRANSLATE_NOOP("SensorTreeModel", "SoC voltages"), SensorKind::Voltage,
        QT_TRANSLATE_NOOP("SensorTreeModel", "Voltage readings for the processor’s SoC supply rails, in volts.")},
    QuantityGroup{u"fan", QT_TRANSLATE_NOOP("SensorTreeModel", "Fans"), SensorKind::Fan,
        QT_TRANSLATE_NOOP("SensorTreeModel", "Fan speeds in revolutions per minute and fan control settings where available.")},
    QuantityGroup{u"current", QT_TRANSLATE_NOOP("SensorTreeModel", "Current readings"), SensorKind::Power,
        QT_TRANSLATE_NOOP("SensorTreeModel", "Electrical current readings for the device’s supply rails, in amperes.")},
    QuantityGroup{u"power", QT_TRANSLATE_NOOP("SensorTreeModel", "Power"), SensorKind::Power,
        QT_TRANSLATE_NOOP("SensorTreeModel", "Power readings and any reported power limits for this device, in watts.")},
    QuantityGroup{u"rail-voltage", NvidiaNvmlSource::RailVoltageTitle, SensorKind::Voltage},
    QuantityGroup{u"rail-power", NvidiaNvmlSource::RailPowerTitle, SensorKind::Power},
    QuantityGroup{u"rail-current", NvidiaNvmlSource::RailCurrentTitle, SensorKind::Power},
    QuantityGroup{u"core-slot-power", QT_TRANSLATE_NOOP("SensorTreeModel", "Core slot power"), SensorKind::Power,
        QT_TRANSLATE_NOOP("SensorTreeModel", "Power in watts for individual processor slots reported by the firmware. Slot numbers identify firmware channels.")},
    QuantityGroup{u"processor-power", QT_TRANSLATE_NOOP("SensorTreeModel", "Power and limits"), SensorKind::Power,
        QT_TRANSLATE_NOOP("SensorTreeModel", "Power of the processor package or shared domains, and available power limits, in watts.")},
    QuantityGroup{u"rapl-configured-limits", QT_TRANSLATE_NOOP("SensorTreeModel", "Configured RAPL power limits"), SensorKind::Power,
        QT_TRANSLATE_NOOP("SensorTreeModel", "Power limits configured for the available RAPL domains and their time windows.")},
    QuantityGroup{u"smu-rails", QT_TRANSLATE_NOOP("SensorTreeModel", "CPU and SoC power rails"), SensorKind::Power},
    QuantityGroup{u"energy", QT_TRANSLATE_NOOP("SensorTreeModel", "Energy"), SensorKind::Power,
        QT_TRANSLATE_NOOP("SensorTreeModel", "Accumulated energy reported by the device since its counters were started.")},
    QuantityGroup{u"humidity", QT_TRANSLATE_NOOP("SensorTreeModel", "Humidity"), SensorKind::Information,
        QT_TRANSLATE_NOOP("SensorTreeModel", "Relative humidity measured by the available sensors, in percent.")},
    QuantityGroup{u"utilization", QT_TRANSLATE_NOOP("SensorTreeModel", "CPU utilization"), SensorKind::Load},
    QuantityGroup{u"gpu-utilization", QT_TRANSLATE_NOOP("SensorTreeModel", "GPU activity"), SensorKind::Load,
        QT_TRANSLATE_NOOP("SensorTreeModel", "Utilization of the graphics and video engines, in percent.")},
    QuantityGroup{u"gpu-performance", QT_TRANSLATE_NOOP("SensorTreeModel", "GPU performance"), SensorKind::Information,
        QT_TRANSLATE_NOOP("SensorTreeModel", "Performance state and any active reasons limiting the graphics processor.")},
    QuantityGroup{u"gpu-pcie", QT_TRANSLATE_NOOP("SensorTreeModel", "PCIe"), SensorKind::Information,
        QT_TRANSLATE_NOOP("SensorTreeModel", "Link speed, lane count and transfer activity reported for the graphics card’s PCIe connection.")},
    QuantityGroup{u"core-utilization", QT_TRANSLATE_NOOP("SensorTreeModel", "Physical core utilization"), SensorKind::Load},
    QuantityGroup{u"frequency", QT_TRANSLATE_NOOP("SensorTreeModel", "Frequencies"), SensorKind::Frequency,
        QT_TRANSLATE_NOOP("SensorTreeModel", "Clock frequencies reported for this device and its individual domains.")},
    QuantityGroup{u"core-slot-clock", QT_TRANSLATE_NOOP("SensorTreeModel", "Core slot clocks"), SensorKind::Frequency,
        QT_TRANSLATE_NOOP("SensorTreeModel", "Current clocks in megahertz for individual processor slots reported by the firmware. Slot numbers identify firmware channels.")},
    QuantityGroup{u"processor-clocks", QT_TRANSLATE_NOOP("SensorTreeModel", "Clocks and fabric"), SensorKind::Frequency,
        QT_TRANSLATE_NOOP("SensorTreeModel", "Current and average clocks for the SoC and internal interconnects such as Infinity Fabric.")},
    QuantityGroup{u"core-frequency", QT_TRANSLATE_NOOP("SensorTreeModel", "CPUFreq by physical core"), SensorKind::Frequency},
    QuantityGroup{u"effective-frequency", QT_TRANSLATE_NOOP("SensorTreeModel", "Effective clocks"), SensorKind::Frequency},
    QuantityGroup{u"core-effective-frequency", QT_TRANSLATE_NOOP("SensorTreeModel", "Effective core frequencies"), SensorKind::Frequency},
    QuantityGroup{u"busy-frequency", QT_TRANSLATE_NOOP("SensorTreeModel", "Busy clocks"), SensorKind::Frequency},
    QuantityGroup{u"cppc-performance", QT_TRANSLATE_NOOP("SensorTreeModel", "CPPC performance"), SensorKind::Load},
    QuantityGroup{u"cpu-idle", QT_TRANSLATE_NOOP("SensorTreeModel", "CPU idle states"), SensorKind::Load},
    QuantityGroup{u"memory-usage", QT_TRANSLATE_NOOP("SensorTreeModel", "Physical memory"), SensorKind::Memory},
    QuantityGroup{u"gpu-memory", QT_TRANSLATE_NOOP("SensorTreeModel", "Video memory"), SensorKind::Memory,
        QT_TRANSLATE_NOOP("SensorTreeModel", "Capacity and usage of graphics memory and any system memory made available to the GPU.")},
    QuantityGroup{u"memory-virtual", QT_TRANSLATE_NOOP("SensorTreeModel", "Virtual memory"), SensorKind::Memory},
    QuantityGroup{u"memory-cache", QT_TRANSLATE_NOOP("SensorTreeModel", "Cache and buffers"), SensorKind::Memory},
    QuantityGroup{u"memory-controller", QT_TRANSLATE_NOOP("SensorTreeModel", "Memory controller clocks"), SensorKind::Frequency,
        QT_TRANSLATE_NOOP("SensorTreeModel", "Clock and operating measurements for the memory controller.")},
    QuantityGroup{u"memory-timings", QT_TRANSLATE_NOOP("SensorTreeModel", "Memory timings"), SensorKind::Memory},
    QuantityGroup{u"memory-secondary-timings", QT_TRANSLATE_NOOP("SensorTreeModel", "Secondary timings"), SensorKind::Memory},
    QuantityGroup{u"memory", QT_TRANSLATE_NOOP("SensorTreeModel", "Memory capacity"), SensorKind::Memory},
    QuantityGroup{u"storage-smart", QT_TRANSLATE_NOOP("SensorTreeModel", "S.M.A.R.T."), SensorKind::Drive},
    QuantityGroup{u"storage-activity", QT_TRANSLATE_NOOP("SensorTreeModel", "Activity"), SensorKind::Drive},
    QuantityGroup{u"network-activity", QT_TRANSLATE_NOOP("SensorTreeModel", "Network activity"), SensorKind::Load},
    QuantityGroup{u"core-ratio", QT_TRANSLATE_NOOP("SensorTreeModel", "Core frequency multipliers"), SensorKind::Frequency},
    QuantityGroup{u"l3-clock", QT_TRANSLATE_NOOP("SensorTreeModel", "L3 effective clocks"), SensorKind::Frequency},
    QuantityGroup{u"l3-current-clock", QT_TRANSLATE_NOOP("SensorTreeModel", "Current L3 clocks"), SensorKind::Frequency,
        QT_TRANSLATE_NOOP("SensorTreeModel", "Current L3 cache clocks in megahertz by firmware slot, with their mean when available.")},
    QuantityGroup{u"l3-temp", QT_TRANSLATE_NOOP("SensorTreeModel", "L3 temperatures"), SensorKind::Temperature,
        QT_TRANSLATE_NOOP("SensorTreeModel", "L3 cache temperatures in degrees Celsius. Rows identify a cache die or a firmware slot, depending on the source.")},
    QuantityGroup{u"other", QT_TRANSLATE_NOOP("SensorTreeModel", "Other measurements"), SensorKind::Information,
        QT_TRANSLATE_NOOP("SensorTreeModel", "Device readings that do not have a dedicated section.")}
};

std::size_t quantityIndex(QStringView quantity)
{
    if (quantity == u"pwm") {
        quantity = u"fan";
    }
    const auto entry = std::ranges::find(quantities, quantity, &QuantityGroup::key);
    return entry == quantities.cend() ? quantities.size() - 1
                                     : static_cast<std::size_t>(entry - quantities.cbegin());
}

SensorKind componentIcon(SensorComponentKind kind)
{
    switch (kind) {
    case SensorComponentKind::Memory:
    case SensorComponentKind::Swap:
        return SensorKind::Memory;
    case SensorComponentKind::Storage:
        return SensorKind::Drive;
    default:
        return SensorKind::Information;
    }
}

constexpr int unclassifiedSourceOrder = 9;
constexpr int unknownSensorsOrder = 10;

int componentDisplayOrder(SensorComponentKind kind, QStringView owner)
{
    switch (kind) {
    case SensorComponentKind::Memory:
    case SensorComponentKind::Swap: return 0;
    case SensorComponentKind::Processor: return 1;
    case SensorComponentKind::Motherboard: return 2;
    // NVMe thermals, SMART and activity share the libsensors component namespace.
    case SensorComponentKind::Storage: return owner == u"libsensors" ? 3 : 4;
    case SensorComponentKind::Graphics: return 5;
    case SensorComponentKind::Network: return 6;
    case SensorComponentKind::Acpi: return 7;
    case SensorComponentKind::Other: return owner == NvidiaNvmlSource::Id ? 5 : 8;
    }
    return 8;
}

bool hasPhysicalComponent(const SensorMetadata& metadata)
{
    return metadata.physicalComponent && !metadata.physicalComponent->key.isEmpty();
}

const SensorComponent* displayComponent(const SensorMetadata& metadata)
{
    if (metadata.placement && !metadata.placement->component.key.isEmpty()) {
        return &metadata.placement->component;
    }
    return hasPhysicalComponent(metadata) ? &*metadata.physicalComponent : nullptr;
}

QStringView presentationGroup(SensorDisplayGroup group, SensorComponentKind kind)
{
    const bool processor = kind == SensorComponentKind::Processor;
    switch (group) {
    case SensorDisplayGroup::Automatic: return {};
    case SensorDisplayGroup::Temperature: return processor ? u"processor-temperatures" : u"temperature";
    case SensorDisplayGroup::CoreTemperature: return u"core-temperature";
    case SensorDisplayGroup::CpuTemperature: return u"temperature";
    case SensorDisplayGroup::L3Temperature: return u"l3-temp";
    case SensorDisplayGroup::Power: return processor ? u"processor-power" : u"power";
    case SensorDisplayGroup::CoreSlotPower: return u"core-slot-power";
    case SensorDisplayGroup::RailPower: return u"smu-rails";
    case SensorDisplayGroup::CoreVid: return u"core-vid";
    case SensorDisplayGroup::CoreRatio: return u"core-ratio";
    case SensorDisplayGroup::CoreEffectiveClock: return u"core-effective-frequency";
    case SensorDisplayGroup::ThreadEffectiveClock: return u"effective-frequency";
    case SensorDisplayGroup::ThreadBusyClock: return u"busy-frequency";
    case SensorDisplayGroup::Voltage: return u"voltage";
    case SensorDisplayGroup::SocVoltage: return processor ? u"smu-rails" : u"soc-voltage";
    case SensorDisplayGroup::Frequency: return processor ? u"processor-clocks" : u"frequency";
    case SensorDisplayGroup::CoreSlotClock: return u"core-slot-clock";
    case SensorDisplayGroup::L3CurrentClock: return u"l3-current-clock";
    case SensorDisplayGroup::MemoryController: return u"memory-controller";
    case SensorDisplayGroup::UnknownSensors: return {};
    }
    Q_UNREACHABLE_RETURN({});
}

bool isSystemSwap(const SensorMetadata& metadata)
{
    return metadata.id.source == u"system-telemetry" && metadata.id.component == u"swap"
        && metadata.id.quantity == u"memory" && metadata.physicalComponent->kind == SensorComponentKind::Swap;
}

LocalizedText memoryGroupDescription(QStringView group)
{
    struct Description {
        QStringView group;
        const char* text;
    };
    static constexpr Description descriptions[] = {
        {u"ram",
            QT_TRANSLATE_NOOP("MemoryPresentation", "System RAM, memory commitments, kernel caches, DRAM timings and swap.")},
        {u"swap",
            QT_TRANSLATE_NOOP("MemoryPresentation", "The heading shows current, minimum, maximum and average swap usage as a percentage of total swap.")},
        {u"memory-usage",
            QT_TRANSLATE_NOOP("MemoryPresentation", "The heading shows current, minimum, maximum and average estimated RAM usage in percent.")},
        {u"memory-virtual",
            QT_TRANSLATE_NOOP("MemoryPresentation", "Memory commitments for all applications and the remaining commit budget.")},
        {u"memory-cache",
            QT_TRANSLATE_NOOP("MemoryPresentation", "Linux counters for cached data and buffers. Some categories overlap.")},
        {u"memory-timings",
            QT_TRANSLATE_NOOP("MemoryPresentation", "Memory clock, clock multiplier and primary DDR4 timings. T denotes one memory clock cycle.")},
        {u"memory-secondary-timings",
            QT_TRANSLATE_NOOP("MemoryPresentation", "Secondary DDR4 timings from the memory controller. T denotes one memory clock cycle.")},
    };
    const auto item = std::ranges::find(descriptions, group, &Description::group);
    return item == std::end(descriptions) ? LocalizedText{} : LocalizedText{"MemoryPresentation", item->text};
}

bool isMemoryUsageSummary(const SensorMetadata& metadata)
{
    const auto& id = metadata.id;
    return id.source == u"system-telemetry" && id.channel == u"utilization"
        && (isSystemSwap(metadata) || (id.component == u"ram" && id.quantity == u"memory-usage"
            && metadata.physicalComponent->kind == SensorComponentKind::Memory));
}

struct GpuRailGroup {
    QStringView quantity;
    QStringView key;
    const char* title;
    const char* channelsDescription;
    const char* summaryDescription;
};

constexpr std::array gpuRailGroups{
    GpuRailGroup{u"voltage", u"rail-voltage", NvidiaNvmlSource::RailVoltageTitle,
        NvidiaNvmlSource::RailVoltageChannelsDescription, NvidiaNvmlSource::RailVoltageDescription},
    GpuRailGroup{u"power", u"rail-power", NvidiaNvmlSource::RailPowerTitle,
        NvidiaNvmlSource::RailPowerChannelsDescription, NvidiaNvmlSource::RailPowerDescription},
    GpuRailGroup{u"current", u"rail-current", NvidiaNvmlSource::RailCurrentTitle,
        NvidiaNvmlSource::RailCurrentChannelsDescription, nullptr},
};

const GpuRailGroup* gpuRailGroup(const SensorMetadata& metadata, SensorComponentKind kind)
{
    const auto& id = metadata.id;
    const auto domain = metadata.physicalLocation ? metadata.physicalLocation->domain : SensorPhysicalDomain::Unknown;
    const bool declared = kind == SensorComponentKind::Graphics && metadata.placement
        && metadata.placement->group == SensorDisplayGroup::RailPower
        && (domain == SensorPhysicalDomain::Unknown || domain == SensorPhysicalDomain::DiscreteGpu
            || domain == SensorPhysicalDomain::IntegratedGpu);
    const bool legacy = id.source == NvidiaNvmlSource::Id
        && (id.channel == u"rail-average" || id.channel.startsWith(u"rail/"));
    if (!declared && !legacy) {
        return nullptr;
    }
    const auto group = std::ranges::find(gpuRailGroups, QStringView(id.quantity), &GpuRailGroup::quantity);
    return group != gpuRailGroups.end() && (group->summaryDescription || id.channel != u"rail-average")
        ? std::to_address(group) : nullptr;
}

bool isRaplCorePower(const SensorId& id)
{
    return id.source == u"rapl-power" && id.channel == u"rapl-energy-window"
        && id.quantity == u"power" && id.component.contains(u"/core/");
}

bool isSmuCoreTemperature(const SensorId& id)
{
    return id.source == SmuCoreTemperatureSource::Id && id.quantity == u"temperature"
        && id.channel.startsWith(u"slot-");
}

bool isCoreTemperature(const SensorMetadata& metadata)
{
    if (metadata.id.quantity != u"temperature") {
        return false;
    }
    const auto domain = metadata.physicalLocation ? metadata.physicalLocation->domain : SensorPhysicalDomain::Unknown;
    return domain == SensorPhysicalDomain::CpuCore || domain == SensorPhysicalDomain::CpuCoreSlot
        || (metadata.cpuLocation && metadata.cpuLocation->scope == CpuSensorLocation::Core)
        || (metadata.physicalCore && metadata.physicalCore->consistent)
        || (metadata.coretempTemperature && metadata.coretempTemperature->scope == CoretempTemperature::Scope::PhysicalCore)
        || isSmuCoreTemperature(metadata.id);
}

bool isSmuLimit(const SensorId& id)
{
    return id.source == SmuCoreTemperatureSource::Id && id.channel.startsWith(u"limit/");
}

bool isSmuRail(const SensorId& id)
{
    return id.source == SmuCoreTemperatureSource::Id && id.channel.startsWith(u"rail/");
}

QStringView clockSummaryGroup(const SensorId& id)
{
    if (id.source == CpuVidSource::Id && id.channel.startsWith(u"ratio/")) {
        return u"core-ratio";
    }
    if (id.source == SmuCoreTemperatureSource::Id) {
        if (id.channel.startsWith(u"core-effective/")) {
            return u"core-effective-frequency";
        }
        if (id.channel.startsWith(u"l3-clock/")) {
            return u"l3-clock";
        }
        if (id.channel.startsWith(u"l3-temp/")) {
            return u"l3-temp";
        }
    }
    return {};
}

bool isSmuPackageMetric(const SensorId& id)
{
    return id.source == SmuCoreTemperatureSource::Id
        && (id.channel.startsWith(u"clock/") || id.channel.startsWith(u"dram/") || id.channel == u"active-cores");
}

bool isK10tempTemperature(const SensorId& id)
{
    return id.source == u"libsensors" && id.component.startsWith(u"k10temp@") && id.quantity == u"temperature";
}

struct SensorSection {
    QStringView key;
    bool standalone = false;
    bool beforePeers = false;
};

SensorSection sectionFor(const SensorMetadata& metadata, const SensorComponent& component,
                         const GpuRailGroup* gpuRail, bool coreTemperature)
{
    const auto& id = metadata.id;
    const bool processor = component.kind == SensorComponentKind::Processor;
    const auto* placement = metadata.placement && &metadata.placement->component == &component
        ? &*metadata.placement : nullptr;
    if (coreTemperature)
        return {u"core-temperature", placement && placement->standalone, placement && placement->standalone};
    if (gpuRail)
        return {gpuRail->key};
    if (placement) {
        const auto key = presentationGroup(placement->group, component.kind);
        if (!key.isEmpty() || placement->standalone)
            return {key.isEmpty() ? QStringView(id.quantity) : key, placement->standalone, placement->standalone};
    }

    if (processor) {
        const auto clockGroup = clockSummaryGroup(id);
        if (!clockGroup.isEmpty())
            return {clockGroup};
        if (id.source == CpuVidSource::Id)
            return {u"core-vid", id.channel == u"effective", id.channel == u"effective"};
        if (id.source == u"rapl-power" && id.channel.startsWith(u"rapl-configured-limit/"))
            return {u"rapl-configured-limits"};
        if (isSmuRail(id) || (isSmuLimit(id) && id.quantity != u"temperature"))
            return {u"smu-rails"};
        if (isRaplPackagePower(id))
            return {u"power", true, true};
        if (isSmuPackageMetric(id))
            return {id.quantity, true};
        const auto domain = metadata.physicalLocation ? metadata.physicalLocation->domain : SensorPhysicalDomain::Unknown;
        if (id.quantity == u"temperature") {
            return {u"temperature", !isSmuLimit(id) && !isK10tempTemperature(id)
                && domain != SensorPhysicalDomain::CpuPackage && domain != SensorPhysicalDomain::CpuSoc};
        }
        if (id.quantity == u"frequency" && !metadata.frequencyPolicy && id.channel != u"scaling_cur_freq")
            return {u"processor-clocks"};
        if (id.quantity == u"power" && !isRaplCorePower(id) && domain != SensorPhysicalDomain::CpuCore
            && !(metadata.cpuLocation && metadata.cpuLocation->scope == CpuSensorLocation::Core))
            return {u"processor-power"};
    }
    if (component.kind == SensorComponentKind::Graphics) {
        if (id.quantity == u"utilization" || id.quantity == u"load")
            return {u"gpu-utilization"};
        if (id.quantity == u"memory")
            return {u"gpu-memory"};
    }
    return {id.quantity};
}

enum class SummaryTarget { Subgroup, Component, Both };

struct SummarySelection {
    GroupSummaryRule rule;
    SummaryTarget target = SummaryTarget::Subgroup;
};

SummarySelection summarySelection(const SensorMetadata& metadata, qsizetype coreVidCount, qsizetype coreRatioCount,
                                  qsizetype effectiveThreadCount)
{
    const auto& id = metadata.id;
    using Strategy = GroupSummaryStrategy;
    const auto kind = displayComponent(metadata)->kind;
    if (kind == SensorComponentKind::Processor && id.source == CpuVidSource::Id && id.channel.startsWith(u"core/")) {
        return {{Strategy::Average, id.quantity, metadata.unit, {}, {}, GroupSummaryWeight::Equal, coreVidCount}};
    }
    if (id.channel == u"rail-average" && gpuRailGroup(metadata, kind)) {
        return {{Strategy::PrimarySensor, id.quantity, metadata.unit, metadata.detail, id}};
    }
    if (kind == SensorComponentKind::Processor && isSmuRail(id) && id.quantity == u"power"
        && (id.channel == u"rail/cpu-power" || id.channel == u"rail/soc-power")) {
        return {{Strategy::Sum, id.quantity, QStringLiteral("W"), {}, {}, GroupSummaryWeight::Equal, 2}};
    }
    if (metadata.placement) {
        const auto group = metadata.placement->group;
        if ((group == SensorDisplayGroup::L3Temperature && id.channel == u"temperature_l3/mean")
            || (group == SensorDisplayGroup::L3CurrentClock && id.channel == u"current_l3clk/mean")) {
            return {{Strategy::PrimarySensor, id.quantity, metadata.unit, metadata.userDescription, id}};
        }
        return {};
    }
    const auto clockGroup = clockSummaryGroup(id);
    if (kind == SensorComponentKind::Processor && !clockGroup.isEmpty()) {
        const auto count = clockGroup == u"core-effective-frequency" ? static_cast<qsizetype>(SmuCoreTemperatureSource::CoreCount)
            : clockGroup == u"core-ratio" ? coreRatioCount : 2;
        return {{Strategy::Average, id.quantity, metadata.unit, {}, {}, GroupSummaryWeight::Equal,
                 count}};
    }
    if (kind == SensorComponentKind::Processor && isK10tempTemperature(id) && id.channel == u"temp1") {
        return {{Strategy::PrimarySensor, id.quantity, metadata.unit, {}, id}};
    }
    if (kind == SensorComponentKind::Processor && isSmuCoreTemperature(id)) {
        return {{Strategy::Average, id.quantity, QStringLiteral("°C"), {"SensorTreeModel",
            QT_TRANSLATE_NOOP("SensorTreeModel", "Average temperature of all 16 cores in one SMU measurement.")},
            {}, GroupSummaryWeight::Equal, SmuCoreTemperatureSource::CoreCount}};
    }
    if (kind == SensorComponentKind::Processor && isRaplCorePower(id)) {
        return {{Strategy::Sum, id.quantity, QStringLiteral("W")}};
    }
    if (kind == SensorComponentKind::Processor && id.source == u"system-telemetry") {
        if (id.quantity == u"effective-frequency" && id.channel == u"aperf-window" && metadata.logicalCpu
            && metadata.logicalCpu->online != false && effectiveThreadCount > 0) {
            return {{Strategy::Average, id.quantity, metadata.unit, {"CpuPresentation",
                QT_TRANSLATE_NOOP("CpuPresentation", "Mean effective frequency of all online threads from one measurement window.")},
                {}, GroupSummaryWeight::Equal, effectiveThreadCount}};
        }
        if (id.quantity == u"utilization" && id.component == u"cpu" && id.channel == u"cpu") {
            return {{Strategy::PrimarySensor, id.quantity, QStringLiteral("%"), {"SensorTreeModel",
                QT_TRANSLATE_NOOP("SensorTreeModel", "Total CPU utilization from the aggregate /proc/stat counters.")}, id}};
        }
        if (id.quantity == u"core-utilization" && metadata.physicalCore) {
            return {{Strategy::Average, id.quantity, QStringLiteral("%"), {"SensorTreeModel",
                QT_TRANSLATE_NOOP("SensorTreeModel", "Physical core utilization · summed busy time divided by summed total time in one sample window.")},
                {}, GroupSummaryWeight::CpuActivity}};
        }
        if (id.quantity == u"frequency" && id.channel == u"scaling_cur_freq" && metadata.frequencyPolicy) {
            return {{Strategy::Average, id.quantity, QStringLiteral("MHz"), {"SensorTreeModel",
                QT_TRANSLATE_NOOP("SensorTreeModel", "Arithmetic mean of unique CPUFreq policy readings. Effective clocks can differ.")}}};
        }
    }
    if (isMemoryUsageSummary(metadata)) {
        const bool swap = isSystemSwap(metadata);
        return {{Strategy::PrimarySensor, id.quantity, QStringLiteral("%"),
                 memoryGroupDescription(swap ? u"swap" : u"memory-usage"), id},
                swap ? SummaryTarget::Component : SummaryTarget::Subgroup};
    }
    // The NVMe driver exposes its primary temperature as temp1_input even when the label is customized.
    if (kind == SensorComponentKind::Storage && id.source == u"libsensors" && id.quantity == u"temperature"
        && id.component.startsWith(u"nvme@") && metadata.originalName == u"temp1_input") {
        return {{Strategy::PrimarySensor, id.quantity, QStringLiteral("°C"), {"SensorTreeModel",
            QT_TRANSLATE_NOOP("SensorTreeModel", "Primary NVMe temperature · Composite.")}, id}, SummaryTarget::Both};
    }
    return {};
}

void mergeSummary(SensorTreeModel::GroupSummaries& summaries, const QPersistentModelIndex& group,
                  const SensorTreeModel::GroupSummaryBinding& binding)
{
    auto existing = summaries.find(group);
    if (existing == summaries.end()) {
        summaries.insert(group, binding);
    } else if (existing->rule == binding.rule) {
        existing->contributors.append(binding.contributors);
    } else {
        // The catalog has conflicting rules for the same stable group key.
        // An ambiguous primary source must never be picked by ordering.
        existing->rule = {};
    }
}

LocalizedText componentTitle(const SensorComponent& physical)
{
    if (!physical.localizedName.isEmpty() || physical.name.isEmpty()) {
        return physical.localizedName;
    }
    const char* source = QT_TRANSLATE_NOOP("SensorTreeModel", "Device — %1");
    switch (physical.kind) {
    case SensorComponentKind::Processor: source = QT_TRANSLATE_NOOP("SensorTreeModel", "Processor — %1"); break;
    case SensorComponentKind::Motherboard: source = QT_TRANSLATE_NOOP("SensorTreeModel", "Motherboard — %1"); break;
    case SensorComponentKind::Storage: source = QT_TRANSLATE_NOOP("SensorTreeModel", "Drive — %1"); break;
    case SensorComponentKind::Network: source = QT_TRANSLATE_NOOP("SensorTreeModel", "Network adapter — %1"); break;
    case SensorComponentKind::Acpi: return {"SensorTreeModel", QT_TRANSLATE_NOOP("SensorTreeModel", "ACPI sensors")};
    case SensorComponentKind::Memory:
    case SensorComponentKind::Swap:
        return {}; // Memory and swap have headings supplied by system telemetry.
    case SensorComponentKind::Graphics:
    case SensorComponentKind::Other: break;
    }
    return {"SensorTreeModel", source, physical.name};
}

QString componentAbbreviation(const SensorComponent& component, const SensorId& id)
{
    if (id.source == NvidiaNvmlSource::Id && component.kind == SensorComponentKind::Other) {
        return QStringLiteral("GPU");
    }
    switch (component.kind) {
    case SensorComponentKind::Processor: return QStringLiteral("CPU");
    case SensorComponentKind::Motherboard: return QStringLiteral("MB");
    case SensorComponentKind::Memory: return QStringLiteral("RAM");
    case SensorComponentKind::Swap: return QStringLiteral("SWAP");
    case SensorComponentKind::Network: return QStringLiteral("NIC");
    case SensorComponentKind::Graphics: return QStringLiteral("GPU");
    case SensorComponentKind::Acpi: return QStringLiteral("ACPI");
    case SensorComponentKind::Storage:
        if (component.localizedName.source.contains("SSD")) {
            return QStringLiteral("SSD");
        }
        return component.localizedName.source.contains("HDD") ? QStringLiteral("HDD") : QStringLiteral("DRV");
    case SensorComponentKind::Other: return QStringLiteral("DEV");
    }
    return {};
}


LocalizedText cpuText(const char* text, QString argument = {})
{
    return {"CpuPresentation", text, std::move(argument)};
}

struct CpuPresentation {
    LocalizedText name;
    LocalizedText description;
    LocalizedText monitorTitle = {};
};

CpuPresentation cpuGroupPresentation(QStringView quantity)
{
    if (quantity == u"core-ratio" || quantity == u"core-effective-frequency" || quantity == u"l3-clock") {
        return {{}, cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "The heading shows the mean of all rows from one fresh snapshot."))};
    }
    if (quantity == u"core-vid") {
        return {{}, cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Voltage requested by each physical core. A value in the heading is the mean from one complete sample."))};
    }
    if (quantity == u"temperature") {
        return {cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "CPU temperature")),
                cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Temperatures reported for the processor as a whole, including any average of the core temperature slots. The heading uses Tctl when available."))};
    }
    if (quantity == u"power") {
        return {cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Core power consumption")),
                cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Average power of individual physical cores calculated from RAPL energy counters. The heading shows the sum when all readings are available."))};
    }
    if (quantity == u"smu-rails") {
        return {{}, cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Electrical readings and limits for the CPU and SoC supply rails. A power reading in the heading shows the combined power of both rails."))};
    }
    if (quantity == u"utilization") {
        return {cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Logical thread utilization")),
                cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "The rows show the utilization of each logical thread."))};
    }
    if (quantity == u"core-utilization") {
        return {{}, cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "The heading shows the combined utilization of the physical cores, weighted by the time observed for their threads."))};
    }
    if (quantity == u"frequency") {
        return {cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "CPUFreq policy frequencies")),
                cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Each CPUFreq policy serves one or more logical processors. The heading shows the average across distinct policies."))};
    }
    if (quantity == u"core-frequency") {
        return {cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Average core frequencies (CPUFreq)")), cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Average CPUFreq readings for the threads of each physical core."))};
    }
    if (quantity == u"effective-frequency") {
        return {cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Effective thread frequencies")), cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "The heading shows the mean effective frequency across all online threads when a complete sample is available. The readings include idle time."))};
    }
    if (quantity == u"busy-frequency") {
        return {cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Active thread frequencies (Busy Clock)")), cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Thread frequencies during the active part of the measurement interval."))};
    }
    if (quantity == u"cppc-performance") {
        return {cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Thread performance (CPPC)")), cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Performance reported by the processor for each logical thread on the CPPC scale."))};
    }
    if (quantity == u"cpu-idle") {
        return {cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Thread idle states")), cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Idle states reported by Linux for each logical thread."))};
    }
    return {};
}

CpuPresentation cpuRowPresentation(const SensorMetadata& metadata)
{
    const auto& id = metadata.id;
    if (isSmuLimit(id) || isSmuRail(id) || id.source == CpuVidSource::Id
        || isSmuPackageMetric(id) || !clockSummaryGroup(id).isEmpty()) {
        return {};
    }
    CpuPresentation result;
    const auto& quantity = id.quantity;
    const auto thread = metadata.logicalCpu ? QString::number(metadata.logicalCpu->number) : QString{};
    if (isRaplPackagePower(metadata.id)) {
        result.name = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Total CPU power consumption"));
        result.description = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Average power consumed by the whole processor package between measurements."));
    } else if (id.source == u"rapl-power") {
        if (isRaplCorePower(id)) {
            result.monitorTitle = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Core %1 power"),
                                          metadata.localizedName.argument);
            result.description = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Average power consumed by this physical core during the measurement interval."));
        } else if (id.component.endsWith(u"/core-plane")) {
            result.description = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Average power of the shared core domain during the measurement interval."));
        } else if (id.channel == u"rapl-energy-window" && id.component.contains(u"/die/")
                   && !id.component.endsWith(u"/uncore") && !id.component.endsWith(u"/dram")) {
            result.description = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Average power of this processor die during the measurement interval."));
        }
    } else if (quantity == u"temperature" && id.component.startsWith(u"k10temp@")) {
        if (metadata.cpuLocation && metadata.cpuLocation->scope == CpuSensorLocation::Ccd) {
            result.name = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "CCD %1 temperature"),
                                  QString::number(metadata.cpuLocation->number));
            result.description = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Temperature of this die, which contains processor cores."));
        } else if (metadata.name == u"Tctl") {
            result.name = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "CPU temperature (Tctl)"));
            result.description = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Temperature reading the processor uses to control cooling."));
        } else if (metadata.name == u"Tdie") {
            result.name = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "CPU die temperature (Tdie)"));
            result.description = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Temperature measured at the processor die."));
        } else if (metadata.name.startsWith(u"Tccd")) {
            bool valid = false;
            const int ccd = metadata.name.sliced(4).toInt(&valid);
            if (valid && ccd > 0) {
                result.name = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "CCD %1 temperature"), QString::number(ccd));
                result.description = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Temperature of this die, which contains processor cores."));
            }
        }
    } else if (quantity == u"utilization") {
        if (id.channel == u"cpu") {
            result.name = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Total CPU utilization"));
            result.description = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Share of time that the system’s logical CPU threads were busy, based on the overall Linux counter."));
        } else {
            result.description = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Share of the measurement interval during which this logical thread was busy."));
            if (!thread.isEmpty()) {
                result.name = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Thread %1 utilization"), thread);
            }
            result.monitorTitle = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Logical thread %1 utilization"),
                                          thread);
        }
    } else if (quantity == u"core-utilization") {
        result.monitorTitle = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Core %1 utilization"),
                                      metadata.localizedName.argument);
        result.description = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Utilization based on the combined activity of this core’s threads. On a core with two SMT threads, one fully busy thread and one idle thread give about 50%."));
    } else if (quantity == u"frequency" && id.channel == u"scaling_cur_freq") {
        if (const auto& policy = metadata.frequencyPolicy; policy && policy->relatedCpus && !policy->relatedCpus->isEmpty()) {
            if (policy->relatedCpus->size() == 1) {
                result.name = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "CPUFreq of thread %1"),
                                      QString::number(policy->relatedCpus->first()));
                result.monitorTitle = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Thread %1 frequency (CPUFreq)"),
                                              result.name.argument);
            } else {
                result.name = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "CPUFreq of threads %1"),
                                      metadata.localizedName.argument);
                result.monitorTitle = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Threads %1 frequency (CPUFreq)"),
                                              result.name.argument);
            }
        }
        result.description = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Frequency reported by the Linux driver for this CPUFreq policy."));
    } else if (quantity == u"core-frequency") {
        if (metadata.physicalCore) {
            const auto core = QString::number(metadata.physicalCore->core);
            result.name = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "CPUFreq of core %1"), core);
            result.monitorTitle = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Core %1 average frequency (CPUFreq)"), core);
        }
        result.description = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Average of the CPUFreq readings for this core’s logical threads."));
    } else if (quantity == u"effective-frequency") {
        result.monitorTitle = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Thread %1 effective frequency"),
                                      thread);
        result.description = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Frequency averaged over the full measurement interval, including idle time."));
    } else if (quantity == u"busy-frequency") {
        if (!thread.isEmpty()) {
            result.name = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Busy Clock of thread %1"), thread);
        }
        result.monitorTitle = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Thread %1 active frequency"),
                                      thread);
        result.description = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Average thread frequency during the active part of the interval. It shows the frequency under load."));
    } else if (quantity == u"cppc-performance") {
        if (!thread.isEmpty()) {
            result.name = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "CPPC of thread %1"), thread);
        }
        result.monitorTitle = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Thread %1 performance (CPPC)"),
                                      thread);
        result.description = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Performance level reported by the processor for this thread in CPPC units."));
    } else if (quantity == u"cpu-idle") {
        result.monitorTitle = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Thread %1"), thread);
        if (metadata.name == u"POLL") {
            result.name = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Polling idle (POLL)"));
        } else if (metadata.name == u"C1") {
            result.name = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Idle (C1)"));
        } else if (metadata.name == u"C2") {
            result.name = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Deep idle (C2)"));
        }
        result.description = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Share of the interval that Linux attributed to this idle state."));
    }
    if (result.description.isEmpty()) {
        result.description = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Reading reported for this processor."));
    }
    if (result.monitorTitle.argument.isEmpty()) {
        result.monitorTitle = {};
    } else if (result.name.isEmpty() && quantity != u"cpu-idle") {
        result.name = result.monitorTitle;
    }
    return result;
}

QString keyPart(const QString& value)
{
    return QString::fromLatin1(QUrl::toPercentEncoding(value));
}

int positionByDisplayOrder(const QStandardItem& parent, const QStandardItem& item, bool orderPeersByGroupId = false)
{
    int position = parent.rowCount();
    const auto order = item.data(SensorTreeModel::DisplayOrderRole);
    if (order.isValid()) {
        const int rank = order.toInt();
        const auto key = orderPeersByGroupId ? item.data(SensorTreeModel::GroupIdRole).toString() : QString{};
        while (position > 0) {
            const auto* sibling = parent.child(position - 1);
            const auto previous = sibling->data(SensorTreeModel::DisplayOrderRole);
            const int previousRank = previous.toInt();
            if (!previous.isValid() || previousRank < rank || (previousRank == rank
                && (!orderPeersByGroupId || sibling->data(SensorTreeModel::GroupIdRole).toString() <= key))) {
                break;
            }
            --position;
        }
    }
    return position;
}

void insertByDisplayOrder(QStandardItem& parent, const QList<QStandardItem*>& row, bool orderPeersByGroupId = false)
{
    parent.insertRow(positionByDisplayOrder(parent, *row.first(), orderPeersByGroupId), row);
}

QList<QStandardItem*> groupRow(const QString& key, const QString& name)
{
    QList<QStandardItem*> row;
    for (int i = 0; i < SensorTreeModel::ColumnCount; ++i) {
        auto* cell = new QStandardItem;
        cell->setData(true, SensorTreeModel::ComponentRole);
        row.append(cell);
    }
    row.first()->setText(name);
    row.first()->setData(key, SensorTreeModel::GroupIdRole);
    return row;
}

void updateMetadata(QStandardItem& item, QStandardItem& current, const SensorMetadata& metadata)
{
    const auto label = metadata.name.isEmpty() ? metadata.id.channel : metadata.name;
    const bool physical = hasPhysicalComponent(metadata);
    const auto* target = displayComponent(metadata);
    item.setText(target || metadata.componentName.isEmpty() ? label
        : QStringLiteral("%1 · %2").arg(metadata.componentName, label));
    item.setData(metadata.localizedName.isEmpty() ? QVariant{} : QVariant::fromValue(metadata.localizedName),
                 SensorTreeModel::TranslationSourceRole);
    const auto kind = metadata.id.quantity == u"memory-timings" && metadata.unit == u"MHz"
        ? SensorKind::Frequency : quantities[quantityIndex(metadata.id.quantity)].icon;
    item.setData(static_cast<int>(kind == SensorKind::Memory && metadata.unit == u"%" ? SensorKind::Load : kind),
                 SensorTreeModel::KindRole);
    item.setData((physical && isMemoryUsageSummary(metadata))
                 || (target && metadata.id.channel == u"rail-average" && gpuRailGroup(metadata, target->kind))
                     ? QVariant(true) : QVariant{},
                 SensorTreeModel::SummaryOnlyRole);
    item.setData(metadata.trackStatistics && !metadata.unit.isEmpty() ? QVariant(metadata.unit) : QVariant{},
                 SensorTreeModel::SensorUnitRole);
    using Statistics = SensorTreeModel::ReadingStatistics;
    const auto statistics = metadata.staticReading ? Statistics::Snapshot
        : metadata.trackStatistics ? Statistics::Session : Statistics::None;
    item.setData(static_cast<int>(statistics), SensorTreeModel::ReadingStatisticsRole);
    const auto historyCandidate = metadata.staticReading || metadata.cachedSnapshot ? QVariant(false)
        : metadata.unit.isEmpty() ? QVariant{} : QVariant(true);
    item.setData(historyCandidate, SensorTreeModel::NumericHistoryRole);
    item.setData(metadata.originalName, SensorTreeModel::DiagnosticAttributeRole);
    item.setData(metadata.boardControllerName.isEmpty() ? QVariant{} : QVariant(QStringList{
        metadata.boardControllerName, metadata.boardControllerDriver}), SensorTreeModel::BoardControllerRole);
    item.setData(physical ? QVariant(metadata.physicalComponent->key) : QVariant{},
                 SensorTreeModel::DiagnosticComponentRole);
    item.setData(metadata.physicalLocation ? QVariant::fromValue(*metadata.physicalLocation) : QVariant{},
                 SensorTreeModel::PhysicalLocationRole);
    item.setData(metadata.placement ? QVariant::fromValue(*metadata.placement) : QVariant{},
                 SensorTreeModel::SensorPlacementRole);
    item.setData(metadata.semanticCaveat.isEmpty() ? QVariant{} : QVariant::fromValue(metadata.semanticCaveat),
                 SensorTreeModel::SemanticCaveatRole);
    item.setData(metadata.pciAddress.isEmpty() ? QVariant{} : QVariant(metadata.pciAddress),
                 SensorTreeModel::DiagnosticPciRole);
    item.setData(metadata.displayFrequencyInMHz ? QVariant(true) : QVariant{}, SensorTreeModel::DisplayFrequencyInMHzRole);
    const bool experimental = metadata.eligibility.qualification == telemetry::SensorQualification::ExperimentalApproved;
    const bool boardInput = physical && metadata.physicalComponent->kind == SensorComponentKind::Motherboard
        && !metadata.readMethod.id.isEmpty();
    item.setData(boardInput ? QVariant(true) : QVariant{}, SensorTreeModel::BoardInputRole);
    item.setData(experimental || boardInput ? QVariant::fromValue(metadata.readMethod) : QVariant{},
                 SensorTreeModel::ReadMethodRole);
    item.setData(experimental || boardInput
        ? QVariant(physical ? metadata.physicalComponent->name : metadata.componentName) : QVariant{},
        SensorTreeModel::SensorComponentNameRole);
    if (experimental) {
        QFont font;
        font.setItalic(true);
        item.setData(QVariant::fromValue(font), Qt::FontRole);
    } else {
        item.setData({}, Qt::FontRole);
    }
    item.setData(experimental ? QVariant(true) : QVariant{}, SensorTreeModel::ExperimentalRole);
    current.setData(metadata.unit, SensorTreeModel::DiagnosticUnitRole);
    QStringList details{metadata.componentName, metadata.id.channel, metadata.originalName, metadata.originalUnit};
    details.removeAll(QString{});
    details.removeDuplicates();
    const bool unresolved = physical && label == metadata.id.channel
        && (metadata.physicalComponent->kind == SensorComponentKind::Motherboard
            || metadata.physicalComponent->kind == SensorComponentKind::Other);
    const auto interpretation = unresolved ? SensorInterpretation::Unidentified : SensorInterpretation::Confirmed;
    item.setData(static_cast<int>(interpretation), SensorTreeModel::InterpretationRole);
    current.setData(static_cast<int>(interpretation), SensorTreeModel::InterpretationRole);
    QVariant note = unresolved ? QVariant::fromValue(LocalizedText{"SensorTreeModel",
        QT_TRANSLATE_NOOP("SensorTreeModel", "The channel's purpose is unconfirmed. The value is reported by the driver.")})
        : QVariant{};
    QVariant cpuOrder;
    if (metadata.physicalCore) {
        cpuOrder = metadata.physicalCore->core;
    } else if (const auto& policy = metadata.frequencyPolicy; policy && policy->relatedCpus && !policy->relatedCpus->isEmpty()) {
        cpuOrder = policy->relatedCpus->first();
        note = QVariant::fromValue(LocalizedText{"SensorTreeModel", QT_TRANSLATE_NOOP("SensorTreeModel",
            "CPUFreq reports a policy frequency. The effective clock can differ. Related CPUs · %1"),
            metadata.localizedName.argument});
    } else if (metadata.logicalCpu) {
        cpuOrder = metadata.logicalCpu->number;
    } else if (isK10tempTemperature(metadata.id)) {
        bool valid = false;
        const auto channel = QStringView(metadata.id.channel);
        if (channel.startsWith(u"temp")) {
            const int number = channel.sliced(4).toInt(&valid);
            if (valid) {
                cpuOrder = number;
            }
        }
    } else if (metadata.id.quantity == QLatin1StringView("utilization") && metadata.id.channel == QLatin1StringView("cpu")) {
        cpuOrder = -1;
    }
    if (!metadata.detail.isEmpty()) {
        note = QVariant::fromValue(metadata.detail);
    }
    item.setData(metadata.displayOrder ? QVariant(*metadata.displayOrder) : cpuOrder, SensorTreeModel::DisplayOrderRole);
    item.setData(metadata.physicalCore ? QVariant(metadata.physicalCore->package) : QVariant{},
                 SensorTreeModel::CpuPackageRole);
    auto location = metadata.cpuLocation;
    if (!location && metadata.physicalCore && metadata.physicalCore->consistent) {
        location = CpuSensorLocation{CpuSensorLocation::Core, metadata.physicalCore->core, metadata.physicalCore->package};
    }
    auto logical = metadata.logicalCpu;
    if (!logical && metadata.frequencyPolicy && metadata.frequencyPolicy->relatedCpus
        && metadata.frequencyPolicy->relatedCpus->size() == 1 && metadata.frequencyPolicy->members.size() == 1) {
        logical = metadata.frequencyPolicy->members.front();
    }
    if (!location && logical && logical->physicalPackage && logical->core) {
        location = CpuSensorLocation{CpuSensorLocation::Thread, logical->number, logical->physicalPackage, logical->core};
    }
    item.setData(location ? QVariant::fromValue(*location) : QVariant{},
                 SensorTreeModel::CpuSensorLocationRole);
    item.setData(metadata.confirmedRange ? QVariant::fromValue(*metadata.confirmedRange) : QVariant{},
                 SensorTreeModel::ConfirmedRangeRole);
    auto fallbackScale = metadata.fallbackScale;
    if (!fallbackScale && metadata.unit == u"%") {
        fallbackScale = SensorScaleCandidate{0, 100, metadata.unit, SensorScaleOrigin::Percent};
    } else if (!fallbackScale && metadata.unit == u"°C" && !metadata.signedTemperature) {
        fallbackScale = SensorScaleCandidate{0, 100, metadata.unit, SensorScaleOrigin::Temperature};
    }
    item.setData(fallbackScale ? QVariant::fromValue(*fallbackScale) : QVariant{}, SensorTreeModel::FallbackScaleRole);
    item.setData(metadata.decimalPlaces ? QVariant(*metadata.decimalPlaces) : QVariant{}, SensorTreeModel::DecimalPlacesRole);
    item.setToolTip(details.join(QLatin1Char('\n')));
    item.setData(note, SensorTreeModel::TooltipTranslationRole);
    const auto presentation = physical && metadata.physicalComponent->kind == SensorComponentKind::Processor
        ? cpuRowPresentation(metadata) : CpuPresentation{};
    if (!presentation.name.isEmpty()) {
        item.setData(QVariant::fromValue(presentation.name), SensorTreeModel::TranslationSourceRole);
    }
    item.setData(presentation.monitorTitle.isEmpty() ? QVariant{} : QVariant::fromValue(presentation.monitorTitle),
                 SensorTreeModel::MonitorTitleRole);
    const auto& description = presentation.description.isEmpty() ? metadata.userDescription : presentation.description;
    item.setData(description.isEmpty() ? QVariant{} : QVariant::fromValue(description),
                 SensorTreeModel::UserDescriptionRole);
    current.setData(note, SensorTreeModel::TooltipTranslationRole);
}

QList<QStandardItem*> sensorRow(const SensorMetadata& metadata)
{
    auto* name = new QStandardItem;
    name->setData(QVariant::fromValue(metadata.id), SensorTreeModel::SensorIdRole);
    QList<QStandardItem*> row{name};
    const auto snapshotEnd = metadata.id.quantity == u"storage-smart"
        ? (metadata.unit == u"°C" ? SensorTreeModel::Average : SensorTreeModel::Maximum)
        : SensorTreeModel::Sensor;
    for (int i = 1; i < SensorTreeModel::ColumnCount; ++i) {
        auto* cell = new QStandardItem(i == SensorTreeModel::Current || (metadata.trackStatistics && !metadata.staticReading)
            ? QStringLiteral("—") : QString{});
        if (i == SensorTreeModel::Current) {
            cell->setData(static_cast<int>(SensorStatus::Unavailable), SensorTreeModel::StatusRole);
        }
        if (i <= snapshotEnd) {
            cell->setData(static_cast<int>(snapshotEnd), SensorTreeModel::SnapshotColumnEndRole);
        }
        row.append(cell);
    }
    updateMetadata(*name, *row[SensorTreeModel::Current], metadata);
    return row;
}

bool hasReadingCell(const SensorTreeModel& model, const QModelIndex& sensor)
{
    return sensor.model() == &model && model.itemFromIndex(sensor.siblingAtColumn(SensorTreeModel::Current));
}
}

template <typename Update>
void SensorModelCoordinator::observeAfter(Observation observation, Update&& update)
{
    // Model signals may synchronously apply another batch or reset statistics.
    // Queue observations in application order and publish after model mutation.
    const bool outermost = !m_observingModel;
    const QScopedValueRollback guard(m_observingModel, true);
    const auto* readings = std::get_if<AcceptedReadings>(&observation);
    if (!readings || !readings->isEmpty()) {
        m_pendingObservations.append(std::move(observation));
    }
    std::forward<Update>(update)();
    if (!outermost) {
        return;
    }
    while (!m_pendingObservations.isEmpty()) {
        const auto next = m_pendingObservations.takeFirst();
        if (const auto* updates = std::get_if<AcceptedReadings>(&next)) {
            emit readingsAccepted(*updates);
        } else {
            emit statisticsReset(std::get<std::chrono::steady_clock::time_point>(next));
        }
    }
}

SensorModelCoordinator::SensorModelCoordinator(SensorSourceManager& manager, SensorTreeModel& model)
    : QObject(&model), m_manager(manager), m_model(model)
{
    Q_ASSERT(QThread::currentThread() == model.thread() && manager.thread() == model.thread());
    connect(&manager, &SensorSourceManager::sensorsDiscovered, this, [this](const SensorDiscovery& discovery) {
        changeStructure([this, discovery] { discover(discovery); });
    });
    const auto readings = [this](const SensorReadingBatch& batch, bool expiresExistingReadings) {
        if (m_changingStructure) {
            m_pendingModelEvents.append([this, batch, expiresExistingReadings] { applyBatch(batch, expiresExistingReadings); });
        } else {
            applyBatch(batch, expiresExistingReadings);
        }
    };
    connect(&manager, &SensorSourceManager::readingsReady, this,
            [readings](const SensorReadingBatch& batch) { readings(batch, false); });
    connect(&manager, &SensorSourceManager::readingsExpired, this,
            [readings](const SensorReadingBatch& batch) { readings(batch, true); });
    connect(&manager, &SensorSourceManager::sourceError, this, [this](const SensorSourceError& error) {
        if (m_changingStructure) {
            m_pendingModelEvents.append([this, error] { applyError(error); });
        } else {
            applyError(error);
        }
    });
    connect(&manager, &SensorSourceManager::sourceStateChanged, this, [this](const SensorSourceStateChange& state) {
        if (state.state != SensorSourceState::Polling && state.state != SensorSourceState::Error) {
            changeStructure([this, state] { applyState(state); });
        }
    });
    connect(&model, &QAbstractItemModel::modelReset, this, [this] {
        AcceptedReadings removed;
        for (const auto& source : std::as_const(m_sources)) {
            for (auto it = source.sensors.cbegin(); it != source.sensors.cend(); ++it) {
                removed.append({it.key(), {}, it->experimentalGeneration.value_or(source.generation), AcceptedReadingKind::Removed});
            }
        }
        observeAfter(std::move(removed), [this] {
            m_sources.clear();
            m_groups.clear();
        });
    });
}

void SensorModelCoordinator::changeStructure(std::function<void()> change)
{
    if (m_changingStructure) {
        m_pendingModelEvents.append(std::move(change));
        return;
    }
    // Model signals can synchronously change the catalog or run a nested event loop.
    const QScopedValueRollback guard(m_changingStructure, true);
    change();
    while (!m_pendingModelEvents.isEmpty()) {
        m_pendingModelEvents.takeFirst()();
    }
}

void SensorModelCoordinator::discover(const SensorDiscovery& discovery)
{
    if (!m_manager.isCurrent(discovery)) {
        return;
    }
    if (discovery.sensors.isEmpty()) {
        applyState({discovery.source, SensorSourceState::Removed});
        return;
    }

    const auto& id = discovery.source.id;
    const auto coreVidCount = id == CpuVidSource::Id ? std::ranges::count_if(discovery.sensors, [](const auto& sensor) {
        return sensor.id.channel.startsWith(u"core/");
    }) : 0;
    const auto coreRatioCount = id == CpuVidSource::Id ? std::ranges::count_if(discovery.sensors, [](const auto& sensor) {
        return sensor.id.channel.startsWith(u"ratio/");
    }) : 0;
    QHash<QString, qsizetype> onlineThreads;
    QHash<QString, qsizetype> effectiveThreads;
    if (id == u"system-telemetry") {
        for (const auto& sensor : discovery.sensors) {
            if (!sensor.physicalComponent || !sensor.logicalCpu || sensor.logicalCpu->online == false) {
                continue;
            }
            if (sensor.id.quantity == u"utilization") {
                ++onlineThreads[sensor.physicalComponent->key];
            } else if (sensor.id.quantity == u"effective-frequency" && sensor.id.channel == u"aperf-window") {
                ++effectiveThreads[sensor.physicalComponent->key];
            }
        }
    }
    auto& rows = m_sources[id];
    rows.generation = discovery.source.generation;
    QSet<QString> usedGroups;
    const auto ensureGroup = [&](const QString& key, const QString& name, QStandardItem& parent,
                                 const LocalizedText& title = {}, bool ownsTitle = true, int position = -1,
                                 std::optional<int> displayOrder = std::nullopt,
                                 SensorKind icon = SensorKind::Information) {
        auto* group = m_model.itemFromIndex(m_groups.value(key));
        if (usedGroups.contains(key)) {
            return group;
        }
        const auto translation = title.isEmpty() ? QVariant{} : QVariant::fromValue(title);
        if (!group) {
            const auto row = groupRow(key, name);
            group = row.first();
            group->setData(translation, SensorTreeModel::TranslationSourceRole);
            group->setData(static_cast<int>(icon), SensorTreeModel::KindRole);
            if (displayOrder) {
                group->setData(*displayOrder, SensorTreeModel::DisplayOrderRole);
                const bool orderPeersByGroupId = &parent == m_model.invisibleRootItem() && *displayOrder != unclassifiedSourceOrder;
                insertByDisplayOrder(parent, row, orderPeersByGroupId);
            } else {
                parent.insertRow(position >= 0 ? position : parent.rowCount(), row);
            }
            m_groups.insert(key, group->index());
        } else if (ownsTitle) {
            group->setText(name);
            group->setData(translation, SensorTreeModel::TranslationSourceRole);
            group->setData(static_cast<int>(icon), SensorTreeModel::KindRole);
        }
        usedGroups.insert(key);
        return group;
    };

    QList<const SensorMetadata*> ordered;
    QSet<QString> boardControllers;
    QHash<QString, int> boardControllerNames;
    ordered.reserve(discovery.sensors.size());
    for (const auto& metadata : discovery.sensors) {
        if (!metadata.catalogOnly) {
            ordered.append(&metadata);
            if (!metadata.boardControllerName.isEmpty() && !boardControllers.contains(metadata.id.component)) {
                boardControllers.insert(metadata.id.component);
                ++boardControllerNames[metadata.boardControllerName];
            }
        }
    }
    std::stable_sort(ordered.begin(), ordered.end(), [](const auto* first, const auto* second) {
        const auto* firstComponent = displayComponent(*first);
        const auto* secondComponent = displayComponent(*second);
        if (!firstComponent || !secondComponent) {
            return firstComponent && !secondComponent;
        }
        return std::tuple{firstComponent->kind, QStringView(first->id.component),
                          quantityIndex(first->id.quantity), QStringView(first->id.channel)}
             < std::tuple{secondComponent->kind, QStringView(second->id.component),
                          quantityIndex(second->id.quantity), QStringView(second->id.channel)};
    });

    const auto flatKey = QStringLiteral("source/") + id;
    QSet<SensorId> usedSensors;
    SensorTreeModel::GroupSummaries summaries;
    QSet<QStandardItem*> coreTemperatureGroupsToSort;
    QList<SensorTreeModel::StatisticsUpdate> changedDevices;
    QList<SensorTreeModel::ReadingUpdate> catalogReadings;
    AcceptedReadings accepted;
    QSet<SensorId> changedUnits;
    for (const auto* metadata : std::as_const(ordered)) {
        if (usedSensors.contains(metadata->id)) {
            continue;
        }
        usedSensors.insert(metadata->id);

        const bool coreTemperature = isCoreTemperature(*metadata);
        QStandardItem* parent = nullptr;
        QStandardItem* component = nullptr;
        QString beforeGroup;
        int directPosition = -1;
        const auto* target = displayComponent(*metadata);
        if (!target && !metadata->semanticCaveat.isEmpty()) {
            const LocalizedText title{"SensorTreeModel", QT_TRANSLATE_NOOP("SensorTreeModel", "Unknown sensors")};
            parent = ensureGroup(QStringLiteral("unknown-sensors"), title.translated(), *m_model.invisibleRootItem(),
                title, true, -1, unknownSensorsOrder);
            parent->setData(QVariant::fromValue(LocalizedText{"SensorTreeModel", QT_TRANSLATE_NOOP("SensorTreeModel",
                "These channels provide readings whose physical meaning or validity in some operating modes is unconfirmed.")}),
                SensorTreeModel::UserDescriptionRole);
        } else if (target) {
            const auto& physical = *target;
            const auto* railGroup = gpuRailGroup(*metadata, physical.kind);
            const auto& groupSource = physical.groupSource.isEmpty() ? id : physical.groupSource;
            const auto physicalKey = QStringLiteral("hardware/") + keyPart(groupSource)
                + QLatin1Char('/') + keyPart(physical.key);
            const bool board = physical.kind == SensorComponentKind::Motherboard && !metadata->boardControllerName.isEmpty();
            const auto boardKey = board ? QStringLiteral("hardware/") + keyPart(groupSource) + QStringLiteral("/motherboard")
                                        : physicalKey;
            auto title = componentTitle(physical);
            if (board && boardControllers.size() == 1) {
                title.argument = physical.usesChipName ? metadata->boardControllerName
                    : QStringLiteral("%1 · %2").arg(physical.name, metadata->boardControllerName);
            } else if (board && physical.usesChipName) {
                title = {"SensorTreeModel", QT_TRANSLATE_NOOP("SensorTreeModel", "Motherboard")};
            }
            auto* root = m_model.invisibleRootItem();
            const bool swap = isSystemSwap(*metadata);
            if (swap) {
                root = ensureGroup(QStringLiteral("hardware/system-telemetry/ram"), QStringLiteral("RAM"), *root,
                                   {"SystemTelemetrySource", "RAM"}, false, -1,
                                   componentDisplayOrder(SensorComponentKind::Memory, {}), SensorKind::Memory);
                root->setData(QVariant::fromValue(memoryGroupDescription(u"ram")), SensorTreeModel::UserDescriptionRole);
            }
            component = ensureGroup(boardKey, physical.name, *root, title,
                                    groupSource == id, -1,
                                    swap ? std::nullopt : std::optional{componentDisplayOrder(physical.kind, groupSource)},
                                    componentIcon(physical.kind));
            component->setData(componentAbbreviation(physical, metadata->id), SensorTreeModel::ComponentAbbreviationRole);
            const bool processor = physical.kind == SensorComponentKind::Processor;
            const bool network = physical.kind == SensorComponentKind::Network
                && (metadata->id.quantity == u"network-activity" || metadata->userDescription.context == "NetworkPresentation");
            const auto section = sectionFor(*metadata, physical, railGroup, coreTemperature);
            const auto order = quantityIndex(section.key);
            const auto quantity = quantities[order];
            auto sectionKey = physicalKey;
            if (processor) {
                component->setData(QVariant::fromValue(cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Temperatures, power, utilization, frequencies and other readings for this processor."))), SensorTreeModel::UserDescriptionRole);
            } else if (network) {
                component->setData(QVariant::fromValue(LocalizedText{"NetworkPresentation",
                    QT_TRANSLATE_NOOP("NetworkPresentation", "Temperature and network traffic of this physical adapter.")}),
                    SensorTreeModel::UserDescriptionRole);
            } else if (physical.kind == SensorComponentKind::Storage) {
                component->setData(QVariant::fromValue(LocalizedText{"StoragePresentation",
                    QT_TRANSLATE_NOOP("StoragePresentation", "Temperature, health and activity readings for this drive.")}),
                    SensorTreeModel::UserDescriptionRole);
            } else if (physical.kind == SensorComponentKind::Memory || swap) {
                component->setData(QVariant::fromValue(memoryGroupDescription(physical.key)),
                                   SensorTreeModel::UserDescriptionRole);
            } else {
                const auto* detail = QT_TRANSLATE_NOOP("SensorTreeModel", "Measurements reported by this device.");
                switch (physical.kind) {
                case SensorComponentKind::Motherboard:
                    detail = QT_TRANSLATE_NOOP("SensorTreeModel", "Temperatures, fan speeds and electrical readings from the board’s sensors.");
                    break;
                case SensorComponentKind::Graphics:
                    detail = QT_TRANSLATE_NOOP("SensorTreeModel", "Temperatures, clocks, activity and memory readings from this graphics device.");
                    break;
                case SensorComponentKind::Acpi:
                    detail = QT_TRANSLATE_NOOP("SensorTreeModel", "Measurements provided by the system firmware through ACPI.");
                    break;
                default: break;
                }
                component->setData(QVariant::fromValue(LocalizedText{"SensorTreeModel", detail}),
                                   SensorTreeModel::UserDescriptionRole);
            }
            if (board && boardControllers.size() > 1) {
                sectionKey = boardKey + QStringLiteral("/controller/") + keyPart(metadata->id.component);
                auto controllerTitle = metadata->boardControllerName;
                if (boardControllerNames.value(controllerTitle) > 1) {
                    controllerTitle += QStringLiteral(" · ") + metadata->id.component.section(QLatin1Char('/'), -1);
                }
                component = ensureGroup(sectionKey, controllerTitle, *component);
            }
            const auto quantityKey = sectionKey + QLatin1Char('/') + quantity.key;
            int position = component->rowCount();
            for (int i = 0; i < position; ++i) {
                const auto* child = component->child(i);
                const auto siblingGroup = child->data(SensorTreeModel::GroupIdRole).toString();
                const auto sibling = siblingGroup.isEmpty()
                    ? child->data(SensorTreeModel::BeforeGroupRole).toString() : siblingGroup;
                const auto siblingOrder = quantityIndex(QStringView(sibling).mid(sibling.lastIndexOf(QLatin1Char('/')) + 1));
                if (siblingOrder > order || (section.beforePeers && siblingOrder == order)) {
                    position = i;
                    break;
                }
            }
            const auto groupPresentation = processor ? cpuGroupPresentation(quantity.key) : CpuPresentation{};
            const auto groupTitle = groupPresentation.name.isEmpty()
                ? LocalizedText{"SensorTreeModel", quantity.title} : groupPresentation.name;
            if (section.standalone) {
                parent = component;
                beforeGroup = quantityKey;
                directPosition = position;
            } else if (railGroup) {
                const LocalizedText railTitle{"NvidiaNvmlSource", railGroup->title};
                parent = ensureGroup(quantityKey, railTitle.translated(), *component, railTitle,
                                     true, position, std::nullopt, quantity.icon);
                const bool summary = metadata->id.source == NvidiaNvmlSource::Id && metadata->id.channel == u"rail-average";
                if (summary || !parent->data(SensorTreeModel::UserDescriptionRole).isValid()) {
                    const auto* detail = summary ? railGroup->summaryDescription : railGroup->channelsDescription;
                    parent->setData(QVariant::fromValue(LocalizedText{"NvidiaNvmlSource", detail}),
                                    SensorTreeModel::UserDescriptionRole);
                }
            } else if (swap) {
                parent = component;
            } else {
                parent = ensureGroup(quantityKey, groupTitle.translated(), *component, groupTitle, true,
                                     position, std::nullopt, quantity.icon);
                if (quantity.key == u"storage-smart" && !parent->data(SensorTreeModel::SmartSnapshotAgeRole).isValid()) {
                    parent->setData(qlonglong{-1}, SensorTreeModel::SmartSnapshotAgeRole);
                }
                if (processor && !clockSummaryGroup(metadata->id).isEmpty()) {
                    parent->setData(2, SensorTreeModel::DecimalPlacesRole);
                }
                if (!groupPresentation.description.isEmpty()) {
                    parent->setData(QVariant::fromValue(groupPresentation.description), SensorTreeModel::UserDescriptionRole);
                } else if (network) {
                    const auto* detail = quantity.key == u"temperature"
                        ? QT_TRANSLATE_NOOP("NetworkPresentation", "Temperature measured by the adapter's sensor.")
                        : QT_TRANSLATE_NOOP("NetworkPresentation", "Receive and transmit rates and traffic totals for this monitoring session.");
                    parent->setData(QVariant::fromValue(LocalizedText{"NetworkPresentation", detail}),
                        SensorTreeModel::UserDescriptionRole);
                } else if (physical.kind == SensorComponentKind::Storage) {
                    const auto* detail = quantity.key == u"temperature"
                        ? QT_TRANSLATE_NOOP("StoragePresentation", "The drive’s composite temperature and the readings from its individual sensors.")
                        : quantity.key == u"storage-smart"
                        ? QT_TRANSLATE_NOOP("StoragePresentation", "Drive health, wear and lifetime counters reported by the drive.")
                        : QT_TRANSLATE_NOOP("StoragePresentation", "Read and write speeds, drive busy time and totals for this monitoring session.");
                    parent->setData(QVariant::fromValue(LocalizedText{"StoragePresentation", detail}),
                        SensorTreeModel::UserDescriptionRole);
                } else {
                    auto description = physical.kind == SensorComponentKind::Memory ? memoryGroupDescription(quantity.key) : LocalizedText{};
                    if (description.isEmpty()) {
                        description = {"SensorTreeModel", quantity.description ? quantity.description
                            : QT_TRANSLATE_NOOP("SensorTreeModel", "Measurements reported by this device.")};
                    }
                    parent->setData(QVariant::fromValue(description), SensorTreeModel::UserDescriptionRole);
                }
                if (processor && quantity.key == u"cpu-idle" && metadata->logicalCpu) {
                    const int number = metadata->logicalCpu->number;
                    const auto cpu = QString::number(number);
                    const auto cpuTitle = cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Thread %1 idle states"), cpu);
                    parent = ensureGroup(quantityKey + QStringLiteral("/cpu-") + cpu,
                                         cpuTitle.translated(), *parent, cpuTitle, true, -1, number, quantity.icon);
                    parent->setData(QVariant::fromValue(cpuText(QT_TRANSLATE_NOOP("CpuPresentation", "Idle states that Linux tracks for this logical thread."))), SensorTreeModel::UserDescriptionRole);
                }
            }
        } else {
            parent = ensureGroup(flatKey, metadata->sourceName.isEmpty() ? id : metadata->sourceName,
                                 *m_model.invisibleRootItem(), {}, true, -1, unclassifiedSourceOrder);
            parent->setData(QVariant::fromValue(LocalizedText{"SensorTreeModel",
                QT_TRANSLATE_NOOP("SensorTreeModel", "Measurements provided by this source.")}), SensorTreeModel::UserDescriptionRole);
        }

        auto& sensor = rows.sensors[metadata->id];
        sensor.experimentalGeneration = !metadata->eligibility.permitsPolling(false)
            ? std::optional{discovery.experimentalGeneration} : std::nullopt;
        const auto readingGeneration = sensor.experimentalGeneration.value_or(rows.generation);
        const bool coreLocationChanged = coreTemperature && sensor.temperatureCoreLocation != metadata->cpuLocation;
        if (coreLocationChanged) {
            sensor.temperatureCoreLocation = metadata->cpuLocation;
            sensor.confirmedCoreStatistics = metadata->cpuLocation ? std::optional{SensorStatistics{}} : std::nullopt;
            if (sensor.index.isValid() && sensor.statistics.count() != 0) {
                changedDevices.append({sensor.index, sensor.statistics, sensor.confirmedCoreStatistics});
            }
        }
        sensor.staticReading = metadata->staticReading.has_value();
        sensor.trackStatistics = metadata->trackStatistics;
        sensor.cachedSnapshot = metadata->cachedSnapshot;
        bool replaced = false;
        if (hasPhysicalComponent(*metadata) && !metadata->physicalComponent->usesChipName) {
            const auto& name = metadata->physicalComponent->name;
            if (!name.isEmpty()) {
                replaced = !sensor.knownDeviceName.isEmpty() && sensor.knownDeviceName != name;
                sensor.knownDeviceName = name;
            }
        }
        if (const auto& cpu = metadata->logicalCpu) {
            if (const auto& previous = sensor.knownCpu) {
                replaced |= previous->physicalPackage != cpu->physicalPackage || previous->core != cpu->core
                    || previous->directoryIdentity != cpu->directoryIdentity;
            }
            sensor.knownCpu = cpu;
        }
        if (const auto& policy = metadata->frequencyPolicy) {
            replaced |= sensor.knownPolicy && !sensor.knownPolicy->sameIdentity(*policy);
            sensor.knownPolicy = policy;
        }
        if (sensor.knownCore) {
            replaced |= !metadata->physicalCore || !sensor.knownCore->sameIdentity(*metadata->physicalCore);
        }
        sensor.knownCore = metadata->physicalCore;
        auto* item = m_model.itemFromIndex(sensor.index);
        const auto previousMethod = sensor.index.data(SensorTreeModel::ReadMethodRole);
        const bool readingMethodChanged = previousMethod.isValid() && !metadata->readMethod.id.isEmpty()
            && previousMethod.value<SensorReadMethod>() != metadata->readMethod;
        if (!item) {
            const auto row = sensorRow(*metadata);
            if (directPosition >= 0) {
                row.first()->setData(beforeGroup, SensorTreeModel::BeforeGroupRole);
                parent->insertRow(directPosition, row);
            } else {
                insertByDisplayOrder(*parent, row);
            }
            sensor.index = row.first()->index();
        } else {
            auto* previous = item->parent();
            const auto thresholdUnit = metadata->trackStatistics ? metadata->unit : QString{};
            const auto previousOrder = coreTemperature ? item->data(SensorTreeModel::DisplayOrderRole) : QVariant{};
            if (item->data(SensorTreeModel::SensorUnitRole).toString() != thresholdUnit
                && m_userThresholds.contains(metadata->id)) {
                changedUnits.insert(metadata->id);
            }
            updateMetadata(*item, *previous->child(item->row(), SensorTreeModel::Current), *metadata);
            if (previous != parent) {
                item->setData(directPosition >= 0 ? QVariant(beforeGroup) : QVariant{}, SensorTreeModel::BeforeGroupRole);
                m_model.relocateSensorRow(*item, *parent,
                    directPosition >= 0 ? directPosition : positionByDisplayOrder(*parent, *item));
                sensor.index = item->index();
            } else if (coreTemperature && previousOrder != item->data(SensorTreeModel::DisplayOrderRole)) {
                coreTemperatureGroupsToSort.insert(parent);
            }
        }
        if (replaced) {
            sensor.hasThresholds = false;
            sensor.minimumTrusted = sensor.maximumTrusted = false;
            if (!sensor.staticReading) {
                catalogReadings.append({sensor.index, {std::nullopt, metadata->unit, {}, SensorStatus::Unavailable},
                                        false, SensorTreeModel::StatisticsPolicy::NewContributor});
            }
            if (hasReadingCell(m_model, sensor.index)) {
                accepted.append({metadata->id, {std::nullopt, metadata->unit, {}, SensorStatus::Unavailable},
                                 readingGeneration, AcceptedReadingKind::Discontinuity});
            }
            if (sensor.statistics.count() != 0) {
                sensor.statistics = {};
                if (sensor.confirmedCoreStatistics) {
                    sensor.confirmedCoreStatistics.emplace();
                }
                changedDevices.append({sensor.index, {}});
            }
        } else if ((readingMethodChanged || (coreLocationChanged && metadata->cpuLocation))
                   && hasReadingCell(m_model, sensor.index)) {
            // A catalog update can precede the first reading under the new mapping.
            const SensorReading unavailable{std::nullopt, metadata->unit, {}, SensorStatus::Unavailable};
            catalogReadings.append({sensor.index, unavailable, false, SensorTreeModel::StatisticsPolicy::Skip});
            accepted.append({metadata->id, unavailable, readingGeneration, AcceptedReadingKind::Availability});
        }
        if (metadata->staticReading) {
            SensorTreeModel::ReadingUpdate update{sensor.index, *metadata->staticReading, false,
                                                  SensorTreeModel::StatisticsPolicy::Skip};
            update.fillSnapshotColumns = metadata->trackStatistics;
            if (const auto rule = m_userThresholds.constFind(metadata->id);
                metadata->trackStatistics && rule != m_userThresholds.cend() && rule->unit == metadata->unit) {
                update.userWarnings.emplace()[0] = compareUserReading(*rule, *metadata->staticReading);
            }
            if (hasReadingCell(m_model, update.sensor)) {
                accepted.append({metadata->id, update.reading, readingGeneration, AcceptedReadingKind::Snapshot});
            }
            catalogReadings.append(std::move(update));
        }
        if (component && hasPhysicalComponent(*metadata)) {
            const auto& key = metadata->physicalComponent->key;
            const auto count = onlineThreads.value(key, effectiveThreads.value(key));
            const auto selection = summarySelection(*metadata, coreVidCount, coreRatioCount, count);
            if (selection.rule.strategy != GroupSummaryStrategy::None) {
                const SensorTreeModel::GroupSummaryBinding binding{selection.rule, {sensor.index}};
                if (selection.target != SummaryTarget::Component) {
                    mergeSummary(summaries, parent->index(), binding);
                }
                if (selection.target != SummaryTarget::Subgroup) {
                    mergeSummary(summaries, component->index(), binding);
                }
            }
        }
    }
    for (auto it = rows.sensors.begin(); it != rows.sensors.end();) {
        if (usedSensors.contains(it.key())) {
            ++it;
        } else {
            const auto index = it->index;
            if (index.isValid()) {
                accepted.append({it.key(), {}, it->experimentalGeneration.value_or(rows.generation), AcceptedReadingKind::Removed});
                m_model.removeRow(index.row(), index.parent());
            }
            it = rows.sensors.erase(it);
        }
    }
    if (!coreTemperatureGroupsToSort.isEmpty()) {
        // Slot identity and reading history survive changes in the physical-core mapping.
        const int sortRole = m_model.sortRole();
        m_model.setSortRole(SensorTreeModel::DisplayOrderRole);
        for (auto* group : coreTemperatureGroupsToSort) {
            group->sortChildren(SensorTreeModel::Sensor);
        }
        m_model.setSortRole(sortRole);
    }
    pruneGroups(rows.groups - usedGroups);
    rows.groups = std::move(usedGroups);
    rows.summaries = std::move(summaries);
    observeAfter(std::move(accepted), [&] {
        m_model.applyReadings(catalogReadings, changedDevices);
        syncGroupSummaries();
        refreshPackagePptScale();
        refreshUserThresholds(changedUnits);
    });
}

void SensorModelCoordinator::pruneGroups(const QSet<QString>& candidates)
{
    auto keys = candidates.values();
    // Subgroup keys extend the parent key. Remove empty children first.
    std::ranges::sort(keys, std::greater{}, &QString::size);
    for (const auto& key : keys) {
        const auto index = m_groups.value(key);
        if (!index.isValid() || m_model.rowCount(index) == 0) {
            m_groups.remove(key);
            if (index.isValid()) {
                m_model.removeRow(index.row(), index.parent());
            }
        }
    }
}

void SensorModelCoordinator::syncGroupSummaries()
{
    SensorTreeModel::GroupSummaries summaries;
    for (const auto& source : std::as_const(m_sources)) {
        for (auto group = source.summaries.cbegin(); group != source.summaries.cend(); ++group) {
            mergeSummary(summaries, group.key(), group.value());
        }
    }
    m_model.setGroupSummaries(std::move(summaries));
}

void SensorModelCoordinator::refreshPackagePptScale()
{
    // The verified Vermeer SMU source publishes the socket budget for package 0.
    // Keep the budget as a visual reference separate from the RAPL reading and its statistics.
    static const SensorId package{QStringLiteral("rapl-power"), QStringLiteral("cpu-package/0"),
                                  QStringLiteral("rapl-energy-window"), QStringLiteral("power")};
    static const SensorId limit{SmuCoreTemperatureSource::Id.toString(), package.component,
                                QStringLiteral("limit/ppt-ceiling"), package.quantity};
    const auto rowFor = [this](const SensorId& id) -> QModelIndex {
        const auto source = m_sources.constFind(id.source);
        if (source != m_sources.cend()) {
            const auto row = source->sensors.constFind(id);
            if (row != source->sensors.cend()) {
                return row->index;
            }
        }
        return {};
    };
    const auto packageRow = rowFor(package);
    if (!packageRow.isValid()) {
        return;
    }
    const auto* reading = m_model.currentReading(rowFor(limit));
    const auto bound = reading && reading->isFresh() && !reading->inputFault && reading->unit == u"W"
        && reading->value && *reading->value > 0
        ? QVariant::fromValue(SensorScaleCandidate{0, *reading->value, reading->unit, SensorScaleOrigin::CpuPptReference})
        : QVariant{};
    if (packageRow.data(SensorTreeModel::PackagePptScaleRole) != bound) {
        m_model.setData(packageRow, bound, SensorTreeModel::PackagePptScaleRole);
    }
}

void SensorModelCoordinator::setUserThresholds(const UserSensorThresholds& rules)
{
    if (m_userThresholds == rules) {
        return;
    }
    QSet<SensorId> changed;
    for (auto it = m_userThresholds.cbegin(); it != m_userThresholds.cend(); ++it) {
        if (rules.value(it.key()) != it.value()) {
            changed.insert(it.key());
        }
    }
    for (auto it = rules.cbegin(); it != rules.cend(); ++it) {
        if (m_userThresholds.value(it.key()) != it.value()) {
            changed.insert(it.key());
        }
    }
    m_userThresholds = rules;
    refreshUserThresholds(changed);
}

void SensorModelCoordinator::refreshUserThresholds(const QSet<SensorId>& changed)
{
    QList<SensorTreeModel::UserThresholdUpdate> updates;
    for (const auto& id : changed) {
        const auto source = m_sources.constFind(id.source);
        if (source == m_sources.cend()) {
            continue;
        }
        const auto sensor = source->sensors.constFind(id);
        if (sensor == source->sensors.cend() || !sensor->index.isValid()) {
            continue;
        }
        SensorTreeModel::UserThresholdUpdate update{sensor->index, std::nullopt, {}};
        if (const auto rule = m_userThresholds.constFind(id); rule != m_userThresholds.cend()
            && rule->unit == sensor->index.data(SensorTreeModel::SensorUnitRole).toString()) {
            update.rule = *rule;
            update.extrema = userExtrema(*rule, sensor->statistics, sensor->minimumTrusted, sensor->maximumTrusted);
        }
        updates.append(std::move(update));
    }
    if (!updates.isEmpty()) {
        m_model.applyUserThresholds(updates);
    }
}

void SensorModelCoordinator::applyBatch(const SensorReadingBatch& batch, bool expiresExistingReadings)
{
    if (!m_manager.isCurrent(batch.source)) {
        return;
    }
    const auto rows = m_sources.find(batch.source.id);
    if (rows == m_sources.end() || rows->generation != batch.source.generation) {
        return;
    }

    QList<SensorTreeModel::ReadingUpdate> updates;
    QList<SensorTreeModel::StatisticsUpdate> statistics;
    AcceptedReadings accepted;
    updates.reserve(batch.samples.size());
    statistics.reserve(batch.samples.size());
    accepted.reserve(batch.samples.size());
    for (const auto& sample : batch.samples) {
        const auto row = rows->sensors.find(sample.id);
        if (row == rows->sensors.end() || row->staticReading || batch.sequence <= row->lastSequence
            || (row->experimentalGeneration && *row->experimentalGeneration != batch.experimentalGeneration)) {
            continue;
        }
        row->lastSequence = batch.sequence;
        const auto& reading = sample.reading;
        const bool predatesReset = m_resetAt && reading.sampledAt && *reading.sampledAt <= *m_resetAt;
        const bool collectStatistics = row->trackStatistics && !predatesReset;
        const auto policy = collectStatistics ? SensorTreeModel::StatisticsPolicy::Accumulate
                                             : SensorTreeModel::StatisticsPolicy::Skip;
        const auto bytes = reading.memoryBytes();
        const auto oldVolumes = bytes ? row->statistics.memoryVolumes() : std::nullopt;
        const auto oldMinimum = oldVolumes ? static_cast<long double>(oldVolumes->minimum) : row->statistics.minimum();
        const auto oldMaximum = oldVolumes ? static_cast<long double>(oldVolumes->maximum) : row->statistics.maximum();
        if (collectStatistics && row->statistics.add(reading)) {
            // Keep the existing statistics. A faulted sample alone cannot prove an excursion.
            const auto value = bytes ? static_cast<long double>(*bytes) : *reading.value;
            const bool trusted = comparableThresholdReading(reading);
            const bool first = row->statistics.count() == 1;
            if (first || value < oldMinimum || (trusted && value == oldMinimum)) {
                row->minimumTrusted = trusted;
            }
            if (first || value > oldMaximum || (trusted && value == oldMaximum)) {
                row->maximumTrusted = trusted;
            }
            if (row->confirmedCoreStatistics) {
                row->confirmedCoreStatistics->add(reading);
            }
            statistics.append({row->index, row->statistics, row->confirmedCoreStatistics});
        }
        SensorTreeModel::ReadingUpdate update{row->index, reading, expiresExistingReadings, policy};
        if (!expiresExistingReadings && (reading.thresholds || (row->hasThresholds && reading.isFresh()))) {
            row->hasThresholds = reading.thresholds.has_value();
            auto& extrema = update.extremaWarnings.emplace();
            if (reading.thresholds && row->statistics.count() != 0 && !row->statistics.memoryVolumes()) {
                const auto& unit = row->statistics.unit();
                if (row->minimumTrusted) {
                    extrema[0] = compareSensorThresholds(*reading.thresholds, row->statistics.minimum(), unit, SensorLimitSide::Lower);
                }
                if (row->maximumTrusted) {
                    extrema[1] = compareSensorThresholds(*reading.thresholds, row->statistics.maximum(), unit, SensorLimitSide::Upper);
                }
            }
        }
        if (const auto rule = m_userThresholds.constFind(sample.id); rule != m_userThresholds.cend()) {
            auto& warnings = update.userWarnings.emplace();
            if (rule->unit == row->index.data(SensorTreeModel::SensorUnitRole).toString()) {
                warnings[0] = compareUserReading(*rule, reading);
                const auto extrema = userExtrema(*rule, row->statistics, row->minimumTrusted, row->maximumTrusted);
                warnings[1] = extrema[0];
                warnings[2] = extrema[1];
            }
        }
        if (hasReadingCell(m_model, update.sensor)) {
            auto kind = AcceptedReadingKind::Live;
            if (expiresExistingReadings || reading.status != SensorStatus::Fresh) {
                kind = AcceptedReadingKind::Availability;
            } else if (row->cachedSnapshot) {
                kind = AcceptedReadingKind::Snapshot;
            }
            accepted.append({sample.id, reading, row->experimentalGeneration.value_or(batch.source.generation), kind});
        }
        updates.append(std::move(update));
    }
    observeAfter(std::move(accepted), [&] {
        const auto smartPollTime = batch.source.id == u"storage-smart" && !expiresExistingReadings
            ? QDateTime::currentDateTimeUtc() : QDateTime{};
        m_model.applyReadings(updates, statistics, smartPollTime);
        if (batch.source.id == SmuCoreTemperatureSource::Id) {
            refreshPackagePptScale();
        }
    });
}

void SensorModelCoordinator::resetStatistics()
{
    m_resetAt = std::chrono::steady_clock::now();
    QList<SensorTreeModel::StatisticsUpdate> updates;
    for (auto& source : m_sources) {
        for (auto& row : source.sensors) {
            if (row.statistics.count() != 0) {
                row.statistics = {};
                if (row.confirmedCoreStatistics) {
                    row.confirmedCoreStatistics.emplace();
                }
                row.minimumTrusted = row.maximumTrusted = false;
                updates.append({row.index, {}});
            }
        }
    }
    observeAfter(*m_resetAt, [&] { m_model.resetStatistics(updates); });
}

void SensorModelCoordinator::applyError(const SensorSourceError& error)
{
    if (m_manager.isCurrent(error.source)) {
        applySourceStatus(error.source, SensorStatus::Error, error.sequence);
    }
}

void SensorModelCoordinator::applySourceStatus(const SensorSourceRun& source, SensorStatus status, quint64 sequence)
{
    const auto rows = m_sources.find(source.id);
    if (rows == m_sources.end() || rows->generation > source.generation) {
        return;
    }

    QList<SensorTreeModel::ReadingUpdate> updates;
    AcceptedReadings accepted;
    updates.reserve(rows->sensors.size());
    accepted.reserve(rows->sensors.size());
    const SensorReading unavailable{std::nullopt, {}, {}, status};
    const auto kind = rows->generation < source.generation
        ? AcceptedReadingKind::Discontinuity : AcceptedReadingKind::Availability;
    for (auto [id, row] : rows->sensors.asKeyValueRange()) {
        if (sequence != 0) {
            if (row.staticReading || sequence <= row.lastSequence) {
                continue;
            }
            row.lastSequence = sequence;
        }
        updates.append({row.index, unavailable});
        if (hasReadingCell(m_model, row.index)) {
            accepted.append({id, unavailable, row.experimentalGeneration.value_or(source.generation), kind});
        }
    }
    observeAfter(std::move(accepted), [&] {
        const auto smartPollTime = source.id == u"storage-smart" ? QDateTime::currentDateTimeUtc() : QDateTime{};
        m_model.applyReadings(updates, {}, smartPollTime);
        if (source.id == SmuCoreTemperatureSource::Id) {
            refreshPackagePptScale();
        }
    });
}

void SensorModelCoordinator::applyState(const SensorSourceStateChange& change)
{
    if (change.state == SensorSourceState::Stopped) {
        applySourceStatus(change.source, SensorStatus::Unavailable);
        return;
    }
    if (change.state == SensorSourceState::Discovering && m_manager.isCurrent(change.source)) {
        const auto previous = m_sources.constFind(change.source.id);
        if (previous != m_sources.cend() && previous->generation < change.source.generation) {
            applySourceStatus(change.source, SensorStatus::Unavailable);
        }
        return;
    }
    if (change.state != SensorSourceState::Removed && change.state != SensorSourceState::Disabled) {
        return;
    }
    const auto it = m_sources.find(change.source.id);
    if (it != m_sources.end() && it->generation <= change.source.generation) {
        const auto rows = std::move(it.value());
        m_sources.erase(it);
        AcceptedReadings removed;
        for (auto it = rows.sensors.cbegin(); it != rows.sensors.cend(); ++it) {
            if (it->index.isValid()) {
                removed.append({it.key(), {}, it->experimentalGeneration.value_or(change.source.generation),
                                AcceptedReadingKind::Removed});
            }
        }
        observeAfter(std::move(removed), [&] {
            for (const auto& sensor : rows.sensors) {
                if (sensor.index.isValid()) {
                    m_model.removeRow(sensor.index.row(), sensor.index.parent());
                }
            }
            pruneGroups(rows.groups);
            syncGroupSummaries();
            refreshPackagePptScale();
        });
    }
}
}
