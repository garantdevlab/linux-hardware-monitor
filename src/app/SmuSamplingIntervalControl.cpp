#include "app/SmuSamplingIntervalControl.h"

#include "core/ApplicationSettings.h"

#include <QFile>
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace lhm {
SmuSamplingIntervalControl::SmuSamplingIntervalControl(const QString& socketPath)
    : m_socketPath(QFile::encodeName(socketPath))
{
}

void SmuSamplingIntervalControl::synchronize(std::chrono::milliseconds interval, bool force)
{
    sockaddr_un address{};
    const auto& supported = MonitoringSettings::mainIntervals;
    if (std::ranges::find(supported, interval) == supported.end()
        || !m_socketPath.startsWith('/') || m_socketPath.contains('\0')
        || m_socketPath.size() >= static_cast<qsizetype>(sizeof(address.sun_path))) {
        return;
    }

    struct stat node{};
    if (::lstat(m_socketPath.constData(), &node) != 0 || !S_ISSOCK(node.st_mode)) {
        m_lastDelivery.reset();
        return;
    }
    const Delivery delivery{static_cast<quint64>(node.st_dev), static_cast<quint64>(node.st_ino),
                            node.st_ctim.tv_sec, node.st_ctim.tv_nsec, interval};
    if (!force && m_lastDelivery == delivery) {
        return;
    }
    m_lastDelivery.reset();
    const int socket = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (socket < 0) {
        return;
    }
    address.sun_family = AF_UNIX;
    const auto pathLength = static_cast<std::size_t>(m_socketPath.size()) + 1;
    std::memcpy(address.sun_path, m_socketPath.constData(), pathLength);
    const auto addressLength = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + pathLength);
    const auto payload = QByteArray::number(interval.count());
    const auto sent = ::sendto(socket, payload.constData(), static_cast<std::size_t>(payload.size()), 0,
                               reinterpret_cast<const sockaddr*>(&address), addressLength);
    ::close(socket);
    if (sent == payload.size()) {
        m_lastDelivery = delivery;
    }
}
}
