#include "app/DiagnosticIntelInterfaces.h"

#include "sensors/DeclarativeHardwareProfiles.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QScopeGuard>

#include <algorithm>
#include <fcntl.h>
#include <optional>
#include <span>
#include <sys/stat.h>
#include <unistd.h>

namespace lhm::diagnostics {
namespace {
using namespace Qt::StringLiterals;

// The PMT feature GUID list has at most 255 lines of u32 hex values.
std::optional<QByteArray> readMetadata(const QString& path)
{
    const int fd = ::open(QFile::encodeName(path).constData(), O_PATH | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return std::nullopt;
    const auto close = qScopeGuard([fd] { ::close(fd); });
    struct stat info{};
    if (::fstat(fd, &info) < 0 || !S_ISREG(info.st_mode))
        return std::nullopt;

    QFile file(u"/proc/self/fd/%1"_s.arg(fd));
    if (!file.open(QIODevice::ReadOnly))
        return std::nullopt;
    const auto bytes = file.read(4097);
    if (file.error() != QFileDevice::NoError || bytes.size() > 4096)
        return std::nullopt;
    return bytes;
}

QJsonValue pmtGuid(const QByteArray& bytes)
{
    static const QRegularExpression pattern(u"\\A0x[0-9a-fA-F]{1,8}\\z"_s);
    const auto text = QString::fromLatin1(bytes.trimmed());
    if (!pattern.match(text).hasMatch())
        return QJsonValue::Null;
    return u"0x%1"_s.arg(QStringView(text).sliced(2).toUInt(nullptr, 16), 8, 16, u'0');
}

QJsonValue pmtSize(const QString& path)
{
    static const QRegularExpression pattern(u"\\A[0-9]{1,10}\\z"_s);
    const auto text = QString::fromLatin1(readMetadata(path).value_or(QByteArray{}).trimmed());
    if (!pattern.match(text).hasMatch())
        return QJsonValue::Null;
    bool valid = false;
    const auto size = text.toUInt(&valid);
    return valid && size > 0 ? QJsonValue(qint64(size)) : QJsonValue::Null;
}

QJsonValue pmtGuids(const QString& path)
{
    const auto bytes = readMetadata(path);
    if (!bytes)
        return QJsonValue::Null;
    const auto list = bytes->trimmed();
    if (list.isEmpty())
        return QJsonArray{};
    QJsonArray guids;
    for (const auto& line : list.split('\n')) {
        const auto guid = pmtGuid(line);
        if (guid.isNull())
            return QJsonValue::Null;
        guids.append(guid);
    }
    return guids;
}

struct Feature {
    QStringView name;
    int id;
};

// Numeric IDs are the values mapped to the exported directory names by
// Linux intel_pmt_features.h/features.c and intel_tpmi.h/vsec_tpmi.c.
constexpr Feature pmtFeatures[]{
    {u"per_core_performance_telemetry", 0x1}, {u"per_core_environment_telemetry", 0x2},
    {u"per_rmid_perf_telemetry", 0x3}, {u"accelerator_telemetry", 0x4}, {u"uncore_telemetry", 0x5},
    {u"crash_log", 0x6}, {u"pete_log", 0x7}, {u"tpmi_control", 0x8}, {u"tracing", 0xa},
    {u"per_rmid_energy_telemetry", 0xb}
};
constexpr Feature tpmiFeatures[]{
    {u"rapl", 0x0}, {u"pem", 0x1}, {u"uncore", 0x2}, {u"sst", 0x5}, {u"plr", 0xc}
};

QJsonValue featureId(std::span<const Feature> features, QStringView name)
{
    const auto found = std::ranges::find(features, name, &Feature::name);
    return found == features.end() ? QJsonValue::Null : QJsonValue(found->id);
}

QJsonObject endpoint(QString type, QString path)
{
    return {{u"interface_type"_s, std::move(type)}, {u"endpoint"_s, std::move(path)},
        {u"guid"_s, QJsonValue::Null}, {u"feature_id"_s, QJsonValue::Null},
        {u"abi_version"_s, QJsonValue::Null}, {u"size_bytes"_s, QJsonValue::Null},
        {u"qualification"_s, u"research_candidate"_s}, {u"payload_status"_s, u"unknown_schema"_s}};
}

QJsonArray candidateProfiles(const QJsonObject& observed, const telemetry::ProfileCatalog& catalog)
{
    constexpr QStringView metadataFields[]{u"feature_id", u"abi_version", u"size_bytes"};
    QJsonArray ids;
    for (const auto& entry : catalog.accepted) {
        if (entry.data.value(u"type"_s).toString() != telemetry::interfaceResearchProfileType)
            continue;
        const auto research = entry.data.value(u"research"_s).toObject();
        if (research.value(u"interface_type"_s) != observed.value(u"interface_type"_s))
            continue;
        if (research.contains(u"guid"_s)) {
            const auto expected = research.value(u"guid"_s).toString().toLower();
            if (expected != observed.value(u"guid"_s) && !observed.value(u"guids"_s).toArray().contains(expected))
                continue;
        }
        const bool matches = std::ranges::all_of(metadataFields,
            [&](const auto& field) { return !research.contains(field) || research.value(field) == observed.value(field); });
        if (matches)
            ids.append(entry.data.value(u"profile_id"_s));
    }
    return ids;
}
}

QJsonArray intelInterfaceMetadata(const QString& sysRoot)
{
    static const QRegularExpression pmtEntry(u"\\A(telem|crashlog)[0-9]{1,10}\\z"_s);
    static const QRegularExpression featureGroup(u"\\Afeatures-[0-9a-f]{4,8}:[0-9a-f]{2}:[0-9a-f]{2}\\.[0-7]\\z"_s);
    static const QRegularExpression featureName(u"\\A[a-z][a-z0-9_]{0,63}\\z"_s);
    static const QRegularExpression tpmiEntry(u"\\Aintel_vsec\\.tpmi(?:-([a-z0-9_-]{1,8}))?\\.[0-9]{1,10}\\z"_s);
    const auto canonicalRoot = QFileInfo(sysRoot).canonicalFilePath();
    if (canonicalRoot.isEmpty())
        return {};
    const QDir root(canonicalRoot);
    const auto rootPrefix = canonicalRoot.endsWith(u'/') ? canonicalRoot : canonicalRoot + u'/';
    const auto insideSysfs = [&](const QFileInfo& entry) {
        return entry.canonicalFilePath().startsWith(rootPrefix);
    };
    const auto directories = [&](const QString& directory) {
        const auto path = root.filePath(directory);
        return insideSysfs(QFileInfo(path))
            ? QDir(path).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name)
            : QFileInfoList{};
    };
    const auto& catalog = telemetry::applicationProfileCatalog();
    QJsonArray interfaces;
    const auto append = [&](QJsonObject entry) {
        entry.insert(u"research_profiles"_s, candidateProfiles(entry, catalog));
        interfaces.append(entry);
    };
    const auto pmtPath = u"class/intel_pmt"_s;
    for (const auto& item : directories(pmtPath)) {
        const auto name = item.fileName();
        const auto match = pmtEntry.match(name);
        const auto path = pmtPath + u'/' + name;
        if (!insideSysfs(item))
            continue;
        if (match.hasMatch()) {
            auto entry = endpoint(match.capturedView(1) == u"telem" ? u"pmt_sysfs_telemetry"_s : u"pmt_sysfs_crashlog"_s, path);
            entry.insert(u"guid"_s, pmtGuid(readMetadata(root.filePath(path + u"/guid")).value_or(QByteArray{})));
            entry.insert(u"size_bytes"_s, pmtSize(root.filePath(path + u"/size")));
            append(entry);
        } else if (featureGroup.match(name).hasMatch()) {
            for (const auto& feature : directories(path)) {
                const auto featureLabel = feature.fileName();
                if (!featureName.match(featureLabel).hasMatch() || !insideSysfs(feature))
                    continue;
                const auto featurePath = path + u'/' + featureLabel;
                auto entry = endpoint(u"pmt_sysfs_feature"_s, featurePath);
                entry.insert(u"feature_id"_s, featureId(pmtFeatures, featureLabel));
                entry.insert(u"guids"_s, pmtGuids(root.filePath(featurePath + u"/guids")));
                append(entry);
            }
        }
    }
    const auto auxiliary = u"bus/auxiliary/devices"_s;
    for (const auto& item : directories(auxiliary)) {
        const auto match = tpmiEntry.match(item.fileName());
        if (!match.hasMatch() || !insideSysfs(item))
            continue;
        auto entry = endpoint(u"tpmi_auxiliary"_s, auxiliary + u'/' + item.fileName());
        entry.insert(u"feature_id"_s, featureId(tpmiFeatures, match.capturedView(1)));
        append(entry);
    }
    return interfaces;
}
}
