#include "sensors/AtaVolumeSource.h"
#include "sensors/AtaSmartClient.h"
#include "sensors/AtaSmartPolling.h"
#include "sensors/StorageInventory.h"

#include <QLocale>
#include <QTimeZone>
#include <algorithm>

namespace lhm {
namespace {
using namespace std::chrono_literals;
using storage::Disk;

const auto source = QString::fromLatin1(AtaVolumeSource::Id);
const auto quantity = QStringLiteral("storage-smart");
const auto bytesUnit = QStringLiteral("B");
constexpr std::uint64_t raw48Maximum = (std::uint64_t{1} << 48) - 1;
constexpr std::uint64_t gibibyte = std::uint64_t{1} << 30;

struct Field {
    const char* channel;
    const char* name;
    const char* nameContext;
    const char* description;
    std::optional<std::uint64_t> ata::Record::*raw;
    std::uint64_t unitBytes;
    int order;
};

constexpr Field hostRead{"ata_host_read", QT_TRANSLATE_NOOP("StorageSmartSource", "Lifetime host reads"),
    "StorageSmartSource", QT_TRANSLATE_NOOP("AtaVolumeSource",
        "Total data the computer has read from the drive over its lifetime."),
    &ata::Record::readSectors, 0, 10};
constexpr Field hostWritten{"ata_host_written", QT_TRANSLATE_NOOP("StorageSmartSource", "Lifetime host writes"),
    "StorageSmartSource", QT_TRANSLATE_NOOP("AtaVolumeSource",
        "Total data the computer has written to the drive over its lifetime."),
    &ata::Record::writtenSectors, 0, 11};
constexpr Field samsungWritten{"ata_host_written", QT_TRANSLATE_NOOP("StorageSmartSource", "Lifetime host writes"),
    "StorageSmartSource", QT_TRANSLATE_NOOP("AtaVolumeSource", "Total data the computer has written to the drive over its lifetime."),
    &ata::Record::rawWrite, 512, 11};
constexpr Field nandWritten{"ata_nand_written", QT_TRANSLATE_NOOP("AtaVolumeSource", "Lifetime NAND writes"),
    "AtaVolumeSource", QT_TRANSLATE_NOOP("AtaVolumeSource", "Total data written to the drive's flash memory over its lifetime, including internal writes."),
    &ata::Record::rawWrite, gibibyte, 12};

LocalizedText ataText(const char* text, QString argument = {})
{
    return {"AtaVolumeSource", text, std::move(argument)};
}

QList<Disk> supportedDisks(const QString& sysRoot, const QString& udevData)
{
    auto disks = storage::inventory(sysRoot, udevData);
    disks.removeIf([](const Disk& disk) { return !storage::ataRule(disk); });
    return disks;
}

template<typename Visit>
void forEachField(const Disk& disk, Visit visit)
{
    const auto* rule = storage::ataRule(disk);
    if (rule->deviceStatistics) {
        visit(hostRead);
        visit(hostWritten);
    }
    if (rule->rawWriteAttribute == 233) {
        visit(nandWritten);
    } else if (rule->rawWriteAttribute == 241) {
        visit(samsungWritten);
    }
}

SensorId sensorId(const Disk& disk, const Field& field)
{
    return {source, disk.sensorKey, QString::fromLatin1(field.channel), quantity};
}

QList<SensorMetadata> catalog(const QList<Disk>& disks)
{
    QList<SensorMetadata> result;
    for (const auto& disk : disks) {
        auto component = disk.component;
        component.groupSource = quantity;
        forEachField(disk, [&](const Field& field) {
            SensorMetadata metadata{sensorId(disk, field), {}, component.name, QStringLiteral("ATA SMART"),
                QString::fromLatin1(field.channel), bytesUnit, bytesUnit, component};
            metadata.localizedName = {field.nameContext, field.name};
            metadata.detail = ataText(field.description);
            metadata.displayOrder = field.order;
            metadata.trackStatistics = false;
            metadata.cachedSnapshot = true;
            result.append(std::move(metadata));
        });
    }
    return result;
}

LocalizedText failureText(ata::Status status)
{
    switch (status) {
    case ata::Status::Unavailable:
        return ataText(QT_TRANSLATE_NOOP("AtaVolumeSource", "ATA helper unavailable"));
    case ata::Status::Denied:
        return ataText(QT_TRANSLATE_NOOP("AtaVolumeSource", "ATA helper access denied"));
    case ata::Status::Error:
        return ataText(QT_TRANSLATE_NOOP("AtaVolumeSource", "ATA helper read error"));
    case ata::Status::Ok:
        return {};
    }
    return {};
}

struct Snapshot {
    const ata::Record* record = nullptr;
    QDateTime time = {};
    LocalizedText error = {};
    bool stale = false;
    AvailabilityReason reason = AvailabilityReason::Unknown;
};

Snapshot snapshotFor(const Disk& disk, const ata::Reply& reply, qint64 now)
{
    if (reply.status != ata::Status::Ok) {
        const auto reason = reply.status == ata::Status::Denied ? AvailabilityReason::AtaHelperDenied
            : reply.status == ata::Status::Unavailable ? AvailabilityReason::AtaHelperUnavailable
            : AvailabilityReason::AtaHelperReadError;
        return {.error = failureText(reply.status), .reason = reason};
    }
    const auto match = storage::matchAtaRecord(disk, reply);
    if (match.identityFailed) {
        return {.error = ataText(QT_TRANSLATE_NOOP("AtaVolumeSource", "ATA drive identity unverified")),
                .reason = AvailabilityReason::IdentityUnverified};
    }
    if (!match.record) {
        return {.error = ataText(QT_TRANSLATE_NOOP("AtaVolumeSource", "ATA snapshot unavailable for this drive")),
                .reason = AvailabilityReason::AtaSnapshotMissing};
    }
    const auto* record = match.record;
    if (now <= 0 || record->sampledSeconds == 0 || record->sampledSeconds > static_cast<std::uint64_t>(now)) {
        return {.error = ataText(QT_TRANSLATE_NOOP("AtaVolumeSource", "ATA snapshot time invalid")),
                .reason = AvailabilityReason::InvalidSample};
    }
    const auto seconds = static_cast<qint64>(record->sampledSeconds);
    return {record, QDateTime::fromSecsSinceEpoch(seconds, QTimeZone(QTimeZone::UTC)), {},
            now - seconds > std::chrono::seconds(30min).count()};
}

SensorReading reading(const Field& field, const Snapshot& snapshot)
{
    SensorReading result{std::nullopt, bytesUnit, snapshot.time, SensorStatus::Unavailable};
    result.thresholdComparable = false;
    if (!snapshot.record) {
        result.detail = snapshot.error;
        result.availabilityReason = snapshot.reason;
        return result;
    }
    const auto& raw = snapshot.record->*field.raw;
    if (!raw || *raw > raw48Maximum) {
        result.detail = ataText(QT_TRANSLATE_NOOP("AtaVolumeSource", "ATA counter unavailable"));
        result.availabilityReason = raw ? AvailabilityReason::InvalidSample : AvailabilityReason::FieldMissing;
        if (!raw) {
            const auto stage = field.raw == &ata::Record::rawWrite
                ? snapshot.record->smartPageState : snapshot.record->statisticsState;
            switch (stage) {
            case ata::PageState::Unsupported:
            case ata::PageState::LogUnsupported: result.availabilityReason = AvailabilityReason::NotApplicable; break;
            case ata::PageState::Disabled: result.availabilityReason = AvailabilityReason::SmartDisabled; break;
            case ata::PageState::InvalidPage: result.availabilityReason = AvailabilityReason::InvalidSample; break;
            case ata::PageState::ReadFailed:
            case ata::PageState::LogDirectoryReadFailed:
            case ata::PageState::SupportedPagesReadFailed: result.availabilityReason = AvailabilityReason::ReadError; break;
            case ata::PageState::Read:
            case ata::PageState::NotRequested: break;
            }
        }
        return result;
    }
    const auto multiplier = field.unitBytes == 0 ? snapshot.record->logicalSectorBytes : field.unitBytes;
    const auto bytes = ata::checkedBytes(*raw, multiplier);
    if (!bytes) {
        result.detail = ataText(QT_TRANSLATE_NOOP("AtaVolumeSource", "ATA counter exceeds the byte range"));
        result.availabilityReason = AvailabilityReason::InvalidSample;
        return result;
    }
    result.status = snapshot.stale ? SensorStatus::Stale : SensorStatus::Fresh;
    result.raw = StorageValue{static_cast<quint64>(*bytes)};
    const QLocale locale;
    result.detail = ataText(snapshot.stale ? QT_TRANSLATE_NOOP("AtaVolumeSource", "Stale ATA snapshot · raw count · %1")
                                          : QT_TRANSLATE_NOOP("AtaVolumeSource", "Raw count · %1"),
        QStringLiteral("%1 × %2 B").arg(locale.toString(static_cast<qulonglong>(*raw)),
                                        locale.toString(static_cast<qulonglong>(multiplier))));
    return result;
}
}

struct AtaVolumeSource::State {
    QString sysRoot;
    QString udevData;
    Read read;
    Now now;
    QList<Disk> disks = {};
    bool catalogUpdated = false;
    std::chrono::milliseconds interval = 1min;
};

AtaVolumeSource::AtaVolumeSource(QString sysRoot, QString udevData, Read read, Now now)
    : m_state(std::make_unique<State>(State{std::move(sysRoot), std::move(udevData),
                                         read ? std::move(read) : [] { return ata::readSystem(); }, std::move(now)}))
{}

AtaVolumeSource::AtaVolumeSource(std::shared_ptr<AtaSmartPolling> polling)
    : AtaVolumeSource(QStringLiteral("/sys"), QStringLiteral("/run/udev/data"), [polling = std::move(polling)] {
        return polling->volumes();
    })
{
    m_state->interval = AtaSmartPolling::temperatureInterval;
}

AtaVolumeSource::~AtaVolumeSource() = default;

QString AtaVolumeSource::sourceId() const
{
    return source;
}

std::chrono::milliseconds AtaVolumeSource::pollInterval() const
{
    return m_state->interval;
}

QList<SensorMetadata> AtaVolumeSource::discover()
{
    m_state->disks = supportedDisks(m_state->sysRoot, m_state->udevData);
    m_state->catalogUpdated = false;
    return catalog(m_state->disks);
}

QList<SensorSample> AtaVolumeSource::read()
{
    auto disks = supportedDisks(m_state->sysRoot, m_state->udevData);
    if (disks != m_state->disks) {
        m_state->disks = std::move(disks);
        m_state->catalogUpdated = true;
    }
    if (m_state->disks.isEmpty()) {
        return {};
    }

    const auto reply = m_state->read();
    const auto now = m_state->now();
    QList<SensorSample> result;
    for (const auto& disk : m_state->disks) {
        const auto snapshot = reply ? snapshotFor(disk, *reply, now)
            : Snapshot{.reason = AvailabilityReason::Waiting};
        forEachField(disk, [&](const Field& field) {
            result.append({sensorId(disk, field), reading(field, snapshot)});
        });
    }
    return result;
}

std::optional<QList<SensorMetadata>> AtaVolumeSource::takeUpdatedCatalog()
{
    return std::exchange(m_state->catalogUpdated, false) ? std::optional{catalog(m_state->disks)} : std::nullopt;
}
}
