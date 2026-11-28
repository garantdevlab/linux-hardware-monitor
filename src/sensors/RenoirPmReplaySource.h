#pragma once

#include "sensors/AmdPmSensorProjection.h"
#include "sensors/ISensorSource.h"

#include <utility>

namespace lhm {
enum class RenoirPmReplayFault { None, ReadError, Timeout };

struct RenoirPmReplayFrame {
    quint32 pmId;
    quint64 generation;
    quint64 sequence;
    QByteArray bytes;
    // Age at delivery in replay time, independent of the archived system's clock.
    std::chrono::milliseconds age{};
    RenoirPmReplayFault fault = RenoirPmReplayFault::None;
};

class RenoirPmReplaySource final : public ISensorSource {
public:
    explicit RenoirPmReplaySource(QList<RenoirPmReplayFrame> frames,
                                  std::chrono::milliseconds interval = std::chrono::milliseconds{700});
    [[nodiscard]] QString sourceId() const override;
    [[nodiscard]] std::chrono::milliseconds pollInterval() const override { return m_interval; }
    [[nodiscard]] QList<SensorMetadata> discover() override;
    [[nodiscard]] QList<SensorSample> read() override;
    [[nodiscard]] std::optional<telemetry::SourceObservation> telemetryObservation() const override;

private:
    [[nodiscard]] QList<SensorSample> unavailable(SensorStatus status, AvailabilityReason reason) const;

    QList<RenoirPmReplayFrame> m_frames;
    std::chrono::milliseconds m_interval;
    QList<telemetry::PmSensorChannel> m_channels;
    qsizetype m_next = 0;
    std::pair<quint64, quint64> m_latest{};
    std::optional<telemetry::RenoirPmReplayObservation> m_observation;
};
}
