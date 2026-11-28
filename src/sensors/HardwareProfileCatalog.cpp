#include "sensors/HardwareProfileCatalog.h"

#include "core/JsonValidation.h"
#include "sensors/PmFormatCatalog.h"
#include "sensors/RenoirPmTable.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>
#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <memory>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>
#include <utility>

namespace lhm::telemetry {
namespace {
using namespace Qt::StringLiterals;
using jsonValidation::hasDuplicateMembers;
using jsonValidation::integer;
using jsonValidation::members;

constexpr qsizetype maxProfileBytes = 1024 * 1024;
constexpr int maxDirectoryDepth = 24;
constexpr QStringView vermeerId = u"gigabyte-b550-aorus-pro-v2-f18-vermeer";
constexpr QStringView renoirId = u"asus-g713ic-329-renoir";
constexpr QStringView palitId = u"palit-rtx4080-595.99.02";

struct FileDescriptor {
    explicit FileDescriptor(int descriptor = -1) : fd(descriptor) {}
    ~FileDescriptor()
    {
        if (fd >= 0)
            ::close(fd);
    }
    FileDescriptor(FileDescriptor&& other) noexcept : fd(std::exchange(other.fd, -1)) {}
    FileDescriptor& operator=(FileDescriptor&& other) noexcept
    {
        std::swap(fd, other.fd);
        return *this;
    }
    int fd;
};

struct OpenDirectory {
    FileDescriptor directory;
    QString error;
    bool absent = false;
};

bool securePermissions(const struct stat& info, CatalogTrust trust)
{
    return trust != CatalogTrust::SystemInstalled
        || (info.st_uid == 0 && (info.st_mode & (S_IWGRP | S_IWOTH)) == 0);
}

OpenDirectory openDirectory(int parent, const QByteArray& name, CatalogTrust trust)
{
    FileDescriptor directory(::openat(parent, name.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (directory.fd < 0) {
        if (errno == ENOENT)
            return {FileDescriptor(), u"catalog directory does not exist"_s, true};
        return {FileDescriptor(), u"cannot open catalog directory without following symbolic links"_s};
    }
    struct stat info{};
    if (::fstat(directory.fd, &info) < 0)
        return {FileDescriptor(), u"cannot inspect catalog directory permissions"_s};
    if (!securePermissions(info, trust))
        return {FileDescriptor(), u"installed catalog directories must be owned by root with no group or other write permission"_s};
    return {std::move(directory), {}};
}

OpenDirectory openCatalogRoot(const QString& absolutePath, CatalogTrust trust)
{
    auto opened = openDirectory(AT_FDCWD, "/", trust);
    for (const auto& part : absolutePath.split(u'/', Qt::SkipEmptyParts)) {
        if (opened.directory.fd < 0)
            break;
        opened = openDirectory(opened.directory.fd, QFile::encodeName(part), trust);
    }
    return opened;
}

bool identifier(const QJsonValue& value, bool profileId = true)
{
    static const QRegularExpression profilePattern(u"\\A[a-z0-9][a-z0-9.-]{0,127}\\z"_s);
    static const QRegularExpression fieldPattern(u"\\A[a-z0-9][a-z0-9_/.-]{0,127}\\z"_s);
    return (profileId ? profilePattern : fieldPattern).match(value.toString()).hasMatch();
}

bool boundedText(const QJsonValue& value)
{
    const QString string = value.toString();
    return !string.isEmpty() && string.size() <= 128 && string.trimmed() == string
        && std::ranges::none_of(string, [](QChar ch) { return ch.category() == QChar::Other_Control; });
}

bool hexadecimal(const QJsonValue& value, qsizetype digits)
{
    const QString string = value.toString();
    return string.size() == 2 + digits && string.startsWith(u"0x")
        && std::ranges::all_of(QStringView(string).sliced(2), [](QChar ch) {
            return (ch >= u'0' && ch <= u'9') || (ch.toLower() >= u'a' && ch.toLower() <= u'f');
        });
}

bool pciMatch(const QJsonValue& value, QString& error)
{
    const auto pci = value.toObject();
    if (!members(pci, {u"vendor", u"device", u"subsystem_vendor", u"subsystem_device", u"revision",
                       u"class", u"driver"}, error))
        return false;
    if (!hexadecimal(pci.value("vendor"), 4) || !hexadecimal(pci.value("device"), 4)) {
        error = u"vendor and device must be four-digit hexadecimal PCI identifiers"_s;
        return false;
    }
    for (auto it = pci.constBegin(); it != pci.constEnd(); ++it) {
        const auto key = it.key();
        const int width = key == u"revision" ? 2 : key == u"class" ? 6 : 4;
        if (key == u"driver" ? !identifier(it.value()) : !hexadecimal(it.value(), width)) {
            error = u"invalid PCI '%1'"_s.arg(key);
            return false;
        }
    }
    return true;
}

bool criteria(const QJsonValue& value, bool optional, QString& error)
{
    if (!value.isObject()) {
        error = u"hardware match criteria must be an object"_s;
        return false;
    }
    const auto fields = value.toObject();
    if (!members(fields, {u"cpu_vendor", u"cpu_family", u"cpu_model", u"cpu_stepping", u"board_vendor",
                          u"board_name", u"bios_version", u"smc_version", u"pci", u"root_pci",
                          u"driver_version", u"architecture", u"vbios_version", u"pmfw_version",
                          u"product_name", u"system_vendor", u"kernel_release"}, error))
        return false;
    for (auto it = fields.constBegin(); it != fields.constEnd(); ++it) {
        const auto key = it.key();
        const auto field = it.value();
        if (key == u"pci" || key == u"root_pci") {
            if (!pciMatch(field, error)) {
                error.prepend(key + u". ");
                return false;
            }
            continue;
        }
        bool valid = boundedText(field);
        if (key == u"cpu_vendor")
            valid = field == u"amd"_s || field == u"intel"_s || field == u"hygon"_s;
        else if (key.startsWith(u"cpu_"))
            valid = integer(field, 0, 255);
        else if (key == u"smc_version")
            valid = hexadecimal(field, 8);
        else if (key == u"pmfw_version" || key == u"vbios_version")
            valid = optional && valid;
        if (!valid) {
            error = u"invalid hardware match criterion '%1'"_s.arg(key);
            return false;
        }
    }
    return true;
}

bool componentIdentity(const QString& type, const QJsonObject& required)
{
    if (type == u"cpu")
        return required.contains("cpu_vendor") && required.contains("cpu_family") && required.contains("cpu_model");
    if (type == u"motherboard")
        return required.contains("board_vendor") && required.contains("board_name");
    if (type == u"gpu")
        return required.contains("pci");
    return true;
}

struct Route {
    QStringView transport;
    QStringView decoder;
    int abi;
    QStringView certifiedProfile = {};
};

constexpr Route routes[]{
    {u"linux_hwmon", u"linux_hwmon_v1", 1},
    {u"rapl_ipc", u"rapl_ipc_v1", 1},
    {u"powercap", u"linux_powercap_v1", 1},
    {u"perf", u"linux_perf_rapl_v1", 1},
    {u"rsmu_frame", u"vermeer_pm_00380805", 1, vermeerId},
    {u"cpu_vid_cache", u"vermeer_vid_v1", 1, vermeerId},
    {u"umc_snapshot", u"vermeer_umc_v3", 3, vermeerId},
    {u"nvml", u"nvml_standard_v1", 1},
    {u"nvapi_power_monitor", u"palit_power_monitor_v1", 1, palitId},
    {u"amdgpu_metrics", u"amdgpu_gpu_metrics_v2_2", 2, renoirId},
};

bool validateRoutes(const QJsonValue& value, const QString& id, bool research,
                    QSet<QString>& transports, QString& error)
{
    if (!value.isUndefined() && !value.isArray()) {
        error = u"routes must be an array"_s;
        return false;
    }
    for (const auto& entry : value.toArray()) {
        const auto route = entry.toObject();
        if (!members(route, {u"transport", u"decoder", u"abi_version"}, error))
            return false;
        const auto transport = route.value("transport").toString();
        if (research && transport == u"rsmu_frame") {
            error = u"blocked research cannot enable an active PM transport"_s;
            return false;
        }
        const auto supported = std::ranges::find(routes, QStringView(transport), &Route::transport);
        if (supported == std::end(routes) || route.value("decoder").toString() != supported->decoder
            || !integer(route.value("abi_version"), supported->abi, supported->abi)) {
            error = u"unsupported transport, decoder or ABI version in routes"_s;
            return false;
        }
        if (!supported->certifiedProfile.isEmpty() && id != supported->certifiedProfile) {
            error = u"private transport qualification is restricted to its certified profile"_s;
            return false;
        }
        if (transports.contains(transport)) {
            error = u"duplicate transport in routes"_s;
            return false;
        }
        transports.insert(transport);
    }
    return true;
}

struct Sensor {
    QStringView id;
    QStringView transport;
    QStringView unit;
    QStringView scope;
    QStringView qualification = u"standard";
};

constexpr Sensor sensors[]{
    {u"cpu_temperature", u"linux_hwmon", u"celsius", u"package"},
    {u"gpu_temperature", u"linux_hwmon", u"celsius", u"device"},
    {u"rapl_power", u"rapl_ipc", u"watts", u"package"},
    {u"rapl_power", u"powercap", u"watts", u"package"},
    {u"rapl_power", u"perf", u"watts", u"package"},
    {u"rsmu_pm", u"rsmu_frame", u"mixed", u"multiple"},
    {u"cpu_vid", u"cpu_vid_cache", u"volts", u"multiple"},
    {u"umc_timings", u"umc_snapshot", u"cycles", u"device"},
    {u"nvml_standard", u"nvml", u"mixed", u"device"},
    {u"rail/4", u"nvapi_power_monitor", u"amperes", u"device", u"experimental_approved"},
    {u"rail/5", u"nvapi_power_monitor", u"amperes", u"device", u"experimental_approved"},
    {u"current_uclk", u"amdgpu_metrics", u"megahertz", u"device", u"experimental_approved"},
    {u"average_cpu_power", u"amdgpu_metrics", u"watts", u"package", u"experimental_approved"},
};

bool validateSensors(const QJsonValue& value, const QSet<QString>& transports, QString& error)
{
    if (!value.isUndefined() && !value.isArray()) {
        error = u"sensors must be an array"_s;
        return false;
    }
    QSet<QString> known;
    for (const auto& entry : value.toArray()) {
        const auto sensor = entry.toObject();
        if (!members(sensor, {u"id", u"transport", u"qualification", u"unit", u"scope",
                              u"semantic_qualification"}, error))
            return false;
        const auto id = sensor.value("id").toString();
        const auto transport = sensor.value("transport").toString();
        const auto supported = std::ranges::find_if(sensors, [&](const auto& candidate) {
            return candidate.id == id && candidate.transport == transport;
        });
        if (supported == std::end(sensors) || !transports.contains(transport)) {
            error = u"unsupported sensor id or undeclared sensor transport"_s;
            return false;
        }
        if (sensor.value("qualification").toString() != supported->qualification) {
            error = u"sensor qualification is incompatible with its provider"_s;
            return false;
        }
        if (const auto semantics = sensor.value("semantic_qualification"); !semantics.isUndefined()
            && (semantics != u"unconfirmed"_s || supported->qualification != u"experimental_approved"
                || transport != u"amdgpu_metrics")) {
            error = u"unsupported semantic qualification for sensor '%1'"_s.arg(id);
            return false;
        }
        if (sensor.value("unit").toString() != supported->unit || sensor.value("scope").toString() != supported->scope) {
            error = u"unsupported unit or scope for sensor '%1'"_s.arg(id);
            return false;
        }
        if (known.contains(id)) {
            error = u"duplicate sensor id '%1'"_s.arg(id);
            return false;
        }
        known.insert(id);
    }
    return true;
}

bool validatePayload(const QJsonValue& value, const QSet<QString>& transports, QString& error)
{
    if (value.isUndefined() && !transports.contains(u"rsmu_frame"_s))
        return true;
    const auto payload = value.toObject();
    if (!members(payload, {u"pm_id", u"format_revision", u"payload_bytes"}, error))
        return false;
    const auto* format = smu::pm::builtinCatalog().resolve(smu::pm::vermeerKey).format;
    const auto key = u"0x%1"_s.arg(smu::pm::vermeerKey.id, 8, 16, u'0');
    if (!transports.contains(u"rsmu_frame"_s) || !format || !format->exactBytes
        || payload.value("pm_id").toString().toLower() != key
        || payload.value("format_revision").toInteger(-1) != format->formatRevision
        || payload.value("payload_bytes").toInteger(-1) != *format->exactBytes) {
        error = u"payload must use the certified Vermeer PM ID, format revision and size for rsmu_frame"_s;
        return false;
    }
    return true;
}

bool validateResearch(const QJsonValue& value, const QString& id, QString& error)
{
    if (value.isUndefined() && id != renoirId)
        return true;
    const auto research = value.toObject();
    if (!members(research, {u"status", u"reason", u"candidate_pm_id", u"observed_pm_id", u"confirmed_payload_bytes",
                            u"risks", u"fields", u"offline_decoder"}, error))
        return false;
    if (research.value("status") != u"blocked"_s || research.value("reason") != u"NO_SAFE_ROUTE"_s
        || !hexadecimal(research.value("candidate_pm_id"), 8) || !research.value("observed_pm_id").isNull()
        || !research.value("confirmed_payload_bytes").isNull()) {
        error = u"research PM candidates must be blocked (NO_SAFE_ROUTE), with null observed ID and payload size"_s;
        return false;
    }
    if (id == renoirId && research.value("candidate_pm_id").toString().toLower() != u"0x00370005") {
        error = u"Renoir research must preserve its static candidate PM ID"_s;
        return false;
    }
    if (research.contains("offline_decoder")) {
        const auto decoder = research.value("offline_decoder").toObject();
        if (!members(decoder, {u"id", u"status", u"minimum_snapshot_bytes"}, error))
            return false;
        if (id != renoirId || decoder.value("id") != u"renoir_pm_00370005"_s
            || decoder.value("status") != u"offline_only"_s
            || !integer(decoder.value("minimum_snapshot_bytes"), smu::renoirPmMinimumSnapshotBytes,
                        smu::renoirPmMinimumSnapshotBytes)) {
            error = u"unsupported Renoir offline decoder or minimum snapshot span"_s;
            return false;
        }
    }
    const auto risks = research.value("risks").toArray();
    if (risks.isEmpty() || !std::ranges::all_of(risks, [](const auto value) { return identifier(value, false); })) {
        error = u"research.risks must contain one or more risk identifiers"_s;
        return false;
    }
    const auto fields = research.value("fields").toArray();
    if (fields.isEmpty()) {
        error = u"research.fields must contain one or more candidate fields"_s;
        return false;
    }
    QSet<QString> ids;
    for (const auto& entry : fields) {
        const auto field = entry.toObject();
        if (!members(field, {u"id", u"offset_bytes", u"unit", u"count"}, error))
            return false;
        const auto fieldId = field.value("id");
        const auto offset = field.value("offset_bytes").toInt(-1);
        const int count = field.contains("count") ? field.value("count").toInt(0) : 1;
        const auto unit = field.value("unit").toString();
        if (!identifier(fieldId, false) || ids.contains(fieldId.toString()) || count < 1 || count > 256
            || offset < 0 || offset % 4 != 0 || offset > 65536 - count * 4) {
            error = u"invalid or duplicate research field id, count or aligned payload offset"_s;
            return false;
        }
        if (unit != u"watts" && unit != u"amperes" && unit != u"celsius" && unit != u"volts"
            && unit != u"megahertz" && unit != u"percent") {
            error = u"unsupported research field unit"_s;
            return false;
        }
        ids.insert(fieldId.toString());
    }
    return true;
}

bool validateEvidence(const QJsonValue& value, QString& error)
{
    static const QRegularExpression referencePattern(u"\\A[A-Za-z0-9_][A-Za-z0-9_.-]*(/[A-Za-z0-9_][A-Za-z0-9_.-]*)*\\z"_s);
    const auto evidence = value.toArray();
    if (evidence.isEmpty()) {
        error = u"evidence must contain one or more references"_s;
        return false;
    }
    for (const auto& entry : evidence) {
        const auto source = entry.toObject();
        if (!members(source, {u"kind", u"reference"}, error))
            return false;
        const auto kind = source.value("kind").toString();
        if (kind != u"linux_abi" && kind != u"hardware_comparison" && kind != u"experimental_protocol"
            && kind != u"archived_replay" && kind != u"static_analysis") {
            error = u"unsupported evidence kind"_s;
            return false;
        }
        const auto reference = source.value("reference").toString();
        if (reference.size() > 256 || !referencePattern.match(reference).hasMatch()) {
            error = u"evidence reference must be a repository-relative path"_s;
            return false;
        }
    }
    return true;
}

bool validateInterfaceResearch(const QJsonObject& profile, QString& error)
{
    if (!members(profile, {u"profile_id", u"schema_version", u"type", u"qualification_version",
                           u"research", u"evidence"}, error))
        return false;
    const auto research = profile.value("research").toObject();
    if (!members(research, {u"status", u"interface_type", u"guid", u"feature_id", u"abi_version", u"size_bytes"}, error))
        return false;
    const auto type = research.value("interface_type").toString();
    const auto inRange = [&](const char* key, qint64 minimum, qint64 maximum) {
        const auto value = research.value(key);
        const auto number = value.toInteger(-1);
        return value.isUndefined() || (number >= minimum && number <= maximum);
    };
    if (research.value("status") != u"research_candidate"_s
        || (type != u"pmt_sysfs_telemetry" && type != u"pmt_sysfs_crashlog"
            && type != u"pmt_sysfs_feature" && type != u"tpmi_auxiliary")
        || (research.contains("guid") && !hexadecimal(research.value("guid"), 8))
        || !inRange("feature_id", 0, std::numeric_limits<quint32>::max())
        || !inRange("abi_version", 0, std::numeric_limits<quint16>::max())
        || !inRange("size_bytes", 1, std::numeric_limits<quint32>::max())) {
        error = u"invalid Intel interface research status, interface type or metadata criteria"_s;
        return false;
    }
    return validateEvidence(profile.value("evidence"), error);
}

bool resolveResearchFieldReferences(QJsonObject& profile, QString& error)
{
    auto research = profile.value("research").toObject();
    if (!research.contains("field_ids"))
        return true;
    const auto references = research.take("field_ids").toArray();
    if (profile.value("profile_id") != renoirId.toString() || profile.value("type") != u"assembly"_s
        || !research.contains("offline_decoder") || research.contains("fields") || references.isEmpty()) {
        error = u"research.field_ids requires the Renoir offline format and replaces inline fields"_s;
        return false;
    }
    const auto* format = smu::pm::builtinCatalog().resolve(
        {0x17, 0x60, smu::pm::Abi::HwinfoSnapshot, smu::renoirPmTableId}, smu::renoirPmMinimumSnapshotBytes).format;
    if (!format) {
        error = u"Renoir offline PM format is unavailable"_s;
        return false;
    }
    QJsonArray fields;
    for (const auto& reference : references) {
        const auto id = reference.toString();
        const auto* field = format->field(id);
        if (!field || field->stride != 4) {
            error = u"unknown or incompatible research field reference"_s;
            return false;
        }
        QJsonObject entry{{u"id"_s, id}, {u"offset_bytes"_s, field->offset}, {u"unit"_s, field->unit}};
        if (field->count != 1)
            entry.insert(u"count"_s, field->count);
        fields.append(entry);
    }
    research.insert(u"fields"_s, fields);
    // Keep the v1 in-memory shape consumed by existing diagnostics.
    profile.insert(u"research"_s, research);
    return true;
}

bool validateProfile(QJsonObject& profile, QString& error)
{
    if (!members(profile, {u"profile_id", u"schema_version", u"type", u"qualification_version", u"match", u"components",
                           u"routes", u"sensors", u"evidence", u"payload", u"research"}, error))
        return false;
    const auto id = profile.value("profile_id");
    const auto type = profile.value("type").toString();
    if (!identifier(id)) {
        error = u"invalid stable profile_id"_s;
        return false;
    }
    if (!integer(profile.value("schema_version"), 1, 1) || !integer(profile.value("qualification_version"), 1, 1)) {
        error = u"unsupported schema_version or qualification_version (expected version 1)"_s;
        return false;
    }
    if (type == interfaceResearchProfileType)
        return validateInterfaceResearch(profile, error);
    if (type != u"cpu" && type != u"motherboard" && type != u"gpu" && type != u"memory" && type != u"assembly") {
        error = u"unsupported hardware profile type"_s;
        return false;
    }
    const auto match = profile.value("match").toObject();
    if (!members(match, {u"required", u"optional"}, error) || !criteria(match.value("required"), false, error)
        || (match.contains("optional") && !criteria(match.value("optional"), true, error)))
        return false;
    const auto required = match.value("required").toObject();
    const auto optional = match.value("optional").toObject();
    for (auto it = optional.constBegin(); it != optional.constEnd(); ++it) {
        if (required.contains(it.key())) {
            error = u"match.%1 is both required and optional"_s.arg(it.key());
            return false;
        }
    }
    const auto components = profile.value("components");
    if (!components.isUndefined() && (type != u"assembly" || !components.isArray())) {
        error = u"only assembly profiles may declare a components array"_s;
        return false;
    }
    if (!componentIdentity(type, required)) {
        error = u"component is missing required hardware identity fields"_s;
        return false;
    }
    const auto research = profile.value("research");
    QSet<QString> transports;
    return validateRoutes(profile.value("routes"), id.toString(), !research.isUndefined(), transports, error)
        && validateSensors(profile.value("sensors"), transports, error)
        && validatePayload(profile.value("payload"), transports, error)
        && resolveResearchFieldReferences(profile, error)
        && validateResearch(profile.value("research"), id.toString(), error)
        && validateEvidence(profile.value("evidence"), error);
}

void readProfile(int parent, const QByteArray& name, const QString& relativePath, ProfileCatalog& catalog)
{
    ++catalog.found;
    // O_PATH checks the entry without opening a device or blocking on a pipe.
    // Reopen the verified descriptor, not a name that could have been replaced.
    FileDescriptor path(::openat(parent, name.constData(), O_PATH | O_NOFOLLOW | O_CLOEXEC));
    struct stat info{};
    QString error;
    const auto read = [&]() -> QJsonObject {
        if (path.fd < 0 || ::fstat(path.fd, &info) < 0 || !S_ISREG(info.st_mode)) {
            error = u"profile must be a regular file without symbolic links"_s;
            return {};
        }
        if (!securePermissions(info, catalog.trust)) {
            error = u"installed profile files must be owned by root with no group or other write permission"_s;
            return {};
        }
        if (info.st_size > maxProfileBytes) {
            error = u"profile file exceeds 1 MiB"_s;
            return {};
        }
        QFile file(u"/proc/self/fd/%1"_s.arg(path.fd));
        if (!file.open(QIODevice::ReadOnly)) {
            error = u"cannot open profile file"_s;
            return {};
        }
        const auto bytes = file.read(maxProfileBytes + 1);
        if (file.error() != QFileDevice::NoError) {
            error = u"cannot read profile file"_s;
            return {};
        }
        if (bytes.size() > maxProfileBytes) {
            error = u"profile file exceeds 1 MiB"_s;
            return {};
        }
        QJsonParseError parse{};
        const auto document = QJsonDocument::fromJson(bytes, &parse);
        if (parse.error != QJsonParseError::NoError) {
            error = u"invalid JSON at byte %1 (%2)"_s.arg(parse.offset).arg(parse.errorString());
            return {};
        }
        if (!document.isObject()) {
            error = u"profile must contain a JSON object"_s;
            return {};
        }
        if (hasDuplicateMembers(bytes)) {
            error = u"duplicate JSON object member"_s;
            return {};
        }
        auto object = document.object();
        return validateProfile(object, error) ? object : QJsonObject();
    };
    auto object = read();
    if (!error.isEmpty())
        catalog.issues.append({relativePath, error});
    else
        catalog.accepted.append({relativePath, std::move(object)});
}

void walkDirectory(FileDescriptor directory, const QString& relativePath, int depth, ProfileCatalog& catalog)
{
    if (depth > maxDirectoryDepth) {
        catalog.issues.append({relativePath, u"catalog directory exceeds the nesting limit"_s});
        return;
    }
    const auto closeDirectory = [](DIR* stream) { ::closedir(stream); };
    std::unique_ptr<DIR, decltype(closeDirectory)> listing(::fdopendir(directory.fd), closeDirectory);
    if (!listing) {
        catalog.issues.append({relativePath, u"cannot list catalog directory"_s});
        return;
    }
    const int parent = std::exchange(directory.fd, -1);
    for (;;) {
        errno = 0;
        const auto entry = ::readdir(listing.get());
        if (!entry) {
            if (errno != 0)
                catalog.issues.append({relativePath, u"cannot finish listing catalog directory"_s});
            break;
        }
        const QByteArray name(entry->d_name);
        if (name == "." || name == ".." || (depth == 0 && (name == "schema" || name == "pm-formats")))
            continue;
        const QString path = (relativePath.isEmpty() ? relativePath : relativePath + u'/') + QFile::decodeName(name);
        struct stat info{};
        if (::fstatat(parent, name.constData(), &info, AT_SYMLINK_NOFOLLOW) < 0) {
            catalog.issues.append({path, u"cannot inspect catalog entry"_s});
            continue;
        }
        if (S_ISDIR(info.st_mode)) {
            auto child = openDirectory(parent, name, catalog.trust);
            if (child.directory.fd >= 0)
                walkDirectory(std::move(child.directory), path, depth + 1, catalog);
            else
                catalog.issues.append({path, child.error});
        } else if (name.endsWith(".json")) {
            readProfile(parent, name, path, catalog);
        } else if (S_ISLNK(info.st_mode)) {
            catalog.issues.append({path, u"symbolic links are not permitted in the catalog"_s});
        }
    }
}

QJsonObject requiredCriteria(const QJsonObject& profile)
{
    return profile.value("match").toObject().value("required").toObject();
}

// Match values are compared exactly, except for the presentation of hex digits.
// A PCI object may contribute additional detail about the same PCI identity.
QString mergeRequired(QJsonObject& target, const QJsonObject& added, bool pci = false)
{
    for (auto it = added.constBegin(); it != added.constEnd(); ++it) {
        const auto key = it.key();
        const auto old = target.value(key);
        if (old.isUndefined()) {
            target.insert(key, it.value());
            continue;
        }
        if (key == u"pci" || key == u"root_pci") {
            auto identity = old.toObject();
            const auto conflict = mergeRequired(identity, it.value().toObject(), true);
            if (!conflict.isEmpty())
                return key + u'.' + conflict;
            target.insert(key, identity);
            continue;
        }
        if ((pci && key != u"driver") || key == u"smc_version") {
            if (old.toString().compare(it.value().toString(), Qt::CaseInsensitive) != 0)
                return key;
        } else if (old != it.value()) {
            return key;
        }
    }
    return {};
}

bool certifiedIdentity(const QJsonObject& profile, const QJsonObject& required, QString& error)
{
    const auto id = profile.value("profile_id").toString();
    const auto type = profile.value("type").toString();
    bool valid = true;
    if (id == vermeerId) {
        valid = type == u"assembly" && required.value("cpu_vendor") == u"amd"_s
            && required.value("cpu_family") == 25 && required.value("cpu_model") == 33
            && required.value("cpu_stepping") == 0
            && required.value("board_vendor") == u"Gigabyte Technology Co., Ltd."_s
            && required.value("board_name") == u"B550 AORUS PRO V2"_s && required.value("bios_version") == u"F18"_s;
    } else if (id == renoirId) {
        const auto gpu = required.value("pci").toObject();
        const auto bridge = required.value("root_pci").toObject();
        valid = type == u"assembly" && required.value("cpu_vendor") == u"amd"_s
            && required.value("cpu_family") == 23 && required.value("cpu_model") == 96
            && required.value("cpu_stepping") == 1 && required.value("board_vendor") == u"ASUSTeK COMPUTER INC."_s
            && required.value("board_name") == u"G713IC"_s && required.value("bios_version") == u"G713IC.329"_s
            && required.value("smc_version").toString().toLower() == u"0x00374b00"
            && gpu.value("vendor").toString().toLower() == u"0x1002"
            && gpu.value("device").toString().toLower() == u"0x1636"
            && gpu.value("subsystem_vendor").toString().toLower() == u"0x1043"
            && gpu.value("subsystem_device").toString().toLower() == u"0x112c"
            && gpu.value("revision").toString().toLower() == u"0xc6" && gpu.value("driver") == u"amdgpu"_s
            && bridge.value("vendor").toString().toLower() == u"0x1022"
            && bridge.value("device").toString().toLower() == u"0x1630"
            && bridge.value("class").toString().toLower() == u"0x060000";
    } else if (id == palitId) {
        const auto pci = required.value("pci").toObject();
        valid = type == u"gpu" && required.size() == 3 && required.value("architecture") == u"x86_64"_s
            && required.value("driver_version") == u"595.99.02"_s && pci.size() == 5
            && pci.value("vendor").toString().toLower() == u"0x10de"
            && pci.value("device").toString().toLower() == u"0x2704"
            && pci.value("subsystem_vendor").toString().toLower() == u"0x1569"
            && pci.value("subsystem_device").toString().toLower() == u"0xf296"
            && pci.value("revision").toString().toLower() == u"0xa1";
    }
    if (!valid)
        error = u"hardware criteria cannot broaden a certified profile's identity"_s;
    return valid;
}

bool resolveRequired(const QJsonObject& profile, const QHash<QString, QJsonObject>& components,
                     QJsonObject& required, QString& error)
{
    required = requiredCriteria(profile);
    const auto type = profile.value("type").toString();
    if (type == interfaceResearchProfileType)
        return certifiedIdentity(profile, required, error);
    QSet<QString> componentTypes;
    for (const auto& entry : profile.value("components").toArray()) {
        if (!identifier(entry)) {
            error = u"components must contain stable component profile identifiers"_s;
            return false;
        }
        const auto id = entry.toString();
        const auto component = components.value(id);
        const auto type = component.value("type").toString();
        if (type.isEmpty()) {
            error = u"unresolved component '%1' (expected a valid component profile in this catalog)"_s.arg(id);
            return false;
        }
        if (componentTypes.contains(type)) {
            error = u"duplicate component type '%1' in assembly"_s.arg(type);
            return false;
        }
        componentTypes.insert(type);
        const auto conflict = mergeRequired(required, requiredCriteria(component));
        if (!conflict.isEmpty()) {
            error = u"assembly and component '%1' disagree on required '%2'"_s.arg(id, conflict);
            return false;
        }
    }
    if (required.isEmpty() && (type != u"memory" || !profile.value("routes").toArray().isEmpty())) {
        error = u"profile is missing identifiable required hardware criteria"_s;
        return false;
    }
    return certifiedIdentity(profile, required, error);
}

void completeCatalog(ProfileCatalog& catalog)
{
    std::ranges::sort(catalog.accepted, {}, &ProfileCatalogEntry::relativePath);
    QHash<QString, qsizetype> idCounts;
    for (const auto& entry : std::as_const(catalog.accepted))
        ++idCounts[entry.data.value("profile_id").toString()];
    QHash<QString, QJsonObject> components;
    for (const auto& entry : std::as_const(catalog.accepted)) {
        const auto id = entry.data.value("profile_id").toString();
        const auto type = entry.data.value("type").toString();
        QString error;
        QJsonObject required;
        if (idCounts.value(id) == 1 && type != u"assembly" && type != interfaceResearchProfileType
            && resolveRequired(entry.data, {}, required, error))
            components.insert(id, entry.data);
    }
    QList<ProfileCatalogEntry> accepted;
    for (auto& entry : catalog.accepted) {
        const auto id = entry.data.value("profile_id").toString();
        QString error;
        QJsonObject required;
        if (idCounts.value(id) != 1)
            error = u"duplicate profile_id '%1'"_s.arg(id);
        else if (resolveRequired(entry.data, components, required, error)) {
            entry.effectiveRequired = std::move(required);
            accepted.append(std::move(entry));
            continue;
        }
        catalog.issues.append({entry.relativePath, error});
    }
    catalog.accepted = std::move(accepted);
    for (qsizetype i = 0; i < catalog.accepted.size(); ++i) {
        const auto& a = catalog.accepted.at(i);
        for (qsizetype j = i + 1; j < catalog.accepted.size(); ++j) {
            const auto& b = catalog.accepted.at(j);
            if (a.data.value("type") != b.data.value("type") || a.effectiveRequired.isEmpty() || b.effectiveRequired.isEmpty())
                continue;
            auto shared = a.effectiveRequired;
            if (!mergeRequired(shared, b.effectiveRequired).isEmpty())
                continue;
            catalog.conflicts.append({a.relativePath, u"required hardware criteria conflict with profile '%1'"_s
                                      .arg(b.data.value("profile_id").toString())});
            catalog.conflicts.append({b.relativePath, u"required hardware criteria conflict with profile '%1'"_s
                                      .arg(a.data.value("profile_id").toString())});
        }
    }
    const auto byPath = [](const ProfileCatalogIssue& a, const ProfileCatalogIssue& b) {
        return std::tie(a.relativePath, a.message) < std::tie(b.relativePath, b.message);
    };
    std::ranges::sort(catalog.issues, byPath);
    std::ranges::sort(catalog.conflicts, byPath);
}

QString containingCatalog(const QString& absoluteDirectory)
{
    QDir directory(absoluteDirectory);
    for (;;) {
        const QFileInfo schema(directory.filePath(u"schema"_s));
        if (schema.isDir() && !schema.isSymLink())
            return directory.absolutePath();
        if (directory.isRoot() || !directory.cdUp())
            return {};
    }
}
}

ProfileCatalog loadProfileCatalog(const QString& root, CatalogTrust trust)
{
    ProfileCatalog catalog;
    catalog.trust = trust;
    if (root.isEmpty()) {
        catalog.issues.append({{}, u"catalog directory was not specified"_s});
        return catalog;
    }
    const auto path = QDir::cleanPath(QFileInfo(root).absoluteFilePath());
    auto opened = openCatalogRoot(path, trust);
    if (opened.directory.fd < 0) {
        if (!opened.absent || trust != CatalogTrust::SystemInstalled)
            catalog.issues.append({{}, opened.error});
        return catalog;
    }
    catalog.available = true;
    walkDirectory(std::move(opened.directory), {}, 0, catalog);
    completeCatalog(catalog);
    return catalog;
}

ProfileCatalog validateProfileFile(const QString& path)
{
    ProfileCatalog catalog;
    const QFileInfo file(QDir::cleanPath(QFileInfo(path).absoluteFilePath()));
    if (path.isEmpty() || file.fileName().isEmpty()) {
        catalog.issues.append({{}, u"profile file was not specified"_s});
        return catalog;
    }
    const auto root = containingCatalog(file.absolutePath());
    const auto relative = root.isEmpty() ? file.fileName() : QDir(root).relativeFilePath(file.absoluteFilePath());
    if (!root.isEmpty() && !relative.startsWith(u"schema/") && relative.endsWith(u".json")) {
        auto whole = loadProfileCatalog(root, CatalogTrust::ValidationOnly);
        catalog.available = whole.available;
        const auto requested = [&](const auto& entry) { return entry.relativePath == relative; };
        std::ranges::copy_if(whole.accepted, std::back_inserter(catalog.accepted), requested);
        std::ranges::copy_if(whole.issues, std::back_inserter(catalog.issues), [&](const auto& issue) {
            return issue.relativePath.isEmpty() || requested(issue);
        });
        std::ranges::copy_if(whole.conflicts, std::back_inserter(catalog.conflicts), requested);
        if (catalog.accepted.isEmpty() && catalog.issues.isEmpty())
            catalog.issues.append({relative, u"profile file does not exist or is outside the discoverable catalog tree"_s});
        catalog.found = file.exists() || file.isSymLink() ? 1 : 0;
        return catalog;
    }
    const auto opened = openCatalogRoot(file.absolutePath(), catalog.trust);
    if (opened.directory.fd < 0) {
        catalog.issues.append({relative, opened.error});
        return catalog;
    }
    catalog.available = true;
    readProfile(opened.directory.fd, QFile::encodeName(file.fileName()), relative, catalog);
    completeCatalog(catalog);
    return catalog;
}
}
