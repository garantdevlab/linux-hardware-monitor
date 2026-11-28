#include "app/DiagnosticReport.h"
#include "app/DiagnosticOutput.h"
#include "app/Application.h"
#include "app/DiagnosticPmTable.h"
#include "app/DiagnosticRenoirQ0.h"
#include "app/DiagnosticCpuPlatform.h"
#include "app/DiagnosticInventory.h"
#include "app/DiagnosticTelemetry.h"
#include "app/SensorVerification.h"
#include "models/SensorTreeModel.h"
#include "sensors/CpuPlatformSnapshot.h"
#include "sensors/RenoirQ0Snapshot.h"
#include "sensors/SensorSourceManager.h"
#include "sensors/SysfsInput.h"
#include "sensors/UmcTimingSnapshot.h"
#include "ui/MonitoringStatus.h"
#include "ui/SensorPanelLayout.h"

#include <QGuiApplication>
#include <QScreen>
#include <QScrollBar>
#include <QSaveFile>
#include <QSet>
#include <QThread>
#include <QSysInfo>
#include <QTreeView>
#include <algorithm>

namespace lhm {
QJsonValue diagnostics::unsignedValue(quint64 value)
{
    constexpr quint64 maxInteroperableInteger = (quint64{1} << 53) - 1;
    return value <= maxInteroperableInteger ? QJsonValue(static_cast<qint64>(value))
        : QJsonValue(QJsonObject{{QStringLiteral("uint64"), QString::number(value)}});
}

namespace {
using namespace Qt::StringLiterals;

QString sourceName(QStringView id)
{
    static constexpr QStringView names[]{
        u"libsensors", u"nvidia-nvml", u"storage-smart", u"storage-ata", u"storage-activity",
        u"network-activity", u"system-telemetry", u"rapl-power", u"rsmu-pm", u"cpu-vid", u"renoir-bclk",
        u"amdgpu-renoir-metrics", u"ui-test"
    };
    for (const auto name : names) {
        if (id == name) {
            return name.toString();
        }
    }
    return u"other"_s;
}

QString readingState(SensorStatus status)
{
    switch (status) {
    case SensorStatus::Fresh: return u"fresh"_s;
    case SensorStatus::Stale: return u"stale"_s;
    case SensorStatus::Unavailable: return u"unavailable"_s;
    case SensorStatus::Error: return u"error"_s;
    }
    return u"unknown"_s;
}

QString sourceState(MonitoringStatus::State state)
{
    using State = MonitoringStatus::State;
    switch (state) {
    case State::Discovering: return u"discovering"_s;
    case State::Waiting: return u"waiting"_s;
    case State::Active: return u"active"_s;
    case State::Degraded: return u"degraded"_s;
    case State::NoSensors: return u"no_sensors"_s;
    case State::CatalogOnly: return u"catalog_only"_s;
    case State::Error: return u"error"_s;
    case State::Stopped: return u"stopped"_s;
    }
    return u"unknown"_s;
}

QString sourceReason(const MonitoringStatus::SourceSnapshot& source)
{
    // Recognize structured outcomes from the existing RAPL diagnostic. Any
    // unrecognized diagnostic or exception gets a code without its text.
    if (source.id == u"rapl-power" && source.diagnostic.context == "RaplPowerSource"
        && (source.diagnostic.source == "RAPL energy counters are restricted by the current permissions."
            || source.diagnostic.source == "Access to the RAPL IPC helper was denied.")) {
        return u"access_denied"_s;
    }
    return u"unknown"_s;
}

QString issueSection(DiagnosticSection section)
{
    switch (section) {
    case DiagnosticSection::Platform: return u"platform"_s;
    case DiagnosticSection::Pci: return u"pci"_s;
    case DiagnosticSection::Storage: return u"storage"_s;
    case DiagnosticSection::Hwmon: return u"hwmon"_s;
    case DiagnosticSection::Graphics: return u"graphics"_s;
    case DiagnosticSection::Network: return u"network"_s;
    case DiagnosticSection::Battery: return u"power_supply"_s;
    case DiagnosticSection::Cpu: return u"cpu_sysfs"_s;
    case DiagnosticSection::CpuTime: return u"cpu_time"_s;
    case DiagnosticSection::Powercap: return u"powercap"_s;
    case DiagnosticSection::RaplPerf: return u"rapl_perf"_s;
    case DiagnosticSection::Sources: return u"sources"_s;
    }
    return u"unknown"_s;
}

QString issueReason(DiagnosticIssueReason reason)
{
    switch (reason) {
    case DiagnosticIssueReason::AccessDenied: return u"access_denied"_s;
    case DiagnosticIssueReason::ReadError: return u"read_error"_s;
    case DiagnosticIssueReason::UnrecognizedFormat: return u"unrecognized_format"_s;
    case DiagnosticIssueReason::DiscoveryError: return u"discovery_error"_s;
    case DiagnosticIssueReason::Unknown: return u"unknown"_s;
    }
    return u"unknown"_s;
}

// Only report value types cross the thread boundary. Raw sensor payloads and
// diagnostic messages may contain identifiers and never enter the JSON.
using CapturedValue = std::variant<std::monostate, double, quint64, QString, Ddr4RefreshBanks, bool>;

CapturedValue numericValue(const QVariant& value)
{
    if (value.metaType() == QMetaType::fromType<quint64>()) {
        return value.toULongLong();
    }
    return value.isValid() ? CapturedValue{value.toDouble()} : CapturedValue{};
}

CapturedValue sensorValue(const SensorReading& reading, const QString& display)
{
    if (reading.status != SensorStatus::Fresh && reading.status != SensorStatus::Stale) {
        return {};
    }
    if (const auto bytes = reading.memoryBytes()) {
        return *bytes;
    }
    if (reading.value) {
        return std::isfinite(*reading.value) ? CapturedValue{*reading.value} : CapturedValue{};
    }
    if (const auto* storage = reading.storageValue()) {
        if (const auto* integer = std::get_if<quint64>(&storage->value)) {
            return *integer;
        }
        if (const auto* localized = std::get_if<LocalizedText>(&storage->value)) {
            return localized->translated();
        }
        // NVMe warnings are displayed using recognized, translated labels.
        return display;
    }
    if (const auto* banks = reading.raw ? std::get_if<Ddr4RefreshBanks>(&*reading.raw) : nullptr) {
        return *banks;
    }
    if (const auto* intrusion = reading.raw ? std::get_if<ChassisIntrusion>(&*reading.raw) : nullptr) {
        return intrusion->active;
    }
    return {};
}

QJsonValue textValue(const QString& text, const diagnostics::ReportText& privacy)
{
    return text.isEmpty() ? QJsonValue::Null : QJsonValue(privacy.clean(text));
}

QJsonValue jsonValue(const CapturedValue& captured, const diagnostics::ReportText& privacy)
{
    return std::visit([&](const auto& value) -> QJsonValue {
        using Value = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<Value, std::monostate>) {
            return QJsonValue::Null;
        } else if constexpr (std::is_same_v<Value, quint64>) {
            return diagnostics::unsignedValue(value);
        } else if constexpr (std::is_same_v<Value, QString>) {
            return textValue(value, privacy);
        } else if constexpr (std::is_same_v<Value, Ddr4RefreshBanks>) {
            return QJsonObject{{u"bank_260"_s, value.bank260}, {u"bank_264"_s, value.bank264}};
        } else {
            return value;
        }
    }, captured);
}

QString timeText(const QDateTime& time)
{
    return time.toUTC().toString(Qt::ISODateWithMs);
}

struct CapturedRow {
    diagnostics::RowBinding binding;
    QString parentId;
    int position = 0;
    QString name;
    QString display;
    QString unit;
    QString statisticsUnit;
    CapturedValue current;
    std::array<CapturedValue, 3> statistics;
    std::optional<SensorStatus> status;
    std::optional<CpuFrequencyDetails> frequencyDetails;
    std::optional<SensorPhysicalLocation> location;
    std::optional<SensorDisplayGroup> displayGroup;
    QDateTime timestamp;
    std::optional<quint64> monotonicNs;
    std::optional<quint64> q0MonotonicNs;
    bool inputFault = false;
};

QString code(SensorPhysicalDomain domain)
{
    using enum SensorPhysicalDomain;
    switch (domain) {
    case Unknown: return u"unknown"_s;
    case CpuPackage: return u"cpu_package"_s;
    case CpuCore: return u"cpu_core"_s;
    case CpuCoreSlot: return u"cpu_core_slot"_s;
    case CpuCache: return u"cpu_cache"_s;
    case CpuSoc: return u"cpu_soc"_s;
    case CpuFabric: return u"cpu_fabric"_s;
    case MemoryController: return u"memory_controller"_s;
    case DiscreteGpu: return u"discrete_gpu"_s;
    case IntegratedGpu: return u"integrated_gpu"_s;
    case GpuVideoEngine: return u"gpu_video_engine"_s;
    case Motherboard: return u"motherboard"_s;
    case Storage: return u"storage"_s;
    case Network: return u"network"_s;
    }
    Q_UNREACHABLE();
}

QString code(SensorDisplayGroup group)
{
    using enum SensorDisplayGroup;
    switch (group) {
    case Automatic: return u"automatic"_s;
    case Temperature: return u"temperature"_s;
    case CoreTemperature: return u"core_temperature"_s;
    case CpuTemperature: return u"cpu_temperature"_s;
    case L3Temperature: return u"l3_temperature"_s;
    case CoreSlotPower: return u"core_slot_power"_s;
    case RailPower: return u"rail_power"_s;
    case CoreVid: return u"core_vid"_s;
    case CoreRatio: return u"core_ratio"_s;
    case CoreEffectiveClock: return u"core_effective_clock"_s;
    case ThreadEffectiveClock: return u"thread_effective_clock"_s;
    case ThreadBusyClock: return u"thread_busy_clock"_s;
    case CoreSlotClock: return u"core_slot_clock"_s;
    case L3CurrentClock: return u"l3_current_clock"_s;
    case Power: return u"power"_s;
    case Voltage: return u"voltage"_s;
    case SocVoltage: return u"soc_voltage"_s;
    case Frequency: return u"frequency"_s;
    case MemoryController: return u"memory_controller"_s;
    case UnknownSensors: return u"unknown_sensors"_s;
    }
    Q_UNREACHABLE();
}
}

struct DiagnosticSnapshot {
    QDateTime capturedAt;
    quint64 capturedMonotonicNs = 0;
    QList<CapturedRow> rows;
    QList<MonitoringStatus::SourceSnapshot> sources;
    qsizetype sensorCount = 0;
    bool experimentalEnabled = false;
    QList<SensorEligibilityStatus> experimentalSensors;
    QJsonObject uiLayout;
    QJsonArray sensorVerifications;
};

QJsonValue diagnosticReadingValue(const SensorReading& reading, const QString& display)
{
    return jsonValue(sensorValue(reading, display), diagnostics::ReportText{});
}

PinnacleMemoryProjection verifyMemoryProjection(const DiagnosticSnapshot& snapshot, QStringView expectedDigest)
{
    for (const auto& source : snapshot.sources) {
        if (source.id != u"system-telemetry" || !source.telemetry)
            continue;
        const auto& queries = source.telemetry->queries;
        const auto capture = std::ranges::find_if(queries, [&](const auto& query) {
            return query.result.value(u"field").toString() == u"active_memory_timings"
                && query.result.value(u"status").toString() == u"read"
                && (expectedDigest.isEmpty() || (query.result.value(u"decoder").toString() == u"pinnacle_umc_v3"
                    && query.result.value(u"snapshot_sha256").toString() == expectedDigest));
        });
        if (capture == queries.end())
            return {};
        const auto rowMatches = [&](QStringView field) {
            const auto query = std::ranges::find_if(queries, [field](const auto& query) {
                return query.sensor && query.result.value(u"field").toString() == field
                    && query.result.value(u"status").toString() == u"read" && query.result.value(u"value").isDouble();
            });
            return query != queries.end() && std::ranges::any_of(snapshot.rows, [&](const CapturedRow& row) {
                const auto* value = std::get_if<double>(&row.current);
                return row.binding.sensor == *query->sensor && row.status == SensorStatus::Fresh
                    && value && *value == query->result.value(u"value").toDouble();
            });
        };
        bool timing = rowMatches(u"tCAS");
        if (expectedDigest.isEmpty() && !timing) {
            const auto channels = capture->result.value(u"channels").toArray();
            if (channels.size() == 2) {
                const auto first = channels[0].toObject().value(u"cl");
                const auto second = channels[1].toObject().value(u"cl");
                timing = first.isDouble() && first == second && std::ranges::any_of(snapshot.rows, [&](const CapturedRow& row) {
                    const auto* value = std::get_if<double>(&row.current);
                    const auto id = row.binding.sensor;
                    return id.source == u"system-telemetry" && id.quantity == u"memory-timings" && id.channel == u"tCAS"
                        && row.status == SensorStatus::Fresh && value && *value == first.toDouble();
                });
            }
        }
        return {true, timing, rowMatches(u"memory_multiplier")};
    }
    return {};
}

PinnacleMemoryProjection verifyPinnacleMemoryProjection(const DiagnosticSnapshot& snapshot, QStringView expectedDigest)
{
    return expectedDigest.isEmpty() ? PinnacleMemoryProjection{} : verifyMemoryProjection(snapshot, expectedDigest);
}

std::shared_ptr<const DiagnosticSnapshot> captureDiagnosticSnapshot(const SensorTreeModel& model,
    const SensorPanelLayout& table, const MonitoringStatus& status, bool experimentalEnabled,
    const SensorSourceManager* sourceManager, QJsonArray sensorVerifications)
{
    Q_ASSERT(model.thread() == QThread::currentThread() && table.thread() == QThread::currentThread());
    auto snapshot = std::make_shared<DiagnosticSnapshot>();
    snapshot->capturedAt = QDateTime::currentDateTimeUtc();
    snapshot->capturedMonotonicNs = static_cast<quint64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
    snapshot->sources = status.snapshot();
    snapshot->experimentalEnabled = experimentalEnabled;
    snapshot->sensorVerifications = std::move(sensorVerifications);
    if (sourceManager)
        snapshot->experimentalSensors = sourceManager->experimentalSensorStatuses();
    const auto* window = table.window();
    QJsonObject geometry{{u"width"_s, window->width()}, {u"height"_s, window->height()},
        {u"normal_width"_s, window->normalGeometry().width()}, {u"minimum_width"_s, window->minimumWidth()},
        {u"maximum_width"_s, window->maximumWidth()}, {u"maximized"_s, window->isMaximized()},
        {u"fullscreen"_s, window->isFullScreen()}};
    if (const auto* screen = window->screen())
        geometry.insert(u"available_screen_width"_s, screen->availableGeometry().width());
    QJsonArray panels;
    for (int index = 0; index < table.panelCount(); ++index) {
        const auto* view = qobject_cast<const QTreeView*>(table.widget(index));
        if (view) {
            const auto* bar = view->horizontalScrollBar();
            panels.append(QJsonObject{{u"width"_s, view->width()}, {u"viewport_width"_s, view->viewport()->width()},
                {u"horizontal_scroll_visible"_s, bar->isVisible()}, {u"horizontal_scroll_range"_s, bar->maximum()}});
        }
    }
    snapshot->uiLayout = {{u"qt_platform"_s, QGuiApplication::platformName()}, {u"window"_s, geometry},
        {u"panels"_s, panels}};
    QSet<SensorId> seen;
    const auto visit = [&](auto&& visit, const QModelIndex& parent, const QString& parentId) -> void {
        int position = 0;
        for (const auto& index : table.tableChildren(parent)) {
            const auto sensor = index.data(SensorTreeModel::SensorIdRole).value<SensorId>();
            if (!sensor.source.isEmpty() && seen.contains(sensor)) {
                continue;
            }
            const auto id = u"r%1"_s.arg(snapshot->rows.size() + 1);
            CapturedRow row;
            row.binding = {id, sensor, index.data(SensorTreeModel::DiagnosticComponentRole).toString(),
                index.data(SensorTreeModel::DiagnosticAttributeRole).toString(),
                index.data(SensorTreeModel::DiagnosticPciRole).toString()};
            if (const auto location = index.data(SensorTreeModel::PhysicalLocationRole); location.isValid()) {
                row.location = location.value<SensorPhysicalLocation>();
            }
            if (const auto placement = index.data(SensorTreeModel::SensorPlacementRole); placement.isValid()) {
                row.displayGroup = placement.value<SensorPlacement>().group;
            }
            if (parent.data(SensorTreeModel::GroupIdRole).toString() == u"unknown-sensors") {
                row.displayGroup = SensorDisplayGroup::UnknownSensors;
            }
            row.position = position++;
            row.parentId = parentId;
            row.name = index.data().toString();
            const auto cell = index.siblingAtColumn(SensorTreeModel::Current);
            row.display = cell.data().toString();
            row.timestamp = cell.data(SensorTreeModel::ReceivedAtRole).toDateTime();
            const auto* reading = model.currentReading(index);
            row.unit = reading && !reading->unit.isEmpty() ? reading->unit
                : cell.data(SensorTreeModel::DiagnosticUnitRole).toString();
            row.statisticsUnit = index.data(SensorTreeModel::StatisticsUnitRole).toString();
            if (const auto status = cell.data(SensorTreeModel::StatusRole); status.isValid()) {
                row.status = static_cast<SensorStatus>(status.toInt());
            }
            row.inputFault = reading && reading->inputFault;
            if (reading && reading->sampledAt)
                row.monotonicNs = static_cast<quint64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                    reading->sampledAt->time_since_epoch()).count());
            if (reading && reading->isFresh() && reading->sampledAt
                && sensor.source == u"amdgpu-renoir-metrics" && sensor.channel.startsWith(u"renoir_q0/")) {
                row.q0MonotonicNs = static_cast<quint64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                    reading->sampledAt->time_since_epoch()).count());
            }
            if (reading && reading->frequencyDetails && !reading->frequencyDetails->driver.isEmpty()) {
                row.frequencyDetails = reading->frequencyDetails;
            }
            if (row.display != u"—") {
                row.current = reading ? sensorValue(*reading, row.display)
                    : numericValue(cell.data(SensorTreeModel::DiagnosticValueRole));
            }
            for (int column = SensorTreeModel::Minimum; column <= SensorTreeModel::Average; ++column) {
                const auto statistic = index.siblingAtColumn(column);
                auto value = numericValue(statistic.data(SensorTreeModel::DiagnosticValueRole));
                if (std::holds_alternative<std::monostate>(value) && reading) {
                    const auto shown = statistic.data().toString();
                    // Static snapshots and cached SMART can mirror the current value.
                    if (!shown.isEmpty() && shown != u"—" && shown == row.display) {
                        value = row.current;
                    }
                }
                row.statistics[static_cast<std::size_t>(column - SensorTreeModel::Minimum)] = std::move(value);
            }
            if (!sensor.source.isEmpty()) {
                seen.insert(sensor);
            }
            snapshot->rows.append(std::move(row));
            visit(visit, index, id);
        }
    };
    visit(visit, {}, {});
    snapshot->sensorCount = seen.size();
    return snapshot;
}

namespace {
QJsonDocument assembleReport(const DiagnosticSnapshot& snapshot, const DiagnosticRoots& roots, DiagnosticReport& result,
                             const std::function<bool()>& cancelled = {})
{
    QList<diagnostics::RowBinding> bindings;
    bindings.reserve(snapshot.sensorCount);
    for (const auto& row : snapshot.rows) {
        if (!row.binding.sensor.source.isEmpty()) {
            bindings.append(row.binding);
        }
    }

    diagnostics::ReportText privacy;
    const auto platformSnapshot = readCpuPlatformSnapshot(roots.sys, roots.proc, {}, cancelled);
    const auto platformCollectedAt = QDateTime::currentDateTimeUtc();
    auto inventory = diagnostics::collectInventory(roots, bindings, platformSnapshot, privacy, cancelled);
    if (cancelled && cancelled()) {
        return {};
    }
    const auto cpuPlatform = diagnostics::serializeCpuPlatformReport(platformSnapshot, privacy, cancelled);
    if (cpuPlatform.isEmpty()) {
        return {};
    }
    const auto telemetry = diagnostics::serializeTelemetryReport(platformSnapshot, platformCollectedAt, inventory, roots, bindings,
        snapshot.sources, snapshot.experimentalEnabled, snapshot.experimentalSensors, cancelled);
    if (!telemetry) {
        return {};
    }
    result.rowCount = snapshot.rows.size();
    result.sensorCount = snapshot.sensorCount;
    result.deviceCount = inventory.devices.size();
    result.issues = std::move(inventory.issues);
    QHash<SensorId, QString> sensorIds;
    QHash<SensorId, QString> tableRows;
    const auto localId = [&sensorIds](const SensorId& id) {
        const auto found = sensorIds.constFind(id);
        if (found != sensorIds.cend()) {
            return *found;
        }
        const auto value = u"s%1"_s.arg(sensorIds.size() + 1);
        sensorIds.insert(id, value);
        return value;
    };
    const telemetry::RenoirQ0Observation* q0Observation = nullptr;
    const telemetry::RenoirMetricsObservation* renoirMetrics = nullptr;
    if (snapshot.experimentalEnabled) {
        for (const auto& source : snapshot.sources) {
            if (source.id != u"amdgpu-renoir-metrics" || !source.telemetry)
                continue;
            if (source.telemetry->renoirQ0)
                q0Observation = &*source.telemetry->renoirQ0;
            if (source.telemetry->renoirMetrics) {
                const auto& frame = *source.telemetry->renoirMetrics;
                constexpr auto age = std::chrono::duration_cast<std::chrono::nanoseconds>(telemetry::renoirQ0MaxAge).count();
                if (snapshot.capturedMonotonicNs >= frame.monotonicNs
                    && snapshot.capturedMonotonicNs - frame.monotonicNs < static_cast<quint64>(age))
                    renoirMetrics = &frame;
            }
            break;
        }
    }
    QJsonArray rows;
    for (const auto& row : snapshot.rows) {
        if (cancelled && cancelled()) {
            return {};
        }
        const auto& id = row.binding.reportId;
        const auto& source = row.binding.sensor.source;
        const bool isSensor = !source.isEmpty();
        QJsonObject entry{{u"id"_s, id}, {u"position"_s, row.position},
            {u"parent_id"_s, row.parentId.isEmpty() ? QJsonValue::Null : QJsonValue(row.parentId)},
            {u"kind"_s, isSensor ? u"sensor"_s : u"group"_s}, {u"name"_s, privacy.clean(row.name)},
            {u"current"_s, jsonValue(row.current, privacy)}, {u"display_current"_s, textValue(row.display, privacy)},
            {u"unit"_s, textValue(row.unit, privacy)},
            {u"status"_s, row.status ? QJsonValue(readingState(*row.status))
                : isSensor ? QJsonValue(u"unavailable"_s) : QJsonValue::Null}};
        if (isSensor) {
            const auto family = sourceName(source);
            entry.insert(u"source"_s, family);
            if (family != u"other" && family != u"storage-smart" && family != u"storage-ata") {
                entry.insert(u"channel"_s, textValue(row.binding.sensor.channel, privacy));
                entry.insert(u"quantity"_s, textValue(row.binding.sensor.quantity, privacy));
            }
            entry.insert(u"sensor_id"_s, localId(row.binding.sensor));
            tableRows.insert(row.binding.sensor, id);
            const auto device = inventory.devicesByRow.value(id);
            entry.insert(u"device_id"_s, device.isEmpty() ? QJsonValue::Null : QJsonValue(device));
        }
        if (row.binding.sensor.source == u"amdgpu-renoir-metrics"
            && row.binding.sensor.channel.startsWith(u"renoir_q0/")) {
            entry.insert(u"source"_s, u"amdgpu_renoir_q0"_s);
            entry.insert(u"channel"_s, row.binding.sensor.channel.sliced(10));
            using enum telemetry::RenoirQ0State;
            constexpr auto maxAge = std::chrono::duration_cast<std::chrono::nanoseconds>(telemetry::renoirQ0MaxAge).count();
            if (q0Observation && (q0Observation->state == Fresh || q0Observation->state == Duplicate)
                && q0Observation->snapshot && row.q0MonotonicNs == q0Observation->snapshot->monotonicNs
                && snapshot.capturedMonotonicNs >= *row.q0MonotonicNs
                && snapshot.capturedMonotonicNs - *row.q0MonotonicNs < static_cast<quint64>(maxAge)) {
                entry.insert(u"amdgpu_q0"_s, diagnostics::renoirQ0FrameIdentity(*q0Observation->snapshot));
            } else {
                entry.insert(u"current"_s, QJsonValue::Null);
                entry.insert(u"display_current"_s, u"—"_s);
                entry.insert(u"status"_s, u"unavailable"_s);
            }
        } else if (source == u"amdgpu-renoir-metrics" && !row.binding.sensor.channel.startsWith(u"mem_info_")) {
            entry.insert(u"channel"_s, row.binding.sensor.channel);
            if (renoirMetrics && row.timestamp == renoirMetrics->sampledAt)
                entry.insert(u"system_clock_counter"_s, diagnostics::unsignedValue(renoirMetrics->boottimeNs));
        }
        if (row.timestamp.isValid()) {
            entry.insert(u"sampled_at"_s, timeText(row.timestamp));
        }
        if (row.monotonicNs)
            entry.insert(u"sampled_monotonic_ns"_s, QString::number(*row.monotonicNs));
        if (row.inputFault) {
            entry.insert(u"input_fault"_s, true);
        }
        if (const auto& location = row.location) {
            const auto number = [](const std::optional<int>& value) {
                return value ? QJsonValue(*value) : QJsonValue(QJsonValue::Null);
            };
            entry.insert(u"physical_location"_s, QJsonObject{{u"domain"_s, code(location->domain)},
                {u"package"_s, number(location->package)}, {u"die"_s, number(location->die)},
                {u"slot"_s, number(location->slot)}});
        }
        if (row.displayGroup) {
            entry.insert(u"display_group"_s, code(*row.displayGroup));
        }
        if (const auto& frequency = row.frequencyDetails) {
            const auto number = [](std::optional<quint64> value) {
                return value ? QJsonValue(static_cast<qint64>(*value)) : QJsonValue(QJsonValue::Null);
            };
            entry.insert(u"cpu_frequency"_s, QJsonObject{
                {u"driver"_s, frequency->driver},
                {u"driver_mode"_s, frequency->driver == u"intel_pstate" ? u"active"_s
                    : frequency->driver == u"intel_cpufreq" ? u"passive"_s : u"acpi"_s},
                {u"scaling_cur_freq_semantics"_s, frequency->driver == u"intel_pstate"
                    ? u"average_pstate_or_arch_value"_s : u"policy_value"_s},
                {u"hardware_current_khz"_s, number(frequency->hardwareCurrentKHz)},
                {u"hardware_average_khz"_s, number(frequency->hardwareAverageKHz)},
                {u"userspace_request_khz"_s, number(frequency->requestedKHz)},
                {u"hwp_enabled"_s, frequency->intelHwpEnabled ? QJsonValue(*frequency->intelHwpEnabled)
                    : QJsonValue(QJsonValue::Null)}});
        }
        static constexpr std::array<QStringView, 3> statistics{u"minimum", u"maximum", u"average"};
        for (std::size_t i = 0; i < statistics.size(); ++i) {
            const auto value = jsonValue(row.statistics[i], privacy);
            if (!value.isNull()) {
                entry.insert(statistics[i].toString(), value);
            }
        }
        if (!row.statisticsUnit.isEmpty() && row.statisticsUnit != row.unit) {
            entry.insert(u"statistics_unit"_s, textValue(row.statisticsUnit, privacy));
        }
        rows.append(entry);
    }

    QHash<QString, QJsonObject> rowsById;
    for (const auto& value : rows) {
        const auto row = value.toObject();
        rowsById.insert(row.value(u"id"_s).toString(), row);
    }
    QJsonArray channels;
    for (const auto& value : inventory.channels) {
        auto channel = value.toObject();
        QJsonArray ids;
        for (const auto& row : channel.value(u"row_ids"_s).toArray()) {
            const auto id = rowsById.value(row.toString()).value(u"sensor_id"_s);
            if (id.isString() && !ids.contains(id))
                ids.append(id);
        }
        channel.insert(u"sensor_ids"_s, ids);
        channels.append(channel);
    }
    QJsonArray sources;
    QJsonArray queries;
    qsizetype monitored = 0;
    qsizetype available = 0;
    qsizetype outsideTable = 0;
    for (const auto& source : snapshot.sources) {
        if (cancelled && cancelled()) {
            return {};
        }
        const auto name = sourceName(source.id);
        const auto reason = sourceReason(source);
        QJsonObject entry{{u"source"_s, name}, {u"state"_s, sourceState(source.state)},
                          {u"detected"_s, source.detected}, {u"available"_s, source.available}};
        if (!source.diagnostic.isEmpty() || source.failedOperation
            || source.state == MonitoringStatus::State::NoSensors || source.state == MonitoringStatus::State::Degraded) {
            entry.insert(u"reason"_s, reason);
        }
        if (source.failedOperation) {
            entry.insert(u"failed_operation"_s, *source.failedOperation == SensorOperation::Read ? u"read"_s : u"discover"_s);
        }
        monitored += source.detected;
        available += source.available;
        QJsonArray sensors;
        for (const auto& channel : source.channels) {
            const auto row = tableRows.value(channel.id);
            outsideTable += row.isEmpty();
            // The original component key can contain a drive serial, a MAC or a GPU UUID.
            QJsonObject sensor{{u"sensor_id"_s, localId(channel.id)},
                {u"row_id"_s, row.isEmpty() ? QJsonValue::Null : QJsonValue(row)},
                {u"name"_s, textValue(channel.name, privacy)}, {u"component_name"_s, textValue(channel.component, privacy)},
                {u"channel"_s, textValue(channel.id.channel, privacy)}, {u"quantity"_s, textValue(channel.id.quantity, privacy)},
                {u"status"_s, channel.status ? readingState(*channel.status) : u"waiting"_s},
                {u"available"_s, channel.fresh}, {u"affects_status"_s, channel.affectsStatus()}};
            const auto rowData = rowsById.value(row);
            for (const auto& key : {u"unit"_s, u"current"_s, u"sampled_at"_s, u"sampled_monotonic_ns"_s, u"device_id"_s}) {
                if (rowData.contains(key))
                    sensor.insert(key, rowData.value(key));
            }
            if (!sensor.contains(u"device_id"_s)) {
                const auto disk = inventory.storageDevicesByComponent.value(channel.id.component);
                if (!disk.isEmpty())
                    sensor.insert(u"device_id"_s, disk);
            }
            if (row.isEmpty() && !(source.id == u"amdgpu-renoir-metrics" && channel.id.channel.startsWith(u"renoir_q0/"))) {
                const auto& reading = channel.lastReading;
                sensor.insert(u"unit"_s, textValue(reading && !reading->unit.isEmpty() ? reading->unit : channel.unit, privacy));
                sensor.insert(u"current"_s, reading ? jsonValue(sensorValue(*reading, {}), privacy) : QJsonValue::Null);
                if (reading && reading->receivedAt.isValid())
                    sensor.insert(u"sampled_at"_s, timeText(reading->receivedAt));
                if (reading && reading->sampledAt)
                    sensor.insert(u"sampled_monotonic_ns"_s, QString::number(std::chrono::duration_cast<std::chrono::nanoseconds>(
                        reading->sampledAt->time_since_epoch()).count()));
            }
            sensor.insert(u"publication"_s, row.isEmpty() ? u"no_model_row"_s : u"model_row_present"_s);
            sensor.insert(u"publication_reason"_s, !row.isEmpty() ? u"linked_by_sensor_id"_s
                : channel.fresh ? u"read_without_model_row"_s : MonitoringStatus::reasonCode(channel.reason));
            if (!channel.fresh) {
                sensor.insert(u"reason"_s, MonitoringStatus::reasonCode(channel.reason));
                sensor.insert(u"reason_scope"_s, MonitoringStatus::sourceLevel(channel.reason) ? u"source"_s : u"sensor"_s);
            }
            if (channel.logicalCpu) {
                sensor.insert(u"logical_cpu"_s, *channel.logicalCpu);
            }
            if (channel.staticReading) {
                sensor.insert(u"catalog_snapshot"_s, true);
            }
            sensors.append(sensor);
        }
        if (source.telemetry) {
            for (const auto& query : source.telemetry->queries) {
                auto record = query.result;
                record.insert(u"source"_s, name);
                if (auto device = record.value(u"device"_s).toObject(); !device.isEmpty()) {
                    for (const auto& key : {u"name"_s, u"driver"_s, u"vbios"_s}) {
                        if (device.contains(key))
                            device.insert(key, privacy.clean(device.value(key).toString()));
                    }
                    record.insert(u"device"_s, device);
                }
                const auto row = query.sensor ? tableRows.value(*query.sensor) : QString{};
                record.insert(u"row_id"_s, row.isEmpty() ? QJsonValue::Null : QJsonValue(row));
                if (query.sensor) {
                    record.insert(u"sensor_id"_s, localId(*query.sensor));
                    record.insert(u"quantity"_s, textValue(query.sensor->quantity, privacy));
                    const auto deviceId = inventory.devicesByRow.value(row);
                    if (!deviceId.isEmpty())
                        record.insert(u"device_id"_s, deviceId);
                }
                if (!record.contains(u"device_id"_s) && !query.storageComponent.isEmpty()) {
                    const auto device = inventory.storageDevicesByComponent.value(query.storageComponent);
                    if (!device.isEmpty())
                        record.insert(u"device_id"_s, device);
                }
                record.insert(u"publication"_s, row.isEmpty() ? u"no_model_row"_s : u"model_row_present"_s);
                if (!record.contains(u"publication_reason"_s)) {
                    const auto status = record.value(u"status"_s).toString();
                    record.insert(u"publication_reason"_s, !row.isEmpty() ? u"linked_by_sensor_id"_s
                        : status == u"read" ? u"read_without_model_row"_s : status);
                }
                queries.append(record);
            }
        }
        entry.insert(u"sensors"_s, sensors);
        entry.insert(u"affects_status"_s, source.state == MonitoringStatus::State::Error
            || source.state == MonitoringStatus::State::Stopped || source.state == MonitoringStatus::State::Degraded);
        if (source.failedOperation || reason == u"access_denied") {
            const auto cause = reason == u"access_denied" ? DiagnosticIssueReason::AccessDenied
                : source.failedOperation == SensorOperation::Read ? DiagnosticIssueReason::ReadError
                : DiagnosticIssueReason::DiscoveryError;
            const DiagnosticIssue issue{DiagnosticSection::Sources, cause, name};
            if (!result.issues.contains(issue)) {
                result.issues.append(issue);
            }
        }
        sources.append(entry);
    }
    QJsonArray issues;
    for (const auto& issue : result.issues) {
        QJsonObject entry{{u"section"_s, issueSection(issue.section)}, {u"reason"_s, issueReason(issue.reason)}};
        if (!issue.source.isEmpty()) {
            entry.insert(u"source"_s, issue.source);
        }
        issues.append(entry);
    }
    result.hardwarePrefix = diagnosticHardwarePrefix(inventory.platform);
    QJsonObject report{
        {u"schema_version"_s, 1}, {u"captured_at"_s, timeText(snapshot.capturedAt)},
        {u"application_version"_s, applicationBuildVersion()},
        {u"os"_s, privacy.clean(QSysInfo::prettyProductName())}, {u"kernel"_s, privacy.clean(QSysInfo::kernelVersion())},
        {u"partial"_s, result.isPartial()}, {u"issues"_s, issues},
        {u"table_coverage"_s, QJsonObject{{u"rows"_s, snapshot.rows.size()}, {u"sensors"_s, snapshot.sensorCount},
            {u"rows_without_sensor_id"_s, snapshot.rows.size() - snapshot.sensorCount},
            {u"monitored_sensors_outside_table"_s, outsideTable}}},
        {u"monitoring"_s, QJsonObject{{u"detected"_s, monitored}, {u"available"_s, available}}},
        {u"ui_layout"_s, snapshot.uiLayout},
        {u"platform"_s, inventory.platform}, {u"cpu_platform"_s, cpuPlatform}, {u"sections"_s, inventory.sections},
        {u"cpu_capabilities"_s, telemetry->capabilities}, {u"telemetry_selection"_s, telemetry->selection},
        {u"telemetry_profiles"_s, telemetry->profiles}, {u"telemetry_lifecycle"_s, telemetry->lifecycle},
        {u"devices"_s, inventory.devices}, {u"channels"_s, channels}, {u"sources"_s, sources},
        {u"query_observations"_s, queries},
        {u"sensor_verifications"_s, filterSensorVerificationDetails(snapshot.sensorVerifications, false, false)},
        {u"rows"_s, rows}
    };
    if (roots.sys == u"/sys" && roots.proc == u"/proc"
        && inventory.platform.value(u"board_name"_s).toObject().value(u"value"_s) == u"G713IC"_s) {
        QByteArray refusal;
        const auto umc = readHostRenoirUmcTimingSnapshot(&refusal);
        QJsonObject status{
            {u"availability"_s, readHostRenoirUmcAvailability()},
            {u"path"_s, u"/run/lhm-umc/renoir-timings-v3"_s},
            {u"status"_s, umc ? u"ready"_s : u"unavailable"_s},
            {u"boot_id"_s, QString::fromLatin1(umcBootId())},
            {u"kernel_release"_s, QSysInfo::kernelVersion()},
            {u"kernel_signature"_s, QString::fromLatin1(sysfsInput::readFile(u"/proc/version_signature"_s, 256).data.trimmed())},
        };
        if (umc) {
            status.insert(u"profile"_s, QString::fromLatin1(umc->profile));
            QJsonArray channels;
            for (const auto& channel : umc->channels) {
                QJsonArray words;
                for (const auto& word : channel.raw.split(' '))
                    words.append(QString::fromLatin1(word));
                channels.append(words);
            }
            status.insert(u"channels_raw_words"_s, channels);
        } else {
            status.insert(u"reason"_s, QString::fromLatin1(refusal));
        }
        report.insert(u"renoir_umc"_s, status);
    }
    // The baseline carries applicability only. Automatic diagnostics fill in
    // the publications captured during its own run.
    report.insert(u"amd_pm_table"_s, diagnostics::PmTableCapture{}.report(report, {}, false));
    const auto q0 = diagnostics::renoirQ0Diagnostic(report, q0Observation, snapshot.experimentalEnabled, snapshot.capturedMonotonicNs);
    if (!q0.isEmpty())
        report.insert(u"amd_renoir_q0"_s, q0);
    if (renoirMetrics) {
        report.insert(u"amd_renoir_gpu_metrics"_s, QJsonObject{
            {u"source"_s, u"amdgpu_gpu_metrics"_s}, {u"format_revision"_s, 2}, {u"content_revision"_s, 2},
            {u"system_clock_counter"_s, diagnostics::unsignedValue(renoirMetrics->boottimeNs)},
            {u"sampled_at"_s, timeText(renoirMetrics->sampledAt)},
            {u"raw_hex"_s, QString::fromLatin1(renoirMetrics->bytes.toHex())}
        });
    }
    return QJsonDocument(report);
}
}

DiagnosticReport buildDiagnosticReport(const DiagnosticSnapshot& snapshot, const DiagnosticRoots& roots,
                                       const std::function<bool()>& cancelled)
{
    DiagnosticReport report;
    report.json = assembleReport(snapshot, roots, report, cancelled).toJson();
    report.sensorVerificationDetails = snapshot.sensorVerifications;
    return report;
}

QJsonDocument collectDiagnosticReport(const SensorTreeModel& model, const SensorPanelLayout& table,
                                       const MonitoringStatus& status, const DiagnosticRoots& roots)
{
    DiagnosticReport summary;
    return assembleReport(*captureDiagnosticSnapshot(model, table, status), roots, summary);
}

bool DiagnosticReport::save(const QString& path, QString* error) const
{
    QSaveFile file(path);
    const bool saved = file.open(QIODevice::WriteOnly) && file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)
        && file.write(json) == json.size() && file.commit();
    if (error)
        *error = saved ? QString{} : file.errorString();
    return saved;
}

QByteArray DiagnosticReport::jsonWithVerificationDetails(bool includeComments, bool includeLogs) const
{
    if ((!includeComments && !includeLogs) || sensorVerificationDetails.isEmpty())
        return json;
    auto report = QJsonDocument::fromJson(json).object();
    report.insert(u"sensor_verifications"_s,
                  filterSensorVerificationDetails(sensorVerificationDetails, includeComments, includeLogs));
    return QJsonDocument(report).toJson();
}
}
