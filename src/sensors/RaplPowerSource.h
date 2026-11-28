#pragma once

#include "sensors/ISensorSource.h"
#include "sensors/RaplDiscovery.h"
#include "sensors/RaplIpc.h"
#include "sensors/RaplPerf.h"

#include <functional>
#include <set>
#include <variant>

namespace lhm {
class RaplPowerSource final : public ISensorSource {
public:
    using Clock = std::chrono::steady_clock;
    struct Readers {
        std::function<rapl::Counter(const rapl::PowercapEvent&)> powercap = {};
        rapl::Perf::Reader perf = {};
        std::function<Clock::time_point()> now = {};
        std::function<rapl::ipc::Batch()> ipc = {};
        rapl::ResumeTracker::BootOffsetReader bootOffset = {};
    };

    explicit RaplPowerSource(QString sysRoot = QStringLiteral("/sys"), QString procRoot = QStringLiteral("/proc"));
    RaplPowerSource(QString sysRoot, QString procRoot, Readers readers);
    [[nodiscard]] static SensorId sensorIdFor(const rapl::Domain& domain);
    [[nodiscard]] static SensorId limitSensorIdFor(const rapl::Domain& domain, rapl::LimitKind kind);

    QString sourceId() const override;
    std::chrono::milliseconds pollInterval() const override;
    QList<SensorMetadata> discover() override;
    QList<SensorSample> read() override;
    std::optional<QList<SensorMetadata>> takeUpdatedCatalog() override;
    LocalizedText diagnostic() const override;
    std::optional<telemetry::SourceObservation> telemetryObservation() const override;
    void suspend() noexcept override;

private:
    struct IpcProvider {
        rapl::PerfEvent event;
        QUuid session;

        friend bool operator==(const IpcProvider&, const IpcProvider&) = default;
    };
    using Provider = std::variant<rapl::PowercapEvent, rapl::PerfEvent, IpcProvider>;
    struct Observation {
        Provider provider;
        rapl::Counter counter;
        Clock::time_point time;
    };
    struct IpcEvidence {
        rapl::ipc::Status status = rapl::ipc::Status::Ok;
        bool framed = false;
        bool sessionChanged = false;
        bool duplicateOrLate = false;
        std::set<rapl::Domain> skippedBaselines;
        QMap<rapl::Domain, rapl::Access> reads;
    };
    struct IntervalEvidence {
        telemetry::Transport transport;
        telemetry::Measurement measurement;
    };
    struct PollEvidence {
        IpcEvidence ipc;
        QMap<rapl::Domain, QList<telemetry::Candidate>> candidates;
        QMap<rapl::Domain, IntervalEvidence> intervals;
        telemetry::ContinuityReason reset = telemetry::ContinuityReason::None;
        bool powercapMetadataDenied = false;
        bool perfMetadataDenied = false;
    };

    QList<SensorSample> scan(bool sample);
    IpcEvidence readIpc(const rapl::Topology& topology, QMap<rapl::Domain, Observation>& selected,
                        QMap<rapl::Domain, rapl::Access>& failures);
    telemetry::Measurement describeInterval(const rapl::Domain& domain, const Observation* before,
        const Observation& after, bool continuous, bool paired, const PollEvidence& evidence);
    void publishLimits(const QList<rapl::PowercapLimit>& configuredLimits, QList<SensorMetadata>& catalog,
                       QList<SensorSample>& samples, bool sample);
    void publishTelemetry(PollEvidence evidence);
    void discardTelemetry(telemetry::Lifecycle state, telemetry::ContinuityReason reason);
    static telemetry::Transport transport(const Provider& provider);
    static std::optional<double> power(const Observation& before, const Observation& after);

    const QString m_sysRoot;
    const QString m_procRoot;
    const std::function<rapl::Counter(const rapl::PowercapEvent&)> m_readPowercap;
    const std::function<Clock::time_point()> m_now;
    const std::function<rapl::ipc::Batch()> m_readIpc;
    rapl::Perf m_perf;
    rapl::ResumeTracker m_resume;
    std::optional<rapl::Topology> m_topology;
    QMap<rapl::Domain, Observation> m_baselines;
    QList<telemetry::QueryObservation> m_counterDiagnostics;
    QMap<rapl::Domain, rapl::PerfEvent> m_ipcCatalog;
    QUuid m_ipcSession;
    quint64 m_ipcSequence = 0;
    quint64 m_latestIpcTime = 0;
    QList<SensorMetadata> m_catalog;
    LocalizedText m_diagnostic;
    bool m_catalogUpdated = false;
    QMap<rapl::Domain, telemetry::DomainObservation> m_observedDomains;
    QMap<std::pair<rapl::Domain, rapl::LimitKind>, telemetry::DomainObservation> m_observedLimits;
    quint64 m_measurementGeneration = 0;
    bool m_hasObservation = false;
};
}
