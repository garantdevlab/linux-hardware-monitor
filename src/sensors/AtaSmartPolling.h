#pragma once

#include "sensors/AtaSmartProtocol.h"

#include <chrono>
#include <functional>
#include <mutex>

namespace lhm {
namespace storage {
struct Disk;
const ata::Rule* ataRule(const Disk& disk);

struct AtaRecordMatch {
    const ata::Record* record = nullptr;
    bool identityFailed = false;
};

AtaRecordMatch matchAtaRecord(const Disk& disk, const ata::Reply& reply);
}

class AtaSmartPolling {
public:
    using Clock = std::chrono::steady_clock;
    using Now = std::function<Clock::time_point()>;
    using Read = std::function<ata::Reply(ata::PollMode)>;
    static constexpr auto temperatureInterval = std::chrono::seconds{10};

    explicit AtaSmartPolling(Read read = {}, Now now = Clock::now);

    // Only the SMART worker issues requests. The volume worker reads the last full result.
    [[nodiscard]] ata::Reply poll();
    [[nodiscard]] std::optional<ata::Reply> volumes() const;

private:
    Read m_read;
    Now m_now;
    std::optional<Clock::time_point> m_lastFull;
    bool m_legacyHelper = false;
    mutable std::mutex m_mutex;
    std::optional<ata::Reply> m_volumes;
};
}
