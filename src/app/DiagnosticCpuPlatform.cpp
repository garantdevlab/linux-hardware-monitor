#include "app/DiagnosticCpuPlatform.h"

#include "app/DiagnosticInventory.h"
#include "sensors/CpuPlatformSnapshot.h"

#include <QJsonArray>
#include <type_traits>

namespace lhm::diagnostics {
namespace {
using namespace Qt::StringLiterals;

QString originName(CpuFieldOrigin origin)
{
    switch (origin) {
    case CpuFieldOrigin::Unknown: return u"unknown"_s;
    case CpuFieldOrigin::Sysfs: return u"sysfs"_s;
    case CpuFieldOrigin::Affinity: return u"affinity"_s;
    case CpuFieldOrigin::Cpuid: return u"cpuid"_s;
    case CpuFieldOrigin::ProcCpuinfo: return u"proc_cpuinfo"_s;
    case CpuFieldOrigin::Fallback: return u"fallback"_s;
    case CpuFieldOrigin::Conflict: return u"conflict"_s;
    }
    return u"unknown"_s;
}

QString issueName(CpuPlatformIssueReason reason)
{
    switch (reason) {
    case CpuPlatformIssueReason::Missing: return u"missing"_s;
    case CpuPlatformIssueReason::Denied: return u"access_denied"_s;
    case CpuPlatformIssueReason::Invalid: return u"invalid"_s;
    case CpuPlatformIssueReason::IoError: return u"io_error"_s;
    case CpuPlatformIssueReason::Conflict: return u"conflict"_s;
    case CpuPlatformIssueReason::Changed: return u"changed"_s;
    }
    return u"unknown"_s;
}

QString vendorName(CpuVendor vendor)
{
    switch (vendor) {
    case CpuVendor::Amd: return u"amd"_s;
    case CpuVendor::Intel: return u"intel"_s;
    case CpuVendor::Hygon: return u"hygon"_s;
    case CpuVendor::Other: return u"other"_s;
    case CpuVendor::Unknown: return u"unknown"_s;
    }
    return u"unknown"_s;
}

QString coreTypeName(CpuCoreType type)
{
    switch (type) {
    case CpuCoreType::Performance: return u"performance"_s;
    case CpuCoreType::Efficient: return u"efficient"_s;
    case CpuCoreType::Other: return u"other"_s;
    case CpuCoreType::Unknown: return u"unknown"_s;
    }
    return u"unknown"_s;
}

template<class T>
QJsonObject field(const CpuField<T>& property, const ReportText& privacy)
{
    QJsonValue value = QJsonValue::Null;
    if (property.value) {
        if constexpr (std::is_same_v<T, QList<int>>) {
            QJsonArray cpus;
            for (const auto cpu : *property.value) {
                cpus.append(cpu);
            }
            value = cpus;
        } else if constexpr (std::is_same_v<T, QStringList>) {
            QJsonArray tokens;
            for (const auto& token : *property.value) {
                tokens.append(privacy.clean(token));
            }
            value = tokens;
        } else if constexpr (std::is_same_v<T, QString>) {
            value = privacy.clean(*property.value);
        } else if constexpr (std::is_same_v<T, bool>) {
            value = *property.value;
        } else {
            value = static_cast<qint64>(*property.value);
        }
    }
    return {{u"value"_s, value}, {u"origin"_s, originName(property.origin)}};
}

QJsonObject policyKey(const CpuField<QString>& key)
{
    // Keys are generated from CPU numbers; their length grows with the CPU mask.
    return {{u"value"_s, key.value ? QJsonValue(*key.value) : QJsonValue::Null}, {u"origin"_s, originName(key.origin)}};
}

QJsonObject cpuIdentity(const CpuIdentity& identity, const ReportText& privacy)
{
    return {{u"vendor"_s, vendorName(identity.vendor)}, {u"vendor_id"_s, field(identity.vendorId, privacy)},
        {u"family"_s, field(identity.family, privacy)}, {u"model"_s, field(identity.model, privacy)},
        {u"stepping"_s, field(identity.stepping, privacy)}, {u"signature"_s, field(identity.signature, privacy)},
        {u"model_name"_s, field(identity.modelName, privacy)}, {u"flags"_s, field(identity.flags, privacy)},
        {u"hypervisor"_s, field(identity.hypervisor, privacy)}, {u"hypervisor_vendor"_s, field(identity.hypervisorVendor, privacy)}};
}

QJsonObject logicalCpu(int id, const CpuPlatformCpu& cpu, const ReportText& privacy)
{
    QJsonValue physicalCore = QJsonValue::Null;
    if (const auto& core = cpu.physicalCore) {
        physicalCore = QJsonObject{{u"package"_s, core->package}, {u"core"_s, core->core},
            {u"die"_s, core->die ? QJsonValue(*core->die) : QJsonValue::Null}};
    }
    return {{u"id"_s, id}, {u"identity"_s, cpuIdentity(cpu.identity, privacy)},
        {u"package"_s, field(cpu.package, privacy)}, {u"die"_s, field(cpu.die, privacy)}, {u"core"_s, field(cpu.core, privacy)},
        {u"present"_s, field(cpu.present, privacy)}, {u"online"_s, field(cpu.online, privacy)},
        {u"allowed"_s, field(cpu.allowed, privacy)}, {u"physical_core"_s, physicalCore},
        {u"thread_siblings"_s, field(cpu.threadSiblings, privacy)}, {u"package_siblings"_s, field(cpu.packageSiblings, privacy)},
        {u"core_type"_s, coreTypeName(cpu.coreType)}, {u"native_core_type"_s, field(cpu.nativeCoreType, privacy)},
        {u"frequency_policy"_s, policyKey(cpu.frequencyPolicy)}};
}
}

QJsonObject serializeCpuPlatformReport(const CpuPlatformSnapshot& snapshot, const ReportText& privacy,
    const std::function<bool()>& cancelled)
{
    if (cancelled && cancelled()) {
        return {};
    }
    QJsonArray cpus;
    for (auto it = snapshot.cpus.cbegin(); it != snapshot.cpus.cend(); ++it) {
        if (cancelled && cancelled()) {
            return {};
        }
        cpus.append(logicalCpu(it.key(), it.value(), privacy));
    }
    QJsonArray policies;
    for (const auto& policy : snapshot.policies) {
        if (cancelled && cancelled()) {
            return {};
        }
        policies.append(QJsonObject{{u"number"_s, policy.number}, {u"key"_s, policyKey(policy.key)},
            {u"related_cpus"_s, field(policy.related, privacy)}, {u"affected_cpus"_s, field(policy.affected, privacy)},
            {u"scaling_driver"_s, field(policy.driver, privacy)}});
    }
    QJsonArray issues;
    for (const auto& issue : snapshot.issues) {
        if (cancelled && cancelled()) {
            return {};
        }
        // The collector generates field names from fixed labels and numeric IDs.
        issues.append(QJsonObject{{u"field"_s, issue.field}, {u"reason"_s, issueName(issue.reason)}});
    }
    return {{u"schema_version"_s, 1}, {u"coherent"_s, snapshot.coherent},
        {u"generation"_s, snapshot.generation.isEmpty() ? QJsonValue::Null : QJsonValue(QString::fromLatin1(snapshot.generation.toHex()))},
        {u"present_cpus"_s, field(snapshot.present, privacy)}, {u"online_cpus"_s, field(snapshot.online, privacy)},
        {u"allowed_cpus"_s, field(snapshot.allowed, privacy)}, {u"cpus"_s, cpus}, {u"frequency_policies"_s, policies},
        {u"issues"_s, issues}};
}
}
