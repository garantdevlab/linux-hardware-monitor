#include "sensors/StorageSmartSource.h"
#include "sensors/AtaSmartPolling.h"
#include "sensors/StorageInventory.h"
#include "sensors/SysfsInput.h"

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusError>
#include <QDBusMetaType>
#include <QDBusReply>
#include <QDBusVariant>
#include <QDeadlineTimer>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QTimeZone>
#include <algorithm>
#include <array>

namespace lhm::storageSmart {
QDBusArgument& operator<<(QDBusArgument& arg, const AtaAttribute& item)
{
    arg.beginStructure();
    arg << item.id << item.name << item.flags << item.value << item.worst << item.threshold
        << item.pretty << item.prettyUnit << item.extra;
    arg.endStructure();
    return arg;
}

const QDBusArgument& operator>>(const QDBusArgument& arg, AtaAttribute& item)
{
    arg.beginStructure();
    arg >> item.id >> item.name >> item.flags >> item.value >> item.worst >> item.threshold
        >> item.pretty >> item.prettyUnit >> item.extra;
    arg.endStructure();
    return arg;
}
}

namespace lhm {
namespace {
using namespace std::chrono_literals;
using namespace Qt::StringLiterals;
using storageSmart::Interfaces;
using storageSmart::Objects;
using storageSmart::AtaAttribute;
using storage::Block;
using storage::Disk;
using storage::inventory;
using storage::normalizeWwn;

const auto smartSource = QStringLiteral("storage-smart");
const auto sourceName = QStringLiteral("UDisks2");
const auto service = QStringLiteral("org.freedesktop.UDisks2");
const auto rootObject = QStringLiteral("/org/freedesktop/UDisks2");
const auto blockInterface = service + QStringLiteral(".Block");
const auto driveInterface = service + QStringLiteral(".Drive");
const auto ataInterface = driveInterface + QStringLiteral(".Ata");
const auto nvmeInterface = service + QStringLiteral(".NVMe.Controller");
const auto namespaceInterface = service + QStringLiteral(".NVMe.Namespace");
const auto partitionInterface = service + QStringLiteral(".Partition");
constexpr auto maxCacheAge = 30min;
constexpr auto maxAtaTemperatureAge = 2 * AtaSmartPolling::temperatureInterval;

enum class CacheState {
    Available, Stale, Empty, Unavailable, InterfaceUnavailable, Denied, Error, SnapshotChanged,
    Unsupported, Disabled, Unmatched
};

LocalizedText smartText(const char* text, QString argument = {})
{
    return {"StorageSmartSource", text, std::move(argument)};
}

LocalizedText stateText(CacheState state)
{
    switch (state) {
    case CacheState::Available: return {};
    case CacheState::Stale: return smartText(QT_TRANSLATE_NOOP("StorageSmartSource", "Stale cache"));
    case CacheState::Empty: return smartText(QT_TRANSLATE_NOOP("StorageSmartSource", "No cached data"));
    case CacheState::Unavailable: return smartText(QT_TRANSLATE_NOOP("StorageSmartSource", "UDisks2 unavailable"));
    case CacheState::InterfaceUnavailable: return smartText(QT_TRANSLATE_NOOP("StorageSmartSource", "SMART interface unavailable"));
    case CacheState::Denied: return smartText(QT_TRANSLATE_NOOP("StorageSmartSource", "Access denied"));
    case CacheState::Error:
    case CacheState::SnapshotChanged: return smartText(QT_TRANSLATE_NOOP("StorageSmartSource", "SMART read error"));
    case CacheState::Unsupported: return smartText(QT_TRANSLATE_NOOP("StorageSmartSource", "SMART unsupported"));
    case CacheState::Disabled: return smartText(QT_TRANSLATE_NOOP("StorageSmartSource", "SMART disabled"));
    case CacheState::Unmatched: return smartText(QT_TRANSLATE_NOOP("StorageSmartSource", "Drive identity unverified"));
    }
    return {};
}

AvailabilityReason cacheReason(CacheState state)
{
    using Reason = AvailabilityReason;
    switch (state) {
    case CacheState::Available: return Reason::Unknown;
    case CacheState::Stale: return Reason::Stale;
    case CacheState::Empty: return Reason::CacheEmpty;
    case CacheState::Unavailable: return Reason::SmartServiceUnavailable;
    case CacheState::InterfaceUnavailable: return Reason::InterfaceUnavailable;
    case CacheState::Denied: return Reason::AccessDenied;
    case CacheState::Error: return Reason::ReadError;
    case CacheState::SnapshotChanged: return Reason::SnapshotChanged;
    case CacheState::Unsupported: return Reason::NotApplicable;
    case CacheState::Disabled: return Reason::SmartDisabled;
    case CacheState::Unmatched: return Reason::IdentityUnverified;
    }
    Q_UNREACHABLE_RETURN(Reason::Unknown);
}

CacheState dbusFailure(const QDBusError& error)
{
    const auto name = error.name();
    if (error.type() == QDBusError::AccessDenied || name == u"org.freedesktop.DBus.Error.AuthFailed"
        || name.startsWith(u"org.freedesktop.UDisks2.Error.NotAuthorized")) {
        return CacheState::Denied;
    }
    switch (error.type()) {
    case QDBusError::ServiceUnknown:
    case QDBusError::Disconnected:
    case QDBusError::NoServer:
    case QDBusError::NoNetwork:
        return CacheState::Unavailable;
    default:
        return name == u"org.freedesktop.DBus.Error.NameHasNoOwner" ? CacheState::Unavailable : CacheState::Error;
    }
}

bool matchesNamespace(const Block& local, const QVariantMap& block, const QVariantMap& remote)
{
    if (!remote.isEmpty() && remote.value(QStringLiteral("NSID")).toUInt() != local.namespaceId) {
        return false;
    }
    const auto wwn = remote.value(QStringLiteral("WWN")).toString().trimmed().toUtf8();
    if (!wwn.isEmpty() && !local.wwid.isEmpty()) {
        return wwn.compare(local.wwid, Qt::CaseInsensitive) == 0;
    }
    if (!local.wwid.startsWith("eui.") && !local.wwid.startsWith("uuid.")) {
        return true;
    }
    const auto links = qdbus_cast<QList<QByteArray>>(block.value(QStringLiteral("Symlinks")));
    const auto expected = QByteArray("/dev/disk/by-id/nvme-") + local.wwid;
    // UDisks2 exposes Unix filenames as NUL-terminated byte arrays.
    return links.contains(expected) || links.contains(expected + '\0');
}

QString matchingDrive(const Disk& disk, const Objects& objects)
{
    QString matched;
    for (auto object = objects.cbegin(); object != objects.cend(); ++object) {
        const auto block = object->constFind(blockInterface);
        if (block == object->cend() || object->contains(partitionInterface)) {
            continue;
        }
        const auto number = block->value(QStringLiteral("DeviceNumber"));
        if (number.metaType().id() != QMetaType::ULongLong) {
            continue;
        }
        const auto local = std::ranges::find(disk.blocks, number.toULongLong(), &Block::number);
        if (local == disk.blocks.cend()) {
            continue;
        }
        const auto path = block->value(QStringLiteral("Drive")).value<QDBusObjectPath>();
        const auto interfaces = objects.constFind(path);
        if (interfaces == objects.cend() || (!matched.isEmpty() && matched != path.path())) {
            return {};
        }
        const auto id = interfaces->value(driveInterface);
        const auto wwn = normalizeWwn(id.value(QStringLiteral("WWN")).toString());
        const bool wwnMatches = disk.wwn.isEmpty() || wwn == disk.wwn || (wwn.isEmpty() && !disk.serial.isEmpty());
        if (id.value(QStringLiteral("Model")).toString().simplified() != disk.component.name
            || (!disk.serial.isEmpty() && id.value(QStringLiteral("Serial")).toString().trimmed() != disk.serial)
            || !wwnMatches) {
            return {};
        }
        if (disk.nvme && !matchesNamespace(*local, *block, object->value(namespaceInterface))) {
            return {};
        }
        matched = path.path();
    }
    return matched;
}

struct AtaEnduranceRule {
    QStringView model;
    QStringView revision;
    uchar attribute;
};

std::optional<uchar> ataEnduranceAttribute(const Disk& disk)
{
    // Normalized values are vendor-specific. Each pair was verified against its ATA SMART data.
    static constexpr std::array rules{
        AtaEnduranceRule{u"KINGSTON SA400S37120G", u"SBFKB1D1", 231},
        AtaEnduranceRule{u"KINGSTON SUV400S37120G", u"0C3J96R9", 231},
        AtaEnduranceRule{u"Samsung SSD 850 EVO 250GB", u"EMT03B6Q", 177},
    };
    for (const auto& rule : rules) {
        if (disk.component.name == rule.model && disk.revision == rule.revision) {
            return rule.attribute;
        }
    }
    return std::nullopt;
}

struct Cache {
    CacheState state;
    QDateTime updated = {};
    QVariantMap properties = {};
    QVariantMap attributes = {};
    std::optional<quint64> ataCycles = std::nullopt;
    bool stale = false;
    bool hasReallocatedSectors = false;
    bool hasPendingSectors = false;
    std::optional<quint64> ataEndurance = std::nullopt;
    bool ataFirmwareUnverified = false;
    QList<AtaAttribute> ataAttributes = {};
    bool attributesAttempted = false;
    QString stage = {};
    QString errorName = {};
    QDateTime queriedAt = {};
};

QString cacheStatus(CacheState state)
{
    switch (state) {
    case CacheState::Available: return u"read"_s;
    case CacheState::Stale: return u"stale"_s;
    case CacheState::Empty: return u"cache_empty"_s;
    case CacheState::Unavailable: return u"udisks2_unavailable"_s;
    case CacheState::InterfaceUnavailable: return u"interface_unavailable"_s;
    case CacheState::Denied: return u"access_denied"_s;
    case CacheState::Error: return u"read_error"_s;
    case CacheState::SnapshotChanged: return u"snapshot_changed"_s;
    case CacheState::Unsupported: return u"unsupported_request"_s;
    case CacheState::Disabled: return u"smart_disabled"_s;
    case CacheState::Unmatched: return u"device_identity_unverified"_s;
    }
    Q_UNREACHABLE_RETURN(QString{});
}

std::optional<quint64> unsignedValue(const QVariant& value)
{
    const auto type = value.metaType().id();
    if (type == QMetaType::ULongLong || type == QMetaType::UChar) {
        return value.toULongLong();
    }
    return std::nullopt;
}

std::optional<quint64> smartTimestamp(const QVariant& value)
{
    if (value.metaType().id() == QMetaType::ULongLong) {
        return value.toULongLong();
    }
    return std::nullopt;
}

class CacheReader {
public:
    explicit CacheReader(const StorageSmartSource::Call& call) : m_call(call) {}

    QList<Cache> read(const QList<Disk>& disks) const
    {
        const auto queriedAt = QDateTime::currentDateTimeUtc();
        const QDBusReply<QString> owner = query(QStringLiteral("org.freedesktop.DBus"),
            QStringLiteral("/org/freedesktop/DBus"), QStringLiteral("org.freedesktop.DBus"),
            QStringLiteral("GetNameOwner"), {service});
        if (!owner.isValid()) {
            return QList<Cache>(disks.size(), {.state = dbusFailure(owner.error()), .stage = u"GetNameOwner"_s,
                .errorName = owner.error().name(), .queriedAt = queriedAt});
        }
        if (!owner.value().startsWith(u":")) {
            return QList<Cache>(disks.size(), {.state = CacheState::Error, .stage = u"GetNameOwner"_s, .queriedAt = queriedAt});
        }
        const QDBusReply<Objects> objects = query(owner.value(), rootObject,
            QStringLiteral("org.freedesktop.DBus.ObjectManager"), QStringLiteral("GetManagedObjects"));
        if (!objects.isValid()) {
            return QList<Cache>(disks.size(), {.state = dbusFailure(objects.error()), .stage = u"GetManagedObjects"_s,
                .errorName = objects.error().name(), .queriedAt = queriedAt});
        }
        QList<Cache> result;
        result.reserve(disks.size());
        const auto map = objects.value();
        for (const auto& disk : disks) {
            const auto path = matchingDrive(disk, map);
            auto cache = path.isEmpty() ? Cache{.state = CacheState::Unmatched, .stage = u"drive_identity"_s}
                : drive(owner.value(), path, map.value(QDBusObjectPath(path)), disk);
            cache.queriedAt = queriedAt;
            result.append(std::move(cache));
        }
        return result;
    }

private:
    QDBusMessage query(const QString& owner, const QString& path, const QString& interface,
                       const QString& method, const QVariantList& arguments = {}) const
    {
        const auto remaining = m_deadline.remainingTime();
        if (remaining <= 0) {
            return QDBusMessage::createError(QDBusError::Timeout, QStringLiteral("SMART poll deadline"));
        }
        auto message = QDBusMessage::createMethodCall(owner, path, interface, method);
        message.setAutoStartService(false);
        message.setInteractiveAuthorizationAllowed(false);
        message.setArguments(arguments);
        return m_call(message, static_cast<int>(std::min<qint64>(1000, remaining)));
    }

    Cache drive(const QString& owner, const QString& path, const Interfaces& interfaces, const Disk& disk) const
    {
        const auto& interface = disk.nvme ? nvmeInterface : ataInterface;
        if (!interfaces.contains(interface)) {
            return {.state = CacheState::InterfaceUnavailable, .stage = u"interface_lookup"_s};
        }
        auto properties = interfaces.value(interface);
        if (!disk.nvme) {
            const auto supported = properties.value(QStringLiteral("SmartSupported"));
            const auto enabled = properties.value(QStringLiteral("SmartEnabled"));
            if (supported.metaType().id() == QMetaType::Bool && !supported.toBool()) {
                return {.state = CacheState::Unsupported, .properties = std::move(properties), .stage = u"SmartSupported"_s};
            }
            if (enabled.metaType().id() == QMetaType::Bool && !enabled.toBool()) {
                return {.state = CacheState::Disabled, .properties = std::move(properties), .stage = u"SmartEnabled"_s};
            }
        }
        const auto epoch = smartTimestamp(properties.value(QStringLiteral("SmartUpdated")));
        const auto now = QDateTime::currentSecsSinceEpoch();
        if (!epoch || *epoch > static_cast<quint64>(now)) {
            return {.state = CacheState::Error, .properties = std::move(properties), .stage = u"SmartUpdated_invalid"_s};
        }
        if (*epoch == 0) {
            return {.state = CacheState::Empty, .properties = std::move(properties), .stage = u"SmartUpdated"_s};
        }
        const auto updated = QDateTime::fromSecsSinceEpoch(static_cast<qint64>(*epoch), QTimeZone(QTimeZone::UTC));
        const bool stale = now - static_cast<qint64>(*epoch) > std::chrono::seconds(maxCacheAge).count();
        Cache cache{stale ? CacheState::Stale : CacheState::Available, updated, std::move(properties), {}, {}, stale};
        cache.attributesAttempted = true;
        cache.stage = u"SmartGetAttributes"_s;
        const auto reply = query(owner, path, interface, QStringLiteral("SmartGetAttributes"), {QVariantMap{}});
        if (disk.nvme) {
            const QDBusReply<QVariantMap> values(reply);
            if (!values.isValid()) {
                cache.state = dbusFailure(values.error());
                cache.errorName = values.error().name();
                return cache;
            }
            cache.attributes = values.value();
        } else {
            const QDBusReply<QList<AtaAttribute>> values(reply);
            if (!values.isValid()) {
                cache.state = dbusFailure(values.error());
                cache.errorName = values.error().name();
                return cache;
            }
            const auto items = values.value();
            cache.ataAttributes = items;
            const auto cycles = std::ranges::find(items, uchar{12}, &AtaAttribute::id);
            if (cycles != items.end() && cycles->name == u"power-cycle-count"
                && cycles->prettyUnit == 1 && cycles->pretty >= 0) {
                cache.ataCycles = static_cast<quint64>(cycles->pretty);
            }
            cache.hasReallocatedSectors = std::ranges::find(
                items, QStringLiteral("reallocated-sector-count"), &AtaAttribute::name) != items.end();
            cache.hasPendingSectors = std::ranges::find(
                items, QStringLiteral("current-pending-sector"), &AtaAttribute::name) != items.end();
            if (const auto id = ataEnduranceAttribute(disk)) {
                const auto revision = interfaces.value(driveInterface).value(QStringLiteral("Revision")).toString().trimmed();
                cache.ataFirmwareUnverified = revision != disk.revision;
                // Use the model-specific ID and normalized byte, independent of the backend's generic label.
                const auto attribute = std::ranges::find(items, *id, &AtaAttribute::id);
                if (!cache.ataFirmwareUnverified && attribute != items.end()
                    && attribute->value >= 0 && attribute->value <= 100) {
                    cache.ataEndurance = static_cast<quint64>(attribute->value);
                }
            }
        }
        const QDBusReply<QDBusVariant> after = query(owner, path,
            QStringLiteral("org.freedesktop.DBus.Properties"), QStringLiteral("Get"),
            {interface, QStringLiteral("SmartUpdated")});
        // A daemon refresh may take place between reading the properties and attributes.
        const auto latest = after.isValid() ? smartTimestamp(after.value().variant()) : std::nullopt;
        if (latest != epoch) {
            cache.state = !after.isValid() ? dbusFailure(after.error())
                : latest ? CacheState::SnapshotChanged : CacheState::Error;
            cache.attributes.clear();
            cache.ataAttributes.clear();
            cache.stage = u"SmartUpdated_recheck"_s;
            cache.errorName = after.error().name();
            cache.ataCycles.reset();
            cache.ataEndurance.reset();
            cache.ataFirmwareUnverified = false;
            cache.hasReallocatedSectors = false;
            cache.hasPendingSectors = false;
        } else {
            cache.stage = u"complete"_s;
        }
        return cache;
    }

    const StorageSmartSource::Call& m_call;
    QDeadlineTimer m_deadline{3000};
};

QJsonValue smartValue(const QVariant& value)
{
    if (value.metaType().id() == QMetaType::ULongLong)
        return QString::number(value.toULongLong());
    if (value.metaType().id() == QMetaType::LongLong)
        return QString::number(value.toLongLong());
    if (value.metaType().id() == QMetaType::UChar || value.metaType().id() == QMetaType::UShort)
        return static_cast<int>(value.toUInt());
    if (value.metaType() == QMetaType::fromType<QDBusArgument>()) {
        const auto argument = value.value<QDBusArgument>();
        if (argument.currentSignature() == u"aq") {
            QJsonArray values;
            for (const auto kelvin : qdbus_cast<QList<quint16>>(argument))
                values.append(static_cast<int>(kelvin));
            return values;
        }
        return QJsonValue::Undefined;
    }
    return QJsonValue::fromVariant(value);
}

QJsonObject smartValues(const QVariantMap& values, QStringView prefix = {})
{
    QJsonObject result;
    for (auto it = values.cbegin(); it != values.cend(); ++it) {
        if (it.key().startsWith(prefix))
            result.insert(it.key(), smartValue(it.value()));
    }
    return result;
}

QJsonObject smartCacheEvidence(const Disk& disk, const Cache& cache)
{
    QJsonObject result{{u"field"_s, u"smart_cache"_s}, {u"api"_s, u"udisks2_SmartGetAttributes"_s},
        {u"status"_s, cacheStatus(cache.state)}, {u"stage"_s, cache.stage},
        {u"request_attempted"_s, cache.attributesAttempted},
        {u"queried_at"_s, cache.queriedAt.toString(Qt::ISODateWithMs)},
        {u"format"_s, disk.nvme ? u"nvme_smart_health_dbus"_s : u"ata_smart_dbus"_s},
        {u"binary_page_status"_s, disk.nvme ? u"interface_exports_decoded_fields_only"_s : u"see_ata_smart_page"_s},
        {u"publication_reason"_s, u"input_for_storage_smart"_s},
        {u"properties"_s, smartValues(cache.properties, u"Smart")}};
    if (cache.updated.isValid())
        result.insert(u"sampled_at"_s, cache.updated.toString(Qt::ISODateWithMs));
    if (!cache.errorName.isEmpty())
        result.insert(u"dbus_error"_s, cache.errorName);
    if (cache.stage != u"complete")
        return result;
    if (disk.nvme) {
        result.insert(u"attributes"_s, smartValues(cache.attributes));
    } else {
        QJsonArray attributes;
        for (const auto& attr : cache.ataAttributes) {
            attributes.append(QJsonObject{{u"id"_s, attr.id}, {u"name"_s, attr.name}, {u"flags"_s, attr.flags},
                {u"value"_s, attr.value}, {u"worst"_s, attr.worst}, {u"threshold"_s, attr.threshold},
                {u"pretty"_s, QString::number(attr.pretty)}, {u"pretty_unit"_s, attr.prettyUnit},
                {u"extra"_s, smartValues(attr.extra)}});
        }
        result.insert(u"attributes"_s, attributes);
    }
    return result;
}

enum class FieldKind {
    Warning, NvmeHours, NvmeEndurance, Attribute, AtaTemp, AtaStatus, AtaHours, AtaCycles, AtaBad, AtaEndurance,
    AtaEarlyBadBlocks, AtaLateBadBlocks, NvmeSpareThreshold, NvmeIdentifyTemperature, NvmeHwmon
};

struct Field {
    const char* name;
    const char* label;
    FieldKind kind;
    const char* description;
    const char* unit = "";
    const char* originalUnit = "";
    bool experimental = false;
};

std::optional<quint64> nvmeAttributeValue(const Field& field, const QVariant& raw)
{
    const auto name = QLatin1StringView(field.name);
    const int expected = field.kind == FieldKind::NvmeIdentifyTemperature ? QMetaType::UShort
        : field.kind == FieldKind::NvmeSpareThreshold ? QMetaType::UChar
        : name == u"ctrl_busy_time" ? QMetaType::ULongLong : QMetaType::UInt;
    return raw.metaType().id() == expected ? std::optional<quint64>{raw.toULongLong()} : std::nullopt;
}

constexpr std::array nvmeFields{
    Field{"SmartCriticalWarning", QT_TRANSLATE_NOOP("StorageSmartSource", "Critical warnings"),
          FieldKind::Warning, QT_TRANSLATE_NOOP("StorageSmartSource",
              "Critical conditions currently reported by the drive, such as overheating or reduced reliability.")},
    Field{"percent_remaining", QT_TRANSLATE_NOOP("StorageSmartSource", "Remaining endurance"),
          FieldKind::NvmeEndurance, QT_TRANSLATE_NOOP("StorageSmartSource",
              "Estimated remaining endurance. Available spare measures remaining reserve capacity."), "%", "%"},
    Field{"avail_spare", QT_TRANSLATE_NOOP("StorageSmartSource", "Available spare"),
          FieldKind::Attribute, QT_TRANSLATE_NOOP("StorageSmartSource",
              "Share of spare capacity the SSD can still use to replace worn or faulty storage areas."), "%", "%"},
    Field{"SmartPowerOnHours", QT_TRANSLATE_NOOP("StorageSmartSource", "Power-on hours"),
          FieldKind::NvmeHours, QT_TRANSLATE_NOOP("StorageSmartSource",
              "Total hours the drive has been powered on, as reported by the drive."), "h", "h"},
    Field{"power_cycles", QT_TRANSLATE_NOOP("StorageSmartSource", "Power cycles"),
          FieldKind::Attribute, QT_TRANSLATE_NOOP("StorageSmartSource",
              "Total number of times the drive has been powered on.")},
    Field{"unsafe_shutdowns", QT_TRANSLATE_NOOP("StorageSmartSource", "Unsafe shutdowns"),
          FieldKind::Attribute, QT_TRANSLATE_NOOP("StorageSmartSource",
              "Number of times the drive lost power without receiving a shutdown notification.")},
    Field{"media_errors", QT_TRANSLATE_NOOP("StorageSmartSource", "Media and data integrity errors"),
          FieldKind::Attribute, QT_TRANSLATE_NOOP("StorageSmartSource",
              "Number of data errors the controller could not correct, including storage and integrity errors.")},
    Field{"num_err_log_entries", QT_TRANSLATE_NOOP("StorageSmartSource", "Error log entries"),
          FieldKind::Attribute, QT_TRANSLATE_NOOP("StorageSmartSource",
              "Total number of entries recorded in the NVMe controller's error log over its lifetime.")},
    Field{"total_data_read", QT_TRANSLATE_NOOP("StorageSmartSource", "Lifetime host reads"),
          FieldKind::Attribute, QT_TRANSLATE_NOOP("StorageSmartSource",
              "Total data the computer has read from the drive, as estimated from the drive's lifetime SMART counter."), "B", "B"},
    Field{"total_data_written", QT_TRANSLATE_NOOP("StorageSmartSource", "Lifetime host writes"),
          FieldKind::Attribute, QT_TRANSLATE_NOOP("StorageSmartSource",
              "Total data the computer has written to the drive, as estimated from the drive's lifetime SMART counter."), "B", "B"},
    Field{"ctrl_busy_time", QT_TRANSLATE_NOOP("StorageSmartSource", "Controller busy time"),
          FieldKind::Attribute, QT_TRANSLATE_NOOP("StorageSmartSource",
              "Lifetime minutes the NVMe controller spent servicing I/O. Current drive activity is shown separately as a percentage."),
          "min", "min", true},
    Field{"spare_thresh", QT_TRANSLATE_NOOP("StorageSmartSource", "Available spare threshold"),
          FieldKind::NvmeSpareThreshold, QT_TRANSLATE_NOOP("StorageSmartSource",
              "The controller can issue a warning when the available spare capacity falls below this percentage."), "%", "%", true},
    Field{"warning_temp_time", QT_TRANSLATE_NOOP("StorageSmartSource", "Time at elevated temperature"),
          FieldKind::Attribute, QT_TRANSLATE_NOOP("StorageSmartSource",
              "Lifetime minutes at or above the NVMe warning temperature and below the critical temperature."), "min", "min", true},
    Field{"critical_temp_time", QT_TRANSLATE_NOOP("StorageSmartSource", "Time at critical temperature"),
          FieldKind::Attribute, QT_TRANSLATE_NOOP("StorageSmartSource",
              "Lifetime minutes at or above the NVMe critical temperature."), "min", "min", true},
    Field{"wctemp", QT_TRANSLATE_NOOP("StorageSmartSource", "NVMe warning temperature (WCTEMP)"),
          FieldKind::NvmeIdentifyTemperature, QT_TRANSLATE_NOOP("StorageSmartSource",
              "Warning threshold for the composite temperature from Identify Controller, reported by UDisks2."), "°C", "K", true},
    Field{"cctemp", QT_TRANSLATE_NOOP("StorageSmartSource", "NVMe critical temperature (CCTEMP)"),
          FieldKind::NvmeIdentifyTemperature, QT_TRANSLATE_NOOP("StorageSmartSource",
              "Critical threshold for the composite temperature from Identify Controller. The Linux NVMe driver also exposes it as temp1_crit."), "°C", "K", true},
    Field{"temp1_max", QT_TRANSLATE_NOOP("StorageSmartSource", "Configured NVMe upper temperature threshold"),
          FieldKind::NvmeHwmon, QT_TRANSLATE_NOOP("StorageSmartSource",
              "Current upper Temperature Threshold feature for the NVMe composite sensor, read from hwmon temp1_max."), "°C", "m°C", true},
    Field{"temp1_alarm", QT_TRANSLATE_NOOP("StorageSmartSource", "NVMe temperature alarm"),
          FieldKind::NvmeHwmon, QT_TRANSLATE_NOOP("StorageSmartSource",
              "Temperature warning bit reported by the NVMe controller via hwmon temp1_alarm."), "", "0/1", true},
};
constexpr std::array ataFields{
    Field{"SmartTemperature", QT_TRANSLATE_NOOP("StorageSmartSource", "SSD temperature"),
          FieldKind::AtaTemp, QT_TRANSLATE_NOOP("StorageSmartSource",
              "Current drive temperature in degrees Celsius. If a new measurement is unavailable, the last saved SMART reading is shown."),
          "°C", "°C"},
    Field{"SmartFailing", QT_TRANSLATE_NOOP("StorageSmartSource", "SMART status"),
          FieldKind::AtaStatus, QT_TRANSLATE_NOOP("StorageSmartSource",
              "The drive's overall SMART health result. OK means the drive has reported no SMART failure.")},
    Field{"SmartPowerOnSeconds", QT_TRANSLATE_NOOP("StorageSmartSource", "Power-on hours"),
          FieldKind::AtaHours, QT_TRANSLATE_NOOP("StorageSmartSource",
              "Total hours the drive has been powered on, as reported by the drive."), "h", "s"},
    Field{"power-cycle-count", QT_TRANSLATE_NOOP("StorageSmartSource", "Power cycles"),
          FieldKind::AtaCycles, QT_TRANSLATE_NOOP("StorageSmartSource",
              "Total number of times the drive has been powered on.")},
    Field{"SmartNumBadSectors", QT_TRANSLATE_NOOP("StorageSmartSource", "Bad sectors"),
          FieldKind::AtaBad, QT_TRANSLATE_NOOP("StorageSmartSource",
              "Sum of available counters for reallocated sectors and sectors pending reallocation."), "sectors", "sectors"},
};
constexpr Field ataEnduranceField{"ata_life_remaining", QT_TRANSLATE_NOOP("StorageSmartSource", "Remaining endurance"),
    FieldKind::AtaEndurance, QT_TRANSLATE_NOOP("StorageSmartSource",
        "Estimated percentage of the drive's rated endurance still remaining."), "%", "%"};
constexpr std::array ataBadBlockFields{
    Field{"ata_nand_bad_blocks_early", QT_TRANSLATE_NOOP("StorageSmartSource", "Early bad NAND blocks"),
          FieldKind::AtaEarlyBadBlocks, QT_TRANSLATE_NOOP("StorageSmartSource",
              "NAND blocks flagged bad early, from ATA SMART attribute 170. The unit is physical NAND blocks."),
          "blocks", "blocks"},
    Field{"ata_nand_bad_blocks_late", QT_TRANSLATE_NOOP("StorageSmartSource", "Later bad NAND blocks"),
          FieldKind::AtaLateBadBlocks, QT_TRANSLATE_NOOP("StorageSmartSource",
              "NAND blocks flagged bad in service, from ATA SMART attribute 170. The unit is physical NAND blocks."),
          "blocks", "blocks"},
};

bool reportsBadBlocks(const Disk& disk)
{
    const auto* rule = storage::ataRule(disk);
    return rule && rule->badBlockAttribute;
}

template<typename Visit>
void forEachField(const Disk& disk, Visit visit)
{
    int order = 0;
    if (disk.nvme) {
        for (const auto& field : nvmeFields) {
            visit(field, order++);
        }
    } else {
        for (const auto& field : ataFields) {
            visit(field, order++);
        }
        if (ataEnduranceAttribute(disk)) {
            visit(ataEnduranceField, order++);
        }
        if (reportsBadBlocks(disk)) {
            for (const auto& field : ataBadBlockFields) {
                visit(field, order++);
            }
        }
    }
}

SensorId sensorId(const Disk& disk, const Field& field)
{
    return {smartSource, disk.sensorKey, QString::fromLatin1(field.name), smartSource};
}

QList<SensorMetadata> catalog(const QList<Disk>& disks)
{
    QList<SensorMetadata> result;
    for (const auto& disk : disks) {
        forEachField(disk, [&](const Field& field, int order) {
            SensorMetadata metadata{sensorId(disk, field), {}, sourceName, sourceName,
                QString::fromLatin1(field.name), QString::fromUtf8(field.unit), QString::fromUtf8(field.originalUnit),
                disk.component};
            metadata.localizedName = smartText(field.label);
            metadata.displayOrder = order;
            metadata.trackStatistics = false;
            metadata.cachedSnapshot = true;
            metadata.detail = smartText(field.description);
            if (field.experimental) {
                metadata.eligibility = {telemetry::SensorQualification::ExperimentalApproved, true,
                    telemetry::Qualification::Confirmed};
                if (metadata.unit == u"°C")
                    metadata.decimalPlaces = 2;
                if (field.kind == FieldKind::NvmeHwmon)
                    metadata.cachedSnapshot = false;
                if (metadata.id.channel != u"cctemp") {
                    metadata.readMethod = {field.kind == FieldKind::NvmeHwmon ? u"nvme/hwmon"_s : u"udisks2/nvme-smart"_s,
                                           u"1"_s};
                }
            }
            result.append(std::move(metadata));
        });
    }
    return result;
}

SensorReading reading(const Field& field, const Cache& cache)
{
    SensorReading result{std::nullopt, QString::fromUtf8(field.unit), {}, SensorStatus::Unavailable};
    result.thresholdComparable = false;
    if (!cache.updated.isValid()) {
        result.detail = stateText(cache.state);
        result.availabilityReason = cacheReason(cache.state);
        return result;
    }

    const auto key = QString::fromLatin1(field.name);
    const auto property = cache.properties.value(key);
    const auto setCounter = [&](std::optional<quint64> value) {
        if (value) {
            result.raw = StorageValue{*value};
        }
    };
    switch (field.kind) {
    case FieldKind::Warning:
        if (property.metaType().id() == QMetaType::QStringList) {
            auto warnings = property.toStringList();
            const bool explicitlyEmpty = warnings.isEmpty();
            warnings.removeIf([](const QString& token) { return token.trimmed().isEmpty(); });
            if (explicitlyEmpty || !warnings.isEmpty()) {
                result.raw = StorageValue{NvmeWarningTokens{std::move(warnings)}};
            }
        }
        break;
    case FieldKind::NvmeHours:
    case FieldKind::AtaHours:
        // Both properties use 0 as the protocol's unknown sentinel.
        if (const auto hours = unsignedValue(property); hours && *hours != 0) {
            if (field.kind == FieldKind::AtaHours) {
                result.value = static_cast<double>(*hours) / 3600.0;
            } else {
                setCounter(hours);
            }
        }
        break;
    case FieldKind::Attribute:
        setCounter(field.experimental ? nvmeAttributeValue(field, cache.attributes.value(key))
                                      : unsignedValue(cache.attributes.value(key)));
        break;
    case FieldKind::NvmeSpareThreshold:
        if (const auto percent = nvmeAttributeValue(field, cache.attributes.value(key)); percent && *percent <= 100)
            setCounter(percent);
        break;
    case FieldKind::NvmeIdentifyTemperature:
        if (const auto kelvin = nvmeAttributeValue(field, cache.attributes.value(key)); kelvin && *kelvin > 0 && *kelvin < 65535)
            result.value = static_cast<double>(static_cast<qint64>(*kelvin) * 1000 - 273150) / 1000.0;
        break;
    case FieldKind::NvmeHwmon:
        Q_UNREACHABLE();
    case FieldKind::NvmeEndurance:
        if (const auto used = unsignedValue(cache.attributes.value(QStringLiteral("percent_used"))); used && *used <= 255) {
            setCounter(100 - std::min<quint64>(*used, 100));
        }
        break;
    case FieldKind::AtaTemp:
        if (property.metaType().id() == QMetaType::Double && std::isfinite(property.toDouble())
            && property.toDouble() > 0) {
            result.value = property.toDouble() - 273.15;
        }
        break;
    case FieldKind::AtaStatus:
        if (property.metaType().id() == QMetaType::Bool) {
            result.raw = StorageValue{property.toBool()
                ? smartText(QT_TRANSLATE_NOOP("StorageSmartSource", "Failing"))
                : smartText(QT_TRANSLATE_NOOP("StorageSmartSource", "OK"))};
        }
        break;
    case FieldKind::AtaCycles:
        setCounter(cache.ataCycles);
        break;
    case FieldKind::AtaEndurance:
        if (cache.ataFirmwareUnverified) {
            result.detail = smartText(QT_TRANSLATE_NOOP("StorageSmartSource", "Drive firmware unverified"));
            result.availabilityReason = AvailabilityReason::FirmwareUnverified;
        } else {
            setCounter(cache.ataEndurance);
        }
        break;
    case FieldKind::AtaBad:
        if (cache.state == CacheState::SnapshotChanged) {
            result.detail = smartText(QT_TRANSLATE_NOOP("StorageSmartSource",
                "SMART snapshot changed while reading attributes."));
            result.availabilityReason = AvailabilityReason::SnapshotChanged;
        } else if ((cache.state == CacheState::Available || cache.state == CacheState::Stale)
                   && !cache.hasReallocatedSectors && !cache.hasPendingSectors) {
            result.detail = smartText(QT_TRANSLATE_NOOP("StorageSmartSource",
                "Neither sector counter is available in the SMART snapshot."));
            result.availabilityReason = AvailabilityReason::SmartSectorCountersMissing;
        } else if ((cache.hasReallocatedSectors || cache.hasPendingSectors)
                   && property.metaType().id() == QMetaType::LongLong && property.toLongLong() >= 0) {
            setCounter(static_cast<quint64>(property.toLongLong()));
            if (!cache.hasPendingSectors) {
                result.detail = smartText(QT_TRANSLATE_NOOP("StorageSmartSource",
                    "Only the reallocated sector counter is available."));
            } else if (!cache.hasReallocatedSectors) {
                result.detail = smartText(QT_TRANSLATE_NOOP("StorageSmartSource",
                    "Only the pending sector counter is available."));
            }
        }
        break;
    case FieldKind::AtaEarlyBadBlocks:
    case FieldKind::AtaLateBadBlocks:
        Q_UNREACHABLE();
    }
    result.receivedAt = cache.updated;
    if (result.value || result.raw) {
        result.status = cache.stale ? SensorStatus::Stale : SensorStatus::Fresh;
        if (cache.stale && result.detail.isEmpty()) {
            result.detail = stateText(CacheState::Stale);
        }
    } else if (result.detail.isEmpty()) {
        const bool attribute = field.kind == FieldKind::Attribute || field.kind == FieldKind::NvmeEndurance
            || field.kind == FieldKind::NvmeSpareThreshold || field.kind == FieldKind::NvmeIdentifyTemperature
            || field.kind == FieldKind::AtaCycles
            || field.kind == FieldKind::AtaBad || field.kind == FieldKind::AtaEndurance;
        const bool attributeError = attribute && cache.state != CacheState::Available && cache.state != CacheState::Stale;
        result.detail = attributeError ? stateText(cache.state)
            : smartText(QT_TRANSLATE_NOOP("StorageSmartSource", "Field unavailable in cache"));
        const auto rawKey = field.kind == FieldKind::NvmeEndurance ? u"percent_used"_s : key;
        const bool malformed = (attribute ? cache.attributes.contains(rawKey) : property.isValid());
        result.availabilityReason = attributeError ? cacheReason(cache.state)
            : malformed ? AvailabilityReason::InvalidSample : AvailabilityReason::FieldMissing;
    }
    return result;
}

QJsonObject nvmeAttributeEvidence(const Field& field, const Cache& cache, const SensorReading& sample, bool enabled)
{
    const auto name = QString::fromLatin1(field.name);
    const auto raw = cache.attributes.value(name);
    const auto rawValue = nvmeAttributeValue(field, raw);
    const bool identify = field.kind == FieldKind::NvmeIdentifyTemperature;
    auto status = cacheStatus(cache.state);
    if (cache.state == CacheState::Available || cache.state == CacheState::Stale) {
        if (sample.availabilityReason == AvailabilityReason::FieldMissing)
            status = u"field_missing"_s;
        else if (sample.availabilityReason == AvailabilityReason::InvalidSample)
            status = identify && rawValue && (*rawValue == 0 || *rawValue == 65535)
                ? u"identify_threshold_not_reported"_s : u"invalid_field"_s;
    }
    QJsonObject record{{u"field"_s, name}, {u"api"_s, u"udisks2_SmartGetAttributes"_s},
        {u"origin"_s, identify ? u"nvme_identify_controller"_s : u"nvme_smart_health_log"_s},
        {u"qualification"_s, u"experimental"_s}, {u"status"_s, status}, {u"stage"_s, cache.stage},
        {u"request_attempted"_s, cache.attributesAttempted}, {u"unit"_s, sample.unit},
        {u"raw_unit"_s, QString::fromUtf8(field.originalUnit)},
        {u"raw_value"_s, raw.isValid() ? smartValue(raw) : QJsonValue::Null},
        {u"value"_s, sample.value ? QJsonValue(*sample.value) : sample.raw ? smartValue(raw) : QJsonValue::Null}};
    if (cache.updated.isValid())
        record.insert(u"sampled_at"_s, cache.updated.toString(Qt::ISODateWithMs));
    if (!cache.errorName.isEmpty())
        record.insert(u"dbus_error"_s, cache.errorName);
    if (!enabled)
        record.insert(u"publication_reason"_s, u"experimental_disabled"_s);
    return record;
}

struct NvmeHwmon {
    QString path;
    QString unavailableReason;
};

NvmeHwmon nvmeHwmonFor(const Disk& disk)
{
    const auto controller = QFileInfo(disk.blocks.first().path + u"/device"_s).canonicalFilePath();
    if (controller.isEmpty())
        return {{}, u"nvme_controller_path_missing"_s};
    const auto identity = sysfsInput::readFile(controller + u"/serial"_s, 128);
    if (identity.status != SensorStatus::Fresh || QString::fromUtf8(identity.data.trimmed()) != disk.serial)
        return {{}, u"nvme_controller_identity_unverified"_s};

    QDir directory(controller);
    QString path;
    for (const auto& entry : directory.entryList({u"hwmon*"_s}, QDir::Dirs | QDir::NoSymLinks)) {
        const auto candidate = directory.filePath(entry);
        if (!sysfsInput::numbered(QFile::encodeName(entry), "hwmon")
            || sysfsInput::readFile(candidate + u"/name"_s, 32).data.trimmed() != "nvme")
            continue;
        if (!path.isEmpty())
            return {{}, u"ambiguous_nvme_hwmon"_s};
        path = candidate;
    }
    return path.isEmpty() ? NvmeHwmon{{}, u"nvme_hwmon_missing"_s} : NvmeHwmon{std::move(path), {}};
}

struct NvmeHwmonSample {
    SensorReading reading;
    QJsonObject evidence;
};

NvmeHwmonSample nvmeHwmonReading(const NvmeHwmon& hwmon, const QString& name, bool enabled)
{
    const bool alarm = name == u"temp1_alarm";
    const auto meaning = alarm ? u"nvme_smart_critical_warning_temperature_bit"_s
        : name == u"temp1_crit" ? u"nvme_identify_controller_cctemp"_s : u"nvme_temperature_threshold_feature"_s;
    const auto unit = alarm ? QString{} : u"°C"_s;
    SensorReading reading{std::nullopt, unit, {}, SensorStatus::Unavailable};
    reading.thresholdComparable = false;
    QJsonObject evidence{{u"field"_s, name}, {u"api"_s, u"nvme_hwmon_sysfs"_s}, {u"origin"_s, meaning},
        {u"qualification"_s, u"experimental"_s}, {u"request_attempted"_s, false},
        {u"unit"_s, unit}, {u"raw_unit"_s, alarm ? u"0/1"_s : u"m°C"_s}};
    const auto missing = [&](QString status, AvailabilityReason reason) {
        evidence.insert(u"status"_s, status);
        reading.availabilityReason = reason;
        return NvmeHwmonSample{reading, evidence};
    };
    if (!enabled)
        return missing(u"experimental_disabled"_s, AvailabilityReason::NotApplicable);
    if (hwmon.path.isEmpty())
        return missing(hwmon.unavailableReason, AvailabilityReason::InterfaceUnavailable);

    evidence.insert(u"request_attempted"_s, true);
    const auto input = sysfsInput::readFile(hwmon.path + u'/' + name, 32);
    if (input.status != SensorStatus::Fresh) {
        evidence.insert(u"errno"_s, input.errorNumber);
        switch (input.errorNumber) {
        case ENOENT: case ENOTDIR: return missing(u"field_missing"_s, AvailabilityReason::FieldMissing);
        case EACCES: case EPERM: return missing(u"access_denied"_s, AvailabilityReason::AccessDenied);
        case EOPNOTSUPP: return missing(u"unsupported_request"_s, AvailabilityReason::InterfaceUnavailable);
        case EAGAIN: case ENODEV: return missing(u"temporarily_unavailable"_s, AvailabilityReason::InterfaceUnavailable);
        default:
            reading.status = SensorStatus::Error;
            return missing(u"read_error"_s, AvailabilityReason::ReadError);
        }
    }
    bool valid = false;
    const auto raw = input.data.trimmed().toLongLong(&valid);
    if (!valid)
        return missing(u"invalid_field"_s, AvailabilityReason::InvalidSample);
    evidence.insert(u"raw_value"_s, raw);
    if (!alarm && (raw == -273150 || raw == 65261850))
        return missing(u"threshold_disabled_or_unset"_s, AvailabilityReason::NotApplicable);
    if (alarm ? raw != 0 && raw != 1 : raw < -273150 || raw > 65261850 || (raw + 273150) % 1000 != 0)
        return missing(u"invalid_field"_s, AvailabilityReason::InvalidSample);
    if (alarm) {
        reading.raw = StorageValue{smartText(raw == 0 ? QT_TRANSLATE_NOOP("StorageSmartSource", "No alarm")
            : QT_TRANSLATE_NOOP("StorageSmartSource", "Alarm active"))};
        evidence.insert(u"value"_s, raw != 0);
    } else {
        reading.value = static_cast<double>(raw) / 1000.0;
        evidence.insert(u"value"_s, *reading.value);
    }
    reading.status = SensorStatus::Fresh;
    reading.receivedAt = QDateTime::currentDateTimeUtc();
    reading.sampledAt = std::chrono::steady_clock::now();
    evidence.insert(u"status"_s, u"read"_s);
    evidence.insert(u"sampled_at"_s, reading.receivedAt.toString(Qt::ISODateWithMs));
    return {std::move(reading), std::move(evidence)};
}

QString helperStatus(const ata::Reply& reply);

std::optional<SensorReading> ataTemperature(const Disk& disk, const ata::Reply& reply, qint64 now,
                                            const QDateTime& udisksUpdated, QString& status)
{
    const auto* rule = storage::ataRule(disk);
    if (!rule) {
        status = u"profile_not_matched"_s;
        return std::nullopt;
    }
    if (reply.status != ata::Status::Ok) {
        status = reply.requestAttempted ? helperStatus(reply) : u"temperature_poll_not_supported"_s;
        return std::nullopt;
    }
    const auto match = storage::matchAtaRecord(disk, reply);
    const auto* record = match.record;
    if (!record || !record->temperatureRaw) {
        status = match.identityFailed ? u"device_identity_unverified"_s : record
            ? u"temperature_attribute_unavailable"_s : u"ata_snapshot_missing"_s;
        return std::nullopt;
    }
    if (now <= 0 || record->temperatureSampledSeconds == 0
        || record->temperatureSampledSeconds > static_cast<std::uint64_t>(now)) {
        status = u"invalid_sample_time"_s;
        return std::nullopt;
    }
    const auto timestamp = static_cast<qint64>(record->temperatureSampledSeconds);
    if (now - timestamp > maxAtaTemperatureAge.count()) {
        status = u"stale"_s;
        return std::nullopt;
    }
    const auto degrees = ata::temperatureCelsius(*rule, *record->temperatureRaw);
    if (!degrees) {
        status = u"invalid_sample"_s;
        return std::nullopt;
    }
    SensorReading result{static_cast<double>(*degrees), QStringLiteral("°C"),
        QDateTime::fromSecsSinceEpoch(timestamp, QTimeZone(QTimeZone::UTC)), SensorStatus::Fresh};
    result.thresholdComparable = false;
    result.udisksSmartCacheTime = udisksUpdated;
    status = u"read"_s;
    return result;
}

QString helperStatus(const ata::Reply& reply)
{
    switch (reply.status) {
    case ata::Status::Ok: return u"read"_s;
    case ata::Status::Unavailable: return u"ata_helper_unavailable"_s;
    case ata::Status::Denied: return u"ata_helper_access_denied"_s;
    case ata::Status::Error: return u"ata_helper_read_error"_s;
    }
    Q_UNREACHABLE_RETURN(QString{});
}

QString pageStatus(ata::PageState state)
{
    const auto code = ata::pageStateCode(state);
    return QString::fromLatin1(code.data(), static_cast<qsizetype>(code.size()));
}

void addRawCounter(QJsonObject& record, QString key, std::optional<std::uint64_t> value)
{
    record.insert(std::move(key), value ? QJsonValue(QString::number(*value)) : QJsonValue::Null);
}

QJsonObject ataPageEvidence(const Disk& disk, const std::optional<ata::Reply>& full, bool helperConfigured, qint64 now)
{
    const auto* rule = storage::ataRule(disk);
    QJsonObject result{{u"field"_s, u"ata_smart_page"_s}, {u"api"_s, u"lhm_ata_smart_full"_s},
        {u"format"_s, u"ata_smart_read_data"_s}, {u"request_attempted"_s, rule && helperConfigured && full.has_value()},
        {u"publication_reason"_s, u"input_for_storage_smart"_s}};
    auto status = u"profile_not_matched"_s;
    QJsonObject omitted;
    if (!rule || !rule->deviceStatistics)
        omitted.insert(u"ata_host_read"_s, u"no_qualified_device_statistics_profile"_s);
    if (!rule || (!rule->deviceStatistics && rule->rawWriteAttribute != 241))
        omitted.insert(u"ata_host_written"_s, u"no_qualified_host_writes_profile"_s);
    if (!rule || rule->rawWriteAttribute != 233)
        omitted.insert(u"ata_nand_written"_s, u"no_qualified_nand_writes_profile"_s);
    if (!rule || !rule->badBlockAttribute) {
        omitted.insert(u"ata_nand_bad_blocks_early"_s, u"no_qualified_nand_block_profile"_s);
        omitted.insert(u"ata_nand_bad_blocks_late"_s, u"no_qualified_nand_block_profile"_s);
    }
    if (!ataEnduranceAttribute(disk))
        omitted.insert(u"ata_life_remaining"_s, u"firmware_profile_not_matched"_s);
    if (!omitted.isEmpty())
        result.insert(u"omitted_fields"_s, omitted);
    if (rule && !helperConfigured)
        status = u"ata_helper_not_configured"_s;
    if (rule && helperConfigured)
        status = full ? helperStatus(*full) : u"awaiting_first_full_poll"_s;
    if (!rule || !helperConfigured || !full || full->status != ata::Status::Ok) {
        result.insert(u"status"_s, status);
        return result;
    }

    const auto match = storage::matchAtaRecord(disk, *full);
    if (!match.record || now <= 0 || !match.record->sampledSeconds
        || match.record->sampledSeconds > static_cast<std::uint64_t>(now)) {
        result.insert(u"status"_s, match.identityFailed ? u"device_identity_unverified"_s
            : match.record ? u"invalid_sample_time"_s : u"ata_snapshot_missing"_s);
        return result;
    }
    const auto& record = *match.record;
    result.insert(u"sampled_at"_s, QDateTime::fromSecsSinceEpoch(static_cast<qint64>(record.sampledSeconds),
                  QTimeZone::UTC).toString(Qt::ISODateWithMs));
    result.insert(u"stale"_s, now - static_cast<qint64>(record.sampledSeconds) > std::chrono::seconds(30min).count());
    result.insert(u"status"_s, full->supportsDiagnostics ? pageStatus(record.smartPageState) : u"ata_helper_upgrade_required"_s);
    if (full->supportsDiagnostics) {
        result.insert(u"page_request_attempted"_s, record.smartPageState == ata::PageState::Read
            || record.smartPageState == ata::PageState::ReadFailed || record.smartPageState == ata::PageState::InvalidPage);
    }
    result.insert(u"statistics_status"_s, full->supportsDiagnostics ? pageStatus(record.statisticsState)
                  : u"legacy_helper_no_stage_status"_s);
    result.insert(u"logical_sector_bytes"_s, static_cast<qint64>(record.logicalSectorBytes));
    result.insert(u"temperature_attribute"_s, static_cast<int>(rule->temperatureAttribute));
    if (rule->rawWriteAttribute)
        result.insert(u"write_attribute"_s, static_cast<int>(rule->rawWriteAttribute));
    addRawCounter(result, u"temperature_raw"_s, record.temperatureRaw);
    if (record.temperatureRaw)
        result.insert(u"temperature_sampled_at"_s, QDateTime::fromSecsSinceEpoch(
            static_cast<qint64>(record.temperatureSampledSeconds), QTimeZone::UTC).toString(Qt::ISODateWithMs));
    addRawCounter(result, u"read_sectors"_s, record.readSectors);
    addRawCounter(result, u"written_sectors"_s, record.writtenSectors);
    addRawCounter(result, u"write_attribute_raw"_s, record.rawWrite);
    if (rule->badBlockAttribute) {
        result.insert(u"bad_block_attribute"_s, static_cast<int>(rule->badBlockAttribute));
        addRawCounter(result, u"early_bad_blocks"_s, record.badBlocks.early);
        addRawCounter(result, u"late_bad_blocks"_s, record.badBlocks.late);
    }
    if (!record.smartPageHex.empty())
        result.insert(u"raw_hex"_s, QString::fromStdString(record.smartPageHex));
    return result;
}

struct BadBlockSnapshot {
    const ata::Record* record = nullptr;
    AvailabilityReason reason = AvailabilityReason::Unknown;
};

BadBlockSnapshot badBlockSnapshot(const Disk& disk, const std::optional<ata::Reply>& full, qint64 now)
{
    using Reason = AvailabilityReason;
    if (!full) {
        return {nullptr, Reason::Waiting};
    }
    switch (full->status) {
    case ata::Status::Unavailable: return {nullptr, Reason::AtaHelperUnavailable};
    case ata::Status::Denied: return {nullptr, Reason::AtaHelperDenied};
    case ata::Status::Error: return {nullptr, Reason::AtaHelperReadError};
    case ata::Status::Ok: break;
    }
    if (!full->supportsBadBlocks) {
        return {nullptr, Reason::AtaHelperUpgradeRequired};
    }
    const auto match = storage::matchAtaRecord(disk, *full);
    if (!match.record) {
        return {nullptr, match.identityFailed ? Reason::IdentityUnverified : Reason::AtaSnapshotMissing};
    }
    const auto stamp = match.record->sampledSeconds;
    if (now <= 0 || stamp == 0 || stamp > static_cast<std::uint64_t>(now)) {
        return {nullptr, Reason::InvalidSample};
    }
    return {match.record, now - static_cast<qint64>(stamp) > std::chrono::seconds(2min).count()
        ? Reason::Stale : Reason::Unknown};
}

SensorReading badBlockReading(const Field& field, const BadBlockSnapshot& snapshot, const QDateTime& udisksUpdated)
{
    using Reason = AvailabilityReason;
    SensorReading reading{std::nullopt, QString::fromLatin1(field.unit), {}};
    reading.thresholdComparable = false;
    reading.udisksSmartCacheTime = udisksUpdated;
    reading.availabilityReason = snapshot.reason;
    if (snapshot.record) {
        const auto value = field.kind == FieldKind::AtaEarlyBadBlocks
            ? snapshot.record->badBlocks.early : snapshot.record->badBlocks.late;
        if (value) {
            reading.raw = StorageValue{static_cast<quint64>(*value)};
            reading.status = snapshot.reason == Reason::Stale ? SensorStatus::Stale : SensorStatus::Fresh;
            reading.receivedAt = QDateTime::fromSecsSinceEpoch(static_cast<qint64>(snapshot.record->sampledSeconds),
                QTimeZone(QTimeZone::UTC));
        } else {
            reading.availabilityReason = Reason::FieldMissing;
            const auto stage = snapshot.record->smartPageState;
            if (stage == ata::PageState::ReadFailed)
                reading.availabilityReason = Reason::ReadError;
            else if (stage == ata::PageState::InvalidPage)
                reading.availabilityReason = Reason::InvalidSample;
            else if (stage == ata::PageState::Disabled)
                reading.availabilityReason = Reason::SmartDisabled;
            else if (stage == ata::PageState::Unsupported)
                reading.availabilityReason = Reason::NotApplicable;
            reading.detail = smartText(QT_TRANSLATE_NOOP("StorageSmartSource", "No validated value for ATA SMART attribute 170."));
        }
    } else if (snapshot.reason == Reason::AtaHelperUpgradeRequired) {
        reading.detail = smartText(QT_TRANSLATE_NOOP("StorageSmartSource", "Update the ATA helper to read NAND block counts."));
    } else if (snapshot.reason != Reason::Waiting) {
        reading.detail = smartText(QT_TRANSLATE_NOOP("StorageSmartSource", "The ATA helper did not provide a verified snapshot."));
    }
    return reading;
}
}

struct StorageSmartSource::State {
    QString sysRoot;
    QString udevData;
    Call call;
    std::shared_ptr<AtaSmartPolling> ata;
    Now now;
    QList<Disk> disks = {};
    QList<Cache> caches = {};
    QList<telemetry::QueryObservation> observations = {};
    std::optional<std::chrono::steady_clock::time_point> lastCacheRead = std::nullopt;
    bool catalogUpdated = false;
};

StorageSmartSource::StorageSmartSource(QString sysRoot, QString udevData, Call call,
                                       std::shared_ptr<AtaSmartPolling> ata, Now now)
    : m_state(std::make_unique<State>(State{std::move(sysRoot), std::move(udevData), std::move(call),
                                          std::move(ata), std::move(now)}))
{
    if (!m_state->call) {
        m_state->call = [](const QDBusMessage& message, int timeout) {
            return QDBusConnection::systemBus().call(message, QDBus::Block, timeout);
        };
    }
}

StorageSmartSource::~StorageSmartSource() = default;

QString StorageSmartSource::sourceId() const
{
    return smartSource;
}

std::chrono::milliseconds StorageSmartSource::pollInterval() const
{
    return m_state->ata ? AtaSmartPolling::temperatureInterval : 1min;
}

QList<SensorMetadata> StorageSmartSource::discover()
{
    m_state->disks = inventory(m_state->sysRoot, m_state->udevData);
    m_state->lastCacheRead.reset();
    m_state->observations.clear();
    m_state->catalogUpdated = false;
    return catalog(m_state->disks);
}

QList<SensorSample> StorageSmartSource::read()
{
    return readForMode(true);
}

QList<SensorSample> StorageSmartSource::readForMode(bool experimentalEnabled)
{
    m_state->observations.clear();
    auto disks = inventory(m_state->sysRoot, m_state->udevData);
    if (disks != m_state->disks) {
        m_state->disks = std::move(disks);
        m_state->lastCacheRead.reset();
        m_state->catalogUpdated = true;
    }
    if (m_state->disks.isEmpty()) {
        return {};
    }

    const auto start = m_state->now();
    const auto direct = m_state->ata && std::ranges::any_of(m_state->disks, storage::ataRule)
        ? m_state->ata->poll() : ata::Reply{.status = ata::Status::Unavailable, .requestAttempted = false};
    const auto full = m_state->ata ? m_state->ata->volumes()
        : std::optional{ata::Reply{ata::Status::Unavailable}};
    if (!m_state->ata || !m_state->lastCacheRead || start - *m_state->lastCacheRead >= 1min) {
        qDBusRegisterMetaType<Interfaces>();
        qDBusRegisterMetaType<Objects>();
        qDBusRegisterMetaType<AtaAttribute>();
        qDBusRegisterMetaType<QList<AtaAttribute>>();
        m_state->caches = CacheReader(m_state->call).read(m_state->disks);
        m_state->lastCacheRead = start;
    }
    const auto now = QDateTime::currentSecsSinceEpoch();
    QList<SensorSample> samples;
    for (qsizetype i = 0; i < m_state->disks.size(); ++i) {
        const auto& disk = m_state->disks[i];
        auto& cache = m_state->caches[i];
        cache.stale = cache.updated.isValid()
            && now - cache.updated.toSecsSinceEpoch() > std::chrono::seconds(maxCacheAge).count();
        if (cache.state == CacheState::Available || cache.state == CacheState::Stale) {
            cache.state = cache.stale ? CacheState::Stale : CacheState::Available;
        }
        m_state->observations.append({smartCacheEvidence(disk, cache), std::nullopt, disk.sensorKey});
        if (!disk.nvme)
            m_state->observations.append({ataPageEvidence(disk, full, bool(m_state->ata), now), std::nullopt, disk.sensorKey});
        const bool nandProfile = reportsBadBlocks(disk);
        const auto blocks = nandProfile ? badBlockSnapshot(disk, full, now) : BadBlockSnapshot{};
        const auto hwmon = disk.nvme && experimentalEnabled ? nvmeHwmonFor(disk) : NvmeHwmon{};
        forEachField(disk, [&](const Field& field, int) {
            if (field.experimental) {
                const auto id = sensorId(disk, field);
                if (field.kind == FieldKind::NvmeHwmon) {
                    auto sample = nvmeHwmonReading(hwmon, id.channel, experimentalEnabled);
                    sample.reading.udisksSmartCacheTime = cache.updated;
                    m_state->observations.append({std::move(sample.evidence), id, disk.sensorKey});
                    if (experimentalEnabled)
                        samples.append({id, std::move(sample.reading)});
                    return;
                }
                auto sample = reading(field, cache);
                auto evidence = nvmeAttributeEvidence(field, cache, sample, experimentalEnabled);
                if (id.channel == u"cctemp") {
                    auto critical = nvmeHwmonReading(hwmon, u"temp1_crit"_s, experimentalEnabled);
                    const bool haveHwmon = critical.reading.status == SensorStatus::Fresh;
                    if (haveHwmon && sample.value)
                        critical.evidence.insert(u"matches_udisks_cctemp"_s, critical.reading.value == sample.value);
                    evidence.insert(u"selected_for_row"_s, experimentalEnabled && !haveHwmon && sample.value.has_value());
                    critical.evidence.insert(u"selected_for_row"_s, haveHwmon);
                    m_state->observations.append({std::move(critical.evidence), id, disk.sensorKey});
                    if (haveHwmon) {
                        critical.reading.udisksSmartCacheTime = cache.updated;
                        sample = std::move(critical.reading);
                    }
                    if (sample.isFresh()) {
                        sample.readMethod = SensorReadMethod{haveHwmon ? u"nvme/hwmon"_s : u"udisks2/nvme-smart"_s, u"1"_s};
                    }
                }
                m_state->observations.append({std::move(evidence), id, disk.sensorKey});
                if (experimentalEnabled)
                    samples.append({id, std::move(sample)});
                return;
            }
            if (field.kind == FieldKind::AtaEarlyBadBlocks || field.kind == FieldKind::AtaLateBadBlocks) {
                samples.append({sensorId(disk, field), badBlockReading(field, blocks, cache.updated)});
                return;
            }
            if (field.kind == FieldKind::AtaTemp) {
                auto directStatus = u"ata_helper_not_configured"_s;
                const auto* rule = storage::ataRule(disk);
                auto temperature = m_state->ata ? ataTemperature(disk, direct, now, cache.updated, directStatus)
                    : std::optional<SensorReading>{};
                QJsonObject record{{u"field"_s, u"ata_temperature"_s}, {u"api"_s, u"lhm_ata_smart"_s},
                    {u"request_attempted"_s, rule && direct.requestAttempted}, {u"status"_s, directStatus},
                    {u"selected_source"_s, temperature ? u"lhm_ata_smart"_s : u"udisks2_cache"_s},
                    {u"unit"_s, u"°C"_s}};
                if (temperature) {
                    record.insert(u"value"_s, *temperature->value);
                    record.insert(u"sampled_at"_s, temperature->receivedAt.toString(Qt::ISODateWithMs));
                    m_state->observations.append({std::move(record), sensorId(disk, field), disk.sensorKey});
                    samples.append({sensorId(disk, field), std::move(*temperature)});
                    return;
                }
                record.insert(u"publication_reason"_s, directStatus);
                m_state->observations.append({std::move(record), sensorId(disk, field), disk.sensorKey});
            }
            auto sample = reading(field, cache);
            if (field.kind == FieldKind::AtaBad && nandProfile
                && sample.availabilityReason == AvailabilityReason::SmartSectorCountersMissing) {
                sample.availabilityReason = AvailabilityReason::NotApplicable;
                sample.detail = smartText(QT_TRANSLATE_NOOP("StorageSmartSource",
                    "This firmware reports bad NAND blocks separately. The SMART cache has no logical sector counters."));
            }
            samples.append({sensorId(disk, field), std::move(sample)});
        });
    }
    return samples;
}

std::optional<telemetry::SourceObservation> StorageSmartSource::telemetryObservation() const
{
    if (m_state->observations.isEmpty())
        return std::nullopt;
    return telemetry::SourceObservation{.domains = {}, .queries = m_state->observations};
}

std::optional<QList<SensorMetadata>> StorageSmartSource::takeUpdatedCatalog()
{
    return std::exchange(m_state->catalogUpdated, false) ? std::optional{catalog(m_state->disks)} : std::nullopt;
}
}
