#include "app/DiagnosticCpuLoad.h"

#include "app/DiagnosticInventory.h"

#include <QThread>
#include <algorithm>
#include <ctime>

namespace lhm {
namespace {
using namespace Qt::StringLiterals;

qint64 threadCpuTime()
{
    timespec value{};
    return clock_gettime(CLOCK_THREAD_CPUTIME_ID, &value) == 0 ? value.tv_sec * 1'000'000'000LL + value.tv_nsec : 0;
}

quint64 stamp(std::chrono::steady_clock::time_point time)
{
    return static_cast<quint64>(std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch()).count());
}
}

DiagnosticCpuLoad::DiagnosticCpuLoad(std::chrono::milliseconds duration, const std::function<bool()>& cancelled,
                                     unsigned maximumWorkers)
{
    const auto deadline = Clock::now() + duration;
    const auto available = static_cast<unsigned>(std::max(1, QThread::idealThreadCount()));
    const auto count = std::min(available, std::max(1u, maximumWorkers));
    m_work.resize(count);
    m_threads.reserve(count);
    for (unsigned index = 0; index < count; ++index) {
        m_threads.emplace_back([this, index, deadline, cancelled](std::stop_token stop) {
            const auto start = Clock::now();
            const auto initialCpu = threadCpuTime();
            quint64 value = index + 1;
            quint64 iterations = 0;
            while (!stop.stop_requested() && !cancelled() && Clock::now() < deadline) {
                for (int item = 0; item < 8192; ++item) {
                    value ^= value << 13;
                    value ^= value >> 7;
                    value ^= value << 17;
                }
                iterations += 8192;
                if ((iterations & ((1 << 19) - 1)) == 0 && !activeConfirmed()
                    && threadCpuTime() - initialCpu >= 100'000'000)
                    m_active.store(true, std::memory_order_relaxed);
            }
            m_work[index] = {start, Clock::now(), threadCpuTime() - initialCpu, iterations, value};
        });
    }
}

DiagnosticCpuLoad::~DiagnosticCpuLoad()
{
    stop();
}

void DiagnosticCpuLoad::stop()
{
    for (auto& thread : m_threads)
        thread.request_stop();
    for (auto& thread : m_threads) {
        if (thread.joinable())
            thread.join();
    }
}

int DiagnosticCpuLoad::threadCount() const
{
    return static_cast<int>(m_threads.size());
}

QJsonObject DiagnosticCpuLoad::result() const
{
    const auto count = m_threads.size();
    auto start = m_work.front().start;
    auto end = m_work.front().end;
    qint64 cpuTime = 0;
    quint64 iterations = 0;
    bool valid = true;
    for (std::size_t index = 0; index < count; ++index) {
        const auto& work = m_work[index];
        start = std::min(start, work.start);
        end = std::max(end, work.end);
        cpuTime += work.cpuTime;
        iterations += work.iterations;
        valid &= work.output != 0;
    }
    const bool confirmed = valid && iterations > 0 && cpuTime >= 100'000'000;
    QJsonObject json{{u"status"_s, confirmed ? u"confirmed"_s : u"unverified"_s},
        {u"work_interval"_s, QJsonObject{
            {u"start_monotonic_ns"_s, diagnostics::unsignedValue(stamp(start))},
            {u"end_monotonic_ns"_s, diagnostics::unsignedValue(stamp(end))},
            {u"duration_ns"_s, diagnostics::unsignedValue(stamp(end) - stamp(start))}}},
        {u"threads"_s, threadCount()}, {u"worker_cpu_time_ns"_s, cpuTime},
        {u"completed_iterations"_s, diagnostics::unsignedValue(iterations)}};
    if (!confirmed)
        json.insert(u"reason"_s, u"insufficient_worker_cpu_time"_s);
    return json;
}
}
