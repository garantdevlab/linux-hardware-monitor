#pragma once

#include "sensors/RaplIpc.h"

#include <functional>
#include <sys/types.h>

namespace lhm::rapl::ipc {
struct SystemSocketIdentity {
    uid_t directoryOwner;
    uid_t socketOwner;
    uid_t listenerUid;
    pid_t listenerPid;
};
struct UmcReply {
    Status status;
    QByteArray frame;
};
struct SnapshotPair {
    Batch first;
    std::optional<Batch> second;
};

[[nodiscard]] Batch pollConfigured();
[[nodiscard]] std::optional<SnapshotPair> pollConfiguredPair(const std::function<bool()>& cancelled,
    const std::function<void()>& betweenFrames = {});
[[nodiscard]] Batch pollSystem(const QString& path, SystemSocketIdentity identity);
[[nodiscard]] Batch poll(const QString& path, uid_t expectedUid);
[[nodiscard]] UmcReply pollUmcConfigured();
[[nodiscard]] UmcReply pollUmc(const QString& path, uid_t expectedUid);
}
