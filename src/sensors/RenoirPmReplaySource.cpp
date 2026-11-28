#include "sensors/RenoirPmReplaySource.h"

#include "sensors/RenoirPmTable.h"

namespace lhm {
using namespace Qt::StringLiterals;
using telemetry::RenoirPmReplayState;

RenoirPmReplaySource::RenoirPmReplaySource(QList<RenoirPmReplayFrame> frames, std::chrono::milliseconds interval)
    : m_frames(std::move(frames)), m_interval(interval), m_channels(telemetry::renoirReplayChannels())
{}

QString RenoirPmReplaySource::sourceId() const
{
    return telemetry::renoirPmReplaySourceId.toString();
}

QList<SensorMetadata> RenoirPmReplaySource::discover()
{
    const auto id = sourceId();
    const auto name = QStringLiteral("Renoir PM Table 0x00370005");
    const SensorComponent component{u"cpu-package/0"_s, name, SensorComponentKind::Processor, false, id};
    QList<SensorMetadata> sensors;
    sensors.reserve(m_channels.size());
    for (const auto& channel : m_channels) {
        const auto label = telemetry::renoirReplayLabel(channel);
        const auto unit = telemetry::pmSensorUnitSymbol(channel.unit);
        SensorMetadata metadata{channel.id, label.translated(), name, id, channel.id.channel, unit, unit, component};
        metadata.localizedName = label;
        metadata.eligibility = channel.eligibility;
        if (channel.mapping->binding == telemetry::MappingBinding::SmuSlot && channel.unit == telemetry::Unit::Celsius)
            metadata.physicalLocation = SensorPhysicalLocation{SensorPhysicalDomain::CpuCoreSlot, 0, {}, channel.index};
        sensors.append(std::move(metadata));
    }
    return sensors;
}

std::optional<telemetry::SourceObservation> RenoirPmReplaySource::telemetryObservation() const
{
    return m_observation ? std::optional{telemetry::SourceObservation{.domains = {}, .renoirPmReplay = m_observation}}
                         : std::nullopt;
}

QList<SensorSample> RenoirPmReplaySource::unavailable(SensorStatus status, AvailabilityReason reason) const
{
    QList<SensorSample> samples;
    samples.reserve(m_channels.size());
    for (const auto& channel : m_channels) {
        SensorReading reading;
        reading.unit = telemetry::pmSensorUnitSymbol(channel.unit);
        reading.status = status;
        reading.availabilityReason = reason;
        samples.append({channel.id, std::move(reading)});
    }
    return samples;
}

QList<SensorSample> RenoirPmReplaySource::read()
{
    m_observation.reset();
    if (m_next == m_frames.size())
        return {};

    const auto& frame = m_frames.at(m_next++);
    auto& observation = m_observation.emplace(telemetry::RenoirPmReplayObservation{
        RenoirPmReplayState::Fresh, frame.pmId, frame.generation, frame.sequence});
    const auto stamp = std::pair{frame.generation, frame.sequence};
    if (!frame.generation || !frame.sequence || frame.age < std::chrono::milliseconds::zero()) {
        observation.state = RenoirPmReplayState::InvalidIdentity;
        return unavailable(SensorStatus::Error, AvailabilityReason::InvalidSample);
    }
    if (stamp <= m_latest) {
        observation.state = frame.generation < m_latest.first ? RenoirPmReplayState::PreviousGeneration
                                                              : RenoirPmReplayState::Duplicate;
        return {};
    }
    m_latest = stamp;
    if (frame.fault != RenoirPmReplayFault::None) {
        observation.state = frame.fault == RenoirPmReplayFault::Timeout
            ? RenoirPmReplayState::Timeout : RenoirPmReplayState::SourceError;
        return unavailable(SensorStatus::Error, AvailabilityReason::SourceReadError);
    }
    // Match the manager's three-interval freshness window for aged replay input.
    if (frame.age >= m_interval * 3) {
        observation.state = RenoirPmReplayState::Stale;
        return unavailable(SensorStatus::Unavailable, AvailabilityReason::Stale);
    }
    const auto table = smu::decodeRenoirPmTable(frame.pmId, frame.bytes);
    if (!table) {
        const bool knownId = frame.pmId == smu::renoirPmTableId;
        observation.state = knownId ? RenoirPmReplayState::SizeMismatch : RenoirPmReplayState::UnknownFormat;
        return unavailable(SensorStatus::Error, knownId ? AvailabilityReason::InvalidSample
                                                        : AvailabilityReason::UnknownPmFormat);
    }

    const auto receivedAt = QDateTime::currentDateTimeUtc().addMSecs(-frame.age.count());
    const auto sampledAt = std::chrono::steady_clock::now() - frame.age;
    QList<SensorSample> samples;
    samples.reserve(m_channels.size());
    for (const auto& channel : m_channels) {
        const auto value = telemetry::pmSensorValue(channel, *table);
        samples.append({channel.id, {
            .value = value, .unit = telemetry::pmSensorUnitSymbol(channel.unit),
            .receivedAt = value ? receivedAt : QDateTime{},
            .status = value ? SensorStatus::Fresh : SensorStatus::Unavailable,
            .sampledAt = value ? std::optional{sampledAt} : std::nullopt,
            .availabilityReason = value ? AvailabilityReason::Unknown : AvailabilityReason::FieldMissing}});
    }
    return samples;
}
}
