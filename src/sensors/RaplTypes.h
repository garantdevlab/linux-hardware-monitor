#pragma once

#include "core/SensorTypes.h"

#include <QMap>
#include <compare>

namespace lhm::rapl {
enum class Scope { Package, Die, CorePlane, Core, Uncore, Dram, Platform };

struct Domain {
    Scope scope;
    // For Platform only, this is a published PSys suffix, or -1 for `psys`.
    int package;
    int die = -1;
    int core = -1;

    friend auto operator<=>(const Domain&, const Domain&) = default;
};

enum class Access { Available, Missing, Denied, Error };

struct Counter {
    Access access;
    quint64 value = 0;
    quint64 enabledNs = 0;
    quint64 runningNs = 0;
    int errorNumber = 0;
};

struct Cpu {
    LogicalCpuTopology logical;
    int die = -1;
    bool packageFromSysfs = false;
    bool coreFromSysfs = false;

    friend bool operator==(const Cpu&, const Cpu&) = default;
};

struct Topology {
    QMap<int, Cpu> cpus;
    QMap<int, SensorComponent> packages;
    QString vendor;

    [[nodiscard]] std::optional<int> singleDiePackage() const;
    friend bool operator==(const Topology&, const Topology&) = default;
};
}
