#pragma once

#include "core/SensorTypes.h"
#include <QHash>

namespace lhm::storage {
struct Block {
    quint64 number;
    uint namespaceId = 0;
    QByteArray wwid;
    QString path;

    friend bool operator==(const Block&, const Block&) = default;
};

struct Disk {
    SensorComponent component;
    QString sensorKey;
    QString serial;
    QString wwn;
    bool nvme;
    QList<Block> blocks;
    QString revision = {};

    friend bool operator==(const Disk&, const Disk&) = default;
};

QString normalizeWwn(QString value);
QList<Disk> inventory(const QString& sysRoot, const QString& udevData,
                      QHash<QString, QString>* excluded = nullptr);
}
