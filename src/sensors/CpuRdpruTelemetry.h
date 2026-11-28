#pragma once

#include "sensors/TelemetryContracts.h"
#include "sensors/RaplDiscovery.h"

#include <QMap>
#include <functional>

namespace lhm {
class CpuRdpruTelemetry {
public:
    using Reader = std::function<QByteArray()>;
    static QByteArray readNative();
    explicit CpuRdpruTelemetry(Reader reader = {}, QString sysRoot = QStringLiteral("/sys"));

    void reset();
    QList<SensorSample> read(const QMap<int, LogicalCpuTopology>& topology,
                             const QMap<int, SensorComponent>& components, bool sample, bool& catalogUpdated);
    [[nodiscard]] const QList<SensorMetadata>& catalog() const { return m_catalog; }
    QList<SensorSample> unavailable();
    [[nodiscard]] const QList<telemetry::QueryObservation>& diagnostics() const { return m_diagnostics; }

private:
    struct Counters {
        quint64 aperf;
        quint64 mperf;
        quint64 rawNs;
        quint64 tsc;
        quint64 verifiedReferenceHz;
    };
    struct Baseline {
        LogicalCpuTopology cpu;
        Counters counters;
    };
    struct Frequencies {
        std::optional<double> effective = std::nullopt;
        std::optional<double> busy = std::nullopt;
        const char* failure = nullptr;
        const char* busyFailure = nullptr;
        std::optional<double> referenceHz = std::nullopt;
    };
    static Frequencies frequencies(const Counters& before, const Counters& after);

    const Reader m_reader;
    const QString m_sysRoot;
    rapl::ResumeTracker m_resume;
    QList<SensorMetadata> m_catalog;
    QMap<int, Baseline> m_baselines;
    QString m_disabledStatus;
    QList<telemetry::QueryObservation> m_diagnostics;
};
}
