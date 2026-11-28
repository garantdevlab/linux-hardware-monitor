#include "sensors/HardwareComponentDiscovery.h"
#include "sensors/SysfsInput.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSet>
#include <algorithm>

namespace lhm {
namespace {
constexpr qsizetype cpuListLimit = 65536;

using sysfsInput::Input;
using sysfsInput::readFile;
using sysfsInput::unsignedNumber;

QMap<int, QString> k10tempAnchors(const QString& sysRoot, const QMap<int, LogicalCpuTopology>& topology)
{
    const auto root = QFileInfo(sysRoot).canonicalFilePath();
    if (root.isEmpty()) {
        return {};
    }
    const auto devices = root + QStringLiteral("/devices/");
    const QDir hwmon(sysRoot + QStringLiteral("/class/hwmon"));
    QMap<int, QSet<QString>> candidates;
    for (const auto& entry : hwmon.entryList({QStringLiteral("hwmon*")}, QDir::Dirs)) {
        const auto canonical = QFileInfo(hwmon.filePath(entry)).canonicalFilePath();
        if (!canonical.startsWith(devices) || readFile(canonical + QStringLiteral("/name")).data.trimmed() != "k10temp") {
            continue;
        }
        const auto device = hwmonDevicePath(canonical);
        if (!device.startsWith(devices) || !isPciDevice(device)) {
            continue;
        }
        const auto location = stableHwmonTopology(device, QStringLiteral("k10temp"));
        const auto local = cpuList(readFile(device + QStringLiteral("/local_cpulist")));
        const auto package = local ? commonPackage(*local, topology) : std::nullopt;
        if (!location.isEmpty() && package) {
            candidates[*package].insert(processorComponentKey(location));
        }
    }
    QMap<int, QString> anchors;
    for (auto it = candidates.cbegin(); it != candidates.cend(); ++it) {
        if (it->size() == 1) {
            anchors.insert(it.key(), *it->cbegin());
        }
    }
    return anchors;
}

QString readAttribute(const QString& path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readLine(1024)).simplified() : QString{};
}

LocalizedText nvmeStorageTitle(const QString& controller, const QString& model)
{
    const QDir dir(controller);
    const LocalizedText fallback{"SensorTreeModel", QT_TRANSLATE_NOOP("SensorTreeModel", "NVMe drive — %1"), model};
    LocalizedText title;
    for (const auto& entry : dir.entryList({QStringLiteral("nvme*n*")}, QDir::Dirs)) {
        const auto block = dir.filePath(entry);
        if (readAttribute(block + QStringLiteral("/nsid")).toUInt() == 0) {
            continue;
        }
        const auto candidate = storageComponentTitle(block, model, StorageInterface::Nvme);
        if (candidate.isEmpty()) {
            continue;
        }
        if (!title.isEmpty() && title != candidate) {
            return fallback; // The interface is known even if the namespaces disagree about the medium.
        }
        title = candidate;
    }
    return title.isEmpty() ? fallback : title;
}

QString manufacturer(QString value)
{
    value.remove(QRegularExpression(QStringLiteral("(?: Technology| Semiconductor)? Co\\., Ltd\\.$")));
    return value;
}

QString productName(const QString& vendor, const QString& model)
{
    if (vendor.isEmpty() || model.isEmpty() || model.startsWith(vendor + QLatin1Char(' '), Qt::CaseInsensitive)) {
        return model;
    }
    return vendor + QLatin1Char(' ') + model;
}

bool includesCpu(const QStringList& ranges, int processor)
{
    return std::ranges::any_of(ranges, [processor](const QString& range) {
        bool validFirst = false;
        const auto bounds = range.split(QLatin1Char('-'));
        const int first = bounds.first().toInt(&validFirst);
        if (bounds.size() == 1) {
            return validFirst && first == processor;
        }
        bool validLast = false;
        const int last = bounds.last().toInt(&validLast);
        return bounds.size() == 2 && validFirst && validLast && first <= processor && processor <= last;
    });
}

QString processorModel(const QString& cpuinfo, const QString& localCpus)
{
    QFile file(cpuinfo);
    if (localCpus.isEmpty() || !file.open(QIODevice::ReadOnly)) {
        return {};
    }
    const auto ranges = localCpus.split(QLatin1Char(','));
    QSet<QString> models;
    bool local = false;
    for (auto line = file.readLine(1024); !line.isEmpty(); line = file.readLine(1024)) {
        const auto colon = line.indexOf(':');
        if (colon < 0) {
            if (line.trimmed().isEmpty()) {
                local = false;
            }
            continue;
        }
        const auto field = line.first(colon).trimmed();
        const auto value = line.sliced(colon + 1).trimmed();
        if (field == "processor") {
            bool valid = false;
            const int processor = value.toInt(&valid);
            local = valid && includesCpu(ranges, processor);
        } else if (field == "model name" && local && !value.isEmpty()) {
            models.insert(QString::fromUtf8(value).simplified());
        }
    }
    if (models.size() != 1) {
        return {};
    }
    return normalizedProcessorModel(*models.cbegin());
}

QString pciParent(QString device)
{
    static const QRegularExpression address(QStringLiteral("^[0-9a-f]{4}:[0-9a-f]{2}:[0-9a-f]{2}\\.[0-7]$"));
    while (const auto separator = device.lastIndexOf(QLatin1Char('/')) + 1) {
        if (address.match(device.mid(separator)).hasMatch()) {
            return device;
        }
        device.truncate(separator - 1);
    }
    return {};
}

QString networkName(const QString& cache, const QString& address)
{
    QFile file(cache + QStringLiteral("/+pci:") + address);
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }
    QString vendor;
    QString model;
    const QByteArrayView vendorKey("E:ID_VENDOR_FROM_DATABASE=");
    const QByteArrayView modelKey("E:ID_MODEL_FROM_DATABASE=");
    while (!file.atEnd()) {
        const auto line = file.readLine(1024);
        if (line.startsWith(vendorKey)) {
            vendor = QString::fromUtf8(line.sliced(vendorKey.size())).simplified();
        } else if (line.startsWith(modelKey)) {
            model = QString::fromUtf8(line.sliced(modelKey.size())).simplified();
        }
        if (!vendor.isEmpty() && !model.isEmpty()) {
            break;
        }
    }
    return productName(manufacturer(vendor), model);
}

QString componentKey(const QString& key)
{
    // Keep the persisted identifier independent of human labels and avoid
    // writing raw sysfs paths into the settings file.
    const auto digest = QCryptographicHash::hash(key.toUtf8(), QCryptographicHash::Sha256).toHex();
    return QString::fromLatin1(digest);
}

SensorComponent component(SensorComponentKind kind, const QString& key, QString name, bool usesChipName = false)
{
    return {componentKey(key), std::move(name), kind, usesChipName};
}

struct NetworkProfile {
    QStringView pciClass;
    QStringView vendor;
    QStringView device;
    QStringView model;
    bool wireless = false;
};

const NetworkProfile* networkProfile(const QString& pci)
{
    static constexpr NetworkProfile profiles[]{
        {u"0x0200", u"0x10ec", u"0x8125", u"Realtek RTL8125 2.5GbE"},
        {u"0x0200", u"0x10ec", u"0x8168", u"Realtek RTL8168 Gigabit Ethernet"},
        {u"0x0200", u"0x8086", u"0x1539", u"Intel I211 Gigabit Ethernet"},
        {u"0x0280", u"0x14c3", u"0x7961", u"MediaTek MT7921", true},
    };
    if (pci.isEmpty() || pciParent(pci) != pci) {
        return nullptr;
    }
    const auto type = readAttribute(pci + QStringLiteral("/class"));
    if (!type.startsWith(u"0x02")) {
        return nullptr;
    }
    const auto vendor = readAttribute(pci + QStringLiteral("/vendor"));
    const auto device = readAttribute(pci + QStringLiteral("/device"));
    const auto* match = std::ranges::find_if(profiles, [&](const auto& profile) {
        return type.startsWith(profile.pciClass) && vendor == profile.vendor && device == profile.device;
    });
    return match == std::end(profiles) ? nullptr : match;
}

SensorComponent networkComponent(const QString& sysRoot, const QString& pci, const QString& fallback)
{
    const auto root = QDir::cleanPath(sysRoot);
    const auto cache = root == u"/sys" ? QStringLiteral("/run/udev/data") : root + QStringLiteral("/run/udev/data");
    const auto address = QFileInfo(pci).fileName();
    const auto name = networkName(cache, address);
    return component(SensorComponentKind::Network, QStringLiteral("network/") + address,
                     name.isEmpty() ? fallback : name, name.isEmpty());
}

SensorComponent confirmedNetworkComponent(const QString& sysRoot, const QString& pci, const NetworkProfile& profile)
{
    auto adapter = networkComponent(sysRoot, pci, profile.model.toString());
    adapter.groupSource = QStringLiteral("libsensors");
    if (profile.wireless) {
        adapter.localizedName = {"NetworkPresentation", QT_TRANSLATE_NOOP("NetworkPresentation", "Wi-Fi adapter — %1"),
                                 adapter.name};
    }
    return adapter;
}
}

std::optional<QList<int>> cpuList(const Input& file)
{
    if (file.status != SensorStatus::Fresh) {
        return std::nullopt;
    }
    QSet<int> cpus;
    const auto list = file.data.simplified();
    if (list.isEmpty()) {
        return QList<int>{};
    }
    qsizetype expanded = 0;
    for (const auto& words : list.split(' ')) {
        for (const auto& token : words.split(',')) {
            const auto bounds = token.split('-');
            const auto first = unsignedNumber<int>(bounds.first());
            const auto last = unsignedNumber<int>(bounds.last());
            if (bounds.size() > 2 || !first || !last || *last < *first) {
                return std::nullopt;
            }
            const auto count = static_cast<qint64>(*last) - *first + 1;
            if (count > cpuListLimit - expanded) {
                return std::nullopt;
            }
            expanded += static_cast<qsizetype>(count);
            for (qint64 cpu = *first; cpu <= *last; ++cpu) {
                cpus.insert(static_cast<int>(cpu));
            }
        }
    }
    auto result = cpus.values();
    std::ranges::sort(result);
    return result;
}

QMap<int, ProcessorInfo> readProcessorInfo(const QString& procRoot)
{
    return parseProcessorInfo(readFile(procRoot + QStringLiteral("/cpuinfo"), processorInfoLimit), false);
}

QMap<int, ProcessorInfo> parseProcessorInfo(const Input& file, bool includeIdentity)
{
    QMap<int, ProcessorInfo> cpus;
    if (file.status != SensorStatus::Fresh) {
        return cpus;
    }
    std::optional<int> cpu;
    for (const auto& line : file.data.split('\n')) {
        if (line.trimmed().isEmpty()) {
            cpu.reset();
            continue;
        }
        const auto colon = line.indexOf(':');
        if (colon < 0) {
            continue;
        }
        const auto key = line.first(colon).trimmed();
        const auto value = QByteArrayView(line).sliced(colon + 1).trimmed();
        if (key == "processor") {
            cpu = unsignedNumber<int>(value);
            if (cpu) {
                cpus.insert(*cpu, {});
            }
        } else if (key == "model name" && cpu) {
            cpus[*cpu].model = normalizedProcessorModel(QString::fromUtf8(value).simplified());
        } else if (key == "physical id" && cpu) {
            cpus[*cpu].package = unsignedNumber<int>(value);
        } else if (key == "vendor_id" && cpu) {
            cpus[*cpu].vendor = QString::fromLatin1(value);
        } else if (key == "core id" && cpu) {
            cpus[*cpu].core = unsignedNumber<int>(value);
        } else if (cpu && includeIdentity) {
            if (key == "cpu family") {
                cpus[*cpu].family = unsignedNumber<int>(value);
            } else if (key == "model") {
                cpus[*cpu].modelId = unsignedNumber<int>(value);
            } else if (key == "stepping") {
                cpus[*cpu].stepping = unsignedNumber<int>(value);
            } else if (key == "flags") {
                auto flags = QString::fromLatin1(QByteArray(value.data(), value.size())).simplified().split(u' ', Qt::SkipEmptyParts);
                std::ranges::sort(flags);
                flags.removeDuplicates();
                cpus[*cpu].flags = std::move(flags);
            }
        }
    }
    return cpus;
}

std::optional<int> commonPackage(const QList<int>& cpus, const QMap<int, LogicalCpuTopology>& topology)
{
    std::optional<int> package;
    for (const int cpu : cpus) {
        const auto entry = topology.constFind(cpu);
        if (entry == topology.cend() || !entry->physicalPackage || (package && package != entry->physicalPackage)) {
            return std::nullopt;
        }
        package = entry->physicalPackage;
    }
    return package;
}

QMap<int, SensorComponent> processorPackages(const QString& sysRoot, const QMap<int, ProcessorInfo>& info,
                                             const QMap<int, LogicalCpuTopology>& topology,
                                             const QString& groupSource)
{
    QMap<int, QSet<QString>> models;
    for (const auto& cpu : topology) {
        if (cpu.physicalPackage) {
            auto& names = models[*cpu.physicalPackage];
            const auto model = info.value(cpu.number).model;
            if (!model.isEmpty()) {
                names.insert(model);
            }
        }
    }
    const auto anchors = k10tempAnchors(sysRoot, topology);
    QMap<int, SensorComponent> packages;
    for (auto it = models.cbegin(); it != models.cend(); ++it) {
        const int package = it.key();
        const auto name = it->size() == 1 ? *it->cbegin() : QString{};
        const LocalizedText fallback{"SystemTelemetrySource", QT_TRANSLATE_NOOP("SystemTelemetrySource", "CPU package %1"),
                                     QString::number(package)};
        const auto anchor = anchors.constFind(package);
        const bool hasAnchor = anchor != anchors.cend();
        packages.insert(package, {hasAnchor ? *anchor : QStringLiteral("cpu-package/%1").arg(package), name,
                                  SensorComponentKind::Processor, false,
                                  hasAnchor ? QStringLiteral("libsensors") : groupSource,
                                  name.isEmpty() ? fallback : LocalizedText{}});
    }
    return packages;
}

std::optional<ProcessorComponentBinding> integratedGpuProcessor(
    const QString& sysRoot, const QString& procRoot, const QString& pciPath)
{
    const auto root = QFileInfo(sysRoot).canonicalFilePath();
    if (root.isEmpty() || !pciPath.startsWith(root + QStringLiteral("/devices/")) || !isPciDevice(pciPath)) {
        return std::nullopt;
    }
    const auto vendor = readFile(pciPath + QStringLiteral("/vendor"), 16).data.trimmed();
    const auto device = readFile(pciPath + QStringLiteral("/device"), 16).data.trimmed();
    const auto driver = QFileInfo(pciPath + QStringLiteral("/driver")).canonicalFilePath();
    const QDir pci(root + QStringLiteral("/bus/pci/devices"));
    if (vendor.isEmpty() || device.isEmpty() || driver.isEmpty() || !pci.exists()) {
        return std::nullopt;
    }
    bool found = false;
    for (const auto& entry : pci.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        const auto path = entry.canonicalFilePath();
        if (path == pciPath) {
            found = true;
        } else if (path.startsWith(root + QStringLiteral("/devices/"))
                   && readFile(path + QStringLiteral("/vendor"), 16).data.trimmed() == vendor
                   && readFile(path + QStringLiteral("/device"), 16).data.trimmed() == device
                   && QFileInfo(path + QStringLiteral("/driver")).canonicalFilePath() == driver) {
            return std::nullopt;
        }
    }
    if (!found) {
        return std::nullopt;
    }
    const auto cpuRoot = root + QStringLiteral("/devices/system/cpu");
    const auto present = cpuList(readFile(cpuRoot + QStringLiteral("/present")));
    if (!present || present->isEmpty()) {
        return std::nullopt;
    }
    const auto info = readProcessorInfo(procRoot);
    QMap<int, LogicalCpuTopology> topology;
    for (const int cpu : *present) {
        const auto package = unsignedNumber<int>(readFile(cpuRoot
            + QStringLiteral("/cpu%1/topology/physical_package_id").arg(cpu)).data);
        const auto procPackage = info.value(cpu).package;
        if (!package || (procPackage && procPackage != package)) {
            return std::nullopt;
        }
        topology.insert(cpu, {cpu, package, std::nullopt, std::nullopt});
    }
    const auto package = commonPackage(*present, topology);
    const auto affinity = readFile(pciPath + QStringLiteral("/local_cpulist"));
    if (affinity.errorNumber != ENOENT) {
        const auto local = cpuList(affinity);
        if (!local || local->isEmpty() || commonPackage(*local, topology) != package) {
            return std::nullopt;
        }
    }
    if (!package || cpuList(readFile(cpuRoot + QStringLiteral("/present"))) != present) {
        return std::nullopt;
    }
    const auto packages = processorPackages(sysRoot, info, topology, QStringLiteral("system-telemetry"));
    return ProcessorComponentBinding{*package, packages.value(*package)};
}

SensorComponent systemMemoryComponent(const QString& moduleSummary)
{
    const auto title = moduleSummary.isEmpty()
        ? LocalizedText{"SystemTelemetrySource", QT_TRANSLATE_NOOP("SystemTelemetrySource", "RAM")}
        : LocalizedText{"SystemTelemetrySource", QT_TRANSLATE_NOOP("SystemTelemetrySource", "RAM — %1"), moduleSummary};
    return {QStringLiteral("ram"), {}, SensorComponentKind::Memory, false, QStringLiteral("system-telemetry"), title};
}

SensorComponent renoirGraphicsComponent(QStringView pciAddress)
{
    auto graphics = component(SensorComponentKind::Graphics, QStringLiteral("graphics/") + pciAddress,
                              QStringLiteral("AMD Radeon Graphics"));
    graphics.groupSource = QStringLiteral("libsensors");
    graphics.localizedName = {"RadeonPresentation",
        QT_TRANSLATE_NOOP("RadeonPresentation", "Graphics card — AMD Radeon Graphics (integrated)")};
    return graphics;
}

QString hwmonDevicePath(const QString& hwmon)
{
    QString device = QFileInfo(hwmon + QStringLiteral("/device")).canonicalFilePath();
    if (device.isEmpty()) {
        device = hwmon;
        device.remove(QRegularExpression(QStringLiteral("(?:/hwmon)?/hwmon[0-9]+$")));
    }
    return device;
}

QString stableHwmonTopology(QString device, const QString& prefix)
{
    if (prefix == QLatin1StringView("nvme")) {
        const auto controller = QRegularExpression(QStringLiteral("/nvme/nvme[0-9]+$")).match(device);
        if (controller.hasMatch()) {
            device.truncate(controller.capturedStart());
        }
    }
    if (QRegularExpression(QStringLiteral("/thermal_zone[0-9]+$")).match(device).hasMatch()) {
        const auto firmware = QFileInfo(device + QStringLiteral("/device")).canonicalFilePath();
        if (!firmware.isEmpty()) {
            device = firmware;
            QFile path(firmware + QStringLiteral("/path"));
            if (path.open(QIODevice::ReadOnly)) {
                const auto name = QString::fromLatin1(path.readLine(512)).trimmed();
                if (name.startsWith(QLatin1Char('\\'))) {
                    return QStringLiteral("acpi:") + name;
                }
            }
        }
    }

    // A class index or an enumerated bus without a stable anchor could
    // identify a different device after reboot. Leave those chips diagnostic.
    const auto root = device.indexOf(QLatin1StringView("/devices/"));
    if (root < 0 || QRegularExpression(QStringLiteral(
            "/(?:hwmon|nvme|thermal_zone|i2c-|host)[0-9]+(?:/|$)")).match(device).hasMatch()) {
        return {};
    }
    const auto location = device.mid(root + 9);
    return location == QLatin1StringView("virtual") ? QString{} : location;
}

bool isPciDevice(const QString& device)
{
    return !pciParent(device).isEmpty();
}

bool isRtl8125(const QString& device)
{
    const auto pci = pciParent(device);
    return !pci.isEmpty()
        && readAttribute(pci + QStringLiteral("/vendor")) == u"0x10ec"
        && readAttribute(pci + QStringLiteral("/device")) == u"0x8125";
}

std::optional<SensorComponent> networkAdapterComponent(const QString& sysRoot, const QString& pci)
{
    const auto* profile = networkProfile(pci);
    return profile ? std::optional{confirmedNetworkComponent(sysRoot, pci, *profile)} : std::nullopt;
}

std::optional<SensorComponent> asusG713icBoard(const QString& topology)
{
    if (topology != u"platform/asus-nb-wmi") {
        return std::nullopt;
    }
    const auto root = QDir::cleanPath(qEnvironmentVariable("SENSORS_SYSFS_ROOT", QStringLiteral("/sys")));
    const auto dmi = root + QStringLiteral("/class/dmi/id/");
    if (readAttribute(dmi + QStringLiteral("board_name")) != u"G713IC"
        || readAttribute(dmi + QStringLiteral("board_vendor")).compare(u"ASUSTeK COMPUTER INC.", Qt::CaseInsensitive) != 0) {
        return std::nullopt;
    }
    return component(SensorComponentKind::Motherboard, QStringLiteral("board/") + topology, QStringLiteral("ASUS G713IC"));
}

QStringView asusB350fCandidateAssignment(QStringView attribute)
{
    struct Channel {
        QStringView attribute;
        QStringView assignment;
    };
    static constexpr Channel channels[]{
        {u"fan1_input", u"CPU_FAN"}, {u"temp1_input", u"CPU"}, {u"temp2_input", u"Motherboard"},
        {u"in0_input", u"Vcore"}, {u"in7_input", u"3VSB"}, {u"in8_input", u"VBAT"},
    };
    for (const auto& channel : channels) {
        if (attribute == channel.attribute)
            return channel.assignment;
    }
    return {};
}

std::optional<SensorComponent> asusB350fBoard(const QString& sysRoot, const QString& device,
                                            const QString& topology, QStringView chip)
{
    if (chip != u"it8665") {
        return std::nullopt;
    }
    const auto driver = QFileInfo(QFileInfo(device + QStringLiteral("/driver")).canonicalFilePath()).fileName();
    const bool native = driver == u"it87" && topology.startsWith(u"platform/it87.");
    const bool wmi = driver == u"lhm_it8665_wmi"
        && topology == u"platform/PNP0C14:00/wmi_bus/wmi_bus-PNP0C14:00/466747A0-70EC-11DE-8A39-0800200C9A66";
    if (!native && !wmi) {
        return std::nullopt;
    }
    const auto dmi = sysRoot + QStringLiteral("/class/dmi/id/");
    if (readAttribute(dmi + QStringLiteral("board_vendor")) != u"ASUSTeK COMPUTER INC."
        || readAttribute(dmi + QStringLiteral("board_name")) != u"ROG STRIX B350-F GAMING"
        || readAttribute(dmi + QStringLiteral("bios_version")) != u"6203") {
        return std::nullopt;
    }
    return component(SensorComponentKind::Motherboard, QStringLiteral("board/") + topology,
                     QStringLiteral("ASUS ROG Strix B350-F Gaming"));
}

QString processorComponentKey(const QString& topology)
{
    return componentKey(QStringLiteral("cpu/") + topology);
}

QString normalizedProcessorModel(QString name)
{
    return name.remove(QRegularExpression(QStringLiteral(" [0-9]+-Core Processor$")));
}

LocalizedText storageComponentTitle(const QString& blockPath, const QString& model, StorageInterface interface)
{
    const auto rotational = readAttribute(blockPath + QStringLiteral("/queue/rotational"));
    if (rotational == u"0") {
        const char* label = QT_TRANSLATE_NOOP("SensorTreeModel", "SSD drive — %1");
        if (interface == StorageInterface::Nvme) {
            label = QT_TRANSLATE_NOOP("SensorTreeModel", "NVMe SSD — %1");
        } else if (interface == StorageInterface::Sata) {
            label = QT_TRANSLATE_NOOP("SensorTreeModel", "SATA SSD — %1");
        }
        return {"SensorTreeModel", label, model};
    }
    if (rotational == u"1") {
        return {"SensorTreeModel", QT_TRANSLATE_NOOP("SensorTreeModel", "HDD drive — %1"), model};
    }
    return {};
}

SensorComponent identifyHardwareComponent(const QString& device, const QString& topology,
                                          const QString& prefix, const QString& chipName)
{
    using Kind = SensorComponentKind;
    const auto root = QDir::cleanPath(qEnvironmentVariable("SENSORS_SYSFS_ROOT", QStringLiteral("/sys")));
    const bool live = root == QLatin1StringView("/sys");
    if (prefix == u"amdgpu") {
        const auto pci = pciParent(device);
        if (!pci.isEmpty() && readAttribute(pci + QStringLiteral("/class")).startsWith(u"0x03")
            && readAttribute(pci + QStringLiteral("/vendor")) == u"0x1002"
            && readAttribute(pci + QStringLiteral("/device")) == u"0x1636"
            && QFileInfo(QFileInfo(pci + QStringLiteral("/driver")).symLinkTarget()).fileName() == u"amdgpu") {
            return renoirGraphicsComponent(QFileInfo(pci).fileName());
        }
    }
    if (prefix == QLatin1StringView("k10temp") && isPciDevice(device)) {
        const auto cpus = readAttribute(device + QStringLiteral("/local_cpulist"));
        const auto name = processorModel(live ? QStringLiteral("/proc/cpuinfo") : root + QStringLiteral("/proc/cpuinfo"),
                                         cpus);
        return {processorComponentKey(topology), name.isEmpty() ? chipName : name, Kind::Processor, name.isEmpty()};
    }
    if (prefix.startsWith(u"it8") && topology.startsWith(u"platform/it87.")) {
        const auto dmi = root + QStringLiteral("/class/dmi/id/");
        const auto name = productName(manufacturer(readAttribute(dmi + QStringLiteral("board_vendor"))),
                                      readAttribute(dmi + QStringLiteral("board_name")));
        return component(Kind::Motherboard, QStringLiteral("board/") + topology,
                         name.isEmpty() ? chipName : name, name.isEmpty());
    }
    if (prefix == QLatin1StringView("nvme")
        && QRegularExpression(QStringLiteral("/nvme/nvme[0-9]+$")).match(device).hasMatch()) {
        const auto name = readAttribute(device + QStringLiteral("/model"));
        auto storage = component(Kind::Storage, QStringLiteral("nvme/") + topology,
                                 name.isEmpty() ? chipName : name, name.isEmpty());
        storage.localizedName = nvmeStorageTitle(device, storage.name);
        return storage;
    }
    if (prefix == QLatin1StringView("r8169") || prefix.startsWith(QLatin1StringView("r8169_"))) {
        const auto pci = pciParent(device);
        if (!pci.isEmpty() && readAttribute(pci + QStringLiteral("/class")).startsWith(QLatin1StringView("0x0200"))) {
            return networkComponent(root, pci, chipName);
        }
    }
    if (prefix == u"mt7921_phy0") {
        const auto pci = pciParent(device);
        if (const auto* profile = networkProfile(pci); profile && profile->wireless) {
            return confirmedNetworkComponent(root, pci, *profile);
        }
    }
    if (prefix == QLatin1StringView("acpitz")) {
        return component(Kind::Acpi, QStringLiteral("acpi/") + topology, QStringLiteral("ACPI"));
    }
    auto other = component(Kind::Other, QStringLiteral("hwmon/") + prefix + QLatin1Char('/') + topology,
                           chipName, true);
    if (prefix.startsWith(u"ucsi_source_psy_") && readAttribute(device + QStringLiteral("/type")) == u"USB") {
        other.localizedName = {"SensorTreeModel", QT_TRANSLATE_NOOP("SensorTreeModel", "USB-C power")};
    } else if (prefix == u"BAT0" && readAttribute(device + QStringLiteral("/type")) == u"Battery") {
        auto model = readAttribute(device + QStringLiteral("/model_name"));
        if (!model.isEmpty()) {
            model.replace(QLatin1Char('-'), QChar(0x2011));
            other.localizedName = {"SensorTreeModel", QT_TRANSLATE_NOOP("SensorTreeModel", "Battery %1"), model};
        }
    }
    return other;
}
}
