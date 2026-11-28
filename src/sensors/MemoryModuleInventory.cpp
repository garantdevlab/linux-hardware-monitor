#include "sensors/MemoryModuleInventory.h"
#include "sensors/SysfsInput.h"

#include <QMap>
#include <QProcess>
#include <QStringList>
#include <algorithm>
#include <array>
#include <tuple>
#include <utility>

namespace lhm {
namespace {
constexpr qsizetype maxProperties = 1024 * 1024;

struct Module {
    QString manufacturer;
    QString part;
    QByteArray type;
    quint64 bytes = 0;
    std::optional<quint32> configuredSpeed;
    bool speedSeen = false;
    bool present = false;
    bool empty = false;
};

QString knownLabel(const QByteArray& bytes)
{
    const auto label = QString::fromUtf8(bytes).simplified();
    const auto normalized = label.toCaseFolded();
    if (label.size() > 128 || normalized == u"unknown" || normalized == u"not specified"
        || normalized == u"not provided" || normalized == u"none" || normalized == u"n/a"
        || normalized == u"to be filled by o.e.m.") {
        return {};
    }
    return label;
}

QString capacity(quint64 bytes)
{
    if (bytes == 0) {
        return {};
    }
    // Keep exact binary units for SMBIOS sizes, including mixed GiB/MiB configurations.
    for (const auto& [unit, suffix] : {std::pair{quint64{1} << 30, u" GiB"},
                                      std::pair{quint64{1} << 20, u" MiB"},
                                      std::pair{quint64{1} << 10, u" KiB"}}) {
        if (bytes % unit == 0) {
            return QString::number(bytes / unit) + QStringView(suffix);
        }
    }
    return QString::number(bytes) + QStringLiteral(" B");
}
}

MemoryModuleInventory parseMemoryModuleInventory(const QByteArray& properties)
{
    if (properties.size() > maxProperties) {
        return {};
    }
    constexpr QByteArrayView prefix("MEMORY_DEVICE_");
    QMap<int, Module> modules;
    for (const auto& line : properties.split('\n')) {
        if (!line.startsWith(prefix)) {
            continue;
        }
        const auto separator = line.indexOf('_', prefix.size());
        const auto equals = line.indexOf('=', separator + 1);
        if (separator < 0 || equals < 0) {
            continue;
        }
        const auto index = sysfsInput::unsignedNumber<int>(QByteArrayView(line).sliced(prefix.size(), separator - prefix.size()));
        if (!index || *index >= 4096) {
            continue;
        }
        const auto property = QByteArrayView(line).sliced(separator + 1, equals - separator - 1);
        const auto value = line.sliced(equals + 1).trimmed();
        if (property == "SIZE") {
            auto& module = modules[*index];
            module.bytes = sysfsInput::unsignedNumber<quint64>(value).value_or(0);
            module.empty |= value == "0";
        } else if (property == "PART_NUMBER") {
            modules[*index].part = knownLabel(value);
        } else if (property == "MANUFACTURER") {
            modules[*index].manufacturer = knownLabel(value);
        } else if (property == "TYPE") {
            modules[*index].type = value;
        } else if (property == "CONFIGURED_SPEED_MTS") {
            auto& module = modules[*index];
            module.configuredSpeed = module.speedSeen ? std::nullopt : sysfsInput::unsignedNumber<quint32>(value);
            module.speedSeen = true;
        } else if (property == "PRESENT") {
            auto& module = modules[*index];
            module.present |= value == "1";
            module.empty |= value == "0";
        }
    }

    using ModuleKey = std::tuple<QString, QString, quint64>;
    QList<std::pair<ModuleKey, int>> groups;
    constexpr std::array<QByteArrayView, 5> ddrTypes{"DDR", "DDR2", "DDR3", "DDR4", "DDR5"};
    std::optional<quint32> commonSpeed;
    bool allSpeedsKnown = true;
    for (const auto& module : std::as_const(modules)) {
        if (module.empty) {
            continue;
        }
        const auto speed = module.configuredSpeed.value_or(0);
        const bool hasIdentity = module.bytes > 0 || !module.part.isEmpty();
        if ((!hasIdentity && !module.present) || speed == 0 || speed == 0xffff || speed > 0x7fffffff
            || std::ranges::find(ddrTypes, QByteArrayView(module.type)) == ddrTypes.end()
            || (commonSpeed && *commonSpeed != speed)) {
            allSpeedsKnown = false;
        } else {
            commonSpeed = speed;
        }
        if (!hasIdentity) {
            continue;
        }
        const ModuleKey key{module.part.isEmpty() ? QString{} : module.manufacturer, module.part, module.bytes};
        const auto group = std::ranges::find(groups, key, &std::pair<ModuleKey, int>::first);
        if (group == groups.end()) {
            groups.append({key, 1});
        } else {
            ++group->second;
        }
    }
    QStringList summary;
    for (const auto& [key, count] : std::as_const(groups)) {
        const auto& [manufacturer, part, bytes] = key;
        QStringList parts{manufacturer, part, capacity(bytes)};
        parts.removeAll(QString{});
        const auto text = parts.join(QLatin1Char(' '));
        summary.append(count == 1 ? text : QStringLiteral("%1 × %2").arg(count).arg(text));
    }
    return {summary.join(QStringLiteral(" + ")), allSpeedsKnown ? commonSpeed : std::nullopt};
}

MemoryModuleInventory readMemoryModuleInventory()
{
    // Query the existing udev database, which contains the properties imported from SMBIOS.
    // This runs once on the source worker. No DMI, SPD, or udev event is triggered here.
    QProcess process;
    process.setStandardInputFile(QProcess::nullDevice());
    process.setStandardErrorFile(QProcess::nullDevice());
    process.start(QStringLiteral("udevadm"),
                  {QStringLiteral("info"), QStringLiteral("--query=property"),
                   QStringLiteral("--path=/sys/devices/virtual/dmi/id")}, QIODevice::ReadOnly);
    if (!process.waitForFinished(500)) {
        if (process.state() != QProcess::NotRunning) {
            process.kill();
            process.waitForFinished(100);
        }
        return {};
    }
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
        return {};
    }
    return parseMemoryModuleInventory(process.readAllStandardOutput());
}
}
