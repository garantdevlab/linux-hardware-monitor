#include "sensors/AtaSmartClient.h"

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>

namespace lhm::ata {
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

class Socket {
public:
    Socket() : fd(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)) {}
    ~Socket() { if (fd >= 0) ::close(fd); }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;

    const int fd;
};

Status socketError(int error)
{
    switch (error) {
    case EACCES: case EPERM:
        return Status::Denied;
    case ENOENT: case ENOTDIR: case EAGAIN: case ECONNREFUSED: case ECONNRESET: case ETIMEDOUT:
        return Status::Unavailable;
    default:
        return Status::Error;
    }
}

Status waitFor(int fd, short events, Clock::time_point deadline)
{
    pollfd descriptor{fd, events, 0};
    for (;;) {
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
        if (remaining <= 0ms) {
            return Status::Unavailable;
        }
        const int ready = ::poll(&descriptor, 1, static_cast<int>(remaining.count()));
        if (ready < 0 && errno == EINTR) {
            continue;
        }
        if (ready == 0) {
            return Status::Unavailable;
        }
        return ready > 0 && !(descriptor.revents & POLLNVAL) ? Status::Ok : Status::Error;
    }
}

bool trustedDirectory(const struct stat& node)
{
    return S_ISDIR(node.st_mode) && node.st_uid == 0 && !(node.st_mode & (S_IWGRP | S_IWOTH));
}

bool trustedSocket(const struct stat& node, uid_t owner)
{
    return S_ISSOCK(node.st_mode) && node.st_uid == owner && (node.st_mode & 07777) == 0600;
}

Reply readSnapshot(Request requested, bool& peerClosed)
{
    peerClosed = false;
    const auto uid = ::geteuid();
    if (uid == 0) {
        return {Status::Denied};
    }
    for (const auto* path : {"/run", "/run/lhm-ata"}) {
        struct stat info{};
        if (::lstat(path, &info) != 0) {
            return {socketError(errno)};
        }
        if (!trustedDirectory(info)) {
            return {Status::Denied};
        }
    }
    struct stat before{};
    if (::lstat(systemSocket, &before) != 0) {
        return {socketError(errno)};
    }
    if (!trustedSocket(before, uid)) {
        return {Status::Denied};
    }
    const Socket connection;
    if (connection.fd < 0) {
        return {socketError(errno)};
    }
    sockaddr_un address{};
    static_assert(sizeof(systemSocket) <= sizeof(address.sun_path));
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, systemSocket, sizeof(systemSocket));
    const auto addressLength = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + sizeof(systemSocket));
    const auto deadline = Clock::now() + 4s;
    if (::connect(connection.fd, reinterpret_cast<const sockaddr*>(&address), addressLength) != 0) {
        if (errno != EINPROGRESS) {
            return {socketError(errno)};
        }
        const auto ready = waitFor(connection.fd, POLLOUT, deadline);
        if (ready != Status::Ok) {
            return {ready};
        }
        int error = 0;
        socklen_t size = sizeof(error);
        if (::getsockopt(connection.fd, SOL_SOCKET, SO_ERROR, &error, &size) != 0 || size != sizeof(error)) {
            return {Status::Error};
        }
        if (error != 0) {
            return {socketError(error)};
        }
    }

    // A systemd Accept=yes listener is owned by the root system manager.
    ucred peer{};
    socklen_t peerSize = sizeof(peer);
    struct stat after{};
    if (::getsockopt(connection.fd, SOL_SOCKET, SO_PEERCRED, &peer, &peerSize) != 0
        || peerSize != sizeof(peer) || peer.pid != 1 || peer.uid != 0
        || ::lstat(systemSocket, &after) != 0 || !trustedSocket(after, uid)
        || after.st_dev != before.st_dev || after.st_ino != before.st_ino) {
        return {Status::Denied};
    }

    // An installed v1 helper may have already sent its passive reply and closed.
    const auto request = pollRequest(requested);
    const auto sent = ::send(connection.fd, request.data(), request.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
    if (sent < 0 && errno != EPIPE && errno != ECONNRESET) {
        return {socketError(errno)};
    }
    if (sent >= 0 && static_cast<std::size_t>(sent) != request.size()) {
        return {Status::Error};
    }

    const auto ready = waitFor(connection.fd, POLLIN, deadline);
    if (ready != Status::Ok) {
        return {ready};
    }
    std::array<char, maxFrameBytes> frame{};
    const auto count = ::recv(connection.fd, frame.data(), frame.size(), MSG_TRUNC);
    if (count < 0) {
        peerClosed = errno == ECONNRESET;
        return {socketError(errno)};
    }
    if (count == 0) {
        peerClosed = true;
        return {Status::Unavailable};
    }
    if (static_cast<std::size_t>(count) > frame.size()) {
        return {Status::Error};
    }
    Version version;
    if (auto records = decode({frame.data(), static_cast<std::size_t>(count)}, &version)) {
        return {Status::Ok, std::move(*records), version != Version::Legacy,
            version == Version::BadBlocks || version == Version::Diagnostics, version == Version::Diagnostics};
    }
    return {Status::Error};
}
}

Reply readSystem(PollMode mode)
{
    bool peerClosed = false;
    if (mode == PollMode::Temperature)
        return readSnapshot({mode, Version::Temperature}, peerClosed);
    static std::atomic preferred{Version::Diagnostics};
    const auto version = preferred.load(std::memory_order_relaxed);
    auto reply = readSnapshot({mode, version}, peerClosed);
    // Allow the single-connection systemd listener to retire the old instance
    // before retrying after an older helper rejects an unknown request.
    if (version == Version::Diagnostics && peerClosed) {
        std::this_thread::sleep_for(50ms);
        reply = readSnapshot({mode, Version::BadBlocks}, peerClosed);
    }
    if (version != Version::Temperature && peerClosed) {
        std::this_thread::sleep_for(50ms);
        reply = readSnapshot({mode, Version::Temperature}, peerClosed);
    }
    if (reply.status == Status::Ok) {
        preferred.store(reply.supportsDiagnostics ? Version::Diagnostics : reply.supportsBadBlocks
            ? Version::BadBlocks : Version::Temperature, std::memory_order_relaxed);
    }
    return reply;
}

}
