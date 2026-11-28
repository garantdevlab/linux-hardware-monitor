#pragma once

#include <QByteArray>
#include <QList>
#include <QMap>
#include <QStringList>
#include <functional>
#include <optional>

namespace lhm {
enum class CpuFieldOrigin { Unknown, Sysfs, Affinity, Cpuid, ProcCpuinfo, Fallback, Conflict };

template<class T>
struct CpuField {
    std::optional<T> value = std::nullopt;
    CpuFieldOrigin origin = CpuFieldOrigin::Unknown;

    friend bool operator==(const CpuField&, const CpuField&) = default;
};

enum class CpuVendor { Amd, Intel, Hygon, Other, Unknown };
enum class CpuCoreType { Performance, Efficient, Other, Unknown };
enum class CpuPlatformIssueReason { Missing, Denied, Invalid, IoError, Conflict, Changed };

struct CpuPlatformIssue {
    QString field;
    CpuPlatformIssueReason reason;

    friend bool operator==(const CpuPlatformIssue&, const CpuPlatformIssue&) = default;
};

struct CpuIdentity {
    CpuVendor vendor = CpuVendor::Unknown;
    CpuField<QString> vendorId;
    CpuField<int> family;
    CpuField<int> model;
    CpuField<int> stepping;
    CpuField<quint32> signature;
    CpuField<QString> modelName;
    CpuField<QStringList> flags;
    CpuField<bool> hypervisor;
    CpuField<QString> hypervisorVendor;
};

struct CpuPhysicalCore {
    int package;
    std::optional<int> die;
    int core;

    friend bool operator==(const CpuPhysicalCore&, const CpuPhysicalCore&) = default;
};

struct CpuPlatformCpu {
    CpuIdentity identity;
    CpuField<int> package;
    CpuField<int> die;
    CpuField<int> core;
    CpuField<bool> present;
    CpuField<bool> online;
    CpuField<bool> allowed;
    CpuField<QList<int>> threadSiblings;
    CpuField<QList<int>> packageSiblings;
    std::optional<CpuPhysicalCore> physicalCore;
    CpuField<quint8> nativeCoreType;
    CpuCoreType coreType = CpuCoreType::Unknown;
    CpuField<QString> frequencyPolicy;
};

struct CpuPlatformPolicy {
    int number;
    CpuField<QString> key;
    CpuField<QList<int>> related;
    CpuField<QList<int>> affected;
    CpuField<QString> driver;
};

struct CpuPlatformSnapshot {
    // A changed snapshot is empty apart from its diagnostic reasons.
    bool coherent = false;
    QByteArray generation;
    QMap<int, CpuPlatformCpu> cpus;
    CpuField<QList<int>> present;
    CpuField<QList<int>> online;
    CpuField<QList<int>> allowed;
    QList<CpuPlatformPolicy> policies;
    QList<CpuPlatformIssue> issues;
};

// CPUID data bound to the queried logical CPU. Missing fields remain unknown.
struct CpuCpuidData {
    QString vendorId;
    std::optional<quint32> signature = std::nullopt;
    std::optional<bool> hypervisor = std::nullopt;
    QString hypervisorVendor;
    std::optional<quint8> nativeCoreType = std::nullopt;
};

struct CpuPlatformReaders {
    std::function<CpuField<QList<int>>()> affinity;
    std::function<QMap<int, CpuCpuidData>(const QList<int>&)> cpuid;
};

[[nodiscard]] CpuPlatformSnapshot readCpuPlatformSnapshot(const QString& sysRoot, const QString& procRoot,
    const CpuPlatformReaders& readers = {}, const std::function<bool()>& cancelled = {});
}
