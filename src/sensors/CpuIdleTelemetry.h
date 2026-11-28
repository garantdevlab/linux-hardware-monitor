#pragma once

#include "core/SensorTypes.h"

#include <QMap>
#include <functional>

namespace lhm {
namespace sysfsInput {
class PolicyDirectory;
}

class CpuIdleTelemetry {
public:
    using Clock = std::chrono::steady_clock;

    explicit CpuIdleTelemetry(std::function<Clock::time_point()> now = Clock::now)
        : m_now(std::move(now)) {}

    QList<SensorSample> read(const QString& cpuRoot, const QMap<int, LogicalCpuTopology>& topology,
                            const QMap<int, SensorComponent>& components, bool sample, bool& catalogUpdated);
    [[nodiscard]] const QList<SensorMetadata>& catalog() const { return m_catalog; }
    QList<SensorSample> unavailable();

private:
    using DirectoryIdentity = std::pair<quint64, quint64>;
    struct Baseline {
        CpuIdleCounters counters;
        Clock::time_point time;
    };
    struct State {
        SensorMetadata metadata;
        DirectoryIdentity idleDirectory;
        DirectoryIdentity stateDirectory;
        std::optional<Baseline> baseline = std::nullopt;
    };
    using States = QMap<int, State>;

    SensorReading measure(const sysfsInput::PolicyDirectory& directory, std::optional<Baseline>& baseline) const;

    std::function<Clock::time_point()> m_now;
    QMap<int, States> m_states;
    QList<SensorMetadata> m_catalog;
};
}
