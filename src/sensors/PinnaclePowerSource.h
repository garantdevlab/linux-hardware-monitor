#pragma once

#include "sensors/ISensorSource.h"

namespace lhm {
class PinnaclePowerSource final : public ISensorSource {
public:
    // This qualifies the local publication protocol. The measurements remain experimental.
    static constexpr telemetry::SensorEligibility eligibility{
        telemetry::SensorQualification::ExperimentalApproved, true, telemetry::Qualification::Confirmed};

    explicit PinnaclePowerSource(QString frame = QStringLiteral("/run/lhm-pinnacle-power/frame.json"),
                                 QString sysRoot = QStringLiteral("/sys"), QString procRoot = QStringLiteral("/proc"));
    [[nodiscard]] QString sourceId() const override;
    [[nodiscard]] std::chrono::milliseconds pollInterval() const override;
    [[nodiscard]] QList<SensorMetadata> discover() override;
    [[nodiscard]] QList<SensorSample> read() override;
    [[nodiscard]] std::optional<telemetry::SourceObservation> telemetryObservation() const override;

private:
    QString m_frame;
    QString m_sysRoot;
    QString m_procRoot;
    QList<SensorMetadata> m_catalog;
    QList<telemetry::QueryObservation> m_queries;
    qint64 m_lastTime = 0;
};
}
