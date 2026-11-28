#include "sensors/StorageIoSource.h"
#include "sensors/StorageInventory.h"
#include "sensors/SysfsInput.h"

#include <QHash>
#include <QFileInfo>
#include <QJsonArray>
#include <QtEndian>
#include <algorithm>
#include <array>
#include <cerrno>
#include <limits>

namespace lhm {
namespace {
using namespace std::chrono_literals;
using namespace Qt::StringLiterals;
using storage::Block;
using storage::Disk;

const auto activitySource = QStringLiteral("storage-activity");
constexpr quint64 sectorBytes = 512;

enum class Metric { ReadRate, WriteRate, Busy, SessionRead, SessionWritten };

struct Field {
    Metric metric;
    const char* channel;
    const char* name;
    const char* unit;
    const char* description;

    bool isTotal() const { return metric == Metric::SessionRead || metric == Metric::SessionWritten; }
};

constexpr std::array fields{
    Field{Metric::ReadRate, "read_rate", QT_TRANSLATE_NOOP("StorageIoSource", "Read speed"), "B/s",
          QT_TRANSLATE_NOOP("StorageIoSource",
              "Average read speed between the last two samples.")},
    Field{Metric::WriteRate, "write_rate", QT_TRANSLATE_NOOP("StorageIoSource", "Write speed"), "B/s",
          QT_TRANSLATE_NOOP("StorageIoSource",
              "Average write speed between the last two samples.")},
    Field{Metric::Busy, "busy", QT_TRANSLATE_NOOP("StorageIoSource", "Total busy"), "%",
          QT_TRANSLATE_NOOP("StorageIoSource",
              "Estimated share of the last sample interval when the drive was handling I/O, including TRIM and cache flushes. Uses the highest share if the NVMe drive exposes several namespaces.")},
    Field{Metric::SessionRead, "session_read", QT_TRANSLATE_NOOP("StorageIoSource", "Read this session"), "B",
          QT_TRANSLATE_NOOP("StorageIoSource",
              "Data read from the drive since monitoring began in this session.")},
    Field{Metric::SessionWritten, "session_written", QT_TRANSLATE_NOOP("StorageIoSource", "Written this session"), "B",
          QT_TRANSLATE_NOOP("StorageIoSource",
              "Data written to the drive since monitoring began in this session.")},
};

struct Counters {
    quint64 readSectors;
    quint64 writtenSectors;
    quint64 busyMs;
};

struct Observation {
    Block block;
    std::pair<quint64, quint64> directory;
    std::optional<quint64> diskSequence;
    Counters counters;
    StorageIoSource::Clock::time_point time;
};

struct Totals {
    quint64 readBytes = 0;
    quint64 writtenBytes = 0;
};

struct Interval {
    Totals totals;
    double readRate = 0;
    double writeRate = 0;
    double busy = 0;
};

struct Session {
    QList<Observation> previous;
    Totals totals;
};

LocalizedText activityText(const char* text)
{
    return {"StorageIoSource", text};
}

SensorId sensorId(const Disk& disk, const Field& field)
{
    return {activitySource, disk.sensorKey, QString::fromLatin1(field.channel), activitySource};
}

QList<SensorMetadata> catalog(const QList<Disk>& disks)
{
    QList<SensorMetadata> result;
    const auto name = QStringLiteral("sysfs");
    for (const auto& disk : disks) {
        auto component = disk.component;
        if (!disk.nvme) {
            component.groupSource = QStringLiteral("storage-smart");
        }
        int order = 0;
        for (const auto& field : fields) {
            const auto unit = QString::fromLatin1(field.unit);
            SensorMetadata metadata{sensorId(disk, field), {}, name, name,
                QString::fromLatin1(field.channel), unit, unit, component};
            metadata.localizedName = activityText(field.name);
            metadata.displayOrder = order++;
            metadata.trackStatistics = !field.isTotal();
            metadata.detail = activityText(field.description);
            result.append(std::move(metadata));
        }
    }
    return result;
}

std::optional<Counters> parseCounters(const QByteArray& data)
{
    const auto values = data.simplified().split(' ');
    // The original 11 fields precede optional discard and flush counters.
    std::array<quint64, 11> counters{};
    if (values.size() < static_cast<qsizetype>(counters.size())) {
        return std::nullopt;
    }
    for (size_t i = 0; i < counters.size(); ++i) {
        const auto value = sysfsInput::unsignedNumber<quint64>(values.at(static_cast<qsizetype>(i)));
        if (!value) {
            return std::nullopt;
        }
        counters[i] = *value;
    }
    return Counters{counters[2], counters[6], counters[9]};
}

bool matchesDisk(const Disk& disk, const sysfsInput::PolicyDirectory& directory)
{
    if (disk.nvme) {
        const auto serial = directory.read(QStringLiteral("device/serial")).data.trimmed();
        const auto model = directory.read(QStringLiteral("device/model")).data;
        return QString::fromUtf8(serial) == disk.serial && QString::fromUtf8(model).simplified() == disk.component.name;
    }
    // Udev may still hold the previous device's properties when a block
    // number is reused. Cross-check native ATA identity against the kernel.
    if (directory.read(QStringLiteral("device/vendor")).data.trimmed() != "ATA") {
        return true;
    }
    if (!disk.wwn.isEmpty()) {
        const auto wwid = directory.read(QStringLiteral("device/wwid")).data.trimmed();
        if (wwid.startsWith("naa.") && storage::normalizeWwn(QString::fromLatin1(wwid)) != disk.wwn) {
            return false;
        }
    }
    const auto page = directory.read(QStringLiteral("device/vpd_pg80")).data;
    if (!disk.serial.isEmpty() && page.size() > 4 && page[1] == '\x80'
        && qFromBigEndian<quint16>(page.constData() + 2) == page.size() - 4) {
        return QString::fromUtf8(page.sliced(4).trimmed()) == disk.serial;
    }
    return true;
}

std::optional<quint64> diskSequence(const sysfsInput::PolicyDirectory& directory)
{
    return sysfsInput::unsignedNumber<quint64>(directory.read(QStringLiteral("diskseq")).data);
}

struct CounterRead {
    SensorStatus status = SensorStatus::Fresh;
    AvailabilityReason reason = AvailabilityReason::Unknown;
    QString code = u"read"_s;
    QString failedBlock = {};
    int error = 0;
    bool statAttempted = false;
};

CounterRead observe(const Disk& disk, const StorageIoSource::Now& now, QList<Observation>& observations)
{
    bool statAttempted = false;
    for (const auto& block : disk.blocks) {
        // Pin the directory so a reattached block cannot replace it between reads.
        const sysfsInput::PolicyDirectory directory(block.path);
        const auto name = QFileInfo(block.path).fileName();
        if (!directory.identity) {
            const auto error = directory.errorNumber();
            return {directory.status, error == EACCES || error == EPERM ? AvailabilityReason::AccessDenied
                : AvailabilityReason::ReadError, u"block_directory_open_failed"_s, name, error, statAttempted};
        }
        const auto sequence = diskSequence(directory);
        if (!matchesDisk(disk, directory)) {
            return {SensorStatus::Unavailable, AvailabilityReason::IdentityUnverified, u"device_identity_unverified"_s,
                    name, 0, statAttempted};
        }
        statAttempted = true;
        const auto input = directory.read(QStringLiteral("stat"));
        const auto time = now();
        if (input.status != SensorStatus::Fresh) {
            const auto error = input.errorNumber;
            const bool denied = error == EACCES || error == EPERM;
            const bool missing = error == ENOENT || error == ENOTDIR;
            return {input.status, denied ? AvailabilityReason::AccessDenied
                : missing ? AvailabilityReason::FieldMissing : AvailabilityReason::ReadError,
                denied ? u"access_denied"_s : missing ? u"stat_missing"_s : u"stat_read_error"_s,
                name, error, true};
        }
        const auto counters = parseCounters(input.data);
        if (!counters) {
            return {SensorStatus::Error, AvailabilityReason::InvalidSample, u"invalid_stat"_s, name, 0, true};
        }
        if (sequence != diskSequence(directory)) {
            return {SensorStatus::Unavailable, AvailabilityReason::IdentityUnverified, u"disk_sequence_changed"_s,
                    name, 0, true};
        }
        observations.append({block, *directory.identity, sequence, *counters, time});
    }
    return {.statAttempted = statAttempted};
}

bool accumulate(quint64 sectors, double seconds, quint64& total, double& rate)
{
    if (sectors > (std::numeric_limits<quint64>::max() - total) / sectorBytes) {
        return false;
    }
    const auto bytes = sectors * sectorBytes;
    total += bytes;
    rate += static_cast<double>(bytes) / seconds;
    return true;
}

std::optional<Interval> measure(const Session& session, const QList<Observation>& current, QString& result)
{
    result = u"waiting_for_pair"_s;
    if (session.previous.isEmpty())
        return std::nullopt;
    result = u"namespace_set_changed"_s;
    if (session.previous.size() != current.size()) {
        return std::nullopt;
    }
    Interval interval{session.totals};
    for (qsizetype i = 0; i < current.size(); ++i) {
        const auto& before = session.previous.at(i);
        const auto& after = current.at(i);
        const auto seconds = std::chrono::duration<double>(after.time - before.time).count();
        const auto& a = before.counters;
        const auto& b = after.counters;
        result = u"block_identity_changed"_s;
        if (before.block != after.block || before.directory != after.directory || before.diskSequence != after.diskSequence) {
            return std::nullopt;
        }
        result = u"nonpositive_interval"_s;
        if (seconds <= 0) {
            return std::nullopt;
        }
        result = u"counter_reset"_s;
        if (b.readSectors < a.readSectors || b.writtenSectors < a.writtenSectors || b.busyMs < a.busyMs) {
            return std::nullopt;
        }
        result = u"byte_total_overflow"_s;
        if (!accumulate(b.readSectors - a.readSectors, seconds, interval.totals.readBytes, interval.readRate)
            || !accumulate(b.writtenSectors - a.writtenSectors, seconds, interval.totals.writtenBytes, interval.writeRate)) {
            return std::nullopt;
        }
        const auto busy = static_cast<double>(b.busyMs - a.busyMs) / (10.0 * seconds);
        // Namespace requests can overlap. Their busy intervals cannot be added.
        interval.busy = std::max(interval.busy, std::min(busy, 100.0));
    }
    result = u"accepted"_s;
    return interval;
}

QJsonArray counterPoints(const QList<Observation>& observations)
{
    QJsonArray points;
    for (const auto& point : observations) {
        points.append(QJsonObject{
            {u"block"_s, QFileInfo(point.block.path).fileName()}, {u"namespace_id"_s, qint64(point.block.namespaceId)},
            {u"disk_sequence"_s, point.diskSequence ? QJsonValue(QString::number(*point.diskSequence)) : QJsonValue::Null},
            {u"monotonic_ns"_s, QString::number(std::chrono::duration_cast<std::chrono::nanoseconds>(
                 point.time.time_since_epoch()).count())},
            {u"read_sectors"_s, QString::number(point.counters.readSectors)},
            {u"written_sectors"_s, QString::number(point.counters.writtenSectors)},
            {u"busy_ms"_s, QString::number(point.counters.busyMs)}});
    }
    return points;
}

QJsonObject appendSamples(QList<SensorSample>& samples, const Disk& disk, Session& session, const StorageIoSource::Now& now)
{
    QList<Observation> current;
    current.reserve(disk.blocks.size());
    const auto read = observe(disk, now, current);
    const bool valid = read.status == SensorStatus::Fresh;
    auto pairStatus = u"stat_unavailable"_s;
    const auto interval = valid ? measure(session, current, pairStatus) : std::nullopt;
    const bool hadBaseline = !session.previous.isEmpty();
    const auto receivedAt = QDateTime::currentDateTimeUtc();
    QJsonObject record{{u"field"_s, u"block_io_counters"_s}, {u"api"_s, u"sysfs_block_stat"_s},
        {u"request_attempted"_s, read.statAttempted}, {u"status"_s, read.code},
        {u"sampled_at"_s, receivedAt.toString(Qt::ISODateWithMs)}, {u"pair_status"_s, pairStatus},
        {u"sector_bytes"_s, static_cast<int>(sectorBytes)},
        {u"before"_s, counterPoints(session.previous)}, {u"after"_s, counterPoints(current)},
        {u"publication_reason"_s, u"input_for_storage_activity"_s}};
    if (!read.failedBlock.isEmpty())
        record.insert(u"failed_block"_s, read.failedBlock);
    if (read.error)
        record.insert(u"errno"_s, read.error);
    session.previous = valid ? std::move(current) : QList<Observation>{};
    if (interval) {
        session.totals = interval->totals;
        record.insert(u"read_rate_bytes_per_second"_s, interval->readRate);
        record.insert(u"write_rate_bytes_per_second"_s, interval->writeRate);
        record.insert(u"busy_percent"_s, interval->busy);
    }
    if (valid) {
        record.insert(u"session_read_bytes"_s, QString::number(session.totals.readBytes));
        record.insert(u"session_written_bytes"_s, QString::number(session.totals.writtenBytes));
    }
    for (const auto& field : fields) {
        SensorReading reading{std::nullopt, QString::fromLatin1(field.unit), {}, read.status};
        reading.thresholdComparable = !field.isTotal();
        if (!valid) {
            reading.availabilityReason = read.reason;
            reading.detail = read.status == SensorStatus::Unavailable
                ? activityText(QT_TRANSLATE_NOOP("StorageIoSource", "Block I/O counters are unavailable."))
                : activityText(QT_TRANSLATE_NOOP("StorageIoSource", "Could not read block I/O counters."));
        } else if (!interval && !field.isTotal()) {
            reading.status = SensorStatus::Unavailable;
            reading.availabilityReason = !hadBaseline ? AvailabilityReason::WaitingForPair
                : pairStatus == u"byte_total_overflow" ? AvailabilityReason::InvalidSample : AvailabilityReason::CounterReset;
            reading.detail = hadBaseline
                ? activityText(QT_TRANSLATE_NOOP("StorageIoSource", "Block I/O baseline reset."))
                : activityText(QT_TRANSLATE_NOOP("StorageIoSource", "Waiting for a second valid I/O sample."));
        } else {
            reading.receivedAt = receivedAt;
            reading.sampledAt = session.previous.back().time;
            switch (field.metric) {
            case Metric::ReadRate: reading.value = interval->readRate; break;
            case Metric::WriteRate: reading.value = interval->writeRate; break;
            case Metric::Busy: reading.value = interval->busy; break;
            case Metric::SessionRead: reading.raw = StorageValue{session.totals.readBytes}; break;
            case Metric::SessionWritten: reading.raw = StorageValue{session.totals.writtenBytes}; break;
            }
        }
        samples.append({sensorId(disk, field), std::move(reading)});
    }
    return record;
}
}

struct StorageIoSource::State {
    QString sysRoot;
    QString udevData;
    Now now;
    QList<Disk> disks = {};
    QHash<QString, Session> sessions = {};
    QList<telemetry::QueryObservation> observations = {};
    bool catalogUpdated = false;
};

StorageIoSource::StorageIoSource(QString sysRoot, QString udevData, Now now)
    : m_state(std::make_unique<State>(State{std::move(sysRoot), std::move(udevData), std::move(now)}))
{}

StorageIoSource::~StorageIoSource() = default;

QString StorageIoSource::sourceId() const
{
    return activitySource;
}

std::chrono::milliseconds StorageIoSource::pollInterval() const
{
    return 1s;
}

QList<SensorMetadata> StorageIoSource::discover()
{
    suspend();
    m_state->disks = storage::inventory(m_state->sysRoot, m_state->udevData);
    m_state->catalogUpdated = false;
    return catalog(m_state->disks);
}

QList<SensorSample> StorageIoSource::read()
{
    m_state->observations.clear();
    auto disks = storage::inventory(m_state->sysRoot, m_state->udevData);
    if (disks != m_state->disks) {
        for (const auto& previous : std::as_const(m_state->disks)) {
            if (std::ranges::find(disks, previous.sensorKey, &Disk::sensorKey) == disks.end()) {
                if (auto session = m_state->sessions.find(previous.sensorKey); session != m_state->sessions.end()) {
                    session->previous.clear();
                }
            }
        }
        m_state->disks = std::move(disks);
        m_state->catalogUpdated = true;
    }
    QList<SensorSample> samples;
    for (const auto& disk : std::as_const(m_state->disks)) {
        auto record = appendSamples(samples, disk, m_state->sessions[disk.sensorKey], m_state->now);
        m_state->observations.append({std::move(record), std::nullopt, disk.sensorKey});
    }
    return samples;
}

std::optional<telemetry::SourceObservation> StorageIoSource::telemetryObservation() const
{
    if (m_state->observations.isEmpty())
        return std::nullopt;
    return telemetry::SourceObservation{.domains = {}, .queries = m_state->observations};
}

std::optional<QList<SensorMetadata>> StorageIoSource::takeUpdatedCatalog()
{
    return std::exchange(m_state->catalogUpdated, false) ? std::optional{catalog(m_state->disks)} : std::nullopt;
}

void StorageIoSource::suspend() noexcept
{
    m_state->observations.clear();
    for (auto& session : m_state->sessions) {
        session.previous.clear();
    }
}
}
