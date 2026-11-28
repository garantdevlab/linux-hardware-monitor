#pragma once

#include "sensors/RaplTypes.h"

#include <chrono>
#include <functional>
#include <map>
#include <optional>

namespace lhm::rapl {

struct PerfEvent {
    Domain domain{};
    long double joulesPerCount = 0;

    [[nodiscard]] int cpu() const { return m_cpu.logical.number; }
    [[nodiscard]] quint32 type() const { return m_type; }
    [[nodiscard]] quint64 config() const { return m_config; }
    [[nodiscard]] const QString& pmuName() const { return m_pmuName; }

    friend bool operator==(const PerfEvent&, const PerfEvent&) = default;

private:
    friend class Perf;
    Cpu m_cpu{};
    quint32 m_type = 0;
    quint64 m_config = 0;
    QString m_pmuName;
    QString m_pmuPath;
    std::pair<quint64, quint64> m_pmuIdentity;
    bool m_native = false;
};

[[nodiscard]] std::optional<double> perfWatts(const Counter& before, const Counter& after, long double joulesPerCount,
                                              std::chrono::steady_clock::duration elapsed);
[[nodiscard]] bool perfCountRegressed(quint64 before, quint64 after);

class Perf {
public:
    enum class DiscoveryScope { All, PackageOnly, PackageAndCores };
    enum class InterruptPolicy { Retry, Return };
    using Reader = std::function<Counter(const PerfEvent&)>;

    explicit Perf(Reader reader = {});
    Perf(const Perf&) = delete;
    Perf& operator=(const Perf&) = delete;

    static QList<PerfEvent> discover(const QString& sysRoot, const Topology& topology, bool* metadataDenied = nullptr,
                                     DiscoveryScope scope = DiscoveryScope::All);
    Counter read(const PerfEvent& event, InterruptPolicy interrupts = InterruptPolicy::Retry);
    // Keep descriptors for the current discovered catalog in domain order.
    void retain(const QList<PerfEvent>& active);
    void reset(const Domain& domain) noexcept;
    void reset() noexcept;

private:
    struct OpenEvent {
        explicit OpenEvent(const PerfEvent& value) : event(value) {}
        ~OpenEvent();
        OpenEvent(const OpenEvent&) = delete;
        OpenEvent& operator=(const OpenEvent&) = delete;

        PerfEvent event;
        int fd = -1;
    };

    Reader m_reader;
    std::map<Domain, OpenEvent> m_events;
};

}
