#include "app/DefaultMonitoring.h"
#include "models/HeatMapData.h"
#include "models/SensorTreeModel.h"
#include "sensors/HardwareComponentDiscovery.h"
#include "sensors/NetworkIoSource.h"
#include "sensors/StorageInventory.h"
#include "sensors/SysfsInput.h"

#include <QDir>
#include <QFileInfo>
#include <QScopeGuard>
#include <QSet>
#include <algorithm>
#include <functional>
#include <limits>
#include <tuple>
#include <sys/sysmacros.h>

namespace lhm {
namespace {
using namespace Qt::StringLiterals;
using Model = SensorTreeModel;
using Visualization = FavoriteVisualizationMode;

QByteArray metadataFile(const QString& path, qsizetype limit = 1024 * 1024)
{
    const auto input = sysfsInput::readFile(path, limit);
    return input.status == SensorStatus::Fresh ? input.data : QByteArray{};
}

std::optional<quint64> deviceNumber(QByteArrayView text)
{
    const auto fields = text.toByteArray().trimmed().split(':');
    if (fields.size() != 2)
        return {};
    bool majorValid = false, minorValid = false;
    const auto majorNumber = fields[0].toUInt(&majorValid);
    const auto minorNumber = fields[1].toUInt(&minorValid);
    if (!majorValid || !minorValid || majorNumber == 0)
        return {};
    const auto number = makedev(majorNumber, minorNumber);
    if (major(number) != majorNumber || minor(number) != minorNumber)
        return {};
    return number;
}

QString rootDisk(const QString& proc, const QString& sys, const QString& udev)
{
    std::optional<quint64> rootNumber;
    for (const auto& line : metadataFile(proc + u"/self/mountinfo"_s).split('\n')) {
        const auto columns = line.simplified().split(' ');
        if (columns.size() < 10 || columns[4] != "/")
            continue;
        const auto number = deviceNumber(columns[2]);
        if (!number || (rootNumber && rootNumber != number))
            return {};
        rootNumber = number;
    }
    if (!rootNumber)
        return {};

    const auto disks = storage::inventory(sys, udev);
    const auto devices = QFileInfo(sys).canonicalFilePath() + u"/devices/"_s;
    const auto block = QFileInfo(sys + u"/dev/block/%1:%2"_s.arg(major(*rootNumber)).arg(minor(*rootNumber))).canonicalFilePath();
    if (block.isEmpty() || !block.startsWith(devices)
        || deviceNumber(metadataFile(block + u"/dev"_s, 64)) != rootNumber)
        return {};

    QSet<QString> visited;
    QSet<QString> keys;
    const std::function<bool(const QString&, int)> visit = [&](const QString& path, int depth) {
        if (depth > 32 || !path.startsWith(devices) || visited.contains(path))
            return false;
        visited.insert(path);
        const auto leave = qScopeGuard([&] { visited.remove(path); });
        if (QFileInfo::exists(path + u"/partition"_s))
            return visit(QFileInfo(path).absolutePath(), depth + 1);
        const QDir slaves(path + u"/slaves"_s);
        const auto children = slaves.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
        if (!children.isEmpty()) {
            for (const auto& child : children) {
                const auto canonical = QFileInfo(slaves.filePath(child)).canonicalFilePath();
                if (canonical.isEmpty() || !visit(canonical, depth + 1))
                    return false;
            }
            return true;
        }
        const auto number = deviceNumber(metadataFile(path + u"/dev"_s, 64));
        if (!number)
            return false;
        QSet<QString> matched;
        for (const auto& disk : disks) {
            for (const auto& candidate : disk.blocks) {
                if (candidate.number == *number && candidate.path == path)
                    matched.insert(disk.sensorKey);
            }
        }
        if (matched.size() != 1)
            return false;
        keys.unite(matched);
        return keys.size() == 1;
    };
    return visit(block, 0) && keys.size() == 1 ? *keys.cbegin() : QString{};
}

struct Routes {
    quint64 metric = std::numeric_limits<quint64>::max();
    QSet<QByteArray> names;

    void consider(const QByteArray& name, quint64 cost)
    {
        if (cost < metric) {
            names.clear();
            metric = cost;
        }
        if (cost == metric)
            names.insert(name);
    }
};

QString defaultNetwork(const QString& proc, const QString& sys)
{
    const auto active = [&](const QByteArray& name) {
        if (name.isEmpty() || name == "lo" || name.contains('/') || name == "." || name == "..")
            return false;
        const auto interface = sys + u"/class/net/"_s + QString::fromLocal8Bit(name);
        bool valid = false;
        const auto flags = metadataFile(interface + u"/flags"_s, 64).trimmed().toUInt(&valid, 16);
        return valid && (flags & 1) && !(flags & 8)
            && metadataFile(interface + u"/operstate"_s, 32).trimmed() == "up";
    };
    Routes v4, v6;
    for (const auto& line : metadataFile(proc + u"/net/route"_s).split('\n')) {
        const auto fields = line.simplified().split(' ');
        if (fields.size() < 11 || fields[1] != "00000000" || fields[7] != "00000000")
            continue;
        bool flagsValid = false, metricValid = false;
        const auto flags = fields[3].toUInt(&flagsValid, 16);
        const auto metric = fields[6].toULongLong(&metricValid);
        if (flagsValid && metricValid && (flags & 1) && !(flags & 0x200) && active(fields[0]))
            v4.consider(fields[0], metric);
    }
    for (const auto& line : metadataFile(proc + u"/net/ipv6_route"_s).split('\n')) {
        const auto fields = line.simplified().split(' ');
        if (fields.size() != 10 || fields[0] != QByteArray(32, '0') || fields[1] != "00"
            || fields[2] != QByteArray(32, '0') || fields[3] != "00")
            continue;
        bool flagsValid = false, metricValid = false;
        const auto flags = fields[8].toUInt(&flagsValid, 16);
        const auto metric = fields[5].toULongLong(&metricValid, 16);
        if (flagsValid && metricValid && (flags & 1) && !(flags & 0x200) && active(fields[9]))
            v6.consider(fields[9], metric);
    }
    const auto names = v4.names | v6.names;
    if (names.size() != 1)
        return {};
    const auto name = *names.cbegin();
    if (!active(name))
        return {};
    const auto interface = sys + u"/class/net/"_s + QString::fromLocal8Bit(name);
    const auto pci = QFileInfo(interface + u"/device"_s).canonicalFilePath();
    const auto devices = QFileInfo(sys).canonicalFilePath() + u"/devices/"_s;
    if (!pci.startsWith(devices))
        return {};
    const auto component = networkAdapterComponent(sys, pci);
    const auto endpoint = component ? physicalNetworkEndpoint(sys, pci) : std::nullopt;
    return endpoint && endpoint->name == name ? component->key : QString{};
}

bool idLess(const SensorId& a, const SensorId& b)
{
    return std::tie(a.source,a.component,a.channel,a.quantity) < std::tie(b.source,b.component,b.channel,b.quantity);
}

template<class Visitor>
void rows(const Model& model, const QModelIndex& parent, const Visitor& visitor)
{
    for (int i = 0; i < model.rowCount(parent); ++i) {
        const auto row = model.index(i, Model::Sensor, parent);
        visitor(row);
        rows(model, row, visitor);
    }
}

bool freshNumeric(const Model& model, const QModelIndex& row)
{
    if (!row.isValid() || row.data(Model::ExperimentalRole).toBool())
        return false;
    const auto* reading = model.currentReading(row);
    if (!reading || !reading->isFresh() || reading->inputFault)
        return false;
    if (reading->value)
        return std::isfinite(*reading->value);
    if (reading->memoryBytes())
        return true;
    const auto* storage = reading->storageValue();
    return storage && std::holds_alternative<quint64>(storage->value);
}

SensorId idOf(const QModelIndex& row) { return row.data(Model::SensorIdRole).value<SensorId>(); }

SensorPhysicalDomain domainOf(const QModelIndex& row)
{
    return row.data(Model::PhysicalLocationRole).value<SensorPhysicalLocation>().domain;
}

QString componentOf(QModelIndex row)
{
    for (; row.isValid(); row = row.parent()) {
        const auto component = row.data(Model::DiagnosticComponentRole).toString();
        if (!component.isEmpty())
            return component;
    }
    return {};
}

int cpuTemperatureRank(const QModelIndex& row)
{
    const auto id = idOf(row);
    if (id.source != u"libsensors" || id.quantity != u"temperature" || row.data(Model::SensorUnitRole).toString() != u"°C")
        return -1;
    const auto location = row.data(Model::CpuSensorLocationRole);
    if (location.isValid() || (domainOf(row) != SensorPhysicalDomain::Unknown
        && domainOf(row) != SensorPhysicalDomain::CpuPackage))
        return -1;
    int rank = -1;
    if (id.component.startsWith(u"k10temp@") && (id.channel == u"temp1" || id.channel == u"temp2"))
        rank = id.channel == u"temp1" ? 0 : 1; // Native Tctl, then native Tdie.
    if (id.component.startsWith(u"coretemp@") && id.channel == u"temp1")
        rank = 0; // coretemp reserves temp1_input for the package sensor.
    return rank < 0 ? -1 : rank + (domainOf(row) == SensorPhysicalDomain::CpuPackage ? 0 : 2);
}

int gpuTemperatureRank(const QModelIndex& row)
{
    const auto id = idOf(row);
    if (row.data(Model::SensorUnitRole).toString() != u"°C" || id.quantity != u"temperature")
        return -1;
    // A fresh NVML core channel is an already-running dedicated-GPU reader.
    // Prefer that explicit native binding over an integrated GPU's shared telemetry.
    if (id.source == u"nvidia-nvml" && id.component.startsWith(u"gpu/GPU-") && id.channel == u"core")
        return 0;
    const auto domain = domainOf(row);
    if (id.source == u"libsensors" && id.component.startsWith(u"amdgpu@") && id.channel == u"temp1") {
        if (domain == SensorPhysicalDomain::DiscreteGpu) return 1;
        if (domain == SensorPhysicalDomain::IntegratedGpu) return 2;
    }
    return -1;
}

struct Choice {
    QModelIndex row;
    SensorId id;
    Visualization visualization = Visualization::Chart;
    std::optional<IndicatorBarOrientation> orientation;
    std::optional<HeatMapSource> heatMap;
};
}

DefaultMonitoringContext detectDefaultMonitoringContext(const QString& procRoot, const QString& sysRoot, const QString& udevData)
{
    return {rootDisk(procRoot,sysRoot,udevData),defaultNetwork(procRoot,sysRoot)};
}

DefaultMonitoringPlan defaultMonitoringPlan(const SensorTreeModel& model, const DefaultMonitoringContext& context)
{
    QList<QModelIndex> candidates;
    QList<QModelIndex> groups;
    rows(model, {}, [&](const QModelIndex& row) {
        if (validUserSensorId(idOf(row)) && freshNumeric(model,row))
            candidates.append(row);
        if (!row.data(Model::ExperimentalRole).toBool() && isCpuGroupFavorite(cpuGroupFavoriteId(row)))
            groups.append(row);
    });
    std::ranges::sort(candidates,[](const auto& a,const auto& b) { return idLess(idOf(a),idOf(b)); });
    const auto find = [&](const auto& predicate, Visualization visualization = Visualization::Chart,
                          std::optional<IndicatorBarOrientation> orientation = {}) -> std::optional<Choice> {
        const auto it = std::ranges::find_if(candidates,predicate);
        if (it == candidates.end()) return {};
        return Choice{*it,idOf(*it),visualization,orientation,{}};
    };
    const auto exact = [&](const SensorId& id,Visualization visualization = Visualization::Chart, QStringView unit = {}) {
        return find([&](const auto& row) { return idOf(row) == id
            && (unit.isEmpty() || row.data(Model::SensorUnitRole).toString() == unit); },visualization);
    };
    const auto ranked = [&](const auto& rank,Visualization visualization,
                            std::optional<IndicatorBarOrientation> orientation = {}) -> std::optional<Choice> {
        std::optional<Choice> result;
        int best = std::numeric_limits<int>::max();
        for (const auto& row : candidates) {
            const int score = rank(row);
            if (score >= 0 && score < best) {
                result = Choice{row,idOf(row),visualization,orientation,{}};
                best = score;
            }
        }
        return result;
    };

    std::optional<Choice> frequency;
    std::ranges::sort(groups,[](const auto& a,const auto& b) { return idLess(cpuGroupFavoriteId(a),cpuGroupFavoriteId(b)); });
    for (const auto& group : groups) {
        if (!canTrackCpuGroup(model,group)) continue;
        for (const auto& metric : cpuGroupHeatMapMetrics(model,group)) {
            if (metric.unit != u"MHz" || metric.layout != CpuGroupHeatMapMetric::Layout::CpuTopology || metric.rows.isEmpty())
                continue;
            const bool standard = std::ranges::all_of(metric.rows,[&](const auto& row) {
                const auto id = idOf(row);
                return id.source == u"system-telemetry" && id.channel == u"core" && id.quantity == u"core-frequency"
                    && freshNumeric(model,row);
            });
            if (standard) {
                const auto id = cpuGroupFavoriteId(group);
                frequency = Choice{group,id,Visualization::HeatMap,{},HeatMapSource{HeatMapSourceKind::CpuGroup,id,metric.key}};
                break;
            }
        }
        if (frequency) break;
    }

    const auto diskActivity = [&](QStringView channel,Visualization visualization = Visualization::Chart) -> std::optional<Choice> {
        if (context.rootDiskSensorKey.isEmpty()) return {};
        return exact({u"storage-activity"_s,context.rootDiskSensorKey,channel.toString(),u"storage-activity"_s},visualization,
                     channel == u"busy" ? u"%" : u"B/s");
    };
    QSet<QString> diskComponents;
    // Identity comes from catalog metadata even before an activity counter pair exists.
    rows(model,{},[&](const QModelIndex& row) {
        const auto id = idOf(row);
        if (!context.rootDiskSensorKey.isEmpty() && id.source == u"storage-activity" && id.component == context.rootDiskSensorKey) {
            const auto component = componentOf(row);
            if (!component.isEmpty()) diskComponents.insert(component);
        }
    });
    const auto storageTemperature = find([&](const QModelIndex& row) {
        if (context.rootDiskSensorKey.isEmpty() || row.data(Model::SensorUnitRole).toString() != u"°C") return false;
        const auto id = idOf(row);
        if (id.source == u"storage-smart" && id.component == context.rootDiskSensorKey
            && id.channel == u"SmartTemperature" && id.quantity == u"storage-smart") return true;
        return diskComponents.size() == 1 && diskComponents.contains(componentOf(row)) && id.source == u"libsensors"
            && id.component.startsWith(u"nvme@") && id.channel == u"temp1" && id.quantity == u"temperature";
    },Visualization::IndicatorBar,IndicatorBarOrientation::Horizontal);
    const auto gpuTemperature = ranked(gpuTemperatureRank,Visualization::CircularIndicator);
    const auto gpuUtilization = find([&](const auto& row) {
        const auto id = idOf(row);
        if (row.data(Model::SensorUnitRole).toString() != u"%") return false;
        return (id.source == u"nvidia-nvml" && id.component.startsWith(u"gpu/GPU-") && id.channel == u"gpu"
            && id.quantity == u"gpu-utilization")
            || (id.source == u"amdgpu-renoir-metrics" && id.channel == u"average_gfx_activity"
                && id.quantity == u"gpu-utilization" && domainOf(row) == SensorPhysicalDomain::IntegratedGpu);
    },Visualization::CircularIndicator);
    const auto network = [&](QStringView channel) -> std::optional<Choice> {
        if (context.defaultNetworkComponentKey.isEmpty()) return {};
        return exact({u"network-activity"_s,context.defaultNetworkComponentKey,channel.toString(),u"network-activity"_s},Visualization::Chart,u"B/s");
    };
    const QList<std::optional<Choice>> preferred{
        ranked(cpuTemperatureRank,Visualization::IndicatorBar,IndicatorBarOrientation::Vertical),
        exact({u"system-telemetry"_s,u"cpu"_s,u"cpu"_s,u"utilization"_s},Visualization::Speedometer,u"%"),frequency,
        exact({u"system-telemetry"_s,u"ram"_s,u"utilization"_s,u"memory-usage"_s},Visualization::CircularIndicator,u"%"),
        storageTemperature,diskActivity(u"read_rate"),diskActivity(u"write_rate"),gpuTemperature,network(u"rx_rate"),network(u"tx_rate")};
    const QList<std::optional<Choice>> reserves{
        exact({u"system-telemetry"_s,u"ram"_s,u"MemAvailable"_s,u"memory-usage"_s},Visualization::IndicatorBar,u"B"),
        diskActivity(u"busy",Visualization::IndicatorBar),gpuUtilization};

    DefaultMonitoringPlan plan;
    plan.layout.mode = FavoriteLayoutMode::Tiles;
    plan.layout.tileAutoLayout = true;
    QSet<SensorId> used;
    const auto append = [&](const Choice& choice) {
        if (used.contains(choice.id) || plan.favorites.size() >= defaultFavoriteSensorLimit) return false;
        used.insert(choice.id);
        QString component;
        for (auto parent = choice.row.parent(); parent.isValid(); parent = parent.parent()) {
            if (parent.data(Model::ComponentAbbreviationRole).isValid()) {
                component = parent.data().toString();
                break;
            }
        }
        plan.favorites.append({choice.id,choice.row.data().toString(),component});
        plan.layout.cardVisualizations.insert(choice.id,choice.visualization);
        if (choice.orientation) plan.layout.indicatorBarOrientations.insert(choice.id,*choice.orientation);
        if (choice.heatMap) plan.layout.heatMapSources.insert(choice.id,*choice.heatMap);
        return true;
    };
    for (const auto& choice : preferred) {
        if (choice && append(*choice)) continue;
        for (const auto& reserve : reserves)
            if (reserve && append(*reserve)) break;
    }
    return plan;
}
}
