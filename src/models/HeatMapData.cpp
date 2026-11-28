#include "models/HeatMapData.h"
#include "models/SensorTreeModel.h"

#include <QCoreApplication>
#include <QMap>
#include <QSet>
#include <algorithm>
#include <cmath>
#include <limits>
#include <tuple>

namespace lhm {
namespace {
bool isCpuCoreLoad(const SensorId& id)
{
    return id.source == u"system-telemetry" && id.channel == u"core" && id.quantity == u"core-utilization";
}

bool isCpuThreadLoad(const SensorId& id)
{
    return id.source == u"system-telemetry" && id.component.startsWith(u"cpu/")
        && id.channel != u"cpu" && id.quantity == u"utilization";
}

bool isCoreTemperature(const SensorId& id)
{
    return id.source == u"rsmu-pm" && id.quantity == u"temperature" && id.channel.startsWith(u"slot-");
}

bool isCcdTemperature(const SensorId& id)
{
    return id.source == u"libsensors" && id.quantity == u"temperature" && id.component.startsWith(u"k10temp@");
}

bool isCorePower(const SensorId& id)
{
    return id.source == u"rapl-power" && id.quantity == u"power" && id.channel == u"rapl-energy-window";
}

bool isCoreFrequencySensor(const SensorId& id)
{
    return id.source == u"system-telemetry" && id.channel == u"core" && id.quantity == u"core-frequency";
}

bool isEffectiveClock(const SensorId& id)
{
    return id.source == u"system-telemetry" && id.component.startsWith(u"cpu/")
        && id.channel == u"aperf-window" && id.quantity == u"effective-frequency";
}

bool isBusyClock(const SensorId& id)
{
    return id.source == u"system-telemetry" && id.component.startsWith(u"cpu/")
        && id.channel == u"aperf-mperf-window" && id.quantity == u"busy-frequency";
}

bool isL3Clock(const SensorId& id)
{
    return id.source == u"rsmu-pm" && id.quantity == u"frequency" && id.channel.startsWith(u"l3-clock/ccd");
}

bool isGpuUtilization(const SensorId& id)
{
    return id.source == u"nvidia-nvml" && id.quantity == u"gpu-utilization" && id.channel == u"gpu";
}

bool isStorageBusy(const SensorId& id)
{
    return id.source == u"storage-activity" && id.quantity == u"storage-activity" && id.channel == u"busy";
}
}

std::optional<HeatMapSourceKind> heatMapGroupForSensor(const SensorId& id)
{
    using Kind = HeatMapSourceKind;
    if (id.source == u"system-telemetry") {
        if (isCpuThreadLoad(id)) return Kind::LogicalThreads;
        if (isCpuCoreLoad(id)) return Kind::PhysicalCores;
        if (isCoreFrequencySensor(id)) return Kind::CoreFrequency;
        if (isEffectiveClock(id)) return Kind::EffectiveClock;
        if (isBusyClock(id)) return Kind::BusyClock;
    } else if (id.source == u"rsmu-pm") {
        if (isCoreTemperature(id)) return Kind::CoreTemperature;
        if (isL3Clock(id)) return Kind::L3Clock;
    } else if (isCcdTemperature(id)) {
        return Kind::CcdTemperature;
    } else if (isCorePower(id)) {
        return Kind::CorePower;
    } else if (isGpuUtilization(id)) {
        return Kind::GpuUtilization;
    } else if (isStorageBusy(id)) {
        return Kind::StorageBusy;
    }
    return std::nullopt;
}

namespace {
std::optional<int> topologyNumber(const QModelIndex& row, const SensorId& id)
{
    // The coordinator fills this role from PhysicalCpuCore::core or LogicalCpuTopology::number
    // for these catalog entries.
    if (isCpuCoreLoad(id) || isCpuThreadLoad(id) || isCoreFrequencySensor(id) || isEffectiveClock(id) || isBusyClock(id)) {
        bool valid = false;
        const int number = row.data(SensorTreeModel::DisplayOrderRole).toInt(&valid);
        if (valid && number >= 0) {
            return number;
        }
    }
    return std::nullopt;
}

HeatMapCell loadCell(const SensorTreeModel& model, const QModelIndex& row, const SensorId& id,
                     std::optional<int> number, const HeatMapData& map)
{
    HeatMapCell cell{id, row.data().toString(), number, std::nullopt, SensorStatus::Unavailable};
    if (isCpuCoreLoad(id) || isCoreFrequencySensor(id)) {
        bool valid = false;
        const int package = row.data(SensorTreeModel::CpuPackageRole).toInt(&valid);
        if (valid) {
            cell.cpuPackage = package;
        }
    }
    if (const auto* reading = model.currentReading(row)) {
        cell.status = reading->status;
        if (reading->unit == map.unit && reading->value && std::isfinite(*reading->value)) {
            if (reading->isFresh()) {
                cell.value = reading->value;
            } else if (reading->status == SensorStatus::Stale) {
                cell.staleValue = reading->value;
            }
        }
        if (reading->isFresh() && reading->unit == map.unit && !reading->value) {
            cell.rawValue = reading->memoryBytes();
            if (!cell.rawValue) {
                if (const auto* storage = reading->storageValue()) {
                    if (const auto* counter = std::get_if<quint64>(&storage->value))
                        cell.rawValue = *counter;
                }
            }
            if (cell.rawValue)
                cell.value = static_cast<double>(*cell.rawValue);
        }
    }
    return cell;
}

template<typename Visit>
void visitRows(const SensorTreeModel& model, const QModelIndex& parent, const Visit& visit)
{
    for (int i = 0; i < model.rowCount(parent); ++i) {
        const auto row = model.index(i, SensorTreeModel::Sensor, parent);
        const auto id = row.data(SensorTreeModel::SensorIdRole).value<SensorId>();
        visit(row, id);
        visitRows(model, row, visit);
    }
}

void includeRange(std::optional<ScalarRange>& total, const ScalarRange& range)
{
    if (total) {
        total->minimum = std::min(total->minimum, range.minimum);
        total->maximum = std::max(total->maximum, range.maximum);
    } else {
        total = range;
    }
}

void sortCpuCells(HeatMapData& map)
{
    // Several packages can have the same core or CCD number.
    std::ranges::sort(map.cells, {}, [](const HeatMapCell& cell) {
        return std::tuple{cell.number, QStringView(cell.id.component), QStringView(cell.id.channel)};
    });
    QHash<QString, QSet<int>> packages;
    QHash<QString, int> counts;
    for (const auto& cell : std::as_const(map.cells)) {
        if (cell.cpuPackage) {
            packages[cell.name].insert(*cell.cpuPackage);
        }
        ++counts[cell.name];
    }
    for (auto& cell : map.cells) {
        if (packages.value(cell.name).size() < 2) {
            cell.cpuPackage.reset();
            if (counts.value(cell.name) > 1 && cell.id.source == u"libsensors") {
                cell.deviceIdentity = cell.id.component;
            }
        }
    }
}

struct CpuScaleRule {
    bool (*matches)(const SensorId&);
    const char* unit;
    double step;
    std::optional<CpuSensorLocation::Scope> scope;
    bool zeroMinimum = false;
};

std::optional<CpuScaleRule> cpuScaleRule(CpuHeatMapGroup group)
{
    using Scope = CpuSensorLocation::Scope;
    switch (group) {
    case CpuHeatMapGroup::CoreTemperature: return CpuScaleRule{isCoreTemperature, "°C", 5.0, Scope::Core};
    case CpuHeatMapGroup::CcdTemperature: return CpuScaleRule{isCcdTemperature, "°C", 5.0, Scope::Ccd};
    case CpuHeatMapGroup::CorePower: return CpuScaleRule{isCorePower, "W", 1.0, Scope::Core, true};
    case CpuHeatMapGroup::EffectiveClock: return CpuScaleRule{isEffectiveClock, "MHz", 100.0, std::nullopt, true};
    case CpuHeatMapGroup::BusyClock: return CpuScaleRule{isBusyClock, "MHz", 100.0, std::nullopt};
    case CpuHeatMapGroup::L3Clock: return CpuScaleRule{isL3Clock, "MHz", 100.0, Scope::Ccd};
    default: return std::nullopt;
    }
}

HeatMapData scaledCpuHeatMap(const SensorTreeModel& model, CpuHeatMapGroup group, const CpuScaleRule& rule,
                             std::optional<ScalarRange>* session)
{
    HeatMapData map;
    map.unit = QString::fromUtf8(rule.unit);
    const bool temperature = isTemperatureUnit(map.unit);
    if (map.unit == u"MHz") {
        map.decimalPlaces = 1;
    }
    std::optional<ScalarRange> confirmed;
    std::optional<ScalarRange> observed;
    bool allConfirmed = true;
    visitRows(model, {}, [&](const QModelIndex& row, const SensorId& id) {
        if (!rule.matches(id) || row.data(SensorTreeModel::SensorUnitRole) != map.unit) {
            return;
        }
        std::optional<int> number;
        std::optional<int> package;
        if (rule.scope) {
            const auto locationData = row.data(SensorTreeModel::CpuSensorLocationRole);
            if (!locationData.isValid()) {
                return;
            }
            const auto location = locationData.value<CpuSensorLocation>();
            if (location.scope != *rule.scope || location.number < 0) {
                return;
            }
            number = location.number;
            package = location.package;
        } else {
            number = topologyNumber(row, id);
        }
        if (!number) {
            return;
        }
        auto cell = loadCell(model, row, id, number, map);
        cell.cpuPackage = package;
        const auto precision = row.data(SensorTreeModel::DecimalPlacesRole);
        if (map.decimalPlaces && precision.isValid()) {
            map.decimalPlaces = std::max(map.decimalPlaces.value_or(0), precision.toInt());
        }
        const auto extrema = group == CpuHeatMapGroup::CoreTemperature
            ? model.confirmedCoreSessionExtrema(row, map.unit) : model.sessionExtrema(row, map.unit);
        if (extrema) {
            includeRange(observed, *extrema);
        } else if (cell.value) {
            includeRange(observed, {*cell.value, *cell.value});
        }
        map.cells.append(std::move(cell));

        const auto scale = model.sensorScale(row);
        // Per-sensor fallback scales must not replace a group’s shared session range.
        if (scale && (scale->source == SensorScaleSource::Hardware || scale->source == SensorScaleSource::Manual)) {
            includeRange(confirmed, {static_cast<double>(scale->minimum), static_cast<double>(scale->maximum)});
        } else {
            allConfirmed = false;
        }
    });
    sortCpuCells(map);
    if (allConfirmed && confirmed) {
        map.minimum = temperature ? 0.0 : confirmed->minimum;
        map.maximum = temperature && confirmed->maximum <= 0 ? rule.step : confirmed->maximum;
        return map;
    }

    if (session && !map.cells.isEmpty()) {
        if (observed) {
            includeRange(*session, *observed);
        }
        observed = *session;
    }
    map.adaptiveScale = true;
    map.scaleConfirmed = false;
    if (observed) {
        const double roundedMinimum = rule.zeroMinimum ? 0.0 : std::floor(observed->minimum / rule.step) * rule.step;
        map.minimum = temperature ? 0.0 : roundedMinimum;
        const double upper = temperature || rule.zeroMinimum ? std::max(0.0, observed->maximum) : observed->maximum;
        map.maximum = std::ceil(upper / rule.step) * rule.step;
        if (map.maximum == roundedMinimum || map.maximum == map.minimum) {
            map.maximum += rule.step;
        }
        map.scaleConfirmed = std::isfinite(map.minimum) && std::isfinite(map.maximum) && map.minimum < map.maximum;
    }
    return map;
}
}

SensorId cpuGroupFavoriteId(const QModelIndex& group)
{
    if (!group.parent().isValid() || group.data(SensorTreeModel::ComponentAbbreviationRole).isValid()) {
        return {};
    }
    const auto key = group.data(SensorTreeModel::GroupIdRole).toString();
    return key.isEmpty() ? SensorId{} : SensorId{QStringLiteral("cpu-heat-map"), key,
        QStringLiteral("group"), QStringLiteral("heat-map")};
}

bool canTrackCpuGroup(const SensorTreeModel& model, const QModelIndex& group)
{
    if (!isCpuGroupFavorite(cpuGroupFavoriteId(group)))
        return false;
    using Model = SensorTreeModel;
    bool hasSensors = false;
    bool cpuOnly = true;
    visitRows(model, group, [&](const QModelIndex& row, const SensorId& id) {
        if (!cpuOnly || !validUserSensorId(id))
            return;
        hasSensors = true;
        const auto topology = row.data(Model::CpuSensorLocationRole);
        if (topology.isValid()) {
            const auto cpu = topology.value<CpuSensorLocation>();
            cpuOnly = cpu.package && *cpu.package >= 0 && cpu.number >= 0
                && (cpu.scope == CpuSensorLocation::Core
                    || (cpu.scope == CpuSensorLocation::Thread && cpu.core && *cpu.core >= 0));
            return;
        }
        const auto physical = row.data(Model::PhysicalLocationRole).value<SensorPhysicalLocation>();
        // A firmware core slot identifies the type of channel even before it is mapped to a Linux core.
        cpuOnly = physical.domain == SensorPhysicalDomain::CpuCoreSlot && physical.slot && *physical.slot >= 0;
    });
    return hasSensors && cpuOnly && !cpuGroupHeatMapMetrics(model, group).isEmpty();
}

QList<CpuGroupHeatMapMetric> cpuGroupHeatMapMetrics(const SensorTreeModel& model, const QModelIndex& group)
{
    if (!isCpuGroupFavorite(cpuGroupFavoriteId(group))) {
        return {};
    }
    using Model = SensorTreeModel;
    using Layout = CpuGroupHeatMapMetric::Layout;
    const auto locationOf = [](const QModelIndex& row) {
        return row.data(Model::CpuSensorLocationRole).value<CpuSensorLocation>();
    };
    QMap<QString, CpuGroupHeatMapMetric> metrics;
    QSet<SensorId> seen;
    visitRows(model, group, [&](const QModelIndex& row, const SensorId& id) {
        const auto topology = row.data(Model::CpuSensorLocationRole);
        const auto unit = row.data(Model::SensorUnitRole).toString();
        if (!validUserSensorId(id) || unit.isEmpty() || seen.contains(id) || !model.numericHistorySupport(row).value_or(false)) {
            return;
        }
        seen.insert(id);
        const auto location = locationOf(row);
        const bool hasCpuTopology = topology.isValid() && location.package && location.number >= 0
            && location.scope != CpuSensorLocation::Ccd && (location.scope != CpuSensorLocation::Thread || location.core);
        if (!hasCpuTopology) {
            const auto physical = row.data(Model::PhysicalLocationRole).value<SensorPhysicalLocation>();
            const bool slot = physical.domain == SensorPhysicalDomain::CpuCoreSlot && physical.slot && *physical.slot >= 0;
            const auto key = (slot ? QStringLiteral("model/firmware-slots|") : QStringLiteral("model/readings|")) + unit;
            auto& metric = metrics[key];
            if (metric.rows.isEmpty()) {
                metric.key = key;
                metric.name = slot ? QCoreApplication::translate("SensorTreeModel", "Firmware slots")
                                   : QStringLiteral("%1 (%2)").arg(group.data().toString(), unit);
                metric.unit = unit;
                metric.layout = slot ? Layout::FirmwareSlots : Layout::CatalogOrder;
            }
            metric.rows.append(row);
            return;
        }
        const bool idle = id.quantity == u"cpu-idle";
        const auto key = QStringList{id.source, id.quantity, unit, QString::number(location.scope),
                                     idle ? id.channel : QString{}}.join(u'|');
        auto& metric = metrics[key];
        if (metric.rows.isEmpty()) {
            metric.key = key;
            metric.unit = unit;
            metric.name = group.data().toString();
            if (idle) {
                const auto state = id.channel.section(u'/', -1);
                metric.name = state;
                if (state == u"POLL") {
                    metric.name = QCoreApplication::translate("CpuPresentation", "Polling idle (POLL)");
                } else if (state == u"C1") {
                    metric.name = QCoreApplication::translate("CpuPresentation", "Idle (C1)");
                } else if (state == u"C2") {
                    metric.name = QCoreApplication::translate("CpuPresentation", "Deep idle (C2)");
                }
            }
            if (id.source == u"cpu-vid") {
                metric.name = id.quantity == u"ratio"
                    ? QCoreApplication::translate("SensorTreeModel", "Core frequency multipliers")
                    : QCoreApplication::translate("SensorTreeModel", "Core VIDs");
            }
        }
        metric.rows.append(row);
    });
    const auto key = [&](const QModelIndex& row) {
        const auto loc = locationOf(row);
        return std::tuple{*loc.package, loc.core.value_or(loc.number), loc.number};
    };
    QList<CpuGroupHeatMapMetric> result;
    for (auto& metric : metrics) {
        if (metric.layout == Layout::CpuTopology) {
            std::ranges::sort(metric.rows, {}, key);
            if (std::ranges::adjacent_find(metric.rows, [&](const auto& a, const auto& b) {
                    return key(a) == key(b);
                }) != metric.rows.end()) {
                continue;
            }
        } else if (metric.layout == Layout::FirmwareSlots) {
            std::ranges::stable_sort(metric.rows, {}, [](const QModelIndex& row) {
                const auto loc = row.data(Model::PhysicalLocationRole).value<SensorPhysicalLocation>();
                return std::pair{loc.package, loc.slot};
            });
        }
        result.append(std::move(metric));
    }
    std::ranges::stable_sort(result, {}, &CpuGroupHeatMapMetric::layout);
    return result;
}

HeatMapData cpuGroupHeatMapData(const SensorTreeModel& model, const CpuGroupHeatMapMetric& metric)
{
    using Model = SensorTreeModel;
    HeatMapData map;
    map.unit = metric.unit;
    if (metric.rows.isEmpty()) {
        return map;
    }
    std::optional<ScalarRange> bounds;
    bool adaptive = false;
    for (const auto& row : metric.rows) {
        if (map.unit != u"%") {
            if (const auto range = model.sensorScale(row, false); range && range->unit == map.unit) {
                includeRange(bounds, {static_cast<double>(range->minimum), static_cast<double>(range->maximum)});
                adaptive |= range->source == SensorScaleSource::Adaptive;
            }
        }
        const auto precision = row.data(Model::DecimalPlacesRole);
        if (precision.isValid())
            map.decimalPlaces = std::max(map.decimalPlaces.value_or(0), precision.toInt());
    }
    if (map.unit != u"%") {
        map.scaleConfirmed = bounds && bounds->minimum < bounds->maximum;
        map.adaptiveScale = adaptive;
        if (bounds) {
            map.minimum = bounds->minimum;
            map.maximum = bounds->maximum;
        }
    }
    if (metric.layout != CpuGroupHeatMapMetric::Layout::CpuTopology) {
        QHash<QString, int> names;
        for (const auto& row : metric.rows)
            ++names[row.data().toString()];
        for (const auto& row : metric.rows) {
            const auto id = row.data(Model::SensorIdRole).value<SensorId>();
            const auto loc = row.data(Model::PhysicalLocationRole).value<SensorPhysicalLocation>();
            auto cell = loadCell(model, row, id, loc.slot, map);
            if (names.value(cell.name) > 1)
                cell.deviceIdentity = id.component;
            cell.cpuPackage = loc.package;
            cell.exactToolTip = true;
            map.cells.append(std::move(cell));
        }
        return map;
    }
    const auto key = [](const CpuSensorLocation& loc) {
        return std::tuple{*loc.package, loc.core.value_or(loc.number), loc.number};
    };
    const auto setTopology = [](HeatMapCell& cell, const CpuSensorLocation& loc) {
        cell.name = loc.scope == CpuSensorLocation::Thread
            ? QCoreApplication::translate("SystemTelemetrySource", "Logical CPU %1").arg(loc.number)
            : QCoreApplication::translate("SystemTelemetrySource", "Core %1").arg(loc.number);
        cell.cpuPackage = loc.package;
        cell.exactToolTip = true;
    };
    QMap<std::tuple<int, int, int>, HeatMapCell> cells;
    QSet<int> packages;
    for (const auto& row : metric.rows) {
        const auto loc = row.data(Model::CpuSensorLocationRole).value<CpuSensorLocation>();
        const auto id = row.data(Model::SensorIdRole).value<SensorId>();
        auto cell = loadCell(model, row, id, loc.number, map);
        setTopology(cell, loc);
        packages.insert(*loc.package);
        cells.insert(key(loc), std::move(cell));
    }
    auto root = metric.rows.front().parent();
    while (root.parent().isValid() && !root.data(Model::ComponentAbbreviationRole).isValid()) {
        root = root.parent();
    }
    const auto scope = metric.rows.front().data(Model::CpuSensorLocationRole).value<CpuSensorLocation>().scope;
    visitRows(model, root, [&](const QModelIndex& row, const SensorId&) {
        const auto location = row.data(Model::CpuSensorLocationRole);
        if (!location.isValid()) {
            return;
        }
        auto loc = location.value<CpuSensorLocation>();
        if (!loc.package || !packages.contains(*loc.package)) {
            return;
        }
        // Known logical threads also confirm the existence of their physical core.
        if (scope == CpuSensorLocation::Core && loc.scope == CpuSensorLocation::Thread && loc.core) {
            loc = CpuSensorLocation{CpuSensorLocation::Core, *loc.core, loc.package};
        }
        if (loc.scope != scope || cells.contains(key(loc))) {
            return;
        }
        const auto locationKey = QStringLiteral("%1/%2").arg(*loc.package).arg(loc.number);
        HeatMapCell cell{{QStringLiteral("cpu-heat-map-cell"), metric.key, locationKey, QStringLiteral("missing")},
                         {}, loc.number, std::nullopt, SensorStatus::Unavailable};
        setTopology(cell, loc);
        cells.insert(key(loc), std::move(cell));
    });
    map.cells = cells.values();
    const int count = static_cast<int>(cells.size());
    const int target = static_cast<int>(std::ceil(std::sqrt(count)));
    map.fixedColumns = count;
    if (scope == CpuSensorLocation::Core) {
        map.fixedColumns = target;
    } else {
        // Choose a stable row width whose line breaks never separate SMT siblings.
        QList<int> breaks;
        for (auto it = cells.cbegin(), previous = it++; it != cells.cend(); previous = it++) {
            breaks.append(std::get<0>(previous.key()) != std::get<0>(it.key())
                || std::get<1>(previous.key()) != std::get<1>(it.key()));
        }
        for (int columns = 2; columns < count; ++columns) {
            if (std::abs(columns - target) >= std::abs(map.fixedColumns - target)) {
                continue;
            }
            bool fits = true;
            for (int boundary = columns; boundary < count; boundary += columns) {
                fits &= breaks.at(boundary - 1) != 0;
            }
            if (fits) {
                map.fixedColumns = columns;
            }
        }
    }
    return map;
}

HeatMapData cpuHeatMapData(const SensorTreeModel& model, CpuHeatMapGroup group, std::optional<ScalarRange>* session)
{
    if (const auto rule = cpuScaleRule(group)) {
        return scaledCpuHeatMap(model, group, *rule, session);
    }
    HeatMapData map;
    const bool frequency = group == CpuHeatMapGroup::CoreFrequency;
    if (frequency) {
        map.unit = QStringLiteral("MHz");
    }
    bool limitsComplete = true;
    CpuFrequencyRange range{std::numeric_limits<quint64>::max(), 0};
    visitRows(model, {}, [&](const QModelIndex& row, const SensorId& id) {
        bool matches = false;
        switch (group) {
        case CpuHeatMapGroup::PhysicalCores: matches = isCpuCoreLoad(id); break;
        case CpuHeatMapGroup::LogicalThreads: matches = isCpuThreadLoad(id); break;
        case CpuHeatMapGroup::CoreFrequency: matches = isCoreFrequencySensor(id); break;
        default: break;
        }
        if (!matches || row.data(SensorTreeModel::SensorUnitRole) != map.unit) {
            return;
        }
        if (const auto number = topologyNumber(row, id)) {
            map.cells.append(loadCell(model, row, id, number, map));
            if (frequency) {
                const auto* reading = model.currentReading(row);
                if (reading && reading->coreFrequencyRange
                    && reading->coreFrequencyRange->minimumKHz > 0
                    && reading->coreFrequencyRange->minimumKHz <= reading->coreFrequencyRange->maximumKHz) {
                    range.minimumKHz = std::min(range.minimumKHz, reading->coreFrequencyRange->minimumKHz);
                    range.maximumKHz = std::max(range.maximumKHz, reading->coreFrequencyRange->maximumKHz);
                } else {
                    limitsComplete = false;
                }
            }
        }
    });
    if (frequency) {
        map.scaleConfirmed = limitsComplete && !map.cells.isEmpty() && range.minimumKHz < range.maximumKHz;
        if (map.scaleConfirmed) {
            map.minimum = static_cast<double>(range.minimumKHz) / 1000.0;
            map.maximum = static_cast<double>(range.maximumKHz) / 1000.0;
        }
    }
    sortCpuCells(map);
    return map;
}

HeatMapData deviceHeatMapData(const SensorTreeModel& model, DeviceHeatMapGroup group)
{
    HeatMapData map;
    visitRows(model, {}, [&](const QModelIndex& row, const SensorId& id) {
        const bool matches = group == DeviceHeatMapGroup::GpuUtilization ? isGpuUtilization(id) : isStorageBusy(id);
        if (!matches || row.data(SensorTreeModel::SensorUnitRole) != map.unit) {
            return;
        }
        auto cell = loadCell(model, row, id, std::nullopt, map);
        auto device = row.parent();
        while (device.parent().isValid()) {
            device = device.parent();
        }
        if (const auto title = device.data().toString(); !title.isEmpty()) {
            cell.name = title;
        }
        map.cells.append(std::move(cell));
    });
    QHash<QString, int> names;
    for (const auto& cell : std::as_const(map.cells)) {
        ++names[cell.name];
    }
    for (auto& cell : map.cells) {
        if (names.value(cell.name) > 1) {
            cell.deviceIdentity = cell.id.component;
        }
    }
    std::ranges::sort(map.cells, {}, [](const HeatMapCell& cell) {
        return std::tie(cell.id.source, cell.id.component, cell.id.channel, cell.id.quantity);
    });
    return map;
}

std::optional<HeatMapData> sensorHeatMapData(const SensorTreeModel& model, const SensorId& id)
{
    if (!validUserSensorId(id)) {
        return std::nullopt;
    }
    const auto role = id.source == u"group-summary" ? SensorTreeModel::GroupSummaryIdRole : SensorTreeModel::SensorIdRole;
    const auto rows = model.match(model.index(0, SensorTreeModel::Sensor), role,
                                  QVariant::fromValue(id), 1, Qt::MatchExactly | Qt::MatchRecursive);
    if (rows.isEmpty()) {
        return std::nullopt;
    }
    const auto& row = rows.first();
    HeatMapData map;
    const auto* reading = model.currentReading(row);
    map.unit = row.data(SensorTreeModel::SensorUnitRole).toString();
    if (!row.data(SensorTreeModel::SensorUnitRole).isValid() && reading) {
        map.unit = reading->unit;
    }
    if (const auto scale = model.sensorScale(row)) {
        map.minimum = scale->minimum;
        map.maximum = scale->maximum;
        map.adaptiveScale = scale->source == SensorScaleSource::Adaptive;
    } else if (model.numericHistorySupport(row) == false) {
        return std::nullopt;
    } else {
        map.scaleConfirmed = false;
        map.adaptiveScale = true;
    }
    const auto precision = row.data(SensorTreeModel::DecimalPlacesRole);
    if (precision.isValid()) {
        map.decimalPlaces = precision.toInt();
    }
    map.cells.append(loadCell(model, row, id, topologyNumber(row, id), map));
    return map;
}
}
