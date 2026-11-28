#pragma once

#include "sensors/ISensorSource.h"

namespace lhm {
class CpuVidSource final : public ISensorSource {
public:
    static constexpr QLatin1StringView Id{"cpu-vid"};
    static constexpr int CoreCount = 16;
    static constexpr int RenoirCoreCount = 8;

    explicit CpuVidSource(QString framePath = QStringLiteral("/run/lhm-cpu-vid/frame.json"),
                          QString sysRoot = QStringLiteral("/sys"), QString procRoot = QStringLiteral("/proc"),
                          QString collectorPath = {});

    [[nodiscard]] QString sourceId() const override;
    [[nodiscard]] std::chrono::milliseconds pollInterval() const override;
    [[nodiscard]] QList<SensorMetadata> discover() override;
    [[nodiscard]] QList<SensorSample> read() override;
    [[nodiscard]] std::optional<telemetry::SourceObservation> telemetryObservation() const override;
    [[nodiscard]] std::optional<QList<SensorMetadata>> takeUpdatedCatalog() override;

private:
    enum class CollectorProfile { Unknown, Unsupported, Vermeer, Renoir };

    QList<telemetry::QueryObservation> m_queryObservations;
    [[nodiscard]] QList<SensorSample> unavailable() const;
    void createCatalog(bool renoir);

    const QString m_framePath;
    const QString m_sysRoot;
    const QString m_procRoot;
    const QString m_collectorPath;
    QList<SensorMetadata> m_catalog;
    CollectorProfile m_collectorProfile = CollectorProfile::Unknown;
    qint64 m_lastTimestamp = 0;
    bool m_catalogUpdated = false;
    bool m_renoir = false;
};

class RenoirBusClockSource final : public ISensorSource {
public:
    explicit RenoirBusClockSource(QString framePath = QStringLiteral("/run/lhm-renoir-bclk/frame"),
                                  QString sysRoot = QStringLiteral("/sys"), QString procRoot = QStringLiteral("/proc"));
    [[nodiscard]] QString sourceId() const override;
    [[nodiscard]] std::chrono::milliseconds pollInterval() const override;
    [[nodiscard]] QList<SensorMetadata> discover() override;
    [[nodiscard]] QList<SensorSample> read() override;
    [[nodiscard]] std::optional<telemetry::SourceObservation> telemetryObservation() const override;

private:
    QJsonObject m_observation;
    const QString m_framePath;
    const QString m_sysRoot;
    const QString m_procRoot;
    SensorId m_id;
    qint64 m_lastTimestamp = 0;
};
}
