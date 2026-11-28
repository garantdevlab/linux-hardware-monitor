#pragma once

#include <QJsonObject>
#include <atomic>
#include <chrono>
#include <functional>
#include <thread>
#include <vector>

namespace lhm {
class DiagnosticCpuLoad final {
public:
    DiagnosticCpuLoad(std::chrono::milliseconds duration, const std::function<bool()>& cancelled, unsigned maximumWorkers = 2);
    ~DiagnosticCpuLoad();

    void stop();
    [[nodiscard]] int threadCount() const;
    [[nodiscard]] bool activeConfirmed() const { return m_active.load(std::memory_order_relaxed); }
    // Only call after joining the workers with stop().
    [[nodiscard]] QJsonObject result() const;

private:
    using Clock = std::chrono::steady_clock;
    struct Work {
        Clock::time_point start, end;
        qint64 cpuTime;
        quint64 iterations, output;
    };
    std::vector<Work> m_work;
    std::atomic_bool m_active{false};
    std::vector<std::jthread> m_threads;
};
}
