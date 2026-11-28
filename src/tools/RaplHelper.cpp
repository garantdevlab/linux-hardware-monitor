#include "tools/RaplHelper.h"
#include "sensors/UmcTimingSnapshot.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <fcntl.h>
#include <limits>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace lhm::rapl::helper {
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr auto ioTimeout = 75ms;
constexpr auto stopPollInterval = 25ms;

class Connection {
public:
    explicit Connection(int fd) : fd(fd) {}
    ~Connection() { ::close(fd); }
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    const int fd;
};

enum class Ready { Yes, Timeout, Stopped, Error };

Ready waitFor(int fd, short events, const std::function<bool()>& stopping, Clock::time_point deadline)
{
    while (!stopping()) {
        const auto remaining = deadline - Clock::now();
        if (remaining <= 0ms) {
            return Ready::Timeout;
        }
        pollfd descriptor{fd, events, 0};
        const auto interval = std::min(std::chrono::ceil<std::chrono::milliseconds>(remaining), stopPollInterval);
        const auto result = ::poll(&descriptor, 1, static_cast<int>(interval.count()));
        if (result > 0) {
            return (descriptor.revents & events) ? Ready::Yes : Ready::Error;
        }
        if (result < 0 && errno != EINTR) {
            return Ready::Error;
        }
    }
    return Ready::Stopped;
}

enum class RequestKind { Rapl, UmcLegacy, UmcExtended };

ipc::Status readRequest(int fd, const std::function<bool()>& stopping, RequestKind& kind)
{
    const auto deadline = Clock::now() + ioTimeout;
    std::array<char, ipc::requestSize> bytes;
    while (true) {
        const auto ready = waitFor(fd, POLLIN, stopping, deadline);
        if (ready != Ready::Yes) {
            return ready == Ready::Timeout ? ipc::Status::TimedOut : ipc::Status::IoError;
        }
        iovec payload{bytes.data(), bytes.size()};
        msghdr message{};
        message.msg_iov = &payload;
        message.msg_iovlen = 1;
        const auto size = ::recvmsg(fd, &message, MSG_TRUNC);
        if (size < 0 && (errno == EINTR || errno == EAGAIN)) {
            continue;
        }
        if (size < 0) {
            return ipc::Status::IoError;
        }
        if ((message.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) || size != ipc::requestSize) {
            return ipc::Status::ProtocolError;
        }
        const QByteArrayView frame(bytes.data(), size);
        if (frame == ipc::umcRequest()) {
            kind = RequestKind::UmcLegacy;
        } else if (frame == ipc::umcExtendedRequest()) {
            kind = RequestKind::UmcExtended;
        } else if (!ipc::validRequest(frame)) {
            return ipc::Status::ProtocolError;
        }
        return ipc::Status::Ok;
    }
}

void writeFrame(int fd, const QByteArray& bytes, const std::function<bool()>& stopping)
{
    if (bytes.isEmpty()) {
        return;
    }
    const auto deadline = Clock::now() + ioTimeout;
    while (waitFor(fd, POLLOUT, stopping, deadline) == Ready::Yes) {
        const auto size = ::send(fd, bytes.constData(), static_cast<size_t>(bytes.size()), MSG_NOSIGNAL);
        if (size >= 0 || (errno != EINTR && errno != EAGAIN)) {
            return;
        }
    }
}

void writeReply(int fd, const ipc::Batch& batch, const std::function<bool()>& stopping)
{
    writeFrame(fd, ipc::encode(batch), stopping);
}

bool socketProperty(int fd, int property, int expected)
{
    int value = 0;
    socklen_t size = sizeof(value);
    return ::getsockopt(fd, SOL_SOCKET, property, &value, &size) == 0 && size == sizeof(value) && value == expected;
}

bool authorized(int fd, uid_t allowedUid)
{
    ucred peer{};
    socklen_t size = sizeof(peer);
    return ::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) == 0 && size == sizeof(peer)
        && peer.uid == allowedUid;
}

bool counterRegressed(const Counter& previous, const Counter& current)
{
    return perfCountRegressed(previous.value, current.value) || current.enabledNs < previous.enabledNs
        || current.runningNs < previous.runningNs;
}
}

Collector::Collector(QString sysRoot, QString procRoot, Perf::Reader reader, CollectionScope scope,
                     ResumeTracker::BootOffsetReader bootOffset)
    : m_sysRoot(std::move(sysRoot)), m_procRoot(std::move(procRoot)), m_perf(std::move(reader)), m_scope(scope),
      m_resume(std::move(bootOffset)) {}

Collector::Catalog Collector::discover() const
{
    Catalog catalog;
    catalog.topology = discoverTopology(m_sysRoot, m_procRoot);
    const auto scope = m_scope == CollectionScope::PackageAndCores ? Perf::DiscoveryScope::PackageAndCores
                                                                 : Perf::DiscoveryScope::PackageOnly;
    catalog.events = Perf::discover(m_sysRoot, catalog.topology, &catalog.metadataDenied, scope);
    return catalog;
}

void Collector::rotateSession()
{
    m_session = QUuid::createUuid();
    m_sequence = 0;
}

void Collector::replaceCatalog(Catalog catalog)
{
    m_catalog = std::move(catalog);
    m_perf.reset();
    m_previous.clear();
    rotateSession();
}

ipc::Batch Collector::reply(ipc::Status status)
{
    if (m_sequence == std::numeric_limits<quint64>::max()) {
        rotateSession();
    }
    return {m_session, ++m_sequence, status, {}};
}

ipc::Batch Collector::collect()
{
    const bool resumed = m_resume.resumed(m_sysRoot);
    auto current = discover();
    if (resumed || current != m_catalog) {
        // Reopen the perf events so their accumulated counts start after sleep.
        replaceCatalog(std::move(current));
    }
    if (m_catalog.events.isEmpty()) {
        return reply(m_catalog.metadataDenied ? ipc::Status::Denied : ipc::Status::Unavailable);
    }
    QList<ipc::Record> records;
    // Package domains are sorted first and remain usable if Core fills the v1 batch.
    const auto count = std::min(m_catalog.events.size(), ipc::maxRecords);
    records.reserve(count);
    bool lostPackageDescriptor = false;
    for (qsizetype i = 0; i < count; ++i) {
        const auto& event = m_catalog.events.at(i);
        auto counter = m_perf.read(event, Perf::InterruptPolicy::Return);
        const auto timestamp = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
        const auto previous = m_previous.find(event.domain);
        const bool package = event.domain.scope == Scope::Package;
        if (counter.access == Access::Available && previous != m_previous.end() && counterRegressed(*previous, counter)) {
            if (package) {
                m_perf.reset();
                m_previous.clear();
                rotateSession();
                return reply(ipc::Status::Unavailable);
            }
            // An invalid Core record ends only this domain's interval.
            m_perf.reset(event.domain);
            counter = {Access::Error};
        }
        if (counter.access == Access::Available) {
            m_previous.insert(event.domain, counter);
        } else if (previous != m_previous.end()) {
            m_previous.erase(previous);
            lostPackageDescriptor |= package;
        }
        records.append({event.domain, counter, static_cast<double>(event.joulesPerCount),
                        static_cast<quint64>(timestamp)});
    }

    // Sleep, CPU hotplug and PMU replacement can race an in-flight batch.
    current = discover();
    if (m_resume.resumed(m_sysRoot) || current != m_catalog) {
        replaceCatalog(std::move(current));
        return reply(ipc::Status::Unavailable);
    }
    if (lostPackageDescriptor) {
        rotateSession();
    }
    auto batch = reply(ipc::Status::Ok);
    batch.records = std::move(records);
    return batch;
}

bool validActivation(int fd, QByteArrayView expectedPath, QByteArrayView listenPid, QByteArrayView listenFds)
{
    sockaddr_un address{};
    if (!expectedPath.startsWith('/') || expectedPath.size() >= static_cast<qsizetype>(sizeof(address.sun_path))
        || listenPid != QByteArray::number(::getpid()) || listenFds != "1"
        || !socketProperty(fd, SO_ACCEPTCONN, 1) || !socketProperty(fd, SO_TYPE, SOCK_SEQPACKET)) {
        return false;
    }
    socklen_t length = sizeof(address);
    const auto size = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + static_cast<size_t>(expectedPath.size()) + 1);
    return ::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length) == 0
        && address.sun_family == AF_UNIX && length == size && address.sun_path[expectedPath.size()] == '\0'
        && QByteArrayView(address.sun_path, expectedPath.size()) == expectedPath;
}

bool serve(int listener, uid_t allowedUid, Collector& collector, const std::function<bool()>& stopping,
           const std::function<QByteArray()>& umcSnapshot)
{
    const int status = ::fcntl(listener, F_GETFL);
    const int flags = ::fcntl(listener, F_GETFD);
    if (status < 0 || flags < 0 || ::fcntl(listener, F_SETFL, status | O_NONBLOCK) < 0
        || ::fcntl(listener, F_SETFD, flags | FD_CLOEXEC) < 0) {
        return false;
    }
    auto nextSample = Clock::time_point::min();
    auto nextUmc = Clock::time_point::min();
    while (!stopping()) {
        const auto ready = waitFor(listener, POLLIN, stopping, Clock::time_point::max());
        if (ready != Ready::Yes) {
            return ready == Ready::Stopped;
        }
        const int fd = ::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
        if (fd < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == ECONNABORTED) {
                continue;
            }
            return false;
        }
        const Connection connection(fd);
        if (!authorized(connection.fd, allowedUid)) {
            writeReply(connection.fd, collector.reply(ipc::Status::Denied), stopping);
            continue;
        }
        auto kind = RequestKind::Rapl;
        const auto request = readRequest(connection.fd, stopping, kind);
        if (stopping()) {
            return true;
        }
        if (request != ipc::Status::Ok) {
            writeReply(connection.fd, collector.reply(request), stopping);
            continue;
        }
        const auto now = Clock::now();
        if (kind != RequestKind::Rapl) {
            if (now < nextUmc) {
                writeReply(connection.fd, collector.reply(ipc::Status::Busy), stopping);
                continue;
            }
            nextUmc = now + ipc::sampleInterval;
            auto frame = umcSnapshot ? umcSnapshot() : QByteArray{};
            if (kind == RequestKind::UmcLegacy && frame.size() <= umcSnapshotLimit) {
                frame = legacyUmcSnapshotFrame(frame);
            }
            if (frame.isEmpty() || frame.size() > umcSnapshotLimit) {
                writeReply(connection.fd, collector.reply(ipc::Status::Unavailable), stopping);
            } else {
                writeFrame(connection.fd, frame, stopping);
            }
            continue;
        }
        if (now < nextSample) {
            writeReply(connection.fd, collector.reply(ipc::Status::Busy), stopping);
            continue;
        }
        nextSample = now + ipc::sampleInterval;
        writeReply(connection.fd, collector.collect(), stopping);
    }
    return true;
}
}
