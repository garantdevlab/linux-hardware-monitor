#include "sensors/SmuCoreTemperatureSource.h"

#include "sensors/HardwareComponentDiscovery.h"
#include "sensors/HardwareProfileRegistry.h"
#include "sensors/RaplDiscovery.h"
#include "sensors/SysfsInput.h"

#include <algorithm>
#include <limits>

namespace lhm {
namespace {
using namespace std::chrono_literals;
using namespace Qt::StringLiterals;
using telemetry::MappingBinding;
using telemetry::MappingCalculation;
using telemetry::PayloadFieldKey;
using telemetry::PmSensorChannel;

constexpr char context[] = "SmuCoreTemperatureSource";
constexpr auto activeLimit = QT_TRANSLATE_NOOP("CpuPresentation", "Active limit reported by the processor for the current profile.");
constexpr auto limitUsage = QT_TRANSLATE_NOOP("CpuPresentation", "Current reading as a percentage of the active limit.");

struct Presentation {
    PayloadFieldKey field;
    const char* label;
    const char* description;
    int order;
    MappingCalculation calculation = MappingCalculation::None;
    bool trackStatistics = true;
};

using enum PayloadFieldKey;
constexpr Presentation presentation[]{
    {PptLimit, QT_TRANSLATE_NOOP("SmuCoreTemperatureSource", "CPU PPT limit"),
        activeLimit, 4, MappingCalculation::None, false},
    {TdcLimit, QT_TRANSLATE_NOOP("SmuCoreTemperatureSource", "CPU TDC limit"),
        activeLimit, 5, MappingCalculation::None, false},
    {EdcLimit, QT_TRANSLATE_NOOP("SmuCoreTemperatureSource", "CPU EDC limit"),
        activeLimit, 6, MappingCalculation::None, false},
    {Ppt, QT_TRANSLATE_NOOP("SmuCoreTemperatureSource", "CPU PPT"),
        QT_TRANSLATE_NOOP("CpuPresentation", "Power counted by the SMU against the socket power budget."), 7},
    {Tdc, QT_TRANSLATE_NOOP("SmuCoreTemperatureSource", "CPU TDC"),
        QT_TRANSLATE_NOOP("CpuPresentation", "Sustained current of the CPU power rail."), 8},
    {Tdc, QT_TRANSLATE_NOOP("SmuCoreTemperatureSource", "CPU EDC estimate"),
        QT_TRANSLATE_NOOP("CpuPresentation", "Estimated from TDC and mean C0 residency across the physical cores."),
        9, MappingCalculation::EstimatedEdc},
    {Ppt, QT_TRANSLATE_NOOP("SmuCoreTemperatureSource", "PPT, % of limit"),
        QT_TRANSLATE_NOOP("CpuPresentation", "Power counted by the SMU as a percentage of the active socket power limit."),
        10, MappingCalculation::PercentOfLimit},
    {Tdc, QT_TRANSLATE_NOOP("SmuCoreTemperatureSource", "TDC limit usage"),
        limitUsage, 11, MappingCalculation::PercentOfLimit},
    {Tdc, QT_TRANSLATE_NOOP("SmuCoreTemperatureSource", "EDC limit usage"),
        QT_TRANSLATE_NOOP("CpuPresentation", "Estimated peak current as a percentage of the active EDC limit."),
        12, MappingCalculation::EstimatedEdcPercent},
    {ThermalLimit, QT_TRANSLATE_NOOP("SmuCoreTemperatureSource", "CPU thermal limit"),
        QT_TRANSLATE_NOOP("CpuPresentation", "Active temperature limit reported by the processor."),
        std::numeric_limits<int>::max()},
    {CpuRailCurrent, QT_TRANSLATE_NOOP("SmuCoreTemperatureSource", "CPU rail current (SMU)"),
        QT_TRANSLATE_NOOP("CpuPresentation", "CPU power rail current from SMU telemetry."), 0},
    {CpuRailPower, QT_TRANSLATE_NOOP("SmuCoreTemperatureSource", "CPU rail power (SMU)"),
        QT_TRANSLATE_NOOP("CpuPresentation", "Power consumed on the CPU power rail."), 1},
    {SocRailCurrent, QT_TRANSLATE_NOOP("SmuCoreTemperatureSource", "SoC rail current (SMU)"),
        QT_TRANSLATE_NOOP("CpuPresentation", "SoC power rail current from SMU telemetry."), 2},
    {SocRailPower, QT_TRANSLATE_NOOP("SmuCoreTemperatureSource", "SoC rail power (SMU)"),
        QT_TRANSLATE_NOOP("CpuPresentation", "Power consumed on the SoC power rail."), 3},
    {SocRailVoltage, QT_TRANSLATE_NOOP("SmuCoreTemperatureSource", "SoC rail voltage (SMU)"),
        QT_TRANSLATE_NOOP("CpuPresentation", "SoC power rail voltage reported by the SMU PM table."), 4},
    {FabricClock, QT_TRANSLATE_NOOP("SmuCoreTemperatureSource", "Infinity Fabric clock (FCLK)"),
        QT_TRANSLATE_NOOP("CpuPresentation", "Infinity Fabric clock in MHz as reported by the SMU."), 4},
    {MemoryControllerClock, QT_TRANSLATE_NOOP("SmuCoreTemperatureSource", "Memory controller clock (UCLK)"),
        QT_TRANSLATE_NOOP("CpuPresentation", "Memory controller clock in MHz as reported by the SMU."), 5},
    {GlobalLimit, QT_TRANSLATE_NOOP("SmuCoreTemperatureSource", "PPT-related CPU frequency (SMU)"),
        QT_TRANSLATE_NOOP("CpuPresentation", "CPU frequency associated with PPT in the SMU PM table."), 6},
    {DramRead, QT_TRANSLATE_NOOP("SmuCoreTemperatureSource", "DRAM read bandwidth"),
        QT_TRANSLATE_NOOP("CpuPresentation", "Rate of data reads from DRAM reported by the SMU."), 7},
    {DramWrite, QT_TRANSLATE_NOOP("SmuCoreTemperatureSource", "DRAM write bandwidth"),
        QT_TRANSLATE_NOOP("CpuPresentation", "Rate of data writes to DRAM reported by the SMU."), 8},
    {AverageActiveCores, QT_TRANSLATE_NOOP("SmuCoreTemperatureSource", "Average active core count"),
        QT_TRANSLATE_NOOP("CpuPresentation", "Average number of physical cores in the active C0 state over the SMU sampling window."), 9},
    {L3Clock, QT_TRANSLATE_NOOP("SmuCoreTemperatureSource", "L3 effective clock (CCD %1)"),
        QT_TRANSLATE_NOOP("CpuPresentation", "Effective clock of the L3 cache on this CCD."), 10},
    {L3Temperature, QT_TRANSLATE_NOOP("SmuCoreTemperatureSource", "L3 temperature (CCD %1)"),
        QT_TRANSLATE_NOOP("CpuPresentation", "Temperature of the L3 cache on this CCD."), 12},
};

QString firmwareText(const QString& sysRoot, QStringView attribute)
{
    const auto value = sysfsInput::readFile(sysRoot + u"/class/dmi/id/" + attribute, 256);
    return value.status == SensorStatus::Fresh ? QString::fromLatin1(value.data.trimmed()) : QString{};
}

AvailabilityReason failureReason(const smu::PmFrame& frame)
{
    if (frame.formatStatus == smu::pm::Status::AmbiguousFormat)
        return AvailabilityReason::AmbiguousPmFormat;
    if (frame.formatStatus == smu::pm::Status::SizeMismatch)
        return AvailabilityReason::InvalidSample;
    const QLatin1StringView code(frame.failure);
    if (frame.formatStatus == smu::pm::Status::UnknownFormat || code == "unsupported_pm_id"_L1)
        return AvailabilityReason::UnknownPmFormat;
    if (code == "frame_expired"_L1)
        return AvailabilityReason::Stale;
    if (code == "frame_access_denied"_L1)
        return AvailabilityReason::AccessDenied;
    return AvailabilityReason::Unknown;
}

void describeScalar(SensorMetadata& metadata, const PmSensorChannel& channel)
{
    const auto& mapping = *channel.mapping;
    if (mapping.calculation == MappingCalculation::FchRefClock) {
        metadata.localizedName = {context, QT_TRANSLATE_NOOP("SmuCoreTemperatureSource", "CPU base clock (BCLK)")};
        metadata.originalName = u"FCH ACPI MMIO"_s;
        metadata.detail = {{}, "FCH ACPI MMIO"};
        metadata.userDescription = {"CpuPresentation", QT_TRANSLATE_NOOP("CpuPresentation",
            "Configured processor reference clock read from FCH registers.")};
        metadata.displayOrder = 0;
        metadata.decimalPlaces = 2;
        metadata.placement = SensorPlacement{*metadata.physicalComponent, SensorDisplayGroup::Frequency, true};
        return;
    }

    const auto primary = mapping.inputs.front();
    const auto entry = std::ranges::find_if(presentation, [&](const Presentation& candidate) {
        return candidate.field == primary && candidate.calculation == mapping.calculation;
    });
    if (entry == std::end(presentation))
        return;
    metadata.localizedName = {context, entry->label};
    metadata.userDescription = {"CpuPresentation", entry->description};
    metadata.displayOrder = entry->order;
    metadata.decimalPlaces = primary == ThermalLimit ? 1 : 2;
    metadata.trackStatistics = entry->trackStatistics;
    if (primary == FabricClock || primary == GlobalLimit) {
        metadata.placement = SensorPlacement{*metadata.physicalComponent, SensorDisplayGroup::Frequency};
    } else if (primary == MemoryControllerClock) {
        metadata.placement = SensorPlacement{systemMemoryComponent(), SensorDisplayGroup::MemoryController};
    } else if (primary == ThermalLimit) {
        metadata.placement = SensorPlacement{*metadata.physicalComponent, SensorDisplayGroup::CpuTemperature};
    } else if (metadata.id.channel.startsWith(u"rail/") || metadata.id.channel.startsWith(u"limit/")) {
        metadata.placement = SensorPlacement{*metadata.physicalComponent, SensorDisplayGroup::RailPower};
    }
    if (primary == SocRailVoltage)
        metadata.physicalLocation = SensorPhysicalLocation{SensorPhysicalDomain::CpuSoc, 0};
    if (primary == L3Clock || primary == L3Temperature) {
        const auto ccd = static_cast<int>(mapping.fieldIndex) + 1;
        metadata.localizedName.argument = QString::number(ccd);
        metadata.displayOrder = entry->order + ccd - 1;
        if (primary == L3Clock)
            metadata.cpuLocation = CpuSensorLocation{CpuSensorLocation::Ccd, ccd, 0};
    }
}
}

SmuCoreTemperatureSource::SmuCoreTemperatureSource(DiscoveryMode discoveryMode)
    : SmuCoreTemperatureSource(smu::PmFrameReader::DefaultPath.toString(),
                               QStringLiteral("/sys"), QStringLiteral("/proc"), discoveryMode)
{
}

SmuCoreTemperatureSource::SmuCoreTemperatureSource(QString framePath, QString sysRoot, QString procRoot,
                                                   DiscoveryMode discoveryMode)
    : m_sysRoot(std::move(sysRoot)), m_procRoot(std::move(procRoot)),
      m_frameReader(std::move(framePath), m_sysRoot, m_procRoot),
      m_catalogVisible(discoveryMode == DiscoveryMode::Immediate)
{
}

QString SmuCoreTemperatureSource::sourceId() const { return Id.toString(); }

std::chrono::milliseconds SmuCoreTemperatureSource::pollInterval() const { return 1s; }

telemetry::BoardFirmware SmuCoreTemperatureSource::firmware() const
{
    return {m_firmware[0], m_firmware[1], m_firmware[2]};
}

QList<SensorMetadata> SmuCoreTemperatureSource::discover()
{
    using namespace telemetry;
    m_catalogUpdated = false;
    m_observation.reset();
    m_platform = observedPlatform(readCpuPlatformSnapshot(m_sysRoot, m_procRoot));
    m_firmware = {firmwareText(m_sysRoot, u"board_vendor"), firmwareText(m_sysRoot, u"board_name"),
                  firmwareText(m_sysRoot, u"bios_version")};
    const auto transport = resolveTransportProfile(m_platform, Abi::RsmuFrameV1, firmware());
    if (!transport.profile) {
        m_payload = nullptr;
        m_channels.clear();
        return {};
    }

    // The qualified service describes both publication ABIs with the same layout
    // and channel mappings. An expected layout can describe an immediate catalog.
    const auto& expected = *transport.assembly->payload;
    const auto payload = resolvePayloadProfile(m_platform, transport.profile->abi, firmware(),
        {expected.schema, expected.formatRevision, expected.payloadBytes});
    m_payload = payload.profile;
    if (!m_payload) {
        m_channels.clear();
        return {};
    }
    m_channels = pmSensorChannels(payload, transport);
    const auto rail = std::ranges::find_if(m_channels, [](const auto& channel) {
        const auto fields = channel.mapping->inputs;
        return !fields.empty() && fields.front() == CpuRailCurrent;
    });
    const auto fch = std::ranges::find_if(m_channels, [](const auto& channel) {
        return channel.mapping->calculation == MappingCalculation::FchRefClock;
    });
    if (fch != m_channels.end() && rail < fch)
        std::rotate(rail, fch, std::next(fch));

    if (!m_catalogVisible || m_channels.isEmpty())
        return {};
    discoverComponent();
    return catalog();
}

LocalizedText SmuCoreTemperatureSource::diagnostic() const
{
    if (m_platform.vendor == CpuVendor::Amd && m_channels.isEmpty())
        return {context, QT_TRANSLATE_NOOP("SmuCoreTemperatureSource", "No qualified SMU PM Table transport on this platform.")};
    return {};
}

void SmuCoreTemperatureSource::discoverComponent()
{
    const SensorComponent fallback{m_channels.first().id.component, {}, SensorComponentKind::Processor, false,
        QStringLiteral("system-telemetry"),
        {"SystemTelemetrySource", QT_TRANSLATE_NOOP("SystemTelemetrySource", "CPU package %1"), QStringLiteral("0")}};
    m_component = rapl::discoverTopology(m_sysRoot, m_procRoot).packages.value(0, fallback);
}

QList<SensorMetadata> SmuCoreTemperatureSource::catalog() const
{
    const auto name = u"SMU PM Table 0x%1"_s.arg(std::get<telemetry::AmdPmTableId>(m_payload->schema).id, 8, 16, u'0');
    const auto* effectiveClock = telemetry::payloadField(*m_payload, CoreEffectiveClock);
    QList<SensorMetadata> result;
    result.reserve(m_channels.size());
    for (const auto& channel : m_channels) {
        const auto unit = telemetry::pmSensorUnitSymbol(channel.unit);
        SensorMetadata metadata{channel.id, {}, m_component.name, sourceId(), name, unit, unit, m_component};
        metadata.eligibility = channel.eligibility;
        metadata.readMethod = {u"rsmu-pm/%1"_s.arg(std::get<telemetry::AmdPmTableId>(m_payload->schema).id, 8, 16, u'0'),
                               QString::number(m_payload->formatRevision)};

        switch (channel.mapping->binding) {
        case MappingBinding::Scalar:
            describeScalar(metadata, channel);
            break;
        case MappingBinding::SmuSlot: {
            const auto slot = static_cast<std::size_t>(*channel.index);
            const int order = m_mapping[slot].value_or(*channel.index);
            const auto* label = m_mapping[slot]
                ? QT_TRANSLATE_NOOP("SmuCoreTemperatureSource", "Core %1 temperature")
                : QT_TRANSLATE_NOOP("SmuCoreTemperatureSource", "Core temperature (SMU slot %1)");
            metadata.originalName = u"%1 · slot %2"_s.arg(name, QString::number(slot));
            metadata.localizedName = {context, label, QString::number(order)};
            metadata.displayOrder = order;
            if (m_mapping[slot])
                metadata.cpuLocation = CpuSensorLocation{CpuSensorLocation::Core, *m_mapping[slot], 0};
            break;
        }
        case MappingBinding::PhysicalCore: {
            const int core = *channel.index;
            if (effectiveClock)
                metadata.originalName = u"%1 · p[%2]"_s.arg(name, QString::number(effectiveClock->firstWord + core));
            metadata.localizedName = {context, QT_TRANSLATE_NOOP("SmuCoreTemperatureSource", "Core %1 effective frequency"),
                QString::number(core)};
            metadata.displayOrder = core;
            metadata.decimalPlaces = 2;
            metadata.cpuLocation = CpuSensorLocation{CpuSensorLocation::Core, core, 0};
            metadata.userDescription = {"CpuPresentation", QT_TRANSLATE_NOOP("CpuPresentation",
                "SMU frequency for this physical core over the full sampling interval, including idle time.")};
            break;
        }
        }
        result.append(std::move(metadata));
    }
    return result;
}

std::optional<QList<SensorMetadata>> SmuCoreTemperatureSource::takeUpdatedCatalog()
{
    return std::exchange(m_catalogUpdated, false) ? std::optional{catalog()} : std::nullopt;
}

std::optional<telemetry::SourceObservation> SmuCoreTemperatureSource::telemetryObservation() const
{
    // A completed read without evidence must clear the previous frame's metadata.
    return telemetry::SourceObservation{.domains = {}, .rsmu = m_observation, .queries = m_queryObservations};
}

void SmuCoreTemperatureSource::setMapping(const CoreMapping& mapping)
{
    if (m_mapping != mapping) {
        m_mapping = mapping;
        m_catalogUpdated = true;
    }
}

QList<SensorSample> SmuCoreTemperatureSource::failed(SensorStatus status, const char* detail,
                                                  AvailabilityReason reason) const
{
    if (!m_catalogVisible) {
        return {};
    }
    QList<SensorSample> result;
    result.reserve(m_channels.size());
    SensorReading reading;
    reading.status = status;
    reading.detail = {context, detail};
    reading.availabilityReason = reason;
    for (const auto& channel : m_channels) {
        reading.unit = telemetry::pmSensorUnitSymbol(channel.unit);
        result.append({channel.id, reading});
    }
    return result;
}

QList<SensorSample> SmuCoreTemperatureSource::read()
{
    using namespace telemetry;
    using namespace Qt::StringLiterals;
    const auto outcome = [](QString status, bool attempted) {
        return QJsonObject{{u"field"_s, u"smu_pm_frame"_s}, {u"api"_s, u"rsmu_service_publication"_s},
            {u"status"_s, status}, {u"request_attempted"_s, attempted},
            {u"sampled_at"_s, QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs)}};
    };
    m_queryObservations.clear();
    if (m_channels.isEmpty()) {
        m_queryObservations.append({outcome(u"profile_not_matched"_s, false)});
        return {};
    }

    const auto retain = m_retainDiagnosticPayload.load(std::memory_order_relaxed);
    using Retention = smu::PmFrameReader::PayloadRetention;
    auto frame = m_frameReader.read(retain ? Retention::Observe : Retention::None);
    if (!frame) {
        m_queryObservations.append({outcome(u"duplicate_publication"_s, true)});
        if (m_observation)
            m_observation->rawPayload.clear();
        return {};
    }

    m_observation = frame->observation;
    if (m_observation && frame->publication) {
        m_observation->sequence = frame->publication->sequence;
        m_observation->publicationMonotonicNs = frame->publication->monotonicNs;
        if (frame->table) {
            m_observation->sampledMonotonicNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                frame->sampledAt.time_since_epoch()).count();
        }
        m_observation->rawPayload = std::move(frame->rawPayload);
    }
    if (!frame->table) {
        m_queryObservations.append({outcome(frame->failure ? QString::fromLatin1(frame->failure) : u"no_decoded_frame"_s, true)});
        return failed(frame->status, frame->detail, failureReason(*frame));
    }

    const auto& observed = *frame->observation;
    const auto id = observed.observedPmId ? observed.observedPmId : observed.legacyTableId;
    const auto payload = resolvePayloadProfile(m_platform, observed.abi, firmware(),
        {id ? SchemaIdentity{AmdPmTableId{*id}} : SchemaIdentity{}, observed.formatRevision, observed.payloadBytes});
    if (!payload.profile) {
        m_queryObservations.append({outcome(u"payload_profile_not_matched"_s, true)});
        return failed(SensorStatus::Error, QT_TRANSLATE_NOOP("SmuCoreTemperatureSource",
            "The SMU PM Table frame is invalid."), AvailabilityReason::InvalidSample);
    }

    if (!m_catalogVisible) {
        discoverComponent();
        m_catalogVisible = true;
        m_catalogUpdated = true;
    }
    setMapping(frame->mapping);

    QList<SensorSample> result;
    result.reserve(m_channels.size());
    for (const auto& channel : m_channels) {
        const auto value = pmSensorValue(channel, *frame->table, frame->baseClockMHz);
        SensorReading reading{.value = value, .unit = pmSensorUnitSymbol(channel.unit), .receivedAt = {}};
        if (value) {
            reading.receivedAt = frame->receivedAt;
            reading.status = SensorStatus::Fresh;
            reading.sampledAt = frame->sampledAt;
        }
        auto evidence = outcome(value ? u"read"_s : u"field_invalid_or_missing"_s, true);
        evidence.insert(u"field"_s, channel.id.channel);
        evidence.insert(u"unit"_s, reading.unit);
        evidence.insert(u"value"_s, value ? QJsonValue(*value) : QJsonValue(QJsonValue::Null));
        evidence.insert(u"sampled_at"_s, frame->receivedAt.toString(Qt::ISODateWithMs));
        if (m_observation->sampledMonotonicNs)
            evidence.insert(u"monotonic_ns"_s, QString::number(*m_observation->sampledMonotonicNs));
        m_queryObservations.append({std::move(evidence), channel.id});
        result.append({channel.id, std::move(reading)});
    }
    return result;
}
}
