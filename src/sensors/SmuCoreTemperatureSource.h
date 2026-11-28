#pragma once

#include "sensors/AmdPmSensorProjection.h"
#include "sensors/ISensorSource.h"
#include "sensors/SmuPmFrameReader.h"

#include <atomic>

namespace lhm {
class SmuCoreTemperatureSource final : public ISensorSource {
public:
    enum class DiscoveryMode { Immediate, OnFirstFrame };
    static constexpr QLatin1StringView Id{"rsmu-pm"};
    static constexpr auto CoreCount = std::tuple_size_v<smu::PmFrame::CoreMapping>;

    explicit SmuCoreTemperatureSource(DiscoveryMode discoveryMode = DiscoveryMode::Immediate);
    explicit SmuCoreTemperatureSource(QString framePath,
                                      QString sysRoot = QStringLiteral("/sys"),
                                      QString procRoot = QStringLiteral("/proc"),
                                      DiscoveryMode discoveryMode = DiscoveryMode::Immediate);

    [[nodiscard]] QString sourceId() const override;
    [[nodiscard]] std::chrono::milliseconds pollInterval() const override;
    [[nodiscard]] QList<SensorMetadata> discover() override;
    [[nodiscard]] QList<SensorSample> read() override;
    [[nodiscard]] std::optional<QList<SensorMetadata>> takeUpdatedCatalog() override;
    [[nodiscard]] LocalizedText diagnostic() const override;
    [[nodiscard]] std::optional<telemetry::SourceObservation> telemetryObservation() const override;
    void retainDiagnosticPayload(bool retain) { m_retainDiagnosticPayload = retain; }

private:
    using CoreMapping = smu::PmFrame::CoreMapping;

    [[nodiscard]] QList<SensorMetadata> catalog() const;
    [[nodiscard]] QList<SensorSample> failed(SensorStatus status, const char* detail,
                                              AvailabilityReason reason) const;
    [[nodiscard]] telemetry::BoardFirmware firmware() const;
    void discoverComponent();
    void setMapping(const CoreMapping& mapping);

    const QString m_sysRoot;
    const QString m_procRoot;
    smu::PmFrameReader m_frameReader;
    telemetry::Platform m_platform;
    std::array<QString, 3> m_firmware;
    const telemetry::PayloadProfile* m_payload = nullptr;
    QList<telemetry::PmSensorChannel> m_channels;
    SensorComponent m_component;
    CoreMapping m_mapping = {};
    std::optional<telemetry::RsmuFrameObservation> m_observation;
    QList<telemetry::QueryObservation> m_queryObservations;
    bool m_catalogVisible;
    bool m_catalogUpdated = false;
    std::atomic_bool m_retainDiagnosticPayload = false;
};
}
