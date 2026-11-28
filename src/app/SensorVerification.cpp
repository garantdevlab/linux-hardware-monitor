#include "app/SensorVerification.h"

#include "app/Application.h"
#include "app/DiagnosticInventory.h"
#include "app/DiagnosticReport.h"
#include "core/UserSensorThreshold.h"
#include "models/SensorTreeModel.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLockFile>
#include <QSaveFile>
#include <QSet>
#include <QSysInfo>
#include <algorithm>

namespace lhm {
namespace {
using namespace Qt::StringLiterals;
using enum SensorStatus;

QString stateCode(SensorStatus status)
{
    switch (status) {
    case Fresh: return u"fresh"_s;
    case Stale: return u"stale"_s;
    case Unavailable: return u"unavailable"_s;
    case Error: return u"error"_s;
    }
    Q_UNREACHABLE();
}

QString currencyCode(VerificationCurrency currency)
{
    switch (currency) {
    case VerificationCurrency::Current: return u"current"_s;
    case VerificationCurrency::NeedsReverification: return u"needs_reverification"_s;
    case VerificationCurrency::SourceUnavailable: return u"source_unavailable"_s;
    }
    Q_UNREACHABLE();
}

bool numeric(const QJsonValue& value)
{
    return value.isDouble() || value.toObject().value(u"uint64"_s).toString().toULongLong() > 0;
}

QJsonObject encode(const SensorVerification& mark)
{
    const auto& data = mark.capture;
    const auto& id = data.id;
    QJsonObject entry{
        {u"sensor_id"_s, QJsonObject{{u"source"_s, id.source}, {u"component"_s, id.component},
                                    {u"channel"_s, id.channel}, {u"quantity"_s, id.quantity}}},
        {u"hardware"_s, data.hardware}, {u"source"_s, data.source},
        {u"application_version"_s, data.applicationVersion}, {u"kernel"_s, data.kernel},
        {u"reading"_s, QJsonObject{{u"value"_s, data.value}, {u"unit"_s, data.unit},
            {u"sampled_at"_s, data.sampledAt.isValid()
                ? QJsonValue(data.sampledAt.toUTC().toString(Qt::ISODateWithMs)) : QJsonValue(QJsonValue::Null)},
            {u"captured_at"_s, data.capturedAt.toUTC().toString(Qt::ISODateWithMs)},
            {u"status"_s, stateCode(data.status)}, {u"input_fault"_s, data.inputFault}}}
    };
    if (const auto& comparison = mark.comparison) {
        entry.insert(u"comparison"_s, QJsonObject{
            {u"result"_s, comparison->result == VerificationComparison::Result::Matches ? u"matches"_s : u"differs"_s},
            {u"reference"_s, QJsonObject{{u"source"_s, comparison->source}, {u"value"_s, comparison->value},
                                        {u"unit"_s, comparison->unit}}}});
    }
    if (const auto& assignment = mark.assignment) {
        entry.insert(u"input_assignment"_s, QJsonObject{{u"label"_s, assignment->label}, {u"source"_s, assignment->source}});
    }
    if (!mark.comment.isEmpty())
        entry.insert(u"comment"_s, mark.comment);
    if (!mark.log.isEmpty())
        entry.insert(u"log"_s, QJsonObject{{u"name"_s, mark.logName}, {u"text"_s, mark.log}});
    return entry;
}

std::optional<SensorVerification> decode(const QJsonObject& entry)
{
    SensorVerification mark;
    auto& data = mark.capture;
    const auto id = entry.value(u"sensor_id"_s).toObject();
    data.id = {id.value(u"source"_s).toString(), id.value(u"component"_s).toString(),
               id.value(u"channel"_s).toString(), id.value(u"quantity"_s).toString()};
    data.hardware = entry.value(u"hardware"_s).toObject();
    data.source = entry.value(u"source"_s).toObject();
    data.applicationVersion = entry.value(u"application_version"_s).toString();
    data.kernel = entry.value(u"kernel"_s).toString();
    const auto reading = entry.value(u"reading"_s).toObject();
    data.value = reading.value(u"value"_s);
    data.unit = reading.value(u"unit"_s).toString();
    data.sampledAt = QDateTime::fromString(reading.value(u"sampled_at"_s).toString(), Qt::ISODateWithMs);
    data.capturedAt = QDateTime::fromString(reading.value(u"captured_at"_s).toString(), Qt::ISODateWithMs);
    data.inputFault = reading.value(u"input_fault"_s).toBool();
    const auto state = reading.value(u"status"_s).toString();
    if (state == u"fresh")
        data.status = Fresh;
    else if (state == u"stale")
        data.status = Stale;
    else if (state == u"error")
        data.status = Error;
    else if (state != u"unavailable")
        return std::nullopt;

    if (entry.contains(u"comparison"_s)) {
        const auto comparison = entry.value(u"comparison"_s).toObject();
        const auto result = comparison.value(u"result"_s).toString();
        const auto reference = comparison.value(u"reference"_s).toObject();
        const auto source = reference.value(u"source"_s).toString();
        const auto value = reference.value(u"value"_s);
        const auto unit = reference.value(u"unit"_s).toString();
        using enum VerificationComparison::Result;
        if ((result != u"matches" && result != u"differs") || !data.canCompare() || source.trimmed().isEmpty()
            || !numeric(value) || unit.trimmed().isEmpty())
            return std::nullopt;
        mark.comparison = VerificationComparison{result == u"matches" ? Matches : Differs, source, value, unit};
    }
    if (entry.contains(u"input_assignment"_s)) {
        const auto assignment = entry.value(u"input_assignment"_s).toObject();
        const auto label = assignment.value(u"label"_s).toString();
        const auto source = assignment.value(u"source"_s).toString();
        if (label.trimmed().isEmpty() || source.trimmed().isEmpty())
            return std::nullopt;
        mark.assignment = VerificationAssignment{label, source};
    }
    if (!validUserSensorId(data.id) || !data.capturedAt.isValid() || data.value.isUndefined()
        || data.source.isEmpty() || data.hardware.isEmpty() || (!mark.comparison && !mark.assignment))
        return std::nullopt;
    mark.comment = entry.value(u"comment"_s).toString();
    const auto log = entry.value(u"log"_s).toObject();
    mark.log = log.value(u"text"_s).toString();
    mark.logName = log.value(u"name"_s).toString();
    return mark;
}

QJsonObject platformKey(const QJsonObject& hardware)
{
    const auto platform = hardware.value(u"platform"_s).toObject();
    QJsonObject identity;
    for (const auto& field : {u"sys_vendor"_s, u"product_name"_s, u"board_vendor"_s, u"board_name"_s,
                             u"board_version"_s, u"cpu_models"_s}) {
        identity.insert(field, platform.value(field).toObject().value(u"value"_s));
    }
    return identity;
}
}

bool VerificationCapture::canCompare() const
{
    return status == Fresh && !inputFault && numeric(value) && !source.value(u"method_id"_s).toString().isEmpty()
        && !source.value(u"method_version"_s).toString().isEmpty();
}

VerificationCapture captureSensorVerification(const SensorTreeModel& model, const QModelIndex& row,
                                              const QJsonObject& platform)
{
    using Model = SensorTreeModel;
    VerificationCapture snapshot;
    snapshot.id = row.data(Model::SensorIdRole).value<SensorId>();
    snapshot.capturedAt = QDateTime::currentDateTimeUtc();
    snapshot.applicationVersion = applicationBuildVersion();
    snapshot.kernel = QSysInfo::kernelVersion();
    snapshot.unit = row.siblingAtColumn(Model::Current).data(Model::DiagnosticUnitRole).toString();
    const auto* reading = model.currentReading(row);
    auto method = row.data(Model::ReadMethodRole).value<SensorReadMethod>();
    const auto controller = row.data(Model::BoardControllerRole).toStringList();
    if (reading) {
        snapshot.value = diagnosticReadingValue(*reading, row.siblingAtColumn(Model::Current).data().toString());
        if (!reading->unit.isEmpty())
            snapshot.unit = reading->unit;
        snapshot.sampledAt = reading->receivedAt;
        snapshot.status = reading->availabilityReason == AvailabilityReason::Stale ? Stale : reading->status;
        snapshot.inputFault = reading->inputFault;
        method = reading->readMethod.value_or(method);
    }
    snapshot.hardware = {{u"platform"_s, platform},
        {u"component_key"_s, row.data(Model::DiagnosticComponentRole).toString()},
        {u"component_name"_s, row.data(Model::SensorComponentNameRole).toString()},
        {u"pci_address"_s, row.data(Model::DiagnosticPciRole).toString()},
        {u"board_controller"_s, controller.value(0)}};
    snapshot.source = {{u"id"_s, snapshot.id.source},
        {u"attribute"_s, row.data(Model::DiagnosticAttributeRole).toString()},
        {u"driver"_s, controller.value(1)}, {u"method_id"_s, method.id}, {u"method_version"_s, method.version}};
    return snapshot;
}

VerificationCurrency verificationCurrency(const VerificationCapture& recorded, const VerificationCapture& current)
{
    using enum VerificationCurrency;
    if (recorded.id != current.id || current.source.value(u"method_id"_s).toString().isEmpty()
        || current.source.value(u"method_version"_s).toString().isEmpty())
        return SourceUnavailable;
    if (recorded.source != current.source || platformKey(recorded.hardware) != platformKey(current.hardware)
        || recorded.hardware.value(u"component_key"_s) != current.hardware.value(u"component_key"_s)
        || recorded.hardware.value(u"pci_address"_s) != current.hardware.value(u"pci_address"_s))
        return NeedsReverification;
    return Current;
}

QJsonArray exportSensorVerifications(const QList<SensorVerification>& marks, const SensorTreeModel& model,
                                     const QJsonObject& platform)
{
    if (marks.isEmpty())
        return {};
    QSet<SensorId> ids;
    for (const auto& mark : marks)
        ids.insert(mark.capture.id);
    QHash<SensorId, VerificationCapture> current;
    const auto visit = [&](auto&& visit, const QModelIndex& parent) -> void {
        for (int i = 0; i < model.rowCount(parent); ++i) {
            const auto row = model.index(i, SensorTreeModel::Sensor, parent);
            const auto id = row.data(SensorTreeModel::SensorIdRole).value<SensorId>();
            if (ids.contains(id))
                current.insert(id, captureSensorVerification(model, row, platform));
            visit(visit, row);
        }
    };
    visit(visit, {});
    QJsonArray result;
    for (const auto& mark : marks) {
        auto entry = encode(mark);
        entry.insert(u"currency"_s, currencyCode(verificationCurrency(mark.capture, current.value(mark.capture.id))));
        result.append(entry);
    }
    return result;
}

QJsonArray filterSensorVerificationDetails(QJsonArray marks, bool includeComments, bool includeLogs)
{
    if (includeComments && includeLogs)
        return marks;
    for (qsizetype i = 0; i < marks.size(); ++i) {
        auto entry = marks.at(i).toObject();
        if (!includeComments)
            entry.remove(u"comment"_s);
        if (!includeLogs)
            entry.remove(u"log"_s);
        marks.replace(i, entry);
    }
    return marks;
}

SensorVerificationStore::SensorVerificationStore(QString path) : m_path(std::move(path)) {}

std::optional<QList<SensorVerification>> SensorVerificationStore::load() const
{
    QFile file(m_path);
    if (!file.exists())
        return QList<SensorVerification>{};
    if (!file.open(QIODevice::ReadOnly))
        return std::nullopt;
    const auto root = QJsonDocument::fromJson(file.readAll()).object();
    if (root.value(u"schema_version"_s).toInt() != 1 || !root.value(u"marks"_s).isArray())
        return std::nullopt;
    QList<SensorVerification> marks;
    QSet<SensorId> ids;
    for (const auto& entry : root.value(u"marks"_s).toArray()) {
        auto mark = decode(entry.toObject());
        if (!mark || ids.contains(mark->capture.id))
            return std::nullopt;
        ids.insert(mark->capture.id);
        marks.append(std::move(*mark));
    }
    return marks;
}

bool SensorVerificationStore::update(const std::optional<SensorVerification>& previous,
                                     const std::optional<SensorVerification>& replacement) const
{
    if ((!previous && !replacement) || (previous && replacement && previous->capture.id != replacement->capture.id)
        || (replacement && !decode(encode(*replacement))) || !QDir().mkpath(QFileInfo(m_path).absolutePath()))
        return false;
    QLockFile lock(m_path + u".lock"_s);
    if (!lock.tryLock())
        return false;
    auto marks = load();
    if (!marks)
        return false;
    const auto id = previous ? previous->capture.id : replacement->capture.id;
    const auto found = std::ranges::find_if(*marks, [&](const auto& mark) { return mark.capture.id == id; });
    if (previous) {
        if (found == marks->end() || encode(*found) != encode(*previous))
            return false;
        if (replacement)
            *found = *replacement;
        else
            marks->erase(found);
    } else {
        if (found != marks->end())
            return false;
        marks->append(*replacement);
    }
    QJsonArray entries;
    for (const auto& mark : *marks)
        entries.append(encode(mark));
    const auto data = QJsonDocument(QJsonObject{{u"schema_version"_s, 1}, {u"marks"_s, entries}}).toJson();
    QSaveFile file(m_path);
    return file.open(QIODevice::WriteOnly) && file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)
        && file.write(data) == data.size() && file.commit();
}
}
