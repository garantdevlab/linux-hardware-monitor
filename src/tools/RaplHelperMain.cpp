#include "tools/RaplHelper.h"
#include "sensors/UmcTimingSnapshot.h"

#include <charconv>
#include <csignal>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace {
using lhm::rapl::helper::Collector;
using lhm::rapl::helper::serve;
using lhm::rapl::helper::validActivation;

constexpr int activationFd = 3;
constexpr int directoryFlags = O_PATH | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW;
constexpr char sessionDirectory[] = "lhm-rapl";
constexpr char socketName[] = "rapl.sock";
volatile std::sig_atomic_t stopRequested = 0;

class FileDescriptor {
public:
    explicit FileDescriptor(int fd) : fd(fd) {}
    ~FileDescriptor() { if (fd >= 0) ::close(fd); }
    FileDescriptor(const FileDescriptor&) = delete;
    FileDescriptor& operator=(const FileDescriptor&) = delete;

    const int fd;
};

class OwnedSocketPath {
public:
    OwnedSocketPath(int parent, const struct stat& created) : m_parent(parent), m_created(created) {}
    ~OwnedSocketPath()
    {
        struct stat current{};
        if (::fstatat(m_parent, socketName, &current, AT_SYMLINK_NOFOLLOW) == 0
            && S_ISSOCK(current.st_mode) && current.st_dev == m_created.st_dev && current.st_ino == m_created.st_ino) {
            ::unlinkat(m_parent, socketName, 0);
        }
    }
    OwnedSocketPath(const OwnedSocketPath&) = delete;
    OwnedSocketPath& operator=(const OwnedSocketPath&) = delete;

private:
    const int m_parent;
    const struct stat m_created;
};

void stop(int)
{
    stopRequested = 1;
}

bool stopping()
{
    return stopRequested != 0;
}

std::optional<uid_t> allowedUid(QByteArrayView input)
{
    uid_t uid = 0;
    const auto end = input.data() + input.size();
    const auto result = std::from_chars(input.data(), end, uid);
    if (result.ec != std::errc{} || result.ptr != end || uid == 0 || uid == std::numeric_limits<uid_t>::max()) {
        return std::nullopt;
    }
    return uid;
}

int openDirectory(const QByteArray& path)
{
    if (!path.startsWith('/') || path.size() == 1) {
        return -1;
    }
    int fd = ::open("/", directoryFlags);
    if (fd < 0) {
        return -1;
    }
    for (const auto& component : path.sliced(1).split('/')) {
        const FileDescriptor parent(fd);
        if (component.isEmpty() || component == "." || component == "..") {
            return -1;
        }
        fd = ::openat(parent.fd, component.constData(), directoryFlags);
        if (fd < 0) {
            return -1;
        }
    }
    return fd;
}

bool privateDirectory(int fd, uid_t uid)
{
    struct stat info{};
    return fd >= 0 && ::fstat(fd, &info) == 0 && S_ISDIR(info.st_mode) && info.st_uid == uid
        && (info.st_mode & 07777) == 0700;
}

const char* runSession(uid_t uid, Collector& collector)
{
    const auto runtimePath = qgetenv("XDG_RUNTIME_DIR");
    const FileDescriptor runtime(openDirectory(runtimePath));
    if (!privateDirectory(runtime.fd, uid)) {
        return "socket-unavailable";
    }
    ::umask(0077);
    if (::mkdirat(runtime.fd, sessionDirectory, 0700) != 0 && errno != EEXIST) {
        return "socket-unavailable";
    }
    const FileDescriptor directory(::openat(runtime.fd, sessionDirectory, directoryFlags));
    if (!privateDirectory(directory.fd, uid)) {
        return "socket-unavailable";
    }

    sockaddr_un address{};
    const auto sessionPath = runtimePath + '/' + sessionDirectory + '/' + socketName;
    // Bind through the held private directory even if an ancestor is renamed.
    const auto bindPath = "/proc/self/fd/" + QByteArray::number(directory.fd) + '/' + socketName;
    const auto fits = [&](const QByteArray& path) {
        return path.size() < static_cast<qsizetype>(sizeof(address.sun_path));
    };
    const FileDescriptor listener(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    if (listener.fd < 0 || !fits(sessionPath) || !fits(bindPath)) {
        return "socket-unavailable";
    }
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, bindPath.constData(), static_cast<size_t>(bindPath.size()));
    const auto size = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + static_cast<size_t>(bindPath.size()) + 1);
    if (::bind(listener.fd, reinterpret_cast<const sockaddr*>(&address), size) != 0) {
        return "socket-unavailable";
    }
    struct stat created{};
    if (::fstatat(directory.fd, socketName, &created, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISSOCK(created.st_mode)
        || created.st_uid != uid) {
        return "socket-unavailable";
    }
    const OwnedSocketPath cleanup(directory.fd, created);
    if (::listen(listener.fd, 8) != 0) {
        return "socket-unavailable";
    }
    return serve(listener.fd, uid, collector, stopping, lhm::readHostUmcSnapshotFrame) ? "stopped" : "io-error";
}

int finish(const char* token, int status)
{
    std::puts(token);
    return status;
}
}

int main(int argc, char** argv)
{
    if ((argc != 4 && argc != 5) || QByteArrayView(argv[2]) != "--allow-uid") {
        return finish("invalid-arguments", 2);
    }
    const auto mode = QByteArrayView(argv[1]);
    const bool system = mode == "--system";
    const bool includeCores = argc == 5;
    if ((!system && mode != "--session")
        || (includeCores && (!system || QByteArrayView(argv[4]) != "--include-cores"))) {
        return finish("invalid-arguments", 2);
    }
    const auto uid = allowedUid(argv[3]);
    if (!uid) {
        return finish("invalid-arguments", 2);
    }
    const auto effective = ::geteuid();
    if (effective == 0 || ::getuid() == 0) {
        return finish("root-refused", 1);
    }
    if (!system && *uid != effective) {
        return finish("invalid-arguments", 2);
    }

    struct sigaction action{};
    action.sa_handler = stop;
    if (::sigemptyset(&action.sa_mask) != 0 || ::sigaction(SIGTERM, &action, nullptr) != 0
        || ::sigaction(SIGINT, &action, nullptr) != 0) {
        return finish("io-error", 1);
    }
    Collector collector(QStringLiteral("/sys"), QStringLiteral("/proc"));
    if (system) {
        if (!validActivation(activationFd, lhm::rapl::ipc::systemSocket, qgetenv("LISTEN_PID"), qgetenv("LISTEN_FDS"))) {
            return finish("socket-unavailable", 1);
        }
        const FileDescriptor listener(activationFd);
        const bool stopped = serve(listener.fd, *uid, collector, stopping, lhm::readHostUmcSnapshotFrame);
        return finish(stopped ? "stopped" : "io-error", stopped ? 0 : 1);
    }
    const auto result = runSession(*uid, collector);
    return finish(result, std::strcmp(result, "stopped") == 0 ? 0 : 1);
}
