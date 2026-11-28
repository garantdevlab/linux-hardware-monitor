#include "sensors/RaplIpcClient.h"
#include "sensors/UmcTimingSnapshot.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <fcntl.h>
#include <linux/magic.h>
#include <linux/openat2.h>
#include <mutex>
#include <poll.h>
#include <shared_mutex>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/xattr.h>
#include <thread>
#include <unistd.h>

namespace lhm::rapl::ipc {
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
std::shared_timed_mutex configuredRequests;

class Descriptor {
public:
    explicit Descriptor(int value) : fd(value) {}
    ~Descriptor() { if (fd >= 0) ::close(fd); }
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;

    const int fd;
};

UmcReply failure(Status status) { return {status, {}}; }

UmcReply exchange(const QString& path, uid_t expectedUid, const QByteArray& request, qsizetype limit,
                  const SystemSocketIdentity* system = nullptr);

Batch raplReply(const UmcReply& reply)
{
    if (reply.status != Status::Ok) {
        return {{}, 0, reply.status, {}};
    }
    return decode(reply.frame).value_or(Batch{{}, 0, Status::ProtocolError, {}});
}

UmcReply umcReply(UmcReply reply)
{
    if (reply.status == Status::Ok && reply.frame.startsWith("LHRS")) {
        const auto error = decode(reply.frame);
        return failure(error && error->status != Status::Ok ? error->status : Status::ProtocolError);
    }
    return reply;
}

bool hasNoAcl(const QByteArray& path, const char* attribute)
{
    return ::lgetxattr(path.constData(), attribute, nullptr, 0) < 0 && errno == ENODATA;
}

int openProcEntry(int proc, const char* name, quint64 flags)
{
    const open_how how{.flags = flags | O_CLOEXEC | O_NOFOLLOW,
                       .mode = 0,
                       .resolve = RESOLVE_BENEATH | RESOLVE_NO_XDEV | RESOLVE_NO_MAGICLINKS};
    return static_cast<int>(::syscall(SYS_openat2, proc, name, &how, sizeof(how)));
}

bool initialNamespace(int proc, const char* name, QByteArrayView expected)
{
    const Descriptor link(openProcEntry(proc, name, O_PATH));
    char target[64];
    if (link.fd < 0) {
        return false;
    }
    const auto length = ::readlinkat(link.fd, "", target, sizeof(target));
    return length >= 0 && QByteArrayView(target, length) == expected;
}

bool isHostClient()
{
    // SO_PEERCRED translates both IDs. Require the Linux initial namespaces
    // (USER_NS_INIT_INO and PID_NS_INIT_INO) before interpreting them as host IDs.
    const Descriptor proc(::open("/proc", O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    struct statfs filesystem{};
    if (::geteuid() == 0 || proc.fd < 0 || ::fstatfs(proc.fd, &filesystem) != 0 || filesystem.f_type != PROC_SUPER_MAGIC
        || !initialNamespace(proc.fd, "self/ns/user", "user:[4026531837]")
        || !initialNamespace(proc.fd, "self/ns/pid", "pid:[4026531836]")) {
        return false;
    }
    const Descriptor init(openProcEntry(proc.fd, "1/comm", O_RDONLY));
    QFile name;
    return init.fd >= 0 && name.open(init.fd, QIODevice::ReadOnly, QFile::DontCloseHandle)
        && name.read(32) == "systemd\n";
}

Status socketError(int error)
{
    switch (error) {
    case ENOENT: case ENOTDIR: case ECONNREFUSED: case ECONNRESET: case EPIPE:
        return Status::Unavailable;
    case EACCES: case EPERM: case EPROTOTYPE:
        return Status::Denied;
    case EAGAIN:
        return Status::Busy;
    case ETIMEDOUT:
        return Status::TimedOut;
    default:
        return Status::IoError;
    }
}

Status waitFor(int fd, short events, Clock::time_point deadline)
{
    pollfd descriptor{fd, events, 0};
    for (;;) {
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
        if (remaining <= 0ms) {
            return Status::TimedOut;
        }
        const int ready = ::poll(&descriptor, 1, static_cast<int>(remaining.count()));
        if (ready < 0 && errno == EINTR) {
            continue;
        }
        if (ready == 0) {
            return Status::TimedOut;
        }
        return ready > 0 && !(descriptor.revents & POLLNVAL) ? Status::Ok : Status::IoError;
    }
}

UmcReply exchangeSession(const QByteArray& request, qsizetype limit)
{
    const auto runtime = QFile::decodeName(qgetenv("XDG_RUNTIME_DIR"));
    if (runtime.isEmpty() || !runtime.startsWith(u'/')) {
        return failure(Status::Unavailable);
    }
    const auto uid = ::geteuid();
    const auto directory = runtime + QStringLiteral("/lhm-rapl");
    for (const auto& path : {runtime, directory}) {
        const auto encoded = QFile::encodeName(path);
        struct stat info{};
        if (::lstat(encoded.constData(), &info) != 0) {
            return failure(socketError(errno));
        }
        if (uid == 0 || !S_ISDIR(info.st_mode) || info.st_uid != uid || (info.st_mode & 07777) != 0700
            || QFileInfo(path).canonicalFilePath() != path) {
            return failure(Status::Denied);
        }
    }
    return exchange(directory + QStringLiteral("/rapl.sock"), uid, request, limit);
}

UmcReply exchangeSystem(const QString& path, SystemSocketIdentity identity, const QByteArray& request, qsizetype limit)
{
    if (!path.startsWith(u'/') || QDir::cleanPath(path) != path || identity.listenerPid <= 0) {
        return failure(Status::ProtocolError);
    }
    const auto directory = QFileInfo(path).path();
    const auto parent = QFileInfo(directory).path();
    for (const auto& ancestor : {parent, directory}) {
        const auto encoded = QFile::encodeName(ancestor);
        struct stat info{};
        if (::lstat(encoded.constData(), &info) != 0) {
            return failure(socketError(errno));
        }
        if (!S_ISDIR(info.st_mode) || info.st_uid != identity.directoryOwner || (info.st_mode & (S_IWGRP | S_IWOTH))
            || QFileInfo(ancestor).canonicalFilePath() != ancestor || !hasNoAcl(encoded, "system.posix_acl_access")
            || !hasNoAcl(encoded, "system.posix_acl_default")) {
            return failure(Status::Denied);
        }
    }
    return exchange(path, identity.listenerUid, request, limit, &identity);
}

UmcReply exchangeConfigured(const QByteArray& request, qsizetype limit)
{
    // Same-UID trust applies only to an explicitly selected session.
    if (qgetenv("LHM_RAPL_IPC_SESSION") == "1") {
        return exchangeSession(request, limit);
    }
    if (!isHostClient()) {
        return failure(Status::Denied);
    }
    return exchangeSystem(QString::fromLatin1(systemSocket), {0, ::geteuid(), 0, 1}, request, limit);
}

UmcReply exchange(const QString& path, uid_t expectedUid, const QByteArray& message, qsizetype limit,
                  const SystemSocketIdentity* system)
{
    sockaddr_un address{};
    const auto encoded = QFile::encodeName(path);
    if (!encoded.startsWith('/') || encoded.contains('\0') || encoded.size() >= static_cast<qsizetype>(sizeof(address.sun_path))) {
        return failure(Status::ProtocolError);
    }
    struct stat info{};
    if (::lstat(encoded.constData(), &info) != 0) {
        return failure(socketError(errno));
    }
    const auto validNode = [&](const struct stat& node) {
        return S_ISSOCK(node.st_mode) && node.st_uid == (system ? system->socketOwner : expectedUid)
            && (!system || ((node.st_mode & 07777) == 0600 && hasNoAcl(encoded, "system.posix_acl_access")));
    };
    if (!validNode(info)) {
        return failure(Status::Denied);
    }

    const Descriptor socket(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    if (socket.fd < 0) {
        return failure(socketError(errno));
    }
    const auto deadline = Clock::now() + 200ms;
    address.sun_family = AF_UNIX;
    const auto length = static_cast<std::size_t>(encoded.size()) + 1;
    std::memcpy(address.sun_path, encoded.constData(), length);
    const auto addressLength = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + length);
    if (::connect(socket.fd, reinterpret_cast<const sockaddr*>(&address), addressLength) != 0) {
        if (errno != EINPROGRESS) {
            return failure(socketError(errno));
        }
        const auto ready = waitFor(socket.fd, POLLOUT, deadline);
        if (ready != Status::Ok) {
            return failure(ready);
        }
        int error = 0;
        socklen_t errorSize = sizeof(error);
        if (::getsockopt(socket.fd, SOL_SOCKET, SO_ERROR, &error, &errorSize) != 0 || errorSize != sizeof(error)) {
            return failure(Status::IoError);
        }
        if (error != 0) {
            return failure(socketError(error));
        }
    }
    ucred peer{};
    socklen_t peerSize = sizeof(peer);
    if (::getsockopt(socket.fd, SOL_SOCKET, SO_PEERCRED, &peer, &peerSize) != 0
        || peerSize != sizeof(peer) || peer.uid != expectedUid || (system && peer.pid != system->listenerPid)) {
        return failure(Status::Denied);
    }
    if (system) {
        // The personal inode owner can change its mode or ACL even though
        // the protected directory prevents replacement by that owner.
        struct stat current{};
        if (::lstat(encoded.constData(), &current) != 0 || current.st_dev != info.st_dev
            || current.st_ino != info.st_ino || !validNode(current)) {
            return failure(Status::Denied);
        }
    }
    const auto sent = ::send(socket.fd, message.constData(), static_cast<std::size_t>(message.size()), MSG_NOSIGNAL);
    if (sent != message.size()) {
        return failure(sent < 0 ? socketError(errno) : Status::IoError);
    }
    const auto ready = waitFor(socket.fd, POLLIN, deadline);
    if (ready != Status::Ok) {
        return failure(ready);
    }
    QByteArray reply(limit, Qt::Uninitialized);
    iovec payload{reply.data(), static_cast<std::size_t>(reply.size())};
    msghdr frame{};
    frame.msg_iov = &payload;
    frame.msg_iovlen = 1;
    const auto size = ::recvmsg(socket.fd, &frame, MSG_TRUNC);
    if (size <= 0) {
        return failure(size < 0 ? socketError(errno) : Status::Unavailable);
    }
    if (size > reply.size() || (frame.msg_flags & (MSG_TRUNC | MSG_CTRUNC))) {
        return failure(Status::ProtocolError);
    }
    reply.resize(size);
    return {Status::Ok, std::move(reply)};
}

Batch pollSnapshot()
{
    return raplReply(exchangeConfigured(request(), maxReplySize));
}

Batch pollFreshSnapshot()
{
    auto batch = pollSnapshot();
    const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch());
    for (const auto& record : batch.records) {
        const auto time = std::chrono::nanoseconds{static_cast<qint64>(record.monotonicNs)};
        if (time > now || now - time > 5s) {
            return {{}, 0, Status::ProtocolError, {}};
        }
    }
    return batch;
}

bool waitForSamplingInterval(const std::function<bool()>& cancelled)
{
    const auto deadline = Clock::now() + sampleInterval + 25ms;
    while (!cancelled() && Clock::now() < deadline) {
        std::this_thread::sleep_until(std::min(deadline, Clock::now() + 25ms));
    }
    return !cancelled();
}
}

Batch pollConfigured()
{
    const std::shared_lock lock(configuredRequests, std::try_to_lock);
    return lock.owns_lock() ? pollSnapshot() : Batch{{}, 0, Status::Busy, {}};
}

std::optional<SnapshotPair> pollConfiguredPair(const std::function<bool()>& cancelled,
    const std::function<void()>& betweenFrames)
{
    // Other local readers can keep their normal cadence without blocking while
    // the report requests two frames. An external client's sequence gap is
    // still detectable from the frames.
    std::unique_lock lock(configuredRequests, std::defer_lock);
    const auto deadline = Clock::now() + 250ms;
    while (!cancelled() && !lock.try_lock_for(25ms)) {
        if (Clock::now() >= deadline) {
            return SnapshotPair{{{}, 0, Status::Busy, {}}, std::nullopt};
        }
    }
    if (cancelled()) {
        return std::nullopt;
    }
    auto first = pollFreshSnapshot();
    if (first.status == Status::Busy && waitForSamplingInterval(cancelled)) {
        first = pollFreshSnapshot();
    }
    if (cancelled()) {
        return std::nullopt;
    }
    if (first.status != Status::Ok) {
        return SnapshotPair{std::move(first), std::nullopt};
    }
    if (betweenFrames) {
        betweenFrames();
    }
    if (!waitForSamplingInterval(cancelled)) {
        return std::nullopt;
    }
    auto second = pollFreshSnapshot();
    if (cancelled()) {
        return std::nullopt;
    }
    return SnapshotPair{std::move(first), std::move(second)};
}

Batch pollSystem(const QString& path, SystemSocketIdentity identity)
{
    return raplReply(exchangeSystem(path, identity, request(), maxReplySize));
}

Batch poll(const QString& path, uid_t expectedUid)
{
    return raplReply(exchange(path, expectedUid, request(), maxReplySize));
}

UmcReply pollUmcConfigured()
{
    const std::shared_lock lock(configuredRequests, std::try_to_lock);
    if (!lock.owns_lock()) {
        return failure(Status::Busy);
    }
    auto reply = umcReply(exchangeConfigured(umcExtendedRequest(), umcSnapshotLimit));
    if (reply.status == Status::ProtocolError) {
        return umcReply(exchangeConfigured(umcRequest(), umcSnapshotLimit));
    }
    return reply;
}

UmcReply pollUmc(const QString& path, uid_t expectedUid)
{
    return umcReply(exchange(path, expectedUid, umcRequest(), umcSnapshotLimit));
}
}
