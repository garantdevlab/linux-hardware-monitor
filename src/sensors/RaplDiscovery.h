#pragma once

#include "sensors/RaplTypes.h"

#include <functional>

namespace lhm::rapl {
struct PowercapEvent {
    Domain domain;
    QString path; // Canonical zone directory.
    quint64 maxEnergyUj = 0;
    quint64 device = 0;
    quint64 inode = 0;

    friend bool operator==(const PowercapEvent&, const PowercapEvent&) = default;
};

enum class LimitKind { Pl1, Pl2 };

struct PowercapLimit {
    Domain domain;
    LimitKind kind;
    Access access;
    quint64 powerUw = 0;
    qint64 windowUs = 0;
};

[[nodiscard]] Topology discoverTopology(const QString& sysRoot, const QString& procRoot);
class ResumeTracker {
public:
    using BootOffsetReader = std::function<std::optional<std::chrono::nanoseconds>()>;

    explicit ResumeTracker(BootOffsetReader readBootOffset = {});
    [[nodiscard]] bool resumed(const QString& sysRoot);

private:
    BootOffsetReader m_readBootOffset;
    std::optional<std::chrono::nanoseconds> m_bootOffset;
    std::optional<quint64> m_suspendCount;
};
[[nodiscard]] QList<PowercapEvent> discoverPowercap(const QString& sysRoot, const Topology& topology,
                                                   bool* metadataDenied = nullptr,
                                                   QList<PowercapLimit>* limits = nullptr);
[[nodiscard]] Counter readPowercap(const PowercapEvent& event, bool* invalidFormat = nullptr);
}
