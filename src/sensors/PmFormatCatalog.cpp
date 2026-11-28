#include "sensors/PmFormatCatalog.h"

#include "core/JsonValidation.h"

#include <QDir>
#include <QFile>
#include <QtEndian>

#include <bit>
#include <cmath>
#include <limits>

static void initializePmFormatResources()
{
    Q_INIT_RESOURCE(lhm_pm_formats);
}

namespace lhm::smu::pm {
namespace {
using namespace Qt::StringLiterals;
using jsonValidation::integer;
using jsonValidation::members;
constexpr auto maxDocumentBytes = 1024 * 1024;
constexpr int floatBytes = 4;
static_assert(sizeof(float) == floatBytes && std::numeric_limits<float>::is_iec559);

std::optional<Key> parseKey(const QJsonObject& object)
{
    QString error;
    if (!members(object, {u"family", u"model", u"abi", u"pm_id"}, error)
        || !integer(object.value("family"), 0, 255) || !integer(object.value("model"), 0, 255))
        return std::nullopt;
    const auto abiName = object.value("abi");
    const auto abi = abiName == u"vermeer_pm_bytes"_s ? std::optional{Abi::VermeerPmBytes}
        : abiName == u"hwinfo_snapshot"_s ? std::optional{Abi::HwinfoSnapshot} : std::nullopt;
    static const QRegularExpression idPattern(u"\\A0x[0-9a-fA-F]{8}\\z"_s);
    const auto id = object.value("pm_id").toString();
    if (!abi || !idPattern.match(id).hasMatch())
        return std::nullopt;
    return Key{object.value("family").toInt(), object.value("model").toInt(), *abi, id.toUInt(nullptr, 16)};
}

std::optional<Qualification> parseQualification(const QJsonValue& value)
{
    if (value == u"confirmed"_s)
        return Qualification::Confirmed;
    if (value == u"plausible"_s)
        return Qualification::Plausible;
    if (value == u"hypothesis"_s)
        return Qualification::Hypothesis;
    if (value == u"unpopulated"_s)
        return Qualification::Unpopulated;
    return std::nullopt;
}

std::optional<Field> parseField(const QJsonObject& object, int minimumBytes)
{
    QString error;
    if (!members(object, {u"offset_bytes", u"encoding", u"unit", u"qualification", u"count", u"stride_bytes",
                           u"scale", u"min", u"max", u"min_inclusive", u"reject_subnormal"}, error)
        || object.value("encoding") != u"float32_le"_s || !integer(object.value("offset_bytes"), 0, minimumBytes - floatBytes))
        return std::nullopt;

    const auto unit = object.value("unit").toString();
    static const QSet<QString> units{u"watts"_s, u"amperes"_s, u"volts"_s, u"celsius"_s, u"megahertz"_s,
                                     u"percent"_s, u"gigabytes_per_second"_s, u"count"_s};
    const auto qualification = parseQualification(object.value("qualification"));
    const int offset = object.value("offset_bytes").toInt();
    const int count = object.value("count").toInt(0);
    const int stride = object.value("stride_bytes").toInt(0);
    const int fieldCount = object.contains("count") ? count : 1;
    const int fieldStride = object.contains("stride_bytes") ? stride : floatBytes;
    if (!qualification || !units.contains(unit) || offset % floatBytes != 0
        || fieldCount < 1 || fieldCount > 256 || fieldStride < floatBytes || fieldStride % floatBytes != 0
        || static_cast<qint64>(offset) + static_cast<qint64>(fieldCount - 1) * fieldStride + floatBytes > minimumBytes)
        return std::nullopt;

    const auto min = object.value("min");
    const auto max = object.value("max");
    const auto scale = object.value("scale");
    const auto minInclusive = object.value("min_inclusive");
    const auto rejectSubnormal = object.value("reject_subnormal");
    const auto validNumber = [](const QJsonValue& value) {
        return value.isUndefined() || (value.isDouble() && std::isfinite(value.toDouble()));
    };
    const double factor = scale.toDouble(1.0);
    if (!validNumber(min) || !validNumber(max) || !validNumber(scale) || factor <= 0.0
        || (!minInclusive.isUndefined() && (!minInclusive.isBool() || min.isUndefined()))
        || (!rejectSubnormal.isUndefined() && !rejectSubnormal.isBool())
        || (min.isDouble() && max.isDouble()
            && (min.toDouble() > max.toDouble() || (min.toDouble() == max.toDouble() && !minInclusive.toBool(true)))))
        return std::nullopt;
    return Field{offset, fieldCount, fieldStride, unit, *qualification,
        min.isDouble() ? std::optional{min.toDouble()} : std::nullopt,
        max.isDouble() ? std::optional{max.toDouble()} : std::nullopt,
        minInclusive.toBool(true), rejectSubnormal.toBool(false), factor};
}

std::optional<Format> parseFormat(const QByteArray& bytes)
{
    if (bytes.size() > maxDocumentBytes)
        return std::nullopt;
    const auto document = QJsonDocument::fromJson(bytes);
    if (!document.isObject() || jsonValidation::hasDuplicateMembers(bytes))
        return std::nullopt;
    const auto object = document.object();
    QString error;
    if (!members(object, {u"schema_version", u"format_revision", u"key", u"length", u"fields"}, error)
        || !integer(object.value("schema_version"), 1, 1) || !integer(object.value("format_revision"), 1, 1))
        return std::nullopt;

    const auto key = parseKey(object.value("key").toObject());
    const auto length = object.value("length").toObject();
    if (!key || !members(length, {u"minimum_bytes", u"exact_bytes"}, error)
        || !integer(length.value("minimum_bytes"), floatBytes, maxDocumentBytes))
        return std::nullopt;
    const int minimumBytes = length.value("minimum_bytes").toInt();
    const auto exact = length.value("exact_bytes");
    if (!exact.isNull() && !integer(exact, minimumBytes, minimumBytes))
        return std::nullopt;

    const auto fields = object.value("fields").toObject();
    if (fields.isEmpty() || fields.size() > 256)
        return std::nullopt;
    Format format{*key, static_cast<quint32>(object.value("format_revision").toInt()), minimumBytes,
        exact.isNull() ? std::nullopt : std::optional<qsizetype>{minimumBytes}, {}};
    static const QRegularExpression fieldPattern(u"\\A[a-z][a-z0-9_]{0,63}\\z"_s);
    for (auto it = fields.constBegin(); it != fields.constEnd(); ++it) {
        const auto field = parseField(it.value().toObject(), minimumBytes);
        if (!field || !fieldPattern.match(it.key()).hasMatch())
            return std::nullopt;
        format.fields.insert(it.key(), *field);
    }
    return format;
}
}

const Field* Format::field(QStringView name) const
{
    const auto found = fields.constFind(name.toString());
    return found == fields.cend() ? nullptr : &found.value();
}

Catalog Catalog::fromJson(const QList<QByteArray>& documents)
{
    Catalog result;
    for (const auto& bytes : documents) {
        auto format = parseFormat(bytes);
        if (!format)
            return {};
        result.m_formats.append(std::move(*format));
    }
    return result;
}

Resolution Catalog::resolve(Key key) const
{
    if (!isValid())
        return {Status::InvalidCatalog};
    const Format* match = nullptr;
    for (const auto& format : m_formats) {
        if (format.key != key)
            continue;
        if (match)
            return {Status::AmbiguousFormat};
        match = &format;
    }
    if (!match)
        return {Status::UnknownFormat};
    return {Status::Matched, match};
}

Resolution Catalog::resolve(Key key, qsizetype size) const
{
    const auto result = resolve(key);
    const auto* format = result.format;
    if (format && (size < format->minimumBytes || (format->exactBytes && size != *format->exactBytes)))
        return {Status::SizeMismatch};
    return result;
}

const Catalog& builtinCatalog()
{
    static const auto catalog = [] {
        initializePmFormatResources();
        const QDir root(u":/pm-formats"_s);
        QList<QByteArray> documents;
        for (const auto& name : root.entryList({u"*.json"_s}, QDir::Files)) {
            QFile file(root.filePath(name));
            if (!file.open(QIODevice::ReadOnly))
                return Catalog{};
            documents.append(file.read(maxDocumentBytes + 1));
            if (file.error() != QFileDevice::NoError)
                return Catalog{};
        }
        return Catalog::fromJson(documents);
    }();
    return catalog;
}

std::optional<double> FrameReader::value(QStringView name, qsizetype index)
{
    const auto* field = m_format.field(name);
    if (!field || index < 0 || index >= field->count) {
        m_valid = false;
        return std::nullopt;
    }
    const auto offset = field->offset + index * field->stride;
    if (offset > m_bytes.size() - floatBytes) {
        m_valid = false;
        return std::nullopt;
    }
    const float raw = std::bit_cast<float>(qFromLittleEndian<quint32>(m_bytes.data() + offset));
    if (!std::isfinite(raw) || (field->rejectSubnormal && std::fpclassify(raw) == FP_SUBNORMAL))
        return std::nullopt;
    const double number = raw;
    if ((field->minimum && (number < *field->minimum || (!field->minInclusive && number == *field->minimum)))
        || (field->maximum && number > *field->maximum))
        return std::nullopt;
    const auto scaled = number * field->scale;
    return std::isfinite(scaled) ? std::optional{scaled} : std::nullopt;
}
}
