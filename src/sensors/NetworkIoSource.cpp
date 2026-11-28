#include "sensors/NetworkIoSource.h"

#include "sensors/HardwareComponentDiscovery.h"
#include "sensors/SysfsInput.h"

#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QScopeGuard>
#include <QSet>
#include <array>
#include <cstring>
#include <limits>
#include <linux/if_link.h>
#include <linux/rtnetlink.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>

namespace lhm {
namespace {
using namespace std::chrono_literals;
using namespace Qt::StringLiterals;
using Clock = NetworkIoSource::Clock;
using Counters = NetworkIoSource::LinkCounters;

const auto source = QStringLiteral("network-activity");

struct Metric {
    const char* channel;
    const char* name;
    const char* description;
    bool receive;
    bool rate;
};

constexpr std::array metrics{
    Metric{"rx_rate", QT_TRANSLATE_NOOP("NetworkIoSource", "Receive speed"),
        QT_TRANSLATE_NOOP("NetworkIoSource", "Average receive rate over the last measurement interval."), true, true},
    Metric{"tx_rate", QT_TRANSLATE_NOOP("NetworkIoSource", "Transmit speed"),
        QT_TRANSLATE_NOOP("NetworkIoSource", "Average transmit rate over the last measurement interval."), false, true},
    Metric{"session_rx", QT_TRANSLATE_NOOP("NetworkIoSource", "Received this session"),
        QT_TRANSLATE_NOOP("NetworkIoSource", "Bytes received since monitoring began in this session."), true, false},
    Metric{"session_tx", QT_TRANSLATE_NOOP("NetworkIoSource", "Sent this session"),
        QT_TRANSLATE_NOOP("NetworkIoSource", "Bytes sent since monitoring began in this session."), false, false},
};

struct Adapter {
    QString device;
    SensorComponent component;
    friend bool operator==(const Adapter&, const Adapter&) = default;
};

struct Observation {
    PhysicalNetworkEndpoint endpoint;
    Counters counters;
    Clock::time_point time;
};

struct Session {
    std::optional<Observation> previous;
    Counters totals{0, 0};
};

struct Interval {
    Counters delta;
    double seconds;
};

QList<Adapter> adapters(const QString& sysRoot)
{
    QList<Adapter> result;
    QSet<QString> seen;
    const auto devices = QFileInfo(sysRoot).canonicalFilePath() + QStringLiteral("/devices/");
    const QDir pci(sysRoot + QStringLiteral("/bus/pci/devices"));
    for (const auto& entry : pci.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        const auto device = QFileInfo(pci.filePath(entry)).canonicalFilePath();
        if (!device.startsWith(devices) || QFileInfo(device).fileName() != entry || seen.contains(device)) {
            continue;
        }
        if (auto component = networkAdapterComponent(sysRoot, device)) {
            seen.insert(device);
            result.append({device, std::move(*component)});
        }
    }
    return result;
}

std::optional<Counters> parseLink(QByteArrayView message, int ifindex, const QByteArray& name)
{
    constexpr auto messageHeader = NLMSG_LENGTH(sizeof(ifinfomsg));
    constexpr auto statsPrefix = offsetof(rtnl_link_stats64, tx_bytes) + sizeof(rtnl_link_stats64::tx_bytes);
    if (message.size() < static_cast<qsizetype>(messageHeader)) {
        return std::nullopt;
    }
    nlmsghdr header{};
    ifinfomsg link{};
    std::memcpy(&header, message.data(), sizeof(header));
    std::memcpy(&link, message.data() + NLMSG_HDRLEN, sizeof(link));
    if (header.nlmsg_len < messageHeader || header.nlmsg_len > static_cast<std::size_t>(message.size())
        || header.nlmsg_type != RTM_NEWLINK || header.nlmsg_seq != 1 || link.ifi_index != ifindex) {
        return std::nullopt;
    }

    auto attrs = message.sliced(static_cast<qsizetype>(messageHeader),
                                static_cast<qsizetype>(header.nlmsg_len - messageHeader));
    bool nameMatches = false;
    std::optional<Counters> counters;
    while (attrs.size() >= static_cast<qsizetype>(sizeof(rtattr))) {
        rtattr attr{};
        std::memcpy(&attr, attrs.data(), sizeof(attr));
        if (attr.rta_len < RTA_LENGTH(0) || RTA_ALIGN(attr.rta_len) > attrs.size()) {
            return std::nullopt;
        }
        const auto payload = attrs.sliced(RTA_LENGTH(0), static_cast<qsizetype>(attr.rta_len - RTA_LENGTH(0)));
        if (attr.rta_type == IFLA_IFNAME) {
            nameMatches = payload.size() == name.size() + 1 && payload.back() == '\0'
                && payload.first(name.size()) == name;
        } else if (attr.rta_type == IFLA_STATS64 && payload.size() >= static_cast<qsizetype>(statsPrefix)) {
            rtnl_link_stats64 stats{};
            std::memcpy(&stats, payload.data(), statsPrefix);
            counters = Counters{stats.rx_bytes, stats.tx_bytes};
        }
        attrs = attrs.sliced(RTA_ALIGN(attr.rta_len));
    }
    return nameMatches ? counters : std::nullopt;
}

std::optional<Counters> readLink(int ifindex, const QByteArray& name)
{
    const int fd = ::socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_ROUTE);
    if (fd < 0) {
        return std::nullopt;
    }
    const auto close = qScopeGuard([fd] { ::close(fd); });
    sockaddr_nl kernel{};
    kernel.nl_family = AF_NETLINK;
    struct Request {
        nlmsghdr header;
        ifinfomsg link;
    };
    Request request{};
    request.header.nlmsg_len = NLMSG_LENGTH(sizeof(request.link));
    request.header.nlmsg_type = RTM_GETLINK;
    request.header.nlmsg_flags = NLM_F_REQUEST;
    request.header.nlmsg_seq = 1;
    request.link.ifi_family = AF_UNSPEC;
    request.link.ifi_index = ifindex;
    if (::sendto(fd, &request, request.header.nlmsg_len, 0, reinterpret_cast<const sockaddr*>(&kernel),
                 sizeof(kernel)) != static_cast<ssize_t>(request.header.nlmsg_len)) {
        return std::nullopt;
    }
    pollfd wait{fd, POLLIN, 0};
    if (::poll(&wait, 1, 150) <= 0 || !(wait.revents & POLLIN)) {
        return std::nullopt;
    }

    std::array<char, 32768> buffer;
    sockaddr_nl sender{};
    socklen_t addressLength = sizeof(sender);
    const auto count = ::recvfrom(fd, buffer.data(), buffer.size(), MSG_TRUNC,
                                  reinterpret_cast<sockaddr*>(&sender), &addressLength);
    if (addressLength != sizeof(sender) || sender.nl_family != AF_NETLINK || sender.nl_pid != 0
        || count <= 0 || static_cast<std::size_t>(count) > buffer.size()) {
        return std::nullopt;
    }
    return parseLink(QByteArrayView(buffer.data(), count), ifindex, name);
}

SensorId sensorId(const Adapter& adapter, const Metric& metric)
{
    return {source, adapter.component.key, QString::fromLatin1(metric.channel), source};
}

QList<SensorMetadata> catalog(const QList<Adapter>& devices)
{
    QList<SensorMetadata> result;
    for (const auto& adapter : devices) {
        int order = 0;
        for (const auto& metric : metrics) {
            const auto unit = metric.rate ? QStringLiteral("B/s") : QStringLiteral("B");
            SensorMetadata row{sensorId(adapter, metric), {}, adapter.component.name, QStringLiteral("rtnetlink"),
                QString::fromLatin1(metric.channel), unit, QStringLiteral("B"), adapter.component};
            row.localizedName = {"NetworkIoSource", metric.name};
            row.userDescription = {"NetworkIoSource", metric.description};
            row.displayOrder = order++;
            row.trackStatistics = metric.rate;
            result.append(std::move(row));
        }
    }
    return result;
}

std::optional<Interval> accumulate(const Observation& observation, Session& session)
{
    const auto before = std::exchange(session.previous, observation);
    if (!before || before->endpoint.index != observation.endpoint.index
        || before->endpoint.directory != observation.endpoint.directory || before->time >= observation.time
        || before->counters.received > observation.counters.received || before->counters.sent > observation.counters.sent) {
        return std::nullopt;
    }
    const Counters delta{observation.counters.received - before->counters.received,
                         observation.counters.sent - before->counters.sent};
    constexpr auto maximum = std::numeric_limits<quint64>::max();
    if (delta.received > maximum - session.totals.received || delta.sent > maximum - session.totals.sent) {
        return std::nullopt;
    }
    session.totals.received += delta.received;
    session.totals.sent += delta.sent;
    return Interval{delta, std::chrono::duration<double>(observation.time - before->time).count()};
}

QJsonObject appendSamples(QList<SensorSample>& output, const Adapter& adapter, Session& session,
                          const std::optional<Observation>& observation)
{
    const auto previous = session.previous;
    const auto wallTime = observation ? QDateTime::currentDateTimeUtc() : QDateTime{};
    std::optional<Interval> interval;
    LocalizedText diagnostics;
    if (observation) {
        interval = accumulate(*observation, session);
        const auto& [endpoint, counters, monotonic] = *observation;
        diagnostics = {"NetworkIoSource", "%1", QStringLiteral("rtnetlink · %1 · ifindex=%2 · rx_bytes=%3 · tx_bytes=%4 · sample_ns=%5")
            .arg(QString::fromLatin1(endpoint.name)).arg(endpoint.index).arg(counters.received).arg(counters.sent)
            .arg(std::chrono::duration_cast<std::chrono::nanoseconds>(monotonic.time_since_epoch()).count())};
    } else {
        session.previous.reset();
    }
    for (const auto& metric : metrics) {
        SensorReading reading{std::nullopt, metric.rate ? QStringLiteral("B/s") : QStringLiteral("B"), {},
                              SensorStatus::Unavailable};
        reading.detail = diagnostics;
        if (observation && (!metric.rate || interval)) {
            reading.status = SensorStatus::Fresh;
            reading.receivedAt = wallTime;
            reading.sampledAt = observation->time;
            if (metric.rate) {
                const auto bytes = metric.receive ? interval->delta.received : interval->delta.sent;
                reading.value = static_cast<double>(bytes) / interval->seconds;
            } else {
                reading.raw = StorageValue{metric.receive ? session.totals.received : session.totals.sent};
                reading.thresholdComparable = false;
            }
        }
        output.append({sensorId(adapter, metric), std::move(reading)});
    }
    if (!observation)
        return {};

    const auto snapshot = [](const Observation& point) {
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(point.time.time_since_epoch()).count();
        return QJsonObject{{u"ifindex"_s, point.endpoint.index}, {u"monotonic_ns"_s, QString::number(ns)},
            {u"rx_bytes"_s, QString::number(point.counters.received)}, {u"tx_bytes"_s, QString::number(point.counters.sent)}};
    };
    QJsonArray snapshots;
    if (previous)
        snapshots.append(snapshot(*previous));
    snapshots.append(snapshot(*observation));
    QJsonObject record{{u"snapshots"_s, snapshots}, {u"sampled_at"_s, wallTime.toString(Qt::ISODateWithMs)},
        {u"ifindex"_s, observation->endpoint.index}, {u"unit"_s, u"B"_s},
        {u"pair_status"_s, interval ? u"accepted"_s : previous ? u"counter_discontinuity"_s : u"waiting_for_pair"_s},
        {u"session_rx_bytes"_s, QString::number(session.totals.received)},
        {u"session_tx_bytes"_s, QString::number(session.totals.sent)}};
    if (interval) {
        record.insert(u"interval_seconds"_s, interval->seconds);
        record.insert(u"rx_rate_bytes_per_second"_s, static_cast<double>(interval->delta.received) / interval->seconds);
        record.insert(u"tx_rate_bytes_per_second"_s, static_cast<double>(interval->delta.sent) / interval->seconds);
    }
    return record;
}
}

std::optional<PhysicalNetworkEndpoint> physicalNetworkEndpoint(const QString& sysRoot, const QString& pci)
{
    const QDir interfaces(pci + QStringLiteral("/net"));
    std::optional<PhysicalNetworkEndpoint> result;
    for (const auto& name : interfaces.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        if (name == u"lo")
            continue;
        const auto path = interfaces.filePath(name);
        const auto classPath = sysRoot + QStringLiteral("/class/net/") + name;
        if (QFileInfo(classPath).canonicalFilePath() != path
            || QFileInfo(path + QStringLiteral("/device")).canonicalFilePath() != pci) {
            continue;
        }
        const sysfsInput::PolicyDirectory directory(path);
        const auto ifindex = sysfsInput::unsignedNumber<int>(directory.read(QStringLiteral("ifindex")).data);
        if (!directory.identity || !ifindex || *ifindex <= 0) {
            continue;
        }
        if (result) {
            return std::nullopt; // A physical function must map to one unambiguous interface.
        }
        result = PhysicalNetworkEndpoint{QFile::encodeName(name), *ifindex, *directory.identity};
    }
    return result;
}

struct NetworkIoSource::State {
    QString sysRoot;
    ReadCounters counters;
    Now now;
    QList<Adapter> devices = {};
    QHash<QString, Session> sessions = {};
    QList<telemetry::QueryObservation> observations = {};
    bool catalogChanged = false;
};

NetworkIoSource::NetworkIoSource(QString sysRoot, ReadCounters readCounters, Now now)
    : m_state(std::make_unique<State>(State{std::move(sysRoot), readCounters ? std::move(readCounters) : readLink,
                                            std::move(now)}))
{}

NetworkIoSource::~NetworkIoSource() = default;

QString NetworkIoSource::sourceId() const { return source; }

std::chrono::milliseconds NetworkIoSource::pollInterval() const { return 1s; }

QList<SensorMetadata> NetworkIoSource::discover()
{
    m_state->devices = adapters(m_state->sysRoot);
    m_state->catalogChanged = false;
    return catalog(m_state->devices);
}

QList<SensorSample> NetworkIoSource::read()
{
    m_state->observations.clear();
    auto devices = adapters(m_state->sysRoot);
    if (devices != m_state->devices) {
        for (const auto& previous : m_state->devices) {
            if (!devices.contains(previous)) {
                m_state->sessions[previous.component.key].previous.reset();
            }
        }
        m_state->devices = std::move(devices);
        m_state->catalogChanged = true;
    }
    QList<SensorSample> result;
    for (const auto& adapter : m_state->devices) {
        std::optional<Observation> observation;
        auto status = u"no_unique_physical_endpoint"_s;
        bool attempted = false;
        if (const auto endpoint = physicalNetworkEndpoint(m_state->sysRoot, adapter.device)) {
            attempted = true;
            const auto counters = m_state->counters(endpoint->index, endpoint->name);
            const auto time = m_state->now();
            // A replacement or rename during RTM_GETLINK must not attach the returned counters to this sample.
            if (counters && endpoint == physicalNetworkEndpoint(m_state->sysRoot, adapter.device)) {
                observation = Observation{*endpoint, *counters, time};
                status = u"read"_s;
            } else {
                status = counters ? u"interface_identity_changed"_s : u"counter_query_failed"_s;
            }
        }
        auto record = appendSamples(result, adapter, m_state->sessions[adapter.component.key], observation);
        record.insert(u"field"_s, u"link_byte_counters"_s);
        record.insert(u"api"_s, u"rtnetlink_RTM_GETLINK_IFLA_STATS64"_s);
        record.insert(u"device"_s, QJsonObject{{u"pci_bdf"_s, QFileInfo(adapter.device).fileName()}});
        record.insert(u"status"_s, status);
        record.insert(u"request_attempted"_s, attempted);
        record.insert(u"publication_reason"_s, u"input_for_network_activity"_s);
        m_state->observations.append({std::move(record)});
    }
    return result;
}

std::optional<telemetry::SourceObservation> NetworkIoSource::telemetryObservation() const
{
    if (m_state->observations.isEmpty())
        return std::nullopt;
    return telemetry::SourceObservation{.domains = {}, .queries = m_state->observations};
}

std::optional<QList<SensorMetadata>> NetworkIoSource::takeUpdatedCatalog()
{
    return std::exchange(m_state->catalogChanged, false) ? std::optional{catalog(m_state->devices)} : std::nullopt;
}

void NetworkIoSource::suspend() noexcept
{
    m_state->observations.clear();
    for (auto& session : m_state->sessions) {
        session.previous.reset();
    }
}
}
