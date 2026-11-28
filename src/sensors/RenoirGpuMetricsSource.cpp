#include "sensors/RenoirGpuMetricsSource.h"

#include "sensors/DeclarativeHardwareProfiles.h"
#include "sensors/HardwareComponentDiscovery.h"
#include "sensors/SysfsInput.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QRegularExpression>
#include <QSet>
#include <QSysInfo>
#include <QVersionNumber>
#include <algorithm>
#include <ctime>
#include <limits>
#include <utility>

namespace lhm {
namespace {
using namespace Qt::StringLiterals;
using namespace std::chrono_literals;
using amdGpuMetrics::Field;
using Domain = SensorPhysicalDomain;
using Group = SensorDisplayGroup;
using sysfsInput::PolicyDirectory;
using sysfsInput::readFile;
constexpr auto context = "RenoirGpuMetricsSource";

std::optional<telemetry::RenoirQ0State> snapshotReadError(const sysfsInput::Input& input)
{
    using enum telemetry::RenoirQ0State;
    if (input.status == SensorStatus::Unavailable)
        return EndpointAbsent;
    if (input.errorNumber == ENODATA || input.errorNumber == EAGAIN)
        return NoSnapshot;
    if (input.errorNumber == EACCES || input.errorNumber == EPERM)
        return AccessDenied;
    if (input.status != SensorStatus::Fresh)
        return ReadError;
    return std::nullopt;
}

SensorReading snapshotReading(telemetry::RenoirQ0State state, const QString& unit,
                              const std::optional<telemetry::RenoirQ0Snapshot>& frame, std::optional<double> value)
{
    using enum telemetry::RenoirQ0State;
    SensorReading reading{std::nullopt, unit, {}, SensorStatus::Unavailable};
    switch (state) {
    case Fresh: {
        if (!value) {
            reading.availabilityReason = AvailabilityReason::InvalidSample;
            break;
        }
        const std::chrono::steady_clock::time_point acquired(std::chrono::nanoseconds(static_cast<qint64>(frame->monotonicNs)));
        const auto age = std::chrono::steady_clock::now() - acquired;
        reading.sampledAt = acquired;
        reading.receivedAt = QDateTime::currentDateTimeUtc().addMSecs(-std::chrono::duration_cast<std::chrono::milliseconds>(age).count());
        reading.value = value;
        reading.status = SensorStatus::Fresh;
        reading.discardValueWhenStale = true;
        break;
    }
    case NoSnapshot: reading.availabilityReason = AvailabilityReason::CacheEmpty; break;
    case AccessDenied: reading.availabilityReason = AvailabilityReason::AccessDenied; break;
    case ReadError: reading.availabilityReason = AvailabilityReason::ReadError; break;
    case UnsupportedAbi: reading.availabilityReason = AvailabilityReason::UnsupportedAbi; break;
    case Invalid:
    case ProjectionMismatch: reading.availabilityReason = AvailabilityReason::InvalidSample; break;
    case Stale: reading.availabilityReason = AvailabilityReason::Stale; break;
    case SessionChanged: reading.availabilityReason = AvailabilityReason::SnapshotChanged; break;
    case WaitingForFresh: reading.availabilityReason = AvailabilityReason::Waiting; break;
    case EndpointAbsent:
    case IdentityChanged:
    case Duplicate: Q_UNREACHABLE();
    }
    return reading;
}

std::optional<quint64> bootTimeNs()
{
    timespec time{};
    if (::clock_gettime(CLOCK_BOOTTIME, &time) != 0)
        return std::nullopt;
    return static_cast<quint64>(time.tv_sec) * 1'000'000'000ULL + static_cast<quint64>(time.tv_nsec);
}

bool radeonHwmonChannel(const QString& device, const QString& attribute)
{
    const QDir hwmon(device + u"/hwmon");
    return std::ranges::any_of(hwmon.entryInfoList({u"hwmon*"_s}, QDir::Dirs | QDir::NoSymLinks), [&](const auto& entry) {
        const auto path = entry.absoluteFilePath();
        return readFile(path + u"/name", 32).data.trimmed() == "amdgpu" && QFileInfo::exists(path + u'/' + attribute);
    });
}

bool isRenoir(const ProcessorInfo& cpu)
{
    return cpu.vendor == u"AuthenticAMD" && cpu.family == 0x17 && cpu.modelId == 0x60;
}

template<class Number>
std::optional<Number> hexAttribute(const PolicyDirectory& directory, const QString& attribute)
{
    const auto text = directory.read(attribute, 32).data.trimmed();
    bool valid = false;
    const auto value = text.toUInt(&valid, 16);
    if (!text.startsWith("0x") || !valid || value > std::numeric_limits<Number>::max())
        return std::nullopt;
    return static_cast<Number>(value);
}

QSet<QString> unconfirmedChannels(const QString& root, const QString& path, const QString& address,
                                 const QMap<int, ProcessorInfo>& cpus, bool& q0ProfileMatches)
{
    const auto& cpu = cpus.first();
    if (!cpu.stepping || !std::ranges::all_of(cpus, [&](const auto& entry) { return entry.stepping == cpu.stepping; }))
        return {};

    const PolicyDirectory gpu(path);
    // SMU firmware identity belongs to the PCI function that supplies the metrics.
    const auto smc = hexAttribute<quint32>(gpu, u"fw_version/smc_fw_version"_s);
    if (!smc)
        return {};
    const auto bridgePath = QFileInfo(root + u"/bus/pci/devices/" + address.first(4) + u":00:00.0").canonicalFilePath();
    if (!bridgePath.startsWith(root + u"/devices/"))
        return {};
    const PolicyDirectory bridge(bridgePath);
    const auto vendor = hexAttribute<quint16>(bridge, u"vendor"_s);
    const auto device = hexAttribute<quint16>(bridge, u"device"_s);
    if (!vendor || !device)
        return {};
    const auto dmi = [&](const QString& attribute) {
        return QString::fromUtf8(readFile(root + u"/class/dmi/id/" + attribute, 256).data.trimmed());
    };
    const auto boardVendor = dmi(u"board_vendor"_s);
    const auto boardName = dmi(u"board_name"_s);
    const auto biosVersion = dmi(u"bios_version"_s);
    const telemetry::HardwareIdentity identity{
        {CpuVendor::Amd, cpu.family, cpu.modelId, cpu.stepping},
        {boardVendor, boardName, biosVersion}, smc,
        {{0x1002, 0x1636, hexAttribute<quint16>(gpu, u"subsystem_vendor"_s),
            hexAttribute<quint16>(gpu, u"subsystem_device"_s), hexAttribute<quint8>(gpu, u"revision"_s), u"amdgpu"_s,
            hexAttribute<quint32>(gpu, u"class"_s), {}, smc},
         {*vendor, *device, {}, {}, {}, {}, hexAttribute<quint32>(bridge, u"class"_s)}}};
    q0ProfileMatches = telemetry::matchesRenoirQ0Hardware(identity, address);
    const auto profile = telemetry::resolveCatalogProfiles(telemetry::applicationProfileCatalog(), identity, {});
    QSet<QString> result;
    if (!profile.assembly)
        return result;
    for (const auto& value : profile.assembly->data.value("sensors").toArray()) {
        const auto sensor = value.toObject();
        if (sensor.value("transport") == u"amdgpu_metrics"_s
            && sensor.value("semantic_qualification") == u"unconfirmed"_s)
            result.insert(sensor.value("id").toString());
    }
    return result;
}

LocalizedText semanticCaveat(Field field)
{
    switch (field) {
    case Field::CurrentUclk:
        return {context, QT_TRANSLATE_NOOP("RenoirGpuMetricsSource",
            "On SMC 55.75.0, this gpu_metrics v2.2 field was always 6 in the captured frames, including under Radeon load. Its physical meaning is unconfirmed.")};
    case Field::AverageCpuPower:
        return {context, QT_TRANSLATE_NOOP("RenoirGpuMetricsSource",
            "In the captured idle frames, VDDCR_VDD reported 0 W at 4–5 W socket power. The meaning of this zero is unconfirmed.")};
    default:
        return {};
    }
}

struct PublishedField {
    Field field;
    QStringView quantity;
    Domain domain;
    Group group;
    const char* name;
    const char* description;
};

// The edge temperature, current GFX clock and socket power already have Renoir
// hwmon presentations. Array indices are firmware slots, not Linux CPU IDs.
constexpr PublishedField published[]{
    {Field::TemperatureSoc, u"temperature", Domain::CpuSoc, Group::CpuTemperature,
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "SoC temperature"),
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Temperature of the processor’s SoC in degrees Celsius.")},
    {Field::TemperatureCore, u"temperature", Domain::CpuCoreSlot, Group::CoreTemperature,
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "CPU core temperature · slot %1"),
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Reading in degrees Celsius from this firmware temperature slot. The mapping of slots to physical cores is unknown.")},
    {Field::TemperatureL3, u"temperature", Domain::CpuCache, Group::L3Temperature,
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "L3 temperature · slot %1"),
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "L3 cache temperature in degrees Celsius for this firmware slot. Its physical location is unknown.")},
    {Field::AverageGfxActivity, u"gpu-utilization", Domain::IntegratedGpu, Group::Automatic,
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Average GFX activity"),
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Average utilization of the integrated graphics engine, as a percentage.")},
    {Field::AverageMmActivity, u"gpu-utilization", Domain::GpuVideoEngine, Group::Automatic,
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Average video-engine activity"),
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Average utilization of the video engine, as a percentage.")},
    {Field::AverageCpuPower, u"power", Domain::CpuPackage, Group::RailPower,
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "VDDCR_VDD rail power"),
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Power in watts on the processor core supply rail. The meaning of a zero reading is unverified.")},
    {Field::AverageSocPower, u"power", Domain::CpuSoc, Group::RailPower,
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "VDDCR_SOC rail power"),
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Power in watts on the processor’s SoC supply rail.")},
    {Field::AverageCorePower, u"power", Domain::CpuCoreSlot, Group::CoreSlotPower,
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "CPU core power · slot %1"),
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Power in watts for this firmware slot. The mapping of slots to physical cores is unknown.")},
    {Field::AverageGfxclk, u"frequency", Domain::IntegratedGpu, Group::Automatic,
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Average GFX clock"),
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Average clock frequency of the integrated graphics engine, in megahertz.")},
    {Field::AverageSocclk, u"frequency", Domain::CpuSoc, Group::Frequency,
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Average SoC clock"),
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Average SoC clock frequency in megahertz.")},
    {Field::AverageFclk, u"frequency", Domain::CpuFabric, Group::Frequency,
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Average fabric clock (FCLK)"),
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Average clock frequency of the Infinity Fabric interconnect, in megahertz.")},
    {Field::AverageVclk, u"frequency", Domain::GpuVideoEngine, Group::Automatic,
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Average video clock (VCLK)"),
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Average video-engine clock frequency in megahertz.")},
    {Field::CurrentSocclk, u"frequency", Domain::CpuSoc, Group::Frequency,
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "SoC clock"),
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Current SoC clock frequency in megahertz.")},
    {Field::CurrentUclk, u"frequency", Domain::MemoryController, Group::MemoryController,
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Memory controller clock (UCLK)"),
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Firmware reading for the memory controller clock. Its physical meaning on this system is unverified.")},
    {Field::CurrentFclk, u"frequency", Domain::CpuFabric, Group::Frequency,
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Current fabric clock (FCLK)"),
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Current clock frequency of the Infinity Fabric interconnect, in megahertz.")},
    {Field::CurrentVclk, u"frequency", Domain::GpuVideoEngine, Group::Automatic,
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Video clock (VCLK)"),
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Current video-engine clock frequency in megahertz.")},
    {Field::CurrentDclk, u"frequency", Domain::GpuVideoEngine, Group::Automatic,
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Video clock (DCLK)"),
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Current clock frequency of the video decoder, in megahertz.")},
    {Field::CurrentCoreclk, u"frequency", Domain::CpuCoreSlot, Group::CoreSlotClock,
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "CPU core clock · slot %1"),
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Current clock frequency in megahertz for this firmware slot. The mapping of slots to physical cores is unknown.")},
    {Field::CurrentL3clk, u"frequency", Domain::CpuCache, Group::L3CurrentClock,
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "L3 clock · slot %1"),
        QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Current L3 cache clock frequency in megahertz for this firmware slot. Its physical location is unknown.")},
};
}

RenoirGpuMetricsSource::RenoirGpuMetricsSource(QString sysRoot, QString procRoot, BootTimeReader bootTime)
    : m_sysRoot(QDir::cleanPath(sysRoot)), m_procRoot(QDir::cleanPath(procRoot)),
      m_bootTime(bootTime ? std::move(bootTime) : BootTimeReader(bootTimeNs)),
      m_kernelGuardsRuntimePm(m_sysRoot != u"/sys"
          || QVersionNumber::fromString(QSysInfo::kernelVersion()) >= QVersionNumber(6, 18))
{
}

QString RenoirGpuMetricsSource::sourceId() const { return id.toString(); }
std::chrono::milliseconds RenoirGpuMetricsSource::pollInterval() const { return 2s; }

bool RenoirGpuMetricsSource::recognizesCpu(const QString& procRoot)
{
    const auto cpus = parseProcessorInfo(readFile(procRoot + u"/cpuinfo", processorInfoLimit), true);
    return !cpus.isEmpty() && std::ranges::all_of(cpus, isRenoir);
}

QList<SensorMetadata> RenoirGpuMetricsSource::discover()
{
    m_channels.clear();
    m_stockMemory.clear();
    m_metricsCatalog.clear();
    m_q0Channels.clear();
    m_stapmChannel.reset();
    m_previousStapm.reset();
    m_q0Observation.reset();
    m_metricsObservation.reset();
    m_standardCoreTemperatures = false;
    m_q0Discovered = false;
    m_stapmDiscovered = false;
    m_catalogChanged = false;
    m_device.clear();
    m_identity.reset();
    const auto cpus = parseProcessorInfo(readFile(m_procRoot + u"/cpuinfo", processorInfoLimit), true);
    if (cpus.isEmpty() || !std::ranges::all_of(cpus, isRenoir))
        return {};

    const auto root = QFileInfo(m_sysRoot).canonicalFilePath();
    m_driver = QFileInfo(root + u"/bus/pci/drivers/amdgpu"_s).canonicalFilePath();
    if (root.isEmpty() || m_driver.isEmpty())
        return {};

    static const QRegularExpression pciAddress(u"\\A[0-9a-f]{4}:[0-9a-f]{2}:[0-9a-f]{2}\\.[0-7]\\z"_s);
    const QDir pci(root + u"/bus/pci/devices"_s);
    QString address;
    for (const auto& entry : pci.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        const auto path = entry.canonicalFilePath();
        if (!pciAddress.match(entry.fileName()).hasMatch() || !path.startsWith(root + u"/devices/"_s))
            continue;
        const PolicyDirectory device(path);
        if (!device.identity || device.read(u"vendor"_s).data.trimmed() != "0x1002"
            || device.read(u"device"_s).data.trimmed() != "0x1636"
            || !device.read(u"class"_s).data.trimmed().startsWith("0x03")
            || QFileInfo(path + u"/driver"_s).canonicalFilePath() != m_driver
            || !QFileInfo::exists(path + u"/gpu_metrics"_s)) {
            continue;
        }
        if (m_identity) {
            m_device.clear();
            m_identity.reset();
            return {}; // No unique device for this AMD CPU and kernel ABI.
        }
        m_device = path;
        m_identity = device.identity;
        address = entry.fileName();
    }
    if (!m_identity)
        return {};

    bool q0ProfileMatches = false;
    const auto unconfirmed = unconfirmedChannels(root, m_device, address, cpus, q0ProfileMatches);
    m_standardCoreTemperatures = q0ProfileMatches;
    const auto graphics = renoirGraphicsComponent(address);
    auto component = graphics;
    component.key = u"graphics/"_s + address;
    const auto processor = integratedGpuProcessor(m_sysRoot, m_procRoot, m_device);
    const auto package = processor ? std::optional{processor->package} : std::nullopt;
    QList<SensorMetadata> result;
    for (const auto& publication : published) {
        const auto info = std::ranges::find(amdGpuMetrics::fields(), publication.field, &amdGpuMetrics::FieldInfo::field);
        if (publication.field == Field::TemperatureSoc && radeonHwmonChannel(m_device, u"temp2_input"_s))
            continue; // Renoir exposes the same SoC temperature as the hwmon hotspot if provided.
        if (publication.field == Field::CurrentFclk && radeonHwmonChannel(m_device, u"freq2_input"_s))
            continue; // Renoir's hwmon memory clock reads CLOCK_FCLK.
        std::optional<SensorPlacement> placement;
        if (publication.group == Group::Automatic) {
            placement = SensorPlacement{graphics};
        } else if (processor || publication.group == Group::L3Temperature || publication.group == Group::L3CurrentClock
                   || publication.group == Group::CoreSlotPower || publication.group == Group::CoreSlotClock
                   || publication.group == Group::RailPower) {
            const auto target = publication.group == Group::MemoryController ? systemMemoryComponent()
                : processor ? processor->component : graphics;
            placement = SensorPlacement{target, publication.group};
        }
        for (int index = 0; index < info->count; ++index) {
            const auto indexed = info->count > 1;
            auto channel = info->name.toString();
            if (indexed)
                channel += u'/' + QString::number(index);
            const SensorId id{sourceId(), u"pci/"_s + address, channel, publication.quantity.toString()};
            auto unit = info->unit.toString();
            SensorMetadata metadata{id, {}, component.name, sourceId(), u"gpu_metrics/"_s + channel, unit,
                info->rawUnit.toString(), component, false,
                {context, publication.name, indexed ? QString::number(index) : QString{}}};
            metadata.pciAddress = address;
            metadata.eligibility = m_standardCoreTemperatures && publication.field == Field::TemperatureCore
                ? telemetry::RenoirQ0Profile::coreTemperatureEligibility : eligibility;
            metadata.readMethod = {u"amdgpu/gpu_metrics"_s, u"2.2/1"_s};
            metadata.detail = {context, QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "AMDGPU gpu_metrics v2.2 · firmware-reported snapshot.")};
            metadata.userDescription = {context, publication.description};
            metadata.physicalLocation = SensorPhysicalLocation{publication.domain, package, {},
                indexed ? std::optional{index} : std::nullopt};
            metadata.placement = placement;
            if (publication.group == Group::CoreSlotPower || publication.group == Group::CoreSlotClock) {
                metadata.displayOrder = index;
            }
            if (q0ProfileMatches && publication.field == Field::AverageCpuPower)
                metadata.detail = semanticCaveat(publication.field);
            else if (unconfirmed.contains(channel))
                metadata.semanticCaveat = semanticCaveat(publication.field);
            result.append(std::move(metadata));
            m_channels.append({publication.field, index, id, std::move(unit)});
        }
    }
    if (q0ProfileMatches) {
        const auto& profile = telemetry::renoirQ0Profile();
        constexpr struct {
            QStringView channel;
            Field field;
            Projection projection;
            Domain domain;
            Group group;
            const char* title;
            QStringView input;
            const char* description;
            bool standalone = false;
        } cpuMetrics[]{
            {u"temperature_core/mean", Field::TemperatureCore, Projection::SlotMean, Domain::CpuPackage,
                Group::CpuTemperature, QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Mean CPU core slot temperature"), u"temperature_core[0..7]",
                QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Mean of the eight firmware temperature slots, in degrees Celsius. The value requires a reading from every slot.")},
            {u"temperature_l3/mean", Field::TemperatureL3, Projection::SlotMean, Domain::CpuCache,
                Group::L3Temperature, QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Mean L3 slot temperature"), u"temperature_l3[0..1]",
                QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Mean temperature of both L3 firmware slots, in degrees Celsius. The value requires both readings.")},
            {u"average_core_power/mean", Field::AverageCorePower, Projection::SlotMean, Domain::CpuPackage,
                Group::CoreSlotPower, QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Mean CPU core slot power"), u"average_core_power[0..7]",
                QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Mean power of the eight firmware slots, in watts. The value requires a reading from every slot."), true},
            {u"core_soc_power", Field::AverageCpuPower, Projection::RailSum, Domain::CpuPackage,
                Group::RailPower, QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Core + SoC rail power (SMU)"),
                u"average_cpu_power + average_soc_power", QT_TRANSLATE_NOOP("RenoirGpuMetricsSource",
                    "Combined power of the processor core and SoC supply rails, in watts. The value requires usable readings from both rails.")},
            {u"current_l3clk/mean", Field::CurrentL3clk, Projection::SlotMean, Domain::CpuCache,
                Group::L3CurrentClock, QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Mean current L3 slot clock"), u"current_l3clk[0..1]",
                QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Mean of the current clock frequencies of both L3 firmware slots, in megahertz. The value requires both readings.")},
            {u"core_thermal_limit_active", Field::ThrottleStatus, Projection::CoreThermalLimit, Domain::CpuPackage,
                Group::Automatic, QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "CPU core thermal limit active (SMU)"), u"throttle_status[4]",
                QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Shows 1 when the firmware is limiting CPU cores due to temperature, and 0 when that limit is inactive.")},
            {u"cpu_prochot_active", Field::ThrottleStatus, Projection::CpuProchot, Domain::CpuPackage,
                Group::Automatic, QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "CPU thermal throttling (PROCHOT)"), u"throttle_status[9]",
                QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Shows 1 when AMDGPU reports CPU PROCHOT throttling, 0 when inactive, and a dash when no fresh status is available.")},
        };
        for (const auto& mapping : profile.cpuDerivedMappings) {
            const auto metric = std::ranges::find(cpuMetrics, mapping.channel, [](const auto& entry) { return entry.channel; });
            if (metric == std::end(cpuMetrics))
                continue;
            const auto field = std::ranges::find(amdGpuMetrics::fields(), metric->field, &amdGpuMetrics::FieldInfo::field);
            const auto unit = field->unit.toString();
            const auto sensor = *telemetry::mappedSensorId(mapping);
            const auto& target = processor ? processor->component : graphics;
            SensorMetadata metadata{sensor, {}, target.name, sourceId(), u"gpu_metrics/"_s + metric->input, unit, {},
                graphics, false, {context, metric->title}};
            metadata.pciAddress = address;
            metadata.userDescription = {context, metric->description};
            metadata.eligibility = eligibility;
            metadata.readMethod = {u"amdgpu/gpu_metrics/renoir-derived"_s, u"2.2/1"_s};
            metadata.physicalLocation = SensorPhysicalLocation{metric->domain, package};
            metadata.placement = SensorPlacement{target, metric->group, metric->standalone};
            const bool throttleFlag = metric->field == Field::ThrottleStatus;
            metadata.trackStatistics = !throttleFlag;
            if (throttleFlag)
                metadata.decimalPlaces = 0;
            if (metric->projection == Projection::CoreThermalLimit) {
                metadata.detail = {context, QT_TRANSLATE_NOOP("RenoirGpuMetricsSource",
                    "Renoir SMU THM_CORE: 1 is active, 0 is inactive. Hardware Thermal Control (HTC) has a separate status.")};
            } else if (metric->projection == Projection::RailSum) {
                metadata.detail = {context, QT_TRANSLATE_NOOP("RenoirGpuMetricsSource",
                    "Sum of VDDCR_VDD and VDDCR_SOC from one SMU snapshot. A zero VDDCR_VDD word leaves the sum unavailable.")};
            } else if (metric->projection == Projection::SlotMean) {
                metadata.detail = {context, QT_TRANSLATE_NOOP("RenoirGpuMetricsSource",
                    "Arithmetic mean of all firmware slots from one SMU snapshot.")};
            }
            m_channels.append({metric->field, 0, sensor, unit, metric->projection});
            result.append(std::move(metadata));
        }
        constexpr struct {
            QStringView channel;
            const char* title;
            const char* description;
        } names[]{
            {u"indep_throttle_status", QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Throttling active"),
                QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Shows 1 when the firmware reports an active reason for throttling, and 0 when it reports none.")},
            {u"mem_info_vram_total", QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Total VRAM"),
                QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Graphics memory capacity available to Radeon.")},
            {u"mem_info_vram_used", QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Used VRAM"),
                QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Graphics memory currently allocated by Radeon.")},
            {u"mem_info_gtt_total", QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Total GTT memory"),
                QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Capacity of the system memory region that Radeon can use for graphics buffers.")},
            {u"mem_info_gtt_used", QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Used GTT memory"),
                QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "System memory that Radeon currently uses for graphics buffers in this region.")},
        };
        for (const auto& mapping : profile.stockMappings) {
            const bool memory = mapping.unit == telemetry::Unit::Bytes;
            if (memory && !QFileInfo::exists(m_device + u'/' + mapping.channel))
                continue;
            const auto name = std::ranges::find(names, mapping.channel, [](const auto& entry) { return entry.channel; });
            if (name == std::end(names))
                continue;
            const auto sensor = *telemetry::mappedSensorId(mapping);
            const auto unit = memory ? u"B"_s : QString{};
            SensorMetadata metadata{sensor, {}, graphics.name, sourceId(),
                memory ? sensor.channel : u"gpu_metrics/"_s + sensor.channel, unit, unit, graphics,
                false, {context, name->title}};
            metadata.detail = memory
                ? LocalizedText{context, QT_TRANSLATE_NOOP("RenoirGpuMetricsSource",
                    "Bytes accounted by the AMDGPU memory manager for this PCI device.")}
                : LocalizedText{context, QT_TRANSLATE_NOOP("RenoirGpuMetricsSource",
                    "AMDGPU gpu_metrics reports at least one known active throttling flag (1) or none (0).")};
            metadata.pciAddress = address;
            metadata.userDescription = {context, name->description};
            metadata.eligibility = eligibility;
            metadata.readMethod = memory ? SensorReadMethod{u"amdgpu/sysfs-memory"_s, u"1"_s}
                                         : SensorReadMethod{u"amdgpu/gpu_metrics/renoir-derived"_s, u"2.2/1"_s};
            metadata.physicalLocation = SensorPhysicalLocation{Domain::IntegratedGpu, package};
            metadata.placement = SensorPlacement{graphics};
            if (memory)
                m_stockMemory.append(sensor);
            else {
                metadata.decimalPlaces = 0;
                metadata.trackStatistics = false;
                m_channels.append({Field::IndependentThrottleStatus, 0, sensor, unit});
            }
            result.append(std::move(metadata));
        }
        for (const auto& mapping : profile.tdcMappings) {
            const bool vdd = mapping.sensor.scope == telemetry::Scope::CorePlane;
            const auto id = *telemetry::mappedSensorId(mapping.sensor);
            const auto name = vdd ? QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "VDD TDC")
                                  : QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "SoC TDC");
            const auto& target = processor ? processor->component : graphics;
            SensorMetadata metadata{id, {}, target.name, u"AMDGPU q0"_s, id.channel, u"A"_s, u"mA"_s,
                target, false, {context, name}};
            metadata.detail = {context, QT_TRANSLATE_NOOP("RenoirGpuMetricsSource",
                "Source: AMDGPU q0 · experimental TDC current, measurement window unknown.")};
            metadata.userDescription = {context, vdd
                ? QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Firmware-reported TDC current on the processor core supply rail, in amperes.")
                : QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Firmware-reported TDC current on the SoC supply rail, in amperes.")};
            metadata.pciAddress = address;
            metadata.decimalPlaces = 3;
            metadata.eligibility = {mapping.qualification, true, telemetry::Qualification::Confirmed};
            metadata.readMethod = {u"amdgpu/renoir-q0/tdc"_s, u"1"_s};
            metadata.physicalLocation = SensorPhysicalLocation{vdd ? Domain::CpuPackage : Domain::CpuSoc, package};
            metadata.placement = SensorPlacement{target, Group::RailPower};
            m_q0Channels.append(std::move(metadata));
        }
        const auto& target = processor ? processor->component : graphics;
        m_stapmChannel = SensorMetadata{*telemetry::mappedSensorId(profile.stapmMapping), {}, target.name,
            u"AMDGPU q0"_s, u"renoir_stapm_snapshot/StapmCurrentLimit"_s, u"W"_s, u"W"_s, target, false,
            {context, QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Skin temperature-aware power limit (STAPM)")}};
        m_stapmChannel->detail = {context, QT_TRANSLATE_NOOP("RenoirGpuMetricsSource",
            "Source: AMDGPU q0 · firmware-reported active STAPM limit. Zero and 65535 are unqualified.")};
        m_stapmChannel->userDescription = {context, QT_TRANSLATE_NOOP("RenoirGpuMetricsSource",
            "Current power limit in watts set by the firmware based on the laptop’s surface temperature. The limit factors into power sharing between the processor and discrete graphics.")};
        m_stapmChannel->pciAddress = address;
        m_stapmChannel->decimalPlaces = 0;
        m_stapmChannel->eligibility = eligibility;
        m_stapmChannel->readMethod = {u"amdgpu/renoir-q0/stapm"_s, u"1"_s};
        m_stapmChannel->physicalLocation = SensorPhysicalLocation{Domain::CpuPackage, package};
        m_stapmChannel->placement = SensorPlacement{target, Group::Power};
    }
    m_metricsCatalog = result;
    return result;
}

QList<SensorSample> RenoirGpuMetricsSource::read()
{
    return readForMode(true);
}

QList<SensorSample> RenoirGpuMetricsSource::readForMode(bool experimentalEnabled)
{
    m_q0Observation.reset();
    if (!experimentalEnabled && !m_standardCoreTemperatures) {
        m_metricsObservation.reset();
        return {};
    }
    std::optional<quint64> publicClock;
    auto result = readMetrics(publicClock);
    if (!experimentalEnabled)
        return result;
    if (!m_stockMemory.isEmpty())
        result.append(readStockMemory());
    if (!m_q0Channels.isEmpty())
        result.append(readQ0(publicClock));
    return result;
}

std::optional<QList<SensorMetadata>> RenoirGpuMetricsSource::takeUpdatedCatalog()
{
    if (!std::exchange(m_catalogChanged, false))
        return std::nullopt;
    auto catalog = m_metricsCatalog;
    if (m_q0Discovered)
        catalog.append(m_q0Channels);
    if (m_stapmDiscovered)
        catalog.append(*m_stapmChannel);
    return catalog;
}

std::optional<telemetry::SourceObservation> RenoirGpuMetricsSource::telemetryObservation() const
{
    if (!m_q0Observation && !m_metricsObservation)
        return std::nullopt;
    return telemetry::SourceObservation{.domains = {}, .renoirQ0 = m_q0Observation,
        .renoirMetrics = m_metricsObservation};
}

QList<SensorSample> RenoirGpuMetricsSource::readQ0(std::optional<quint64> publicClock)
{
    using enum telemetry::RenoirQ0State;
    const PolicyDirectory device(m_device);
    const auto stillBound = [&] {
        return device.identity == m_identity
            && QFileInfo(m_device + u"/driver"_s).canonicalFilePath() == m_driver;
    };
    const auto read = [&]() -> telemetry::RenoirQ0Observation {
        if (!stillBound())
            return m_q0.invalidate(IdentityChanged);
        const auto input = device.read(telemetry::renoirTdcSnapshotAttribute.toString(), 256);
        if (m_resume.resumed(m_sysRoot))
            m_q0.requireNewGeneration();
        if (!stillBound())
            return m_q0.invalidate(IdentityChanged);
        if (const auto failure = snapshotReadError(input))
            return m_q0.invalidate(*failure);
        const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch());
        return m_q0.inspect(input.data, static_cast<quint64>(now.count()), publicClock);
    };
    m_q0Observation = read();
    if (m_q0Observation->state == Fresh || m_q0Observation->state == Duplicate) {
        const auto input = device.read(telemetry::renoirStapmSnapshotAttribute.toString(), 256);
        if (!stillBound()) {
            m_q0Observation = m_q0.invalidate(IdentityChanged);
        } else if (const auto failure = snapshotReadError(input)) {
            m_q0Observation->stapm = telemetry::RenoirStapmObservation{*failure};
        } else {
            m_q0Observation->stapm = telemetry::inspectRenoirStapm(input.data, *m_q0Observation->snapshot);
        }
    }
    const auto state = m_q0Observation->state;
    if (state == EndpointAbsent || state == IdentityChanged) {
        if (std::exchange(m_q0Discovered, false))
            m_catalogChanged = true;
        if (std::exchange(m_stapmDiscovered, false))
            m_catalogChanged = true;
        m_previousStapm.reset();
        return {};
    }
    if (state == WaitingForFresh || (!m_q0Discovered && state != Fresh))
        return {};

    if (!m_q0Discovered) {
        m_q0Discovered = true;
        m_catalogChanged = true;
    }

    QList<SensorSample> result;
    const auto& frame = m_q0Observation->snapshot;
    if (state != Duplicate) {
        for (const auto& channel : m_q0Channels) {
            std::optional<double> value;
            if (state == Fresh) {
                const auto raw = channel.physicalLocation->domain == Domain::CpuPackage ? frame->vddTdc : frame->socTdc;
                value = raw * telemetry::RenoirQ0Profile::amperesPerWord;
            }
            result.append({channel.id, snapshotReading(state, channel.unit, frame, value)});
        }
    }

    auto& stapm = m_q0Observation->stapm;
    if (stapm && stapm->state == Fresh && state == Duplicate) {
        stapm->state = !m_previousStapm ? WaitingForFresh
            : stapm->words == m_previousStapm ? Duplicate : Invalid;
    }
    const auto stapmState = stapm ? stapm->state : state;
    if (stapmState == Fresh) {
        m_previousStapm = stapm->words;
        if (!std::exchange(m_stapmDiscovered, true))
            m_catalogChanged = true;
    } else if (stapmState != Duplicate) {
        m_previousStapm.reset();
        if (stapmState == EndpointAbsent && std::exchange(m_stapmDiscovered, false))
            m_catalogChanged = true;
    }
    if (m_stapmDiscovered && stapmState != Duplicate) {
        const auto value = stapmState == Fresh ? stapm->words->currentWatts() : std::nullopt;
        result.append({m_stapmChannel->id, snapshotReading(stapmState, m_stapmChannel->unit, frame, value)});
    }
    return result;
}

QList<SensorSample> RenoirGpuMetricsSource::readStockMemory() const
{
    const PolicyDirectory device(m_device);
    const auto stillBound = [&] {
        return device.identity == m_identity
            && QFileInfo(m_device + u"/driver"_s).canonicalFilePath() == m_driver;
    };
    QList<SensorSample> result;
    for (const auto& id : m_stockMemory) {
        SensorReading reading{std::nullopt, u"B"_s, {}, SensorStatus::Unavailable};
        if (!stillBound()) {
            reading.availabilityReason = AvailabilityReason::IdentityUnverified;
        } else {
            const auto input = device.read(id.channel, 32);
            const auto bytes = sysfsInput::unsignedNumber<quint64>(input.data);
            if (!stillBound()) {
                reading.availabilityReason = AvailabilityReason::IdentityUnverified;
            } else if (input.status == SensorStatus::Fresh && bytes) {
                reading.raw = MemoryBytes{*bytes};
                reading.receivedAt = QDateTime::currentDateTimeUtc();
                reading.status = SensorStatus::Fresh;
            } else if (input.errorNumber == EACCES || input.errorNumber == EPERM) {
                reading.availabilityReason = AvailabilityReason::AccessDenied;
            } else {
                reading.availabilityReason = input.status == SensorStatus::Fresh ? AvailabilityReason::InvalidSample
                    : input.status == SensorStatus::Unavailable ? AvailabilityReason::InterfaceUnavailable
                    : AvailabilityReason::ReadError;
            }
        }
        result.append({id, std::move(reading)});
    }
    return result;
}

QList<SensorSample> RenoirGpuMetricsSource::readMetrics(std::optional<quint64>& publicClock)
{
    m_metricsObservation.reset();
    if (m_channels.isEmpty())
        return {};

    const auto unavailable = [&](AvailabilityReason reason, SensorStatus status = SensorStatus::Unavailable) {
        QList<SensorSample> result;
        result.reserve(m_channels.size());
        for (const auto& channel : m_channels) {
            SensorReading reading{std::nullopt, channel.unit, {}, status};
            reading.availabilityReason = reason;
            result.append({channel.id, std::move(reading)});
        }
        return result;
    };
    const PolicyDirectory device(m_device);
    const auto stillBound = [&] {
        return QFileInfo(m_device + u"/driver"_s).canonicalFilePath() == m_driver;
    };
    if (device.identity != m_identity || !stillBound())
        return unavailable(AvailabilityReason::NotApplicable);

    const auto active = [&] { return device.read(u"power/runtime_status"_s, 32).data.trimmed() == "active"; };
    if (!active() || (!m_kernelGuardsRuntimePm && device.read(u"power/control"_s, 16).data.trimmed() != "on"))
        return unavailable(AvailabilityReason::GpuRuntimeInactive);
    if (m_resume.resumed(m_sysRoot))
        m_q0.requireNewGeneration();
    const auto before = m_bootTime();
    if (!before)
        return unavailable(AvailabilityReason::InvalidSample, SensorStatus::Error);
    const auto input = device.read(u"gpu_metrics"_s, 4096);
    const auto after = m_bootTime();
    const auto steadyNow = std::chrono::steady_clock::now();
    const auto wallNow = QDateTime::currentDateTimeUtc();
    const bool resumed = m_resume.resumed(m_sysRoot);
    if (resumed)
        m_q0.requireNewGeneration();
    if (!after || *after < *before || !stillBound())
        return unavailable(AvailabilityReason::Stale, SensorStatus::Stale);
    if (input.status != SensorStatus::Fresh) {
        if (!active())
            return unavailable(AvailabilityReason::GpuRuntimeInactive);
        if (input.errorNumber == EACCES || input.errorNumber == EPERM)
            return unavailable(AvailabilityReason::AccessDenied);
        return unavailable(input.status == SensorStatus::Unavailable ? AvailabilityReason::NotApplicable
            : AvailabilityReason::ReadError, input.status);
    }
    const auto metrics = amdGpuMetrics::decode(input.data);
    if (metrics.status != amdGpuMetrics::Status::Valid)
        return unavailable(metrics.status == amdGpuMetrics::Status::UnsupportedFormat ? AvailabilityReason::UnsupportedAbi
            : AvailabilityReason::InvalidSample, SensorStatus::Error);

    // Renoir's driver timestamps every refreshed snapshot with CLOCK_BOOTTIME.
    // Its absolute epoch differs from steady_clock once the system has slept.
    const auto stamp = metrics.boottimeNs();
    if (stamp && *stamp <= *after)
        publicClock = stamp;
    if (resumed || !stamp || *stamp < *before || *stamp > *after || (m_lastClock && *stamp <= *m_lastClock)
        || *after - *stamp > 2'000'000'000ULL) {
        return unavailable(AvailabilityReason::Stale, SensorStatus::Stale);
    }
    m_lastClock = stamp;
    const auto age = std::chrono::nanoseconds(*after - *stamp);
    const auto sampledAt = steadyNow - age;
    const auto wall = wallNow.addMSecs(-std::chrono::duration_cast<std::chrono::milliseconds>(age).count());
    const auto monoNs = std::chrono::duration_cast<std::chrono::nanoseconds>(sampledAt.time_since_epoch()).count();
    m_metricsObservation = telemetry::RenoirMetricsObservation{*stamp, static_cast<quint64>(monoNs), wall, input.data};
    QList<SensorSample> result;
    result.reserve(m_channels.size());
    for (const auto& channel : m_channels) {
        std::optional<double> value;
        switch (channel.projection) {
        case Projection::Value:
            value = metrics.value(channel.field, channel.index);
            break;
        case Projection::SlotMean:
            value = metrics.slotMean(channel.field);
            break;
        case Projection::RailSum: {
            const auto vdd = metrics.value(Field::AverageCpuPower);
            const auto soc = metrics.value(Field::AverageSocPower);
            if (vdd && *vdd > 0 && soc)
                value = *vdd + *soc;
            break;
        }
        case Projection::CoreThermalLimit:
        case Projection::CpuProchot: {
            using enum amdGpuMetrics::ThrottleReason;
            const auto reason = channel.projection == Projection::CpuProchot ? CpuProchot : CoreTemperature;
            if (const auto active = metrics.throttleActive(reason))
                value = *active ? 1.0 : 0.0;
            break;
        }
        }
        if (channel.field == Field::IndependentThrottleStatus) {
            if (const auto throttlers = metrics.activeThrottlers())
                value = throttlers->isEmpty() ? 0.0 : 1.0;
        }
        SensorReading reading{value, channel.unit, value ? wall : QDateTime{},
            value ? SensorStatus::Fresh : SensorStatus::Unavailable, false, value ? std::optional{sampledAt} : std::nullopt};
        reading.availabilityReason = value ? AvailabilityReason::Unknown : AvailabilityReason::FieldMissing;
        reading.discardValueWhenStale = channel.projection == Projection::CpuProchot;
        result.append({channel.id, std::move(reading)});
    }
    return result;
}
}
