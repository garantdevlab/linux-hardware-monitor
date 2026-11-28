#pragma once

#include "core/SensorTypes.h"

#include <QHash>
#include <QMap>

namespace lhm {
struct CppcFeedback {
    quint64 reference;
    quint64 delivered;
};

[[nodiscard]] std::optional<CppcFeedback> parseCppcFeedback(const QByteArray& data);

class CpuCppcTelemetry {
public:
    QList<SensorSample> read(const QString& cpuRoot, const QMap<int, LogicalCpuTopology>& topology,
                            const QMap<int, SensorComponent>& components, bool sample, bool& catalogUpdated);
    [[nodiscard]] const QList<SensorMetadata>& catalog() const { return m_catalog; }
    QList<SensorSample> unavailable();

private:
    struct Baseline {
        LogicalCpuTopology cpu;
        std::pair<quint64, quint64> cppcDirectory;
        CpuCppcCounters counters;
        std::chrono::steady_clock::time_point time;
        std::optional<quint64> wrapSeconds;
    };

    QList<SensorMetadata> m_catalog;
    QHash<int, Baseline> m_baselines;
};
}
