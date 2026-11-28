#pragma once

#include "sensors/AmdGpuMetrics.h"
#include "sensors/ISensorSource.h"
#include "sensors/RaplDiscovery.h"
#include "sensors/RenoirQ0Snapshot.h"

#include <functional>

namespace lhm {
class RenoirGpuMetricsSource final : public ISensorSource {
public:
    static constexpr QStringView id = u"amdgpu-renoir-metrics";
    using BootTimeReader = std::function<std::optional<quint64>()>;
    static constexpr telemetry::SensorEligibility eligibility{telemetry::SensorQualification::ExperimentalApproved,
        true, telemetry::Qualification::Confirmed};

    explicit RenoirGpuMetricsSource(QString sysRoot = QStringLiteral("/sys"),
        QString procRoot = QStringLiteral("/proc"), BootTimeReader bootTime = {});
    [[nodiscard]] static bool recognizesCpu(const QString& procRoot);
    [[nodiscard]] QString sourceId() const override;
    [[nodiscard]] std::chrono::milliseconds pollInterval() const override;
    [[nodiscard]] QList<SensorMetadata> discover() override;
    [[nodiscard]] QList<SensorSample> read() override;
    [[nodiscard]] QList<SensorSample> readForMode(bool experimentalEnabled) override;
    [[nodiscard]] std::optional<QList<SensorMetadata>> takeUpdatedCatalog() override;
    [[nodiscard]] std::optional<telemetry::SourceObservation> telemetryObservation() const override;

private:
    enum class Projection { Value, SlotMean, RailSum, CoreThermalLimit, CpuProchot };

    struct Channel {
        amdGpuMetrics::Field field;
        int index;
        SensorId id;
        QString unit;
        Projection projection = Projection::Value;
    };

    [[nodiscard]] QList<SensorSample> readMetrics(std::optional<quint64>& publicClock);
    [[nodiscard]] QList<SensorSample> readQ0(std::optional<quint64> publicClock);
    [[nodiscard]] QList<SensorSample> readStockMemory() const;

    QString m_sysRoot;
    QString m_procRoot;
    BootTimeReader m_bootTime;
    bool m_kernelGuardsRuntimePm;
    rapl::ResumeTracker m_resume;
    QString m_device;
    QString m_driver;
    std::optional<std::pair<quint64, quint64>> m_identity;
    QList<Channel> m_channels;
    QList<SensorId> m_stockMemory;
    std::optional<quint64> m_lastClock;
    telemetry::RenoirQ0Reader m_q0;
    std::optional<telemetry::RenoirQ0Observation> m_q0Observation;
    std::optional<telemetry::RenoirMetricsObservation> m_metricsObservation;
    QList<SensorMetadata> m_metricsCatalog;
    QList<SensorMetadata> m_q0Channels;
    std::optional<SensorMetadata> m_stapmChannel;
    std::optional<telemetry::RenoirStapmWords> m_previousStapm;
    bool m_standardCoreTemperatures = false;
    bool m_q0Discovered = false;
    bool m_stapmDiscovered = false;
    bool m_catalogChanged = false;
};
}
