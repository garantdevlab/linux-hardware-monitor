#pragma once

#include "sensors/ISensorSource.h"

#include <memory>

namespace lhm {
class NvidiaNvmlSource final : public ISensorSource {
public:
    static constexpr QLatin1StringView Id{"nvidia-nvml"};
    static constexpr int RailVoltageOrder = 1029;
    static constexpr int RailPowerOrder = RailVoltageOrder + 1;
    static constexpr int RailCurrentOrder = RailPowerOrder + 1;
    static constexpr auto* RailVoltageTitle = QT_TRANSLATE_NOOP("NvidiaNvmlSource", "GPU rail voltage");
    static constexpr auto* RailPowerTitle = QT_TRANSLATE_NOOP("NvidiaNvmlSource", "GPU rail power");
    static constexpr auto* RailCurrentTitle = QT_TRANSLATE_NOOP("NvidiaNvmlSource", "GPU power rail current");
    static constexpr auto* RailVoltageDescription = QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Average voltage of channels 3, 4 and 5 from the same sample.");
    static constexpr auto* RailPowerDescription = QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Average of the eight channels below. Some channels cover the same power circuits. Total card power is shown in the GPU power row.");
    static constexpr auto* RailVoltageChannelsDescription = QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Voltage in volts for each available GPU power input, as reported by the driver.");
    static constexpr auto* RailPowerChannelsDescription = QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Latest power reading in watts for each available GPU power input. The GPU power row shows the whole card.");
    static constexpr auto* RailCurrentChannelsDescription = QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Electrical current in amperes for each available GPU power channel, as reported by the driver.");

    NvidiaNvmlSource();
    ~NvidiaNvmlSource() override;
    [[nodiscard]] static bool hasPowerRailBoardProfile(quint32 device, quint32 subsystem);

    [[nodiscard]] QString sourceId() const override;
    [[nodiscard]] std::chrono::milliseconds pollInterval() const override;
    [[nodiscard]] QList<SensorMetadata> discover() override;
    [[nodiscard]] QList<SensorSample> read() override;
    [[nodiscard]] QList<SensorSample> readForMode(bool experimentalEnabled) override;
    [[nodiscard]] std::optional<QList<SensorMetadata>> takeUpdatedCatalog() override;
    [[nodiscard]] std::optional<telemetry::SourceObservation> telemetryObservation() const override;
    void suspend() noexcept override;

private:
    struct Session;
    std::unique_ptr<Session> m_session;
    QList<telemetry::QueryObservation> m_discovery;
};
}
