#pragma once

#include "sensors/CpuCppcTelemetry.h"
#include "sensors/CpuIdleTelemetry.h"
#include "sensors/CpuRdpruTelemetry.h"
#include "sensors/ISensorSource.h"
#include "sensors/MemoryModuleInventory.h"
#include "sensors/SmuPmFrameReader.h"
#include "sensors/UmcTimingSnapshot.h"

#include <QHash>
#include <QMap>
#include <QSet>
#include <utility>

namespace lhm {
namespace sysfsInput { struct Input; }

// Key -1 is the aggregate CPU line. A null entry marks a malformed line.
[[nodiscard]] QMap<int, std::optional<CpuTimeCounters>> parseCpuTimeCounters(const sysfsInput::Input& file);
[[nodiscard]] std::optional<CpuActivityDelta> cpuActivityDelta(const CpuTimeCounters& before, const CpuTimeCounters& after);

class SystemTelemetrySource final : public ISensorSource {
public:
    // Roots, the CPPC cadence floor, the RDPRU reader and a decoded UMC snapshot are injectable for fixtures.
    // Construction does no I/O.
    explicit SystemTelemetrySource(QString procRoot = QStringLiteral("/proc"),
                                   QString sysRoot = QStringLiteral("/sys"),
                                   std::chrono::milliseconds cppcMinimumInterval = std::chrono::milliseconds{750},
                                   CpuRdpruTelemetry::Reader rdpruReader = {}, QString pmFramePath = {},
                                   std::optional<UmcTimingSnapshot> umcSnapshot = std::nullopt,
                                   std::optional<MemoryModuleInventory> memoryModules = std::nullopt);

    [[nodiscard]] QString sourceId() const override;
    [[nodiscard]] std::chrono::milliseconds pollInterval() const override;
    [[nodiscard]] QList<SensorMetadata> discover() override;
    [[nodiscard]] QList<SensorSample> read() override;
    [[nodiscard]] QList<SensorSample> readForMode(bool experimentalEnabled) override;
    [[nodiscard]] std::optional<QList<SensorMetadata>> takeUpdatedCatalog() override;
    [[nodiscard]] std::optional<telemetry::SourceObservation> telemetryObservation() const override;

private:
    [[nodiscard]] QList<telemetry::QueryObservation> memoryDiagnostics() const;
    QJsonObject m_memoryRatioDiagnostic;
    QJsonObject m_memoryRateDiagnostic;
    QByteArray m_umcRefusal;
    QByteArray m_pinnacleUmcRefusal;
    void readVermeerUmc();
    QString m_umcIpcResult;
    int m_umcRetries = 0;
    bool m_pinnacleUmcAuditStand = false;
    bool m_intelCpu = false;
    struct CpuDirectory {
        std::pair<quint64, quint64> identity;
        std::optional<int> package;
        std::optional<int> core;
        std::optional<int> die;

        friend bool operator==(const CpuDirectory&, const CpuDirectory&) = default;
    };
    using CpuDirectories = QMap<int, CpuDirectory>;
    using CpuSiblingMasks = QMap<int, QList<int>>;
    struct CpuBaseline {
        CpuTimeCounters counters;
        std::chrono::steady_clock::time_point time;
    };

    static CpuDirectories cpuDirectories(const QString& cpuRoot);
    static CpuSiblingMasks cpuSiblingMasks(const QString& cpuRoot, const CpuDirectories& directories);
    void discoverCatalog(const QList<int>& statCpus, std::optional<QList<int>> online, CpuDirectories directories);
    [[nodiscard]] QList<SensorMetadata> catalog() const;
    QList<SensorSample> readPolicies(bool sample);
    QList<SensorSample> readMemory(bool sample, bool experimentalEnabled = false);
    std::optional<SensorReading> readMemoryDataRate(const SensorMetadata& item,
        const std::optional<smu::PmFrame>& frame, const QDateTime& wall,
        std::chrono::steady_clock::time_point sampledAt);
    void addMemoryTimings(const SensorComponent& ram);
    void discoverCores(const QMap<int, LogicalCpuTopology>& topology, const CpuDirectories& directories);
    void refreshCoreCatalog();
    void appendCoreReadings(QList<SensorSample>& samples, const QHash<int, qsizetype>& threadRows,
                            const QList<SensorSample>& policies) const;
    SensorReading utilization(int cpu, const CpuTimeCounters& counters, const QDateTime& wall,
                              std::chrono::steady_clock::time_point time);

    const QString m_procRoot;
    const QString m_sysRoot;
    const std::chrono::milliseconds m_cppcMinimumInterval;
    std::optional<std::chrono::steady_clock::time_point> m_lastCppcPoll;
    QList<SensorMetadata> m_catalog;
    std::optional<SensorMetadata> m_maxThreadUtilization;
    QList<SensorMetadata> m_memoryCatalog;
    std::optional<MemoryModuleInventory> m_memoryModules;
    std::optional<UmcTimingSnapshot> m_umcSnapshot;
    smu::PmFrameReader m_pmFrameReader;
    CpuCppcTelemetry m_cppc;
    CpuIdleTelemetry m_idle;
    CpuRdpruTelemetry m_rdpru;
    QMap<int, SensorMetadata> m_frequencyCatalog;
    QMap<int, LogicalCpuTopology> m_cpuTopology;
    QMap<int, SensorComponent> m_cpuComponents; // Package number, or allCpus for the system group.
    QMap<std::pair<int, int>, PhysicalCpuCore> m_cores;
    QList<SensorMetadata> m_coreCatalog;
    QHash<int, SensorId> m_corePolicyByCpu;
    QSet<int> m_knownCpus;
    CpuDirectories m_cpuDirectories;
    CpuSiblingMasks m_siblingMasks;
    std::optional<QList<int>> m_online;
    std::optional<QList<int>> m_lastStatCpus;
    QHash<int, CpuBaseline> m_baselines;
    bool m_catalogUpdated = false;
};
}
