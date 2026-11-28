#include "sensors/CpuPlatformSnapshot.h"

#include "sensors/CpuPlatformNative.h"
#include "sensors/HardwareComponentDiscovery.h"
#include "sensors/SysfsInput.h"

#include <QCryptographicHash>
#include <QDataStream>
#include <QDir>
#include <QSet>
#include <algorithm>
#include <memory>
#include <tuple>

namespace lhm {
namespace {
using Origin = CpuFieldOrigin;
using Issue = CpuPlatformIssueReason;
using sysfsInput::Input;
using sysfsInput::PolicyDirectory;
using sysfsInput::unsignedNumber;
constexpr int maximumCpuId = 65'535;
constexpr qsizetype maximumEntries = 16'384;
constexpr qsizetype maximumCpus = 8'192;
constexpr qsizetype topologyReadBudget = 32 * 1024 * 1024;
constexpr qsizetype maskMemberBudget = 1024 * 1024;

template<class T>
CpuField<T> observed(std::optional<T> value, Origin origin)
{
    return value ? CpuField<T>{std::move(value), origin} : CpuField<T>{};
}

template<class T>
CpuField<T> observed(T value, Origin origin)
{
    return {std::move(value), origin};
}

QString cpuField(int cpu, const QString& property)
{
    return QStringLiteral("cpu/%1/%2").arg(cpu).arg(property);
}

std::unique_ptr<PolicyDirectory> openRoot(const QString& path)
{
    if (!path.startsWith(u'/') || path != QDir::cleanPath(path) || path.contains(QChar::Null)) {
        return {};
    }
    auto directory = std::make_unique<PolicyDirectory>(QStringLiteral("/"));
    for (const auto& part : path.split(u'/', Qt::SkipEmptyParts)) {
        directory.reset(new PolicyDirectory(directory->child(part)));
    }
    return directory;
}

Issue reason(const Input& input)
{
    if (input.errorNumber == EACCES || input.errorNumber == EPERM) {
        return Issue::Denied;
    }
    if (input.errorNumber == ELOOP) {
        return Issue::Invalid;
    }
    return input.status == SensorStatus::Unavailable ? Issue::Missing : Issue::IoError;
}

bool token(QStringView value, qsizetype limit)
{
    return !value.isEmpty() && value.size() <= limit && std::ranges::all_of(value, [](QChar ch) {
        return (ch >= u'a' && ch <= u'z') || (ch >= u'A' && ch <= u'Z') || (ch >= u'0' && ch <= u'9')
            || ch == u'_' || ch == u'-' || ch == u'+';
    });
}

bool includes(const QList<int>& outer, const QList<int>& inner)
{
    return std::ranges::includes(outer, inner);
}

class Scan {
public:
    CpuPlatformSnapshot snapshot;
    QCryptographicHash hash{QCryptographicHash::Sha256};

    template<class... Values>
    void record(const Values&... values)
    {
        QByteArray bytes;
        QDataStream data(&bytes, QIODevice::WriteOnly);
        data.setVersion(QDataStream::Qt_6_0);
        (data << ... << values);
        hash.addData(bytes);
    }

    void issue(const QString& field, Issue why)
    {
        snapshot.issues.append({field, why});
    }

    void recordDirectory(const PolicyDirectory& dir)
    {
        record(dir.identity.has_value(), static_cast<qint32>(dir.errorNumber()));
        if (dir.identity) {
            record(dir.identity->first, dir.identity->second);
        }
    }

    Input input(const PolicyDirectory& dir, const QString& name, qsizetype limit = sysfsInput::attributeLimit)
    {
        // Bound worst-case storage of repeated masks in malformed fixture trees.
        const auto available = std::min(limit, m_remaining);
        const auto result = available > 0 ? dir.read(name, available) : Input{SensorStatus::Error, {}, EOVERFLOW};
        m_remaining -= result.status == SensorStatus::Error && !result.errorNumber ? available : result.data.size();
        record(static_cast<quint8>(result.status), static_cast<qint32>(result.errorNumber), result.data);
        return result;
    }

    QMap<int, QString> directories(const PolicyDirectory& dir, QByteArrayView prefix, const QString& field)
    {
        recordDirectory(dir);
        const auto entries = dir.entries(maximumEntries);
        if (!entries) {
            issue(field, reason({dir.status, {}, dir.errorNumber()}));
            return {};
        }
        QMap<int, QString> result;
        for (const auto& entry : *entries) {
            const auto id = sysfsInput::numbered(entry.toLatin1(), prefix);
            if (id && *id <= maximumCpuId) {
                result.insert(*id, entry);
            }
        }
        record(result.keys());
        return result;
    }

    CpuField<QList<int>> mask(const Input& result, const QString& field, Origin origin = Origin::Sysfs)
    {
        if (result.status != SensorStatus::Fresh) {
            issue(field, reason(result));
            return {};
        }
        if (m_maskMembers == 0) {
            issue(field, Issue::Invalid);
            return {};
        }
        const auto list = cpuList(result);
        if (!list || (!list->isEmpty() && list->last() > maximumCpuId) || list->size() > m_maskMembers) {
            issue(field, Issue::Invalid);
            return {};
        }
        m_maskMembers -= list->size();
        return observed(list, origin);
    }

    CpuField<int> coordinate(const PolicyDirectory& dir, const QString& file, const QString& field,
                             std::optional<int> procValue = std::nullopt)
    {
        const auto result = input(dir, file);
        if (result.status != SensorStatus::Fresh) {
            issue(field, reason(result));
            return observed(procValue, Origin::ProcCpuinfo);
        }
        if (result.data.trimmed() == "-1") {
            issue(field, Issue::Missing);
            return observed(procValue, Origin::ProcCpuinfo);
        }
        const auto id = unsignedNumber<int>(result.data);
        if (!id) {
            issue(field, Issue::Invalid);
            return observed(procValue, Origin::ProcCpuinfo);
        }
        if (procValue && procValue != id) {
            return conflict<int>(field);
        }
        return observed(id, Origin::Sysfs);
    }

    template<class T>
    CpuField<T> conflict(const QString& field)
    {
        issue(field, Issue::Conflict);
        return {std::nullopt, Origin::Conflict};
    }

private:
    qsizetype m_remaining = topologyReadBudget;
    qsizetype m_maskMembers = maskMemberBudget;
};

CpuIdentity procIdentity(const ProcessorInfo& proc)
{
    CpuIdentity identity;
    if (token(proc.vendor, 32)) {
        identity.vendorId = observed(proc.vendor, Origin::ProcCpuinfo);
    }
    if (!proc.model.isEmpty() && proc.model.size() <= 256) {
        identity.modelName = observed(proc.model, Origin::ProcCpuinfo);
    }
    identity.family = observed(proc.family, Origin::ProcCpuinfo);
    identity.model = observed(proc.modelId, Origin::ProcCpuinfo);
    identity.stepping = observed(proc.stepping, Origin::ProcCpuinfo);
    if (!proc.flags.isEmpty() && proc.flags.size() <= 512
        && std::ranges::all_of(proc.flags, [](const QString& flag) { return token(flag, 64); })) {
        identity.flags = observed(proc.flags, Origin::ProcCpuinfo);
        if (proc.flags.contains(QStringLiteral("hypervisor"))) {
            identity.hypervisor = observed(true, Origin::ProcCpuinfo);
        }
    }
    return identity;
}

CpuVendor vendor(const CpuField<QString>& field)
{
    if (!field.value) {
        return CpuVendor::Unknown;
    }
    const auto& id = *field.value;
    if (id == u"AuthenticAMD") {
        return CpuVendor::Amd;
    }
    if (id == u"GenuineIntel") {
        return CpuVendor::Intel;
    }
    if (id == u"HygonGenuine") {
        return CpuVendor::Hygon;
    }
    return CpuVendor::Other;
}

template<class T>
void mergeCpuid(Scan& scan, CpuField<T>& field, std::optional<T> value, const QString& property)
{
    if (value) {
        field = field.value && field.value != value
            ? scan.conflict<T>(property) : observed(std::move(value), Origin::Cpuid);
    }
}

void applyCpuid(Scan& scan, const QMap<int, CpuCpuidData>& cpuid, const QList<int>& eligible)
{
    for (auto it = scan.snapshot.cpus.begin(); it != scan.snapshot.cpus.end(); ++it) {
        const int number = it.key();
        auto& identity = it->identity;
        const auto entry = cpuid.constFind(number);
        const bool expected = std::ranges::binary_search(eligible, number);
        if (!expected || entry == cpuid.cend()) {
            if (expected) {
                scan.issue(cpuField(number, QStringLiteral("cpuid")), Issue::Missing);
            }
            identity.vendor = vendor(identity.vendorId);
            continue;
        }
        const auto& native = entry.value();
        const auto vendorId = token(native.vendorId, 32) ? std::optional{native.vendorId} : std::nullopt;
        mergeCpuid(scan, identity.vendorId, vendorId, cpuField(number, QStringLiteral("vendor_id")));
        identity.vendor = vendor(identity.vendorId);
        identity.signature = observed(native.signature, Origin::Cpuid);
        if (native.signature && identity.vendor != CpuVendor::Unknown && identity.vendor != CpuVendor::Other) {
            const quint32 signature = *native.signature;
            const int baseFamily = static_cast<int>(signature >> 8 & 0xf);
            const int family = baseFamily + (baseFamily == 0xf ? static_cast<int>(signature >> 20 & 0xff) : 0);
            const int model = static_cast<int>(signature >> 4 & 0xf)
                + ((baseFamily == 6 || baseFamily == 0xf) ? static_cast<int>(signature >> 12 & 0xf0) : 0);
            mergeCpuid(scan, identity.family, std::optional{family}, cpuField(number, QStringLiteral("family")));
            mergeCpuid(scan, identity.model, std::optional{model}, cpuField(number, QStringLiteral("model")));
            mergeCpuid(scan, identity.stepping, std::optional{static_cast<int>(signature & 0xf)},
                       cpuField(number, QStringLiteral("stepping")));
        }
        mergeCpuid(scan, identity.hypervisor, native.hypervisor, cpuField(number, QStringLiteral("hypervisor")));
        if (identity.hypervisor.value == true && token(native.hypervisorVendor, 16)) {
            identity.hypervisorVendor = observed(native.hypervisorVendor, Origin::Cpuid);
        }
        if (identity.vendor == CpuVendor::Intel && native.nativeCoreType) {
            it->nativeCoreType = observed(native.nativeCoreType, Origin::Cpuid);
            if (*native.nativeCoreType == 0x40) {
                it->coreType = CpuCoreType::Performance;
            } else if (*native.nativeCoreType == 0x20) {
                it->coreType = CpuCoreType::Efficient;
            }
        }
        scan.record(qint32(number), vendorId.value_or(QString{}), native.signature.has_value(),
                    native.signature.value_or(0), native.hypervisor.has_value(), native.hypervisor.value_or(false),
                    identity.hypervisorVendor.value.value_or(QString{}), it->nativeCoreType.value.has_value(),
                    it->nativeCoreType.value.value_or(0));
    }
}

CpuField<bool> membership(const CpuField<QList<int>>& mask, int cpu)
{
    return mask.value ? observed(std::ranges::binary_search(*mask.value, cpu), mask.origin)
                      : CpuField<bool>{std::nullopt, mask.origin};
}

CpuField<QList<int>> siblings(Scan& scan, const PolicyDirectory& topology, const QString& standard,
                              const QString& alias, const QString& field, int cpu,
                              const CpuField<QList<int>>& present)
{
    const auto first = scan.input(topology, standard);
    const auto second = scan.input(topology, alias);
    auto selected = first.status == SensorStatus::Unavailable && second.status == SensorStatus::Fresh
        ? scan.mask(second, field, Origin::Fallback) : scan.mask(first, field);
    if (!selected.value) {
        return selected;
    }
    if (first.status == SensorStatus::Fresh && second.status == SensorStatus::Fresh) {
        const auto alternative = scan.mask(second, field, Origin::Fallback);
        if (alternative.value && alternative.value != selected.value) {
            return scan.conflict<QList<int>>(field);
        }
    }
    if (!std::ranges::binary_search(*selected.value, cpu)
        || (present.value && !includes(*present.value, *selected.value))) {
        return scan.conflict<QList<int>>(field);
    }
    return selected;
}

void readCpu(Scan& scan, const PolicyDirectory& cpuRoot, const QString& directory, int number,
             const ProcessorInfo& proc, bool hasProc)
{
    const auto dir = cpuRoot.child(directory);
    const auto topology = dir.child(QStringLiteral("topology"));
    scan.recordDirectory(dir);
    scan.recordDirectory(topology);
    auto& cpu = scan.snapshot.cpus[number];
    cpu.identity = procIdentity(proc);
    cpu.package = scan.coordinate(topology, QStringLiteral("physical_package_id"),
                                  cpuField(number, QStringLiteral("package")), proc.package);
    cpu.die = scan.coordinate(topology, QStringLiteral("die_id"), cpuField(number, QStringLiteral("die")));
    cpu.core = scan.coordinate(topology, QStringLiteral("core_id"), cpuField(number, QStringLiteral("core")), proc.core);
    cpu.present = membership(scan.snapshot.present, number);
    if (cpu.present.origin == Origin::Unknown && dir.identity) {
        cpu.present = observed(true, Origin::Fallback);
    }
    cpu.online = membership(scan.snapshot.online, number);
    const auto local = scan.input(dir, QStringLiteral("online"), 64);
    const auto localOnline = unsignedNumber<int>(local.data);
    if (localOnline && *localOnline <= 1) {
        const bool online = *localOnline == 1;
        if (cpu.online.value && *cpu.online.value != online) {
            cpu.online = scan.conflict<bool>(cpuField(number, QStringLiteral("online")));
        } else if (cpu.online.origin == Origin::Unknown) {
            cpu.online = observed(online, Origin::Sysfs);
        }
    } else if (local.status == SensorStatus::Fresh) {
        scan.issue(cpuField(number, QStringLiteral("online")), Issue::Invalid);
    } else if (local.status != SensorStatus::Unavailable || cpu.online.origin == Origin::Unknown) {
        scan.issue(cpuField(number, QStringLiteral("online")), reason(local));
    }
    if (cpu.online.origin == Origin::Unknown && hasProc) {
        cpu.online = observed(true, Origin::Fallback);
    }
    cpu.allowed = membership(scan.snapshot.allowed, number);
    // Linux often retains offline CPU directories without topology attributes.
    if (cpu.online.value == false || cpu.present.value == false) {
        return;
    }
    cpu.threadSiblings = siblings(scan, topology, QStringLiteral("core_cpus_list"),
                                  QStringLiteral("thread_siblings_list"),
                                  cpuField(number, QStringLiteral("thread_siblings")), number, scan.snapshot.present);
    cpu.packageSiblings = siblings(scan, topology, QStringLiteral("package_cpus_list"),
                                   QStringLiteral("core_siblings_list"),
                                   cpuField(number, QStringLiteral("package_siblings")), number, scan.snapshot.present);
}

void validatePhysicalCores(Scan& scan)
{
    using Coordinates = std::tuple<int, std::optional<int>, int>;
    QMap<Coordinates, QList<int>> byCoordinates;
    const auto& cpus = scan.snapshot.cpus;
    // Compare first, then annotate. The result must not depend on traversal order.
    QMap<int, QList<int>> onlinePackages;
    for (auto it = cpus.cbegin(); it != cpus.cend(); ++it) {
        if (it->package.origin == Origin::Sysfs && it->online.value == true) {
            onlinePackages[*it->package.value].append(it.key());
        }
    }
    QList<int> inconsistentPackages;
    for (auto it = cpus.cbegin(); it != cpus.cend(); ++it) {
        const auto& cpu = it.value();
        if (!cpu.packageSiblings.value || cpu.package.origin != Origin::Sysfs) {
            continue;
        }
        const auto online = onlinePackages.constFind(*cpu.package.value);
        if (online != onlinePackages.cend() && !includes(*cpu.packageSiblings.value, online.value())) {
            inconsistentPackages.append(it.key());
            continue;
        }
        for (const int peer : *cpu.packageSiblings.value) {
            const auto related = cpus.constFind(peer);
            if (related != cpus.cend() && related->online.value != false && related->package.origin == Origin::Sysfs
                && (related->package.value != cpu.package.value
                    || (related->packageSiblings.value && related->packageSiblings.value != cpu.packageSiblings.value))) {
                inconsistentPackages.append(it.key());
                break;
            }
        }
    }
    for (const int number : inconsistentPackages) {
        scan.snapshot.cpus[number].packageSiblings =
            scan.conflict<QList<int>>(cpuField(number, QStringLiteral("package_siblings")));
    }
    for (auto it = cpus.cbegin(); it != cpus.cend(); ++it) {
        const auto& cpu = it.value();
        if (cpu.package.origin == Origin::Sysfs && cpu.core.origin == Origin::Sysfs
            && cpu.die.origin != Origin::Conflict && cpu.online.origin != Origin::Conflict
            && cpu.packageSiblings.origin != Origin::Conflict && cpu.online.value != false && cpu.present.value != false) {
            byCoordinates[{*cpu.package.value, cpu.die.value, *cpu.core.value}].append(it.key());
        }
    }
    for (auto it = byCoordinates.cbegin(); it != byCoordinates.cend(); ++it) {
        const auto& numbers = it.value();
        bool compatible = true;
        bool missing = false;
        for (const int number : numbers) {
            const auto cpu = cpus.constFind(number);
            if (!cpu->threadSiblings.value) {
                missing = true;
                continue;
            }
            auto active = *cpu->threadSiblings.value;
            active.removeIf([&](int peer) {
                const auto entry = cpus.constFind(peer);
                return entry != cpus.cend() && entry->online.value == false;
            });
            compatible &= active == numbers;
        }
        const auto& [package, die, core] = it.key();
        if (compatible && !missing) {
            for (const int number : numbers) {
                scan.snapshot.cpus[number].physicalCore = CpuPhysicalCore{package, die, core};
            }
        } else {
            for (const int number : numbers) {
                scan.issue(cpuField(number, QStringLiteral("physical_core")),
                           compatible ? Issue::Missing : Issue::Conflict);
            }
        }
    }
}

QString policyKey(const QList<int>& related)
{
    QStringList ids;
    ids.reserve(related.size());
    for (const int cpu : related) {
        ids.append(QString::number(cpu));
    }
    return QStringLiteral("cpus/") + ids.join(u',');
}

void readPolicies(Scan& scan, const PolicyDirectory& cpuRoot, const std::function<bool()>& cancelled)
{
    const auto cpufreq = cpuRoot.child(QStringLiteral("cpufreq"));
    const auto directories = scan.directories(cpufreq, "policy", QStringLiteral("cpufreq"));
    QMap<int, qsizetype> ownership;
    QSet<qsizetype> ambiguous;
    for (auto it = directories.cbegin(); it != directories.cend(); ++it) {
        if (cancelled && cancelled()) {
            return;
        }
        const auto dir = cpufreq.child(it.value());
        scan.recordDirectory(dir);
        const auto prefix = QStringLiteral("policy/%1/").arg(it.key());
        CpuPlatformPolicy policy{.number = it.key(), .key = {}, .related = {}, .affected = {}, .driver = {}};
        policy.related = scan.mask(scan.input(dir, QStringLiteral("related_cpus")), prefix + QStringLiteral("related_cpus"));
        policy.affected = scan.mask(scan.input(dir, QStringLiteral("affected_cpus")), prefix + QStringLiteral("affected_cpus"));
        const auto driver = scan.input(dir, QStringLiteral("scaling_driver"), 64);
        const auto name = QString::fromLatin1(driver.data.trimmed());
        if (driver.status != SensorStatus::Fresh) {
            scan.issue(prefix + QStringLiteral("scaling_driver"), reason(driver));
        } else if (token(name, 64)) {
            policy.driver = observed(name, Origin::Sysfs);
        } else {
            scan.issue(prefix + QStringLiteral("scaling_driver"), Issue::Invalid);
        }
        if (policy.affected.value && ((policy.related.value && !includes(*policy.related.value, *policy.affected.value))
                || (scan.snapshot.online.value && !includes(*scan.snapshot.online.value, *policy.affected.value)))) {
            policy.affected = scan.conflict<QList<int>>(prefix + QStringLiteral("affected_cpus"));
        }
        if (policy.related.value && !policy.related.value->isEmpty()) {
            if (scan.snapshot.present.value && !includes(*scan.snapshot.present.value, *policy.related.value)) {
                policy.related = scan.conflict<QList<int>>(prefix + QStringLiteral("related_cpus"));
            } else {
                const auto index = scan.snapshot.policies.size();
                policy.key = observed(policyKey(*policy.related.value), Origin::Sysfs);
                for (const int cpu : *policy.related.value) {
                    const auto owner = ownership.constFind(cpu);
                    if (owner == ownership.cend()) {
                        ownership.insert(cpu, index);
                    } else {
                        ambiguous.insert(index);
                        ambiguous.insert(owner.value());
                    }
                }
            }
        }
        scan.snapshot.policies.append(std::move(policy));
    }
    for (qsizetype index = 0; index < scan.snapshot.policies.size(); ++index) {
        auto& policy = scan.snapshot.policies[index];
        if (ambiguous.contains(index)) {
            policy.key = scan.conflict<QString>(QStringLiteral("policy/%1/key").arg(policy.number));
        }
    }
    for (auto it = ownership.cbegin(); it != ownership.cend(); ++it) {
        if (auto cpu = scan.snapshot.cpus.find(it.key()); cpu != scan.snapshot.cpus.end()) {
            cpu->frequencyPolicy = scan.snapshot.policies.at(it.value()).key;
        }
    }
}

bool collect(Scan& scan, const QString& sysRoot, const QString& procRoot, const CpuPlatformReaders& readers,
             const std::function<bool()>& cancelled)
{
    if (cancelled && cancelled()) {
        return false;
    }
    const auto sys = openRoot(sysRoot);
    const auto proc = openRoot(procRoot);
    const auto devices = sys ? sys->child(QStringLiteral("devices"))
                             : PolicyDirectory(QStringLiteral(""), -1);
    const auto cpuRoot = devices.child(QStringLiteral("system")).child(QStringLiteral("cpu"));
    const auto directories = scan.directories(cpuRoot, "cpu", QStringLiteral("cpu_sysfs"));
    auto& snapshot = scan.snapshot;
    snapshot.present = scan.mask(scan.input(cpuRoot, QStringLiteral("present")), QStringLiteral("present_cpus"));
    snapshot.online = scan.mask(scan.input(cpuRoot, QStringLiteral("online")), QStringLiteral("online_cpus"));
    if (snapshot.present.value && snapshot.online.value && !includes(*snapshot.present.value, *snapshot.online.value)) {
        snapshot.online = scan.conflict<QList<int>>(QStringLiteral("online_cpus"));
    }
    const bool native = sysRoot == u"/sys" && procRoot == u"/proc";
    snapshot.allowed = readers.affinity ? readers.affinity() : native ? readCpuPlatformAffinity() : CpuField<QList<int>>{};
    if (snapshot.allowed.value) {
        auto& allowed = *snapshot.allowed.value;
        std::ranges::sort(allowed);
        if (allowed.size() > maximumCpus || (!allowed.isEmpty() && (allowed.first() < 0 || allowed.last() > maximumCpuId))
            || std::ranges::adjacent_find(allowed) != allowed.end()) {
            snapshot.allowed = {};
            scan.issue(QStringLiteral("allowed_cpus"), Issue::Invalid);
        } else if (snapshot.online.value && !includes(*snapshot.online.value, allowed)) {
            snapshot.allowed = scan.conflict<QList<int>>(QStringLiteral("allowed_cpus"));
        }
    } else if (native || readers.affinity) {
        scan.issue(QStringLiteral("allowed_cpus"), Issue::IoError);
    }
    scan.record(static_cast<quint8>(snapshot.allowed.origin), snapshot.allowed.value.value_or(QList<int>{}));

    const auto procInput = proc ? proc->read(QStringLiteral("cpuinfo"), processorInfoLimit)
                                : Input{SensorStatus::Unavailable};
    scan.record(static_cast<quint8>(procInput.status), static_cast<qint32>(procInput.errorNumber));
    const auto cpuinfo = parseProcessorInfo(procInput, true);
    if (procInput.status != SensorStatus::Fresh) {
        scan.issue(QStringLiteral("cpuinfo"), reason(procInput));
    } else if (cpuinfo.isEmpty()) {
        scan.issue(QStringLiteral("cpuinfo"), Issue::Invalid);
    }
    QSet<int> candidates;
    candidates.unite(QSet<int>(directories.keyBegin(), directories.keyEnd()));
    candidates.unite(QSet<int>(cpuinfo.keyBegin(), cpuinfo.keyEnd()));
    for (const auto* mask : {&snapshot.present, &snapshot.online, &snapshot.allowed}) {
        if (mask->value) {
            candidates.unite(QSet<int>(mask->value->begin(), mask->value->end()));
        }
    }
    auto numbers = candidates.values();
    std::ranges::sort(numbers);
    if (numbers.size() > maximumCpus || (!numbers.isEmpty() && numbers.last() > maximumCpuId)) {
        scan.issue(QStringLiteral("cpus"), Issue::Invalid);
        return false;
    }
    scan.record(numbers);
    const auto power = sys ? sys->child(QStringLiteral("power")) : PolicyDirectory(QStringLiteral(""), -1);
    const auto suspend = power.child(QStringLiteral("suspend_stats"));
    // Include the successful-suspend counter in the fingerprint when the kernel exposes it.
    scan.input(suspend, QStringLiteral("success"), 64);

    for (const int number : numbers) {
        if (cancelled && cancelled()) {
            return false;
        }
        const auto procCpu = cpuinfo.value(number);
        scan.record(procCpu.vendor, procCpu.package.value_or(-1), procCpu.core.value_or(-1),
                    procCpu.family.value_or(-1), procCpu.modelId.value_or(-1), procCpu.stepping.value_or(-1), procCpu.flags);
        const auto dirName = directories.value(number, QStringLiteral("cpu%1").arg(number));
        readCpu(scan, cpuRoot, dirName, number, procCpu, cpuinfo.contains(number));
    }
    validatePhysicalCores(scan);
    readPolicies(scan, cpuRoot, cancelled);
    return !(cancelled && cancelled());
}

QList<int> cpuidEligible(const CpuPlatformSnapshot& snapshot)
{
    QList<int> result;
    if (snapshot.allowed.value && snapshot.allowed.origin == Origin::Affinity) {
        for (const int cpu : *snapshot.allowed.value) {
            const auto entry = snapshot.cpus.constFind(cpu);
            if (entry != snapshot.cpus.cend() && entry->online.origin == Origin::Sysfs && entry->online.value == true
                && entry->present.value != false) {
                result.append(cpu);
            }
        }
    }
    return result;
}

CpuPlatformSnapshot incompleteSnapshot(QList<CpuPlatformIssue> issues)
{
    CpuPlatformSnapshot result;
    result.issues = std::move(issues);
    return result;
}
}

CpuPlatformSnapshot readCpuPlatformSnapshot(const QString& sysRoot, const QString& procRoot,
    const CpuPlatformReaders& readers, const std::function<bool()>& cancelled)
{
    for (int attempt = 0; attempt < 2; ++attempt) {
        Scan before;
        if (!collect(before, sysRoot, procRoot, readers, cancelled)) {
            return incompleteSnapshot(std::move(before.snapshot.issues));
        }
        const bool native = sysRoot == u"/sys" && procRoot == u"/proc";
        const auto eligible = native || readers.cpuid ? cpuidEligible(before.snapshot) : QList<int>{};
        if (cancelled && cancelled()) {
            return {};
        }
        const auto cpuid = eligible.isEmpty() ? QMap<int, CpuCpuidData>{}
            : readers.cpuid ? readers.cpuid(eligible)
            : native ? readCpuPlatformCpuid(eligible) : QMap<int, CpuCpuidData>{};
        Scan after;
        if (!collect(after, sysRoot, procRoot, readers, cancelled)) {
            return incompleteSnapshot(std::move(after.snapshot.issues));
        }
        if (before.hash.result() == after.hash.result()) {
            applyCpuid(after, cpuid, eligible);
            after.snapshot.generation = after.hash.result();
            after.snapshot.coherent = true;
            return std::move(after.snapshot);
        }
    }
    return incompleteSnapshot({{QStringLiteral("topology"), Issue::Changed}});
}
}
