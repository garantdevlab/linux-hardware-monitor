#include "sensors/StorageInventory.h"
#include "sensors/HardwareComponentDiscovery.h"
#include "sensors/SysfsInput.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QMap>
#include <QSet>
#include <algorithm>
#include <sys/sysmacros.h>

namespace lhm::storage {
namespace {
QByteArray readAttribute(const QString& path)
{
    return sysfsInput::readFile(path, 1024).data.trimmed();
}

QHash<QByteArray, QByteArray> udevProperties(const QString& udevData, const QByteArray& dev)
{
    QHash<QByteArray, QByteArray> properties;
    const auto data = sysfsInput::readFile(udevData + QStringLiteral("/b") + QString::fromLatin1(dev)).data;
    for (const auto& line : data.split('\n')) {
        const auto equal = line.indexOf('=');
        if (line.startsWith("E:") && equal > 2) {
            properties.insert(line.sliced(2, equal - 2), line.sliced(equal + 1));
        }
    }
    return properties;
}

QString ataModel(const QHash<QByteArray, QByteArray>& properties)
{
    auto encoded = properties.value("ID_MODEL_ENC");
    encoded.replace("%", "%25").replace("\\x", "%");
    return QString::fromUtf8(QByteArray::fromPercentEncoding(encoded)).simplified();
}

QString stableKey(const QString& identity)
{
    return QString::fromLatin1(QCryptographicHash::hash(identity.toUtf8(), QCryptographicHash::Sha256).toHex());
}

}

QString normalizeWwn(QString value)
{
    value = value.trimmed().toLower();
    if (value.startsWith(u"0x") || value.startsWith(u"naa.")) {
        value.remove(0, value.startsWith(u"0x") ? 2 : 4);
    }
    return value;
}

QList<Disk> inventory(const QString& sysRoot, const QString& udevData, QHash<QString, QString>* excluded)
{
    const QDir blockClass(sysRoot + QStringLiteral("/class/block"));
    QMap<QString, Disk> disks;
    QSet<QString> ambiguous;
    for (const auto& name : blockClass.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        const auto reject = [excluded, &name](const char* reason) {
            if (excluded)
                excluded->insert(name, QString::fromLatin1(reason));
        };
        const auto path = blockClass.filePath(name);
        if (QFileInfo::exists(path + QStringLiteral("/partition"))) {
            continue;
        }
        const auto dev = readAttribute(path + QStringLiteral("/dev"));
        const auto split = dev.indexOf(':');
        if (split < 0) {
            reject("invalid_block_device_number");
            continue;
        }
        bool validMajor = false;
        bool validMinor = false;
        const auto majorNumber = dev.first(split).toUInt(&validMajor);
        const auto minorNumber = dev.sliced(split + 1).toUInt(&validMinor);
        if (!validMajor || !validMinor || majorNumber == 0) {
            reject("invalid_block_device_number");
            continue;
        }
        const auto canonical = QFileInfo(path).canonicalFilePath();
        if (canonical.isEmpty()) {
            reject("block_path_unavailable");
            continue;
        }
        Block block{makedev(majorNumber, minorNumber), 0, {}, canonical};
        const auto parent = QFileInfo(path + QStringLiteral("/device")).canonicalFilePath();
        const auto nsid = readAttribute(path + QStringLiteral("/nsid")).toUInt();
        if (nsid != 0) {
            const auto topology = stableHwmonTopology(parent, QStringLiteral("nvme"));
            const auto serial = QString::fromUtf8(readAttribute(parent + QStringLiteral("/serial")));
            if (topology.isEmpty() || serial.isEmpty()
                || readAttribute(parent + QStringLiteral("/transport")) != "pcie"
                || !isPciDevice(parent)) {
                reject(topology.isEmpty() ? "nvme_topology_unverified" : serial.isEmpty()
                    ? "nvme_serial_missing" : "nvme_pcie_transport_unverified");
                continue;
            }
            auto component = identifyHardwareComponent(parent, topology, QStringLiteral("nvme"), QStringLiteral("NVMe"));
            if (component.kind != SensorComponentKind::Storage || component.usesChipName) {
                reject("nvme_model_unverified");
                continue;
            }
            component.groupSource = QStringLiteral("libsensors");
            block.namespaceId = nsid;
            block.wwid = readAttribute(path + QStringLiteral("/wwid"));
            const auto key = component.key;
            const auto previous = disks.find(key);
            if (previous == disks.end()) {
                const auto sensorKey = stableKey(QStringLiteral("nvme/") + key + QChar::Null + component.name
                                                 + QChar::Null + serial);
                disks.insert(key, {std::move(component), sensorKey, serial, {}, true, {block}});
            } else if (previous->serial == serial && previous->component.name == component.name) {
                const auto sameNamespace = [&block](const Block& other) {
                    return other.number == block.number || other.namespaceId == block.namespaceId;
                };
                if (std::ranges::none_of(previous->blocks, sameNamespace)) {
                    previous->blocks.append(block);
                }
            } else {
                ambiguous.insert(key);
                reject("ambiguous_disk_identity");
            }
            continue;
        }

        if (parent.isEmpty() || !isPciDevice(parent)) {
            reject("ata_pci_transport_unverified");
            continue;
        }
        const auto udev = udevProperties(udevData, dev);
        const auto deviceType = udev.value("ID_TYPE");
        if (udev.value("ID_BUS") != "ata" || udev.value("ID_ATA") != "1" || udev.value("ID_CDROM") == "1"
            || (!deviceType.isEmpty() && deviceType != "disk")) {
            reject(udev.isEmpty() ? "udev_disk_identity_unavailable" : "not_a_native_ata_disk");
            continue;
        }
        const auto model = ataModel(udev);
        const auto serial = QString::fromUtf8(udev.value("ID_SERIAL_SHORT")).trimmed();
        const auto revision = QString::fromUtf8(udev.value("ID_REVISION")).trimmed();
        auto wwn = normalizeWwn(QString::fromLatin1(udev.value("ID_WWN_WITH_EXTENSION", udev.value("ID_WWN"))));
        if (model.isEmpty() || (wwn.isEmpty() && serial.isEmpty())) {
            reject("ata_model_or_identity_missing");
            continue;
        }
        const auto interface = udev.value("ID_ATA_SATA") == "1" ? StorageInterface::Sata : StorageInterface::Unknown;
        const auto title = storageComponentTitle(path, model, interface);
        if (title.isEmpty()) {
            reject("ata_device_class_unverified");
            continue;
        }
        const auto identity = wwn.isEmpty()
            ? QStringLiteral("ata/model/") + model + QChar::Null + serial : QStringLiteral("ata/wwn/") + wwn;
        const auto key = stableKey(identity);
        if (const auto previous = disks.constFind(key); previous == disks.cend()) {
            disks.insert(key, {{key, model, SensorComponentKind::Storage, false, {}, title},
                               key, serial, std::move(wwn), false, {block}, revision});
        } else if (previous->blocks.front() != block) {
            ambiguous.insert(key);
            reject("ambiguous_disk_identity");
        }
    }
    for (const auto& key : std::as_const(ambiguous)) {
        if (excluded) {
            for (const auto& block : disks.value(key).blocks)
                excluded->insert(QFileInfo(block.path).fileName(), QStringLiteral("ambiguous_disk_identity"));
        }
        disks.remove(key);
    }
    return disks.values();
}
}
