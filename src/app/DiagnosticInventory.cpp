#include "app/DiagnosticInventory.h"

#include "sensors/CpuCppcTelemetry.h"
#include "sensors/HardwareComponentDiscovery.h"
#include "sensors/LibSensorsSource.h"
#include "sensors/NetworkIoSource.h"
#include "sensors/NvidiaNvmlSource.h"
#include "sensors/RaplDiscovery.h"
#include "sensors/RaplPerf.h"
#include "sensors/RaplPowerSource.h"
#include "sensors/StorageInventory.h"
#include "sensors/SysfsInput.h"
#include "sensors/SystemTelemetrySource.h"

#include <QDir>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSet>
#include <QSysInfo>
#include <algorithm>
#include <tuple>

namespace lhm::diagnostics {
using namespace Qt::StringLiterals;

ReportText::ReportText()
{
    exclude(QDir::homePath());
    exclude(QFileInfo(QDir::homePath()).fileName());
    exclude(qEnvironmentVariable("USER"));
    exclude(qEnvironmentVariable("LOGNAME"));
    exclude(QSysInfo::machineHostName());
    exclude(qEnvironmentVariable("HOSTNAME"));
}

void ReportText::exclude(const QString& value)
{
    const auto clean = value.trimmed();
    if (!clean.isEmpty()) {
        auto pattern = QRegularExpression::escape(clean);
        if (clean.size() < 4) {
            pattern = u"(?<![\\p{L}\\p{N}])"_s + pattern + u"(?![\\p{L}\\p{N}])"_s;
        }
        const QRegularExpression token(pattern, QRegularExpression::CaseInsensitiveOption);
        if (!m_private.contains(token)) {
            m_private.append(token);
        }
    }
}

QString ReportText::clean(const QString& value) const
{
    static const QRegularExpression sensitive(QStringLiteral(
        R"((?:^|[\s=(\["'])\s*(?:[/\\]|[A-Za-z]:[/\\]|~[/\\])[^\s]|(?:/home/|/root/|/run/user/|\\Users\\)|)"
        R"((?<![\da-f])(?:[\da-f]{2}[:-]){5}[\da-f]{2}(?![\da-f])|)"
        R"((?<![\da-f])[\da-f]{4}\.[\da-f]{4}\.[\da-f]{4}(?![\da-f])|)"
        R"((?<![\d.])(?:\d{1,3}\.){3}\d{1,3}(?![\d.])|(?<![\da-f:])(?:[\da-f]{0,4}:){2,7}[\da-f]{0,4}(?![\da-f:])|)"
        R"([\da-f]{8}(?:-[\da-f]{4}){3}-[\da-f]{12}|(?<![\da-f])[\da-f]{12,}(?![\da-f])|)"
        R"(\b(?:serial(?:[ _-]?(?:number|no))?|s/n|hostname|username|wwn|wwid|uuid|mac(?:[ _-]?address)?|ip(?:[ _-]?address)?)\s*[:=]|)"
        R"([\p{Cc}\p{Cf}]|\b[^\s@]+@[^\s@]+\.[^\s@]+\b)"), QRegularExpression::CaseInsensitiveOption);
    if (value.size() > 256 || sensitive.match(value).hasMatch()) {
        return u"[redacted]"_s;
    }
    auto result = value;
    for (const auto& token : m_private) {
        result.replace(token, u"[redacted]"_s);
    }
    return result;
}

namespace {
using sysfsInput::Input;
using sysfsInput::readFile;

enum class Availability { Available, Missing, Denied, Unknown, Skipped, UnsupportedProfile };
enum class SampleStatus { Read, Missing, AccessDenied, ReadError, UnrecognizedFormat, Skipped, NotProbed, Unsupported, Temporary };
using IssueReason = DiagnosticIssueReason;

struct Sample {
    SampleStatus status;
    QJsonValue value = QJsonValue::Undefined;
    QString unit = {};
    QDateTime time = {};
    int errorNumber = 0;
};

Sample sampled(const QJsonValue& value, QStringView unit, const QDateTime& time)
{
    if (value.isUndefined()) {
        return {SampleStatus::UnrecognizedFormat, QJsonValue::Undefined, unit.toString(), time};
    }
    return {SampleStatus::Read, value, unit.toString(), time};
}

QJsonValue integer(const Input& input)
{
    const auto value = sysfsInput::unsignedNumber<quint64>(input.data);
    return value ? unsignedValue(*value) : QJsonValue::Undefined;
}

QJsonValue signedInteger(const Input& input)
{
    const auto bytes = QByteArrayView(input.data).trimmed();
    if (bytes.isEmpty()) {
        return QJsonValue::Undefined;
    }
    qint64 value{};
    const auto end = bytes.data() + bytes.size();
    const auto result = std::from_chars(bytes.data(), end, value);
    if (result.ec != std::errc{} || result.ptr != end) {
        return QJsonValue::Undefined;
    }
    if (value >= 0) {
        return unsignedValue(static_cast<quint64>(value));
    }
    constexpr qint64 minExact = 1 - (qint64{1} << 53);
    return value >= minExact ? QJsonValue(value) : QJsonValue(QJsonObject{{u"int64"_s, QString::number(value)}});
}

QJsonValue batteryStatus(const Input& input)
{
    const auto text = QByteArrayView(input.data).trimmed();
    for (const QByteArrayView known : {"Unknown", "Charging", "Discharging", "Not charging", "Full"}) {
        if (text == known) {
            return QString::fromLatin1(known.data(), known.size());
        }
    }
    return QJsonValue::Undefined;
}

QJsonValue cppcFeedback(const Input& input)
{
    if (const auto counters = parseCppcFeedback(input.data)) {
        return QJsonObject{{u"reference"_s, unsignedValue(counters->reference)},
                           {u"delivered"_s, unsignedValue(counters->delivered)}};
    }
    return QJsonValue::Undefined;
}

QJsonValue cpuListValue(const Input& input)
{
    const auto cpus = cpuList(input);
    if (!cpus) {
        return QJsonValue::Undefined;
    }
    QJsonArray values;
    for (const auto cpu : *cpus) {
        values.append(cpu);
    }
    return values;
}

QString code(Availability availability)
{
    switch (availability) {
    case Availability::Available: return u"available"_s;
    case Availability::Missing: return u"missing"_s;
    case Availability::Denied: return u"access_denied"_s;
    case Availability::Unknown: return u"unknown"_s;
    case Availability::Skipped: return u"skipped"_s;
    case Availability::UnsupportedProfile: return u"unsupported_profile"_s;
    }
    return u"unknown"_s;
}

Availability availability(SensorStatus status, int error = 0)
{
    if (status == SensorStatus::Fresh) {
        return Availability::Available;
    }
    if (error == EACCES || error == EPERM) {
        return Availability::Denied;
    }
    if (status == SensorStatus::Unavailable) {
        return Availability::Missing;
    }
    return Availability::Unknown;
}

Availability availability(const Input& input)
{
    return availability(input.status, input.errorNumber);
}

using SampleParser = QJsonValue (*)(const Input&);

Sample sampleFile(const Input& input, const QDateTime& timestamp, QStringView unit, SampleParser parse)
{
    Sample result{SampleStatus::ReadError};
    switch (availability(input)) {
    case Availability::Available: return sampled(parse(input), unit, timestamp);
    case Availability::Missing: result.status = SampleStatus::Missing; break;
    case Availability::Denied: result.status = SampleStatus::AccessDenied; break;
    default:
        if (input.errorNumber == EOPNOTSUPP || input.errorNumber == ENOSYS)
            result.status = SampleStatus::Unsupported;
        else if (input.errorNumber == EAGAIN || input.errorNumber == EBUSY || input.errorNumber == ENODATA)
            result.status = SampleStatus::Temporary;
        break;
    }
    result.errorNumber = input.errorNumber;
    result.unit = unit.toString();
    result.time = timestamp;
    return result;
}

Sample measure(const QString& path, QStringView unit, SampleParser parse = integer, qsizetype limit = 128)
{
    const auto input = readFile(path, limit);
    return sampleFile(input, QDateTime::currentDateTimeUtc(), unit, parse);
}

QString canonical(const QString& path)
{
    return QFileInfo(path).canonicalFilePath();
}

Availability presence(const QString& path)
{
    struct stat info{};
    if (::lstat(QFile::encodeName(path).constData(), &info) == 0) {
        return Availability::Available;
    }
    return availability(sysfsInput::openFailure(), errno);
}

Availability readable(const QString& path)
{
    if (::faccessat(AT_FDCWD, QFile::encodeName(path).constData(), R_OK, AT_EACCESS) == 0) {
        return Availability::Available;
    }
    const int error = errno;
    return availability(sysfsInput::openFailure(), error);
}

struct PciDevice {
    QString id;
    bool graphics;
};

class Collector {
public:
    Collector(const DiagnosticRoots& roots, const QList<RowBinding>& rows,
              const CpuPlatformSnapshot& snapshot, ReportText& text);
    Inventory collect(const std::function<bool()>& cancelled);
    [[nodiscard]] QJsonObject platformIdentity();

private:
    QStringList entries(const QString& path, QStringView section = {});
    QJsonObject field(const QString& path, const QRegularExpression& format = {});
    QJsonObject observed(Availability state, const QJsonValue& value = QJsonValue::Undefined,
                         IssueReason reason = IssueReason::Unknown);
    void markIncomplete(IssueReason reason = IssueReason::Unknown);
    QString device(const QString& key, QStringView kind, const QJsonObject& properties = {});
    void bind(const RowBinding& row, const QString& deviceId);
    void bindComponent(const QString& component, const QString& deviceId);
    QString pciFor(QString path) const;
    QStringList rowIds(const QString& key, QStringView source, QStringView channel) const;
    void channel(QStringView family, QStringView field, const QString& deviceId, Availability state,
                 const QStringList& rows = {}, const QJsonObject& details = {});
    void channel(QStringView family, QStringView field, const QString& deviceId, const Sample& sample,
                 const QStringList& rows = {}, QJsonObject details = {});
    QJsonObject sampleDetails(const Sample& sample, QJsonObject details = {});
    void collectPlatform();
    void collectPci();
    void collectStorage();
    void collectHwmon();
    void collectGraphics();
    void collectNetwork();
    void collectBattery();
    void collectCpu();
    void collectRapl(const rapl::Topology& topology);

    const DiagnosticRoots& m_roots;
    const CpuPlatformSnapshot& m_cpuSnapshot;
    ReportText& m_text;
    Inventory m_report;
    DiagnosticSection m_section = DiagnosticSection::Platform;
    QHash<QString, QString> m_devices;
    QHash<QString, PciDevice> m_pci;
    QHash<QString, QString> m_networkComponents;
    QSet<QString> m_graphicsPaths;
    QMultiHash<QString, const RowBinding*> m_components;
    QMultiHash<QString, const RowBinding*> m_attributes;
    QMultiHash<QString, const RowBinding*> m_pciRows;
    QList<storage::Disk> m_disks;
    QHash<QString, QString> m_storageExcluded;
};

Collector::Collector(const DiagnosticRoots& roots, const QList<RowBinding>& rows,
                     const CpuPlatformSnapshot& snapshot, ReportText& text)
    : m_roots(roots), m_cpuSnapshot(snapshot), m_text(text)
{
    for (const auto& row : rows) {
        m_components.insert(row.sensor.component, &row);
        if (!row.component.isEmpty() && row.component != row.sensor.component) {
            m_components.insert(row.component, &row);
        }
        if (!row.attribute.isEmpty()) {
            m_attributes.insert(row.attribute, &row);
        }
        if (!row.pciAddress.isEmpty()) {
            m_pciRows.insert(row.pciAddress, &row);
        }
    }
    m_disks = storage::inventory(m_roots.sys, m_roots.udev, &m_storageExcluded);
    for (const auto& disk : std::as_const(m_disks)) {
        m_text.exclude(disk.serial);
        m_text.exclude(disk.wwn);
        for (const auto& block : disk.blocks) {
            m_text.exclude(QString::fromLatin1(block.wwid));
        }
    }
}

void Collector::markIncomplete(IssueReason reason)
{
    const DiagnosticIssue issue{m_section, reason, {}};
    if (!m_report.issues.contains(issue)) {
        m_report.issues.append(issue);
    }
}

QJsonObject Collector::observed(Availability state, const QJsonValue& value, IssueReason reason)
{
    if (state == Availability::Denied) {
        markIncomplete(IssueReason::AccessDenied);
    } else if (state == Availability::Unknown) {
        markIncomplete(reason);
    }
    QJsonObject result{{u"availability"_s, code(state)}};
    if (!value.isUndefined()) {
        result.insert(u"value"_s, value);
    }
    return result;
}

QStringList Collector::entries(const QString& path, QStringView section)
{
    const auto resolved = canonical(path);
    const sysfsInput::PolicyDirectory dir(resolved.isEmpty() ? path : resolved);
    auto names = dir.entries();
    auto state = availability(dir.status, dir.errorNumber());
    if (!names && state == Availability::Available) {
        state = Availability::Unknown;
    }
    const auto result = observed(state, QJsonValue::Undefined, IssueReason::DiscoveryError);
    if (!section.isEmpty()) {
        m_report.sections.insert(section.toString(), result);
    }
    if (names) {
        names->sort();
    }
    return names.value_or(QStringList{});
}

QJsonObject Collector::field(const QString& path, const QRegularExpression& format)
{
    const auto input = readFile(path, 256);
    auto state = availability(input);
    if (state != Availability::Available) {
        return observed(state, QJsonValue::Undefined, IssueReason::ReadError);
    }
    const auto value = QString::fromUtf8(input.data.trimmed());
    if (value.isEmpty()) {
        return observed(Availability::Missing);
    }
    if (!format.pattern().isEmpty() && !format.match(value).hasMatch()) {
        return observed(Availability::Unknown, QJsonValue::Undefined, IssueReason::UnrecognizedFormat);
    }
    return observed(state, m_text.clean(value));
}

QString Collector::device(const QString& key, QStringView kind, const QJsonObject& properties)
{
    if (const auto existing = m_devices.constFind(key); existing != m_devices.cend()) {
        return existing.value();
    }
    const auto id = u"d%1"_s.arg(m_report.devices.size() + 1);
    m_devices.insert(key, id);
    auto entry = properties;
    entry.insert(u"id"_s, id);
    entry.insert(u"kind"_s, kind.toString());
    m_report.devices.append(entry);
    return id;
}

void Collector::bind(const RowBinding& row, const QString& deviceId)
{
    if (!m_report.devicesByRow.contains(row.reportId)) {
        m_report.devicesByRow.insert(row.reportId, deviceId);
    }
}

void Collector::bindComponent(const QString& component, const QString& deviceId)
{
    for (const auto* row : m_components.values(component)) {
        bind(*row, deviceId);
    }
}

QString Collector::pciFor(QString path) const
{
    while (!path.isEmpty()) {
        if (const auto device = m_pci.constFind(path); device != m_pci.cend()) {
            return device->id;
        }
        path.truncate(path.lastIndexOf(u'/') < 0 ? 0 : path.lastIndexOf(u'/'));
    }
    return {};
}

QStringList Collector::rowIds(const QString& key, QStringView source, QStringView channel) const
{
    QStringList ids;
    for (const auto* row : m_components.values(key)) {
        if (row->sensor.source == source && row->sensor.channel == channel) {
            ids.append(row->reportId);
        }
    }
    ids.sort();
    return ids;
}

void Collector::channel(QStringView family, QStringView field, const QString& deviceId, Availability state,
                        const QStringList& rows, const QJsonObject& details)
{
    // An unknown explanation for an unrepresented but readable channel
    // does not indicate a collection failure.
    if (state == Availability::Denied) {
        markIncomplete(IssueReason::AccessDenied);
    }
    auto entry = details;
    entry.insert(u"family"_s, family.toString());
    entry.insert(u"field"_s, field.toString());
    entry.insert(u"device_id"_s, deviceId);
    entry.insert(u"availability"_s, code(state));
    entry.insert(u"row_ids"_s, QJsonArray::fromStringList(rows));
    if (rows.isEmpty() || state != Availability::Available) {
        entry.insert(u"reason"_s, state == Availability::Available ? u"unknown"_s : code(state));
    }
    entry.insert(u"publication"_s, rows.isEmpty() ? u"no_model_row"_s : u"model_row_present"_s);
    const auto sample = entry.value(u"sample"_s).toObject().value(u"status"_s).toString();
    entry.insert(u"publication_reason"_s, !rows.isEmpty() ? u"linked_by_sensor_id"_s
        : sample == u"read" ? u"read_without_model_row"_s
        : !sample.isEmpty() ? sample : code(state));
    m_report.channels.append(entry);
}

QJsonObject Collector::sampleDetails(const Sample& sample, QJsonObject details)
{
    QJsonObject object;
    switch (sample.status) {
    case SampleStatus::Read:
        object = {{u"status"_s, u"read"_s}, {u"value"_s, sample.value}, {u"unit"_s, sample.unit},
                  {u"sampled_at"_s, sample.time.toString(Qt::ISODateWithMs)}};
        break;
    case SampleStatus::Missing:
        object.insert(u"status"_s, u"missing"_s);
        break;
    case SampleStatus::AccessDenied:
        object.insert(u"status"_s, u"access_denied"_s);
        markIncomplete(IssueReason::AccessDenied);
        break;
    case SampleStatus::ReadError:
        object.insert(u"status"_s, u"read_error"_s);
        markIncomplete(IssueReason::ReadError);
        break;
    case SampleStatus::UnrecognizedFormat:
        object.insert(u"status"_s, u"unrecognized_format"_s);
        markIncomplete(IssueReason::UnrecognizedFormat);
        break;
    case SampleStatus::Skipped:
        object = {{u"status"_s, u"skipped"_s}, {u"reason"_s, u"gpu_poll_skipped"_s}};
        break;
    case SampleStatus::NotProbed:
        object.insert(u"status"_s, u"not_probed"_s);
        break;
    case SampleStatus::Unsupported:
        object.insert(u"status"_s, u"unsupported_request"_s);
        break;
    case SampleStatus::Temporary:
        object.insert(u"status"_s, u"temporarily_unavailable"_s);
        break;
    }
    object.insert(u"request_attempted"_s, sample.time.isValid() || sample.status == SampleStatus::Read
        || sample.status == SampleStatus::UnrecognizedFormat);
    if (sample.time.isValid())
        object.insert(u"sampled_at"_s, sample.time.toString(Qt::ISODateWithMs));
    if (!sample.unit.isEmpty())
        object.insert(u"unit"_s, sample.unit);
    if (sample.errorNumber)
        object.insert(u"errno"_s, sample.errorNumber);
    details.insert(u"sample"_s, object);
    return details;
}

void Collector::channel(QStringView family, QStringView field, const QString& deviceId, const Sample& sample,
                        const QStringList& rows, QJsonObject details)
{
    auto state = Availability::Unknown;
    switch (sample.status) {
    case SampleStatus::Read:
    case SampleStatus::UnrecognizedFormat:
    case SampleStatus::NotProbed: state = Availability::Available; break;
    case SampleStatus::Missing: state = Availability::Missing; break;
    case SampleStatus::AccessDenied: state = Availability::Denied; break;
    case SampleStatus::Skipped: state = Availability::Skipped; break;
    case SampleStatus::Unsupported:
    case SampleStatus::Temporary:
    case SampleStatus::ReadError: break;
    }
    channel(family, field, deviceId, state, rows, sampleDetails(sample, std::move(details)));
}

void Collector::collectPlatform()
{
    m_report.platform = platformIdentity();
}

QJsonObject Collector::platformIdentity()
{
    QJsonObject platform;
    const auto dmi = m_roots.sys + u"/class/dmi/id/"_s;
    for (const QStringView name : {u"sys_vendor", u"product_name", u"board_vendor", u"board_name",
                                  u"board_version", u"chassis_type", u"bios_vendor", u"bios_version"}) {
        platform.insert(name.toString(), field(dmi + name));
    }
    QStringList models;
    for (const auto& info : readProcessorInfo(m_roots.proc)) {
        const auto model = m_text.clean(info.model);
        if (!model.isEmpty() && !models.contains(model)) {
            models.append(model);
        }
    }
    const auto info = readable(m_roots.proc + u"/cpuinfo"_s);
    platform.insert(u"cpu_models"_s, observed(models.isEmpty()
        ? (info == Availability::Available ? Availability::Unknown : info) : Availability::Available,
        QJsonArray::fromStringList(models)));
    return platform;
}

void Collector::collectPci()
{
    static const QRegularExpression address(u"^[0-9a-f]{4}:[0-9a-f]{2}:[0-9a-f]{2}\\.[0-7]$"_s);
    static const QRegularExpression hex(u"^0x[0-9a-fA-F]{2,6}$"_s);
    static const QRegularExpression driverName(u"^[a-zA-Z][a-zA-Z0-9_-]{0,63}$"_s);
    const auto root = m_roots.sys + u"/bus/pci/devices"_s;
    bool identityComplete = true;
    for (const auto& bdf : entries(root, u"pci")) {
        if (!address.match(bdf).hasMatch()) {
            continue;
        }
        const auto path = canonical(root + u'/' + bdf);
        if (path.isEmpty()) {
            identityComplete = false;
            markIncomplete();
            continue;
        }
        QJsonObject attributes;
        for (const QStringView name : {u"vendor", u"device", u"subsystem_vendor", u"subsystem_device", u"class", u"revision"}) {
            attributes.insert(name.toString(), field(path + u'/' + name, hex));
        }
        identityComplete &= attributes.value(u"vendor"_s).toObject().value(u"value"_s).isString()
            && attributes.value(u"device"_s).toObject().value(u"value"_s).isString();
        const auto driverPath = path + u"/driver"_s;
        const QFileInfo driverLink(driverPath);
        const auto driver = QFileInfo(driverLink.symLinkTarget()).fileName();
        const auto driverPresence = presence(driverPath);
        attributes.insert(u"driver"_s, driverName.match(driver).hasMatch()
            ? observed(Availability::Available, m_text.clean(driver))
            : observed(driverPresence == Availability::Available ? Availability::Unknown : driverPresence));
        const bool graphics = attributes.value(u"class"_s).toObject().value(u"value"_s).toString().startsWith(u"0x03");
        if (graphics) {
            static const QRegularExpression runtimeStates(u"^(active|suspended|suspending|resuming|unsupported|error)$"_s);
            attributes.insert(u"runtime_status"_s, field(path + u"/power/runtime_status"_s, runtimeStates));
            if (driver == u"amdgpu") {
                // AMDGPU's fw_version attribute formats its cached SMC version.
                static const QRegularExpression smcVersion(u"^0x[0-9a-fA-F]{8}$"_s);
                attributes.insert(u"smc_fw_version"_s, field(path + u"/fw_version/smc_fw_version"_s, smcVersion));
            } else if (driver == u"nvidia") {
                static const QRegularExpression moduleVersion(u"^[0-9]+(?:\\.[0-9]+){1,3}$"_s);
                attributes.insert(u"kernel_driver_version"_s,
                                  field(m_roots.sys + u"/module/nvidia/version"_s, moduleVersion));
            }
        }
        const auto id = device(u"pci/"_s + bdf, graphics ? u"gpu" : u"pci", attributes);
        m_pci.insert(path, {id, graphics});
        for (const auto* row : m_pciRows.values(bdf)) {
            bind(*row, id);
        }
        if (const auto adapter = networkAdapterComponent(m_roots.sys, path)) {
            m_networkComponents.insert(path, adapter->key);
            bindComponent(adapter->key, id);
        }
        if (graphics && attributes.value(u"vendor"_s).toObject().value(u"value"_s).toString() == u"0x10de") {
            const auto pciValue = [&](const QString& name) {
                return attributes.value(name).toObject().value(u"value"_s).toString().toUInt(nullptr, 16);
            };
            const auto chip = pciValue(u"device"_s);
            const auto subVendor = pciValue(u"subsystem_vendor"_s);
            const auto subDevice = pciValue(u"subsystem_device"_s);
            QStringList railRows;
            for (const auto* row : m_pciRows.values(bdf)) {
                if (row->sensor.source == u"nvidia-nvml"
                    && row->sensor.channel.startsWith(u"rail/")) {
                    railRows.append(row->reportId);
                }
            }
            railRows.sort();
            const auto state = !railRows.isEmpty() ? Availability::Available
                : chip && subVendor && subDevice
                    && !NvidiaNvmlSource::hasPowerRailBoardProfile((chip << 16) | 0x10de, (subDevice << 16) | subVendor)
                    ? Availability::UnsupportedProfile : Availability::Unknown;
            const auto details = railRows.isEmpty() ? QJsonObject{}
                : sampleDetails({SampleStatus::Skipped}, {{u"measurement"_s, u"skipped_gpu_poll"_s}});
            channel(u"graphics", u"nvapi_power_rails", id, state, railRows, details);
        }
    }
    auto status = m_report.sections.value(u"pci"_s).toObject();
    if (status.value(u"availability"_s) == u"available"_s) {
        status.insert(u"identity_complete"_s, identityComplete);
        m_report.sections.insert(u"pci"_s, status);
    }
}

void Collector::collectStorage()
{
    const auto root = m_roots.sys + u"/class/block"_s;
    const auto blockNames = entries(root, u"storage");
    QSet<QString> collected;
    for (const auto& disk : std::as_const(m_disks)) {
        const auto controller = canonical(disk.blocks.front().path + u"/device"_s);
        const auto firmware = [&] {
            if (!disk.revision.isEmpty()) {
                return observed(Availability::Available, m_text.clean(disk.revision));
            }
            return controller.isEmpty() ? observed(Availability::Missing)
                : field(controller + (disk.nvme ? u"/firmware_rev"_s : u"/rev"_s));
        }();
        QJsonObject details{{u"model"_s, observed(Availability::Available, m_text.clean(disk.component.name))},
                            {u"firmware"_s, firmware}, {u"interface"_s, disk.nvme ? u"nvme"_s : u"ata"_s}};
        if (const auto pci = pciFor(controller); !pci.isEmpty()) {
            details.insert(u"parent_id"_s, pci);
        }
        const auto id = device(u"disk/"_s + disk.sensorKey, u"storage", details);
        m_report.storageDevicesByComponent.insert(disk.sensorKey, id);
        bindComponent(disk.sensorKey, id);
        bindComponent(disk.component.key, id);
        if (!controller.isEmpty()) {
            m_devices.insert(u"controller/"_s + controller, id);
        }
        for (const auto& block : disk.blocks) {
            collected.insert(block.path);
        }
    }

    // Inventory used by the polling sources requires verified disk identities.
    // Keep basic metadata for other physical block devices as well.
    for (const auto& name : blockNames) {
        const auto path = canonical(root + u'/' + name);
        const auto controller = canonical(path + u"/device"_s);
        if (path.isEmpty() || controller.isEmpty() || collected.contains(path)
            || presence(path + u"/partition"_s) == Availability::Available) {
            continue;
        }
        const bool nvme = sysfsInput::unsignedNumber<uint>(readFile(path + u"/nsid"_s, 32).data).value_or(0) != 0;
        QJsonObject details{{u"model"_s, field(controller + u"/model"_s)},
                            {u"firmware"_s, field(controller + (nvme ? u"/firmware_rev"_s : u"/rev"_s))}};
        details.insert(u"storage_monitoring"_s, QJsonObject{{u"status"_s, u"excluded"_s},
            {u"reason"_s, m_storageExcluded.value(name, u"disk_identity_unverified"_s)}});
        if (const auto pci = pciFor(controller); !pci.isEmpty()) {
            details.insert(u"parent_id"_s, pci);
        }
        device(u"controller/"_s + controller, u"storage", details);
    }
}

void Collector::collectHwmon()
{
    static const QRegularExpression chipEntry(u"^hwmon[0-9]+$"_s);
    static const QRegularExpression chipName(u"^[a-zA-Z][a-zA-Z0-9_:-]{0,63}$"_s);
    static const QRegularExpression graphicsChip(u"^(amdgpu|radeon|nouveau|nvidia|i915|xe)(?:$|[_:-])"_s);
    static const QRegularExpression sensorInput(u"^(temp|fan|in|curr|power|energy|humidity|freq)[0-9]+_(input|average)$"_s);
    static const QRegularExpression pwm(u"^pwm[0-9]+(?:_(enable|mode|freq))?$"_s);
    static const QRegularExpression attribute(u"^(?:(?:temp|in|curr|power|energy|fan|humidity|freq)[0-9]+"
        "(?:_(?:input|average|lowest|highest|min|max|lcrit|crit|emergency|cap|cap_min|cap_max|"
        "alarm|fault|min_alarm|max_alarm|crit_alarm|lcrit_alarm|cap_alarm))|"
        "pwm[0-9]+(?:_(?:enable|mode|freq))?|intrusion[0-9]+_alarm)$"_s);
    const auto root = m_roots.sys + u"/class/hwmon"_s;
    for (const auto& entry : entries(root, u"hwmon")) {
        if (!chipEntry.match(entry).hasMatch()) {
            continue;
        }
        const auto path = canonical(root + u'/' + entry);
        if (path.isEmpty()) {
            markIncomplete();
            continue;
        }
        const auto nameField = field(path + u"/name"_s, chipName);
        const auto chip = nameField.value(u"value"_s).toString();
        const auto devicePath = hwmonDevicePath(path);
        const auto topology = stableHwmonTopology(devicePath, chip);
        const auto b350f = asusB350fBoard(m_roots.sys, devicePath, topology, chip);
        const auto physical = b350f ? *b350f : topology.isEmpty() ? SensorComponent{}
            : identifyHardwareComponent(devicePath, topology, chip, chip);
        const auto key = chip + u'@' + topology;
        const auto pci = pciFor(devicePath);
        const auto disk = m_devices.value(u"controller/"_s + devicePath);
        const bool graphics = graphicsChip.match(chip).hasMatch() || m_graphicsPaths.contains(devicePath)
            || std::ranges::any_of(m_pci, [&](const PciDevice& device) {
            return device.id == pci && device.graphics;
        });
        QJsonObject details{{u"chip"_s, nameField}};
        const auto boardDriver = b350f ? QFileInfo(canonical(devicePath + u"/driver"_s)).fileName() : QString{};
        if (b350f) {
            details.insert(u"driver"_s, boardDriver);
            if (boardDriver == u"lhm_it8665_wmi") {
                details.insert(u"transport"_s, u"acpi_wmi_asushw"_s);
                details.insert(u"chip_id"_s, u"0x8665"_s);
                details.insert(u"chip_revision"_s, field(path + u"/chip_revision"_s));
            }
        }
        if (!topology.isEmpty())
            details.insert(u"topology"_s, m_text.clean(topology));
        auto parent = disk.isEmpty() ? pci : disk;
        const auto coretemp = chip == u"coretemp"_s ? coretempTemperatureBindings(path, m_cpuSnapshot)
            : QMap<QString, CoretempTemperature>{};
        if (parent.isEmpty()) {
            parent = m_devices.value(u"component/"_s + physical.key);
        }
        if (const auto binding = std::ranges::find_if(coretemp, [](const auto& value) { return value.package.has_value(); });
            binding != coretemp.cend()) {
            parent = m_devices.value(u"cpu-package/%1"_s.arg(*binding->package), parent);
        }
        if (!parent.isEmpty()) {
            details.insert(u"parent_id"_s, parent);
        }
        const auto id = device(u"hwmon/"_s + path, u"hwmon", details);
        for (const auto* row : m_components.values(key)) {
            if (row->sensor.source == u"libsensors") {
                bind(*row, parent.isEmpty() ? id : parent);
            }
        }
        for (const auto& name : entries(path)) {
            if (!attribute.match(name).hasMatch()) {
                continue;
            }
            QStringList rows;
            for (const auto* row : m_attributes.values(name)) {
                if (!topology.isEmpty() && row->sensor.source == u"libsensors" && row->sensor.component == key) {
                    rows.append(row->reportId);
                }
            }
            rows.sort();
            const auto input = sensorInput.match(name);
            if (!graphics && input.hasMatch()) {
                static const QHash<QString, QString> units{
                    {u"temp"_s, u"m°C"_s}, {u"fan"_s, u"RPM"_s}, {u"in"_s, u"mV"_s},
                    {u"curr"_s, u"mA"_s}, {u"power"_s, u"µW"_s}, {u"energy"_s, u"µJ"_s},
                    {u"humidity"_s, u"milli%RH"_s}, {u"freq"_s, u"Hz"_s}};
                QJsonObject thermal;
                if (b350f && (input.capturedView(1) == u"fan" || input.capturedView(1) == u"temp"
                             || input.capturedView(1) == u"in")) {
                    thermal.insert(u"qualification"_s, u"experimental"_s);
                    thermal.insert(u"origin"_s, u"motherboard_hwmon"_s);
                    thermal.insert(u"verification_status"_s, u"unverified_physical_assignment"_s);
                    if (boardDriver == u"lhm_it8665_wmi") {
                        const auto candidate = asusB350fCandidateAssignment(name);
                        if (!candidate.isEmpty()) {
                            thermal.insert(u"candidate_assignment"_s, candidate.toString());
                            thermal.insert(u"assignment_status"_s, u"unverified"_s);
                        }
                    }
                    if (input.capturedView(1) == u"in") {
                        thermal.insert(u"board_divider"_s, QJsonValue::Null);
                        thermal.insert(u"verification_status"_s, u"divider_unverified"_s);
                        if (boardDriver == u"lhm_it8665_wmi") {
                            thermal.insert(u"nominal_adc_mv_per_count"_s, 10.9);
                        }
                    }
                }
                const auto prefix = name.left(name.lastIndexOf(u'_'));
                const auto labelPath = path + u'/' + prefix + u"_label"_s;
                if (presence(labelPath) != Availability::Missing)
                    thermal.insert(u"label"_s, field(labelPath));
                if (input.capturedView(1) == u"power")
                    thermal.insert(u"averaging"_s, input.capturedView(2) == u"average"
                        ? u"driver_average_window_unspecified"_s : u"instantaneous"_s);
                if (const auto binding = coretemp.constFind(name); binding != coretemp.cend()) {
                    const auto number = [](std::optional<int> value) {
                        return value ? QJsonValue(*value) : QJsonValue(QJsonValue::Null);
                    };
                    thermal.insert(u"coretemp"_s, QJsonObject{{u"label"_s, binding->driverLabel},
                        {u"scope"_s, binding->scope == CoretempTemperature::Scope::Package ? u"package"_s : u"core"_s},
                        {u"zone"_s, number(binding->zone)}, {u"package"_s, number(binding->package)},
                        {u"die"_s, number(binding->die)}, {u"core"_s, number(binding->core)}});
                }
                channel(u"hwmon", name, id, measure(path + u'/' + name, units.value(input.captured(1)), signedInteger), rows, thermal);
                continue;
            }
            const auto fanControl = pwm.match(name);
            if (!graphics && fanControl.hasMatch()) {
                const auto attribute = fanControl.capturedView(1);
                const auto unit = attribute.isEmpty() ? u"0–255" : attribute == u"freq" ? u"Hz" : u"code";
                QJsonObject controlDetails;
                if (attribute.isEmpty())
                    controlDetails.insert(u"percent_per_step"_s, 100.0 / 255.0);
                channel(u"hwmon", name, id, measure(path + u'/' + name, unit), rows, controlDetails);
                continue;
            }
            if (!graphics && name.startsWith(u"intrusion")) {
                channel(u"hwmon", name, id, measure(path + u'/' + name, u"0/1"), rows);
                continue;
            }
            // Opening an input can resume a GPU. Linked rows carry the
            // readings already captured from the model.
            auto state = readable(path + u'/' + name);
            if (graphics && state == Availability::Available) {
                state = Availability::Skipped;
            }
            if (state == Availability::Unknown) {
                markIncomplete();
            }
            channel(u"hwmon", name, id, state, rows,
                    sampleDetails({graphics ? SampleStatus::Skipped : SampleStatus::NotProbed},
                        {{u"measurement"_s, graphics ? u"skipped_gpu_poll"_s : u"not_probed"_s}}));
        }
    }
}

void Collector::collectGraphics()
{
    static const QRegularExpression drmName(u"^(card[0-9]+|renderD[0-9]+)$"_s);
    const auto root = m_roots.sys + u"/class/drm"_s;
    QSet<QString> inspected;
    for (const auto& name : entries(root, u"graphics")) {
        if (!drmName.match(name).hasMatch()) {
            continue;
        }
        const auto path = canonical(root + u'/' + name + u"/device"_s);
        if (path.isEmpty()) {
            continue;
        }
        m_graphicsPaths.insert(path);
        const auto pci = pciFor(path);
        QJsonObject details{{u"node_type"_s, name.startsWith(u"card") ? u"card"_s : u"render"_s}};
        if (!pci.isEmpty()) {
            details.insert(u"parent_id"_s, pci);
        }
        const auto interfaceId = device(u"drm/"_s + name, u"drm", details);
        if (inspected.contains(path)) {
            continue;
        }
        inspected.insert(path);
        const auto id = pci.isEmpty() ? interfaceId : pci;
        for (const QStringView field : {u"gpu_busy_percent", u"mem_busy_percent", u"mem_info_vram_total",
                                       u"mem_info_vram_used", u"mem_info_gtt_total", u"mem_info_gtt_used",
                                       u"gt_cur_freq_mhz", u"gt_act_freq_mhz"}) {
            auto state = presence(path + u'/' + field);
            const bool exists = state == Availability::Available;
            if (exists) {
                channel(u"graphics", field, id, Sample{SampleStatus::Skipped}, {}, {{u"measurement"_s, u"skipped_gpu_poll"_s}});
            } else {
                const auto status = state == Availability::Missing ? SampleStatus::Missing
                    : state == Availability::Denied ? SampleStatus::AccessDenied : SampleStatus::ReadError;
                channel(u"graphics", field, id, Sample{status});
            }
        }
    }
}

void Collector::collectNetwork()
{
    const auto root = m_roots.sys + u"/class/net"_s;
    for (const auto& name : entries(root, u"network")) {
        const auto path = canonical(root + u'/' + name);
        if (path.isEmpty()) {
            continue;
        }
        const auto parent = canonical(path + u"/device"_s);
        const auto pci = pciFor(parent);
        QJsonObject details{{u"device_backed"_s, !parent.isEmpty()}};
        if (!pci.isEmpty()) {
            details.insert(u"parent_id"_s, pci);
        }
        QString selection = parent.isEmpty() ? u"no_physical_device"_s
            : pci.isEmpty() ? u"no_pci_device_binding"_s : u"network_adapter_profile_not_matched"_s;
        QString key;
        if (const auto adapter = m_networkComponents.constFind(parent); adapter != m_networkComponents.cend()) {
            const auto endpoint = physicalNetworkEndpoint(m_roots.sys, parent);
            if (endpoint && endpoint->name == QFile::encodeName(name)) {
                key = adapter.value();
                selection = u"selected_unique_physical_endpoint"_s;
                details.insert(u"ifindex"_s, endpoint->index);
            } else {
                selection = endpoint ? u"another_endpoint_selected"_s : u"endpoint_missing_ambiguous_or_identity_unreadable"_s;
            }
        }
        details.insert(u"selection_reason"_s, selection);
        if (name == u"lo")
            details.insert(u"selection_reason"_s, u"loopback"_s);
        const auto id = device(u"net/"_s + path, u"network_interface", details);
        for (const auto& [field, rate, total] : {
                 std::tuple<QStringView, QStringView, QStringView>{u"rx_bytes", u"rx_rate", u"session_rx"},
                 {u"tx_bytes", u"tx_rate", u"session_tx"}}) {
            auto rows = rowIds(key, u"network-activity", rate);
            rows.append(rowIds(key, u"network-activity", total));
            channel(u"network", field, id, measure(path + u"/statistics/"_s + field, u"B"), rows);
        }
    }
}

void Collector::collectBattery()
{
    const auto root = m_roots.sys + u"/class/power_supply"_s;
    for (const auto& name : entries(root, u"power_supply")) {
        const auto path = canonical(root + u'/' + name);
        if (path.isEmpty()) {
            continue;
        }
        const auto type = readFile(path + u"/type"_s, 64);
        if (type.data.trimmed() != "Battery") {
            observed(availability(type), QJsonValue::Undefined, IssueReason::ReadError);
            continue;
        }
        QJsonObject details{{u"model"_s, field(path + u"/model_name"_s)}, {u"vendor"_s, field(path + u"/manufacturer"_s)}};
        if (const auto pci = pciFor(path); !pci.isEmpty()) {
            details.insert(u"parent_id"_s, pci);
        }
        const auto id = device(u"battery/"_s + path, u"battery", details);
        for (const auto& [field, unit, parse] : {
                 std::tuple<QStringView, QStringView, SampleParser>{u"capacity", u"%", integer},
                 {u"status", u"state", batteryStatus},
                 {u"energy_now", u"µWh", integer}, {u"energy_full", u"µWh", integer}, {u"energy_full_design", u"µWh", integer},
                 {u"charge_now", u"µAh", integer}, {u"charge_full", u"µAh", integer}, {u"charge_full_design", u"µAh", integer},
                 {u"voltage_now", u"µV", integer}, {u"current_now", u"µA", signedInteger}, {u"power_now", u"µW", signedInteger},
                 {u"cycle_count", u"cycles", integer}, {u"temp", u"0.1 °C", signedInteger}}) {
            channel(u"battery", field, id, measure(path + u'/' + field, unit, parse));
        }
    }
}

void Collector::collectCpu()
{
    using sysfsInput::numbered;
    const auto root = m_roots.sys + u"/devices/system/cpu"_s;
    const auto cpuEntries = entries(root, u"cpu_sysfs");
    const auto topology = rapl::discoverTopology(m_roots.sys, m_roots.proc);
    const auto system = device(u"cpus"_s, u"cpu_system");
    bindComponent(u"cpu"_s, system);
    for (auto it = topology.packages.cbegin(); it != topology.packages.cend(); ++it) {
        const auto key = u"cpu-package/%1"_s.arg(it.key());
        const auto id = device(key, u"cpu_package",
                               {{u"package"_s, it.key()}, {u"model"_s, m_text.clean(it->name)}, {u"parent_id"_s, system}});
        bindComponent(it->key, id);
        bindComponent(key, id);
        m_devices.insert(u"component/"_s + it->key, id);
    }

    const auto stat = readFile(m_roots.proc + u"/stat"_s, 4 * 1024 * 1024);
    const auto statTime = QDateTime::currentDateTimeUtc();
    m_section = DiagnosticSection::CpuTime;
    auto state = availability(stat);
    const auto times = parseCpuTimeCounters(stat);
    if (state == Availability::Available && times.isEmpty()) {
        state = Availability::Unknown;
    }
    m_report.sections.insert(u"cpu_time"_s, observed(state, QJsonValue::Undefined,
        stat.status == SensorStatus::Fresh ? IssueReason::UnrecognizedFormat : IssueReason::ReadError));
    const auto reportTimes = [&](int number, const QString& id, const QString& key) {
        const auto it = times.constFind(number);
        if (it == times.cend()) {
            return;
        }
        const auto rows = rowIds(key, u"system-telemetry", number < 0 ? u"cpu"_s : u"cpu%1"_s.arg(number));
        const auto& counters = it.value();
        m_section = DiagnosticSection::CpuTime;
        if (!counters) {
            for (const QStringView name : {u"user", u"nice", u"system", u"idle"}) {
                channel(u"cpu_time", name, id, Availability::Unknown, rows,
                        sampleDetails({SampleStatus::UnrecognizedFormat}));
            }
        } else {
            for (const auto& [name, ticks] : {
                     std::pair<QStringView, std::optional<quint64>>{u"user", counters->user}, {u"nice", counters->nice},
                     {u"system", counters->system}, {u"idle", counters->idle}, {u"iowait", counters->ioWait},
                     {u"irq", counters->irq}, {u"softirq", counters->softIrq}, {u"steal", counters->steal},
                     {u"guest", counters->guest}, {u"guest_nice", counters->guestNice}}) {
                channel(u"cpu_time", name, id, ticks ? sampled(unsignedValue(*ticks), u"USER_HZ", statTime)
                    : Sample{SampleStatus::Missing}, rows);
            }
        }
        m_section = DiagnosticSection::Cpu;
    };
    m_section = DiagnosticSection::Cpu;
    reportTimes(-1, system, u"cpu"_s);

    QSet<int> cpuNumbers;
    for (const auto& node : cpuEntries) {
        if (const auto cpu = numbered(node.toLatin1(), "cpu")) {
            cpuNumbers.insert(*cpu);
        }
    }
    for (const auto number : times.keys()) {
        if (number >= 0) {
            cpuNumbers.insert(number);
        }
    }
    auto numbers = cpuNumbers.values();
    std::ranges::sort(numbers);
    for (const int number : numbers) {
        const auto key = u"cpu/%1"_s.arg(number);
        const auto physicalPackage = topology.cpus.value(number).logical.physicalPackage;
        const auto parent = physicalPackage ? m_devices.value(u"cpu-package/%1"_s.arg(*physicalPackage), system) : system;
        const auto id = device(key, u"logical_cpu", {{u"cpu"_s, number}, {u"parent_id"_s, parent}});
        for (const auto* row : m_components.values(key)) {
            if (row->sensor.component == key) {
                // A thread binding is more specific than its display component.
                m_report.devicesByRow.insert(row->reportId, id);
            }
        }
        reportTimes(number, id, key);
        const auto cpuPath = root + u"/cpu%1"_s.arg(number);
        const auto cppcRows = rowIds(key, u"system-telemetry", u"feedback_ctrs");
        for (const auto& [field, unit, parse] : {
                 std::tuple<QStringView, QStringView, SampleParser>{u"feedback_ctrs", u"count", cppcFeedback},
                 {u"reference_perf", u"CPPC", integer}, {u"nominal_freq", u"MHz", integer}, {u"wraparound_time", u"s", integer}}) {
            channel(u"acpi_cppc", field, id, measure(cpuPath + u"/acpi_cppc/"_s + field, unit, parse), cppcRows);
        }
        const auto idle = cpuPath + u"/cpuidle"_s;
        for (const auto& dir : entries(idle)) {
            const auto index = numbered(dir.toLatin1(), "state");
            if (!index) {
                continue;
            }
            QStringList rows;
            for (const auto* row : m_components.values(key)) {
                if (row->sensor.source == u"system-telemetry" && row->sensor.quantity == u"cpu-idle"
                    && row->sensor.channel.startsWith(dir + u'/')) {
                    rows.append(row->reportId);
                }
            }
            rows.sort();
            for (const QStringView field : {u"time", u"usage"}) {
                channel(u"cpuidle", field, id, measure(idle + u'/' + dir + u'/' + field, field == u"time" ? u"µs" : u"count"), rows,
                        {{u"idle_state"_s, *index}});
            }
        }
    }

    const auto policies = root + u"/cpufreq"_s;
    QMap<int, LogicalCpuTopology> cpuTopology;
    for (const auto& cpu : topology.cpus) {
        cpuTopology.insert(cpu.logical.number, cpu.logical);
    }
    for (const auto& dir : entries(policies, u"cpufreq")) {
        const auto number = numbered(dir.toLatin1(), "policy");
        if (!number) {
            continue;
        }
        const auto dirPath = policies + u'/' + dir;
        const auto relatedInput = readFile(dirPath + u"/related_cpus"_s);
        const auto relatedTime = QDateTime::currentDateTimeUtc();
        const auto related = cpuList(relatedInput);
        const auto package = related ? commonPackage(*related, cpuTopology) : std::nullopt;
        const auto parent = package ? m_devices.value(u"cpu-package/%1"_s.arg(*package), system) : system;
        const auto id = device(u"cpufreq/"_s + dir, u"cpufreq_policy", {{u"policy"_s, *number}, {u"parent_id"_s, parent}});
        QStringList rows;
        for (const auto* row : m_attributes.values(dir + u"/scaling_cur_freq"_s)) {
            if (row->sensor.source == u"system-telemetry") {
                rows.append(row->reportId);
                m_report.devicesByRow.insert(row->reportId, id);
            }
        }
        rows.sort();
        for (const QStringView field : {u"scaling_cur_freq", u"scaling_min_freq", u"scaling_max_freq",
                                       u"cpuinfo_min_freq", u"cpuinfo_max_freq"}) {
            channel(u"cpufreq", field, id, measure(dirPath + u'/' + field, u"kHz"), rows);
        }
        channel(u"cpufreq", u"related_cpus", id, sampleFile(relatedInput, relatedTime, u"logical CPU", cpuListValue), rows);
        channel(u"cpufreq", u"affected_cpus", id,
                measure(dirPath + u"/affected_cpus"_s, u"logical CPU", cpuListValue, sysfsInput::attributeLimit), rows);
    }
    collectRapl(topology);
}

void Collector::collectRapl(const rapl::Topology& topology)
{
    bool powercapDenied = false;
    bool perfDenied = false;
    QList<rapl::PowercapLimit> limits;
    const auto zones = rapl::discoverPowercap(m_roots.sys, topology, &powercapDenied, &limits);
    const auto events = rapl::Perf::discover(m_roots.sys, topology, &perfDenied);
    m_section = DiagnosticSection::Powercap;
    m_report.sections.insert(u"powercap"_s, observed(powercapDenied ? Availability::Denied
        : zones.isEmpty() && limits.isEmpty() ? Availability::Missing : Availability::Available));
    m_section = DiagnosticSection::RaplPerf;
    m_report.sections.insert(u"rapl_perf"_s, observed(perfDenied ? Availability::Denied
        : events.isEmpty() ? Availability::Missing : Availability::Available));

    const auto describe = [&](QStringView family, QStringView field, const rapl::Domain& domain, const Sample& sample,
                              const QJsonObject& extra = {}, std::optional<rapl::LimitKind> kind = std::nullopt) {
        const auto key = domain.scope == rapl::Scope::Platform ? u"cpus"_s : u"cpu-package/%1"_s.arg(domain.package);
        const auto id = m_devices.value(key, m_devices.value(u"cpus"_s));
        const auto sensor = kind ? RaplPowerSource::limitSensorIdFor(domain, *kind)
            : RaplPowerSource::sensorIdFor(domain);
        auto detail = extra;
        switch (domain.scope) {
        case rapl::Scope::Package: detail.insert(u"scope"_s, u"package"_s); break;
        case rapl::Scope::Die: detail.insert(u"scope"_s, u"die"_s); break;
        case rapl::Scope::CorePlane: detail.insert(u"scope"_s, u"core_plane"_s); break;
        case rapl::Scope::Core: detail.insert(u"scope"_s, u"core"_s); break;
        case rapl::Scope::Uncore: detail.insert(u"scope"_s, u"uncore"_s); break;
        case rapl::Scope::Dram: detail.insert(u"scope"_s, u"dram"_s); break;
        case rapl::Scope::Platform:
            detail.insert(u"scope"_s, u"platform"_s);
            if (domain.package >= 0)
                detail.insert(u"platform_zone"_s, domain.package);
            break;
        }
        if (domain.die >= 0) {
            detail.insert(u"die"_s, domain.die);
        }
        if (domain.core >= 0) {
            detail.insert(u"core"_s, domain.core);
        }
        channel(family, field, id, sample, rowIds(sensor.component, sensor.source, sensor.channel), detail);
    };
    m_section = DiagnosticSection::Powercap;
    for (const auto& zone : zones) {
        bool invalidFormat = false;
        const auto result = rapl::readPowercap(zone, &invalidFormat);
        Sample sample{SampleStatus::ReadError};
        switch (result.access) {
        case rapl::Access::Available:
            sample = sampled(unsignedValue(result.value), u"µJ", QDateTime::currentDateTimeUtc());
            break;
        case rapl::Access::Missing: sample.status = SampleStatus::Missing; break;
        case rapl::Access::Denied: sample.status = SampleStatus::AccessDenied; break;
        default:
            if (invalidFormat) {
                sample.status = SampleStatus::UnrecognizedFormat;
            }
            break;
        }
        describe(u"powercap", u"energy_uj", zone.domain, sample);
    }
    for (const auto& limit : limits) {
        const auto field = limit.kind == rapl::LimitKind::Pl1 ? u"pl1" : u"pl2";
        Sample sample{SampleStatus::ReadError};
        QJsonObject detail;
        switch (limit.access) {
        case rapl::Access::Available:
            sample = sampled(unsignedValue(limit.powerUw), u"µW", QDateTime::currentDateTimeUtc());
            detail.insert(u"window_us"_s, unsignedValue(static_cast<quint64>(limit.windowUs)));
            break;
        case rapl::Access::Missing: sample.status = SampleStatus::Missing; break;
        case rapl::Access::Denied: sample.status = SampleStatus::AccessDenied; break;
        case rapl::Access::Error: break;
        }
        describe(u"powercap", field, limit.domain, sample, detail, limit.kind);
    }
    m_section = DiagnosticSection::RaplPerf;
    for (const auto& event : events) {
        // Discovery has confirmed the event's metadata. Polling state comes
        // from the existing source; the report does not open perf events.
        describe(u"rapl_perf", u"energy", event.domain, {SampleStatus::NotProbed},
                 {{u"measurement"_s, u"not_probed"_s}, {u"cpu"_s, event.cpu()}});
    }
}

Inventory Collector::collect(const std::function<bool()>& cancelled)
{
    const auto collect = [this, &cancelled](DiagnosticSection section, void (Collector::*scan)()) {
        if (!cancelled || !cancelled()) {
            m_section = section;
            (this->*scan)();
        }
    };
    collect(DiagnosticSection::Platform, &Collector::collectPlatform);
    collect(DiagnosticSection::Pci, &Collector::collectPci);
    collect(DiagnosticSection::Storage, &Collector::collectStorage);
    collect(DiagnosticSection::Cpu, &Collector::collectCpu);
    collect(DiagnosticSection::Graphics, &Collector::collectGraphics);
    collect(DiagnosticSection::Hwmon, &Collector::collectHwmon);
    collect(DiagnosticSection::Network, &Collector::collectNetwork);
    collect(DiagnosticSection::Battery, &Collector::collectBattery);
    return std::move(m_report);
}
}

QJsonObject collectDiagnosticPlatformIdentity(const DiagnosticRoots& roots)
{
    ReportText text;
    const CpuPlatformSnapshot cpu;
    return Collector(roots, {}, cpu, text).platformIdentity();
}

Inventory collectInventory(const DiagnosticRoots& roots, const QList<RowBinding>& rows,
                           const CpuPlatformSnapshot& snapshot, ReportText& text,
                           const std::function<bool()>& cancelled)
{
    if (roots.sys.isEmpty() || roots.proc.isEmpty()) {
        return {};
    }
    return Collector(roots, rows, snapshot, text).collect(cancelled);
}
}
