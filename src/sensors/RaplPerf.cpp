#include "sensors/RaplPerf.h"
#include "sensors/SysfsInput.h"

#include <QDir>
#include <QFileInfo>
#include <QSet>
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <linux/perf_event.h>
#include <sys/syscall.h>

namespace lhm::rapl {
namespace {
using sysfsInput::PolicyDirectory;
using sysfsInput::unsignedNumber;

const auto eventSource = QStringLiteral("/bus/event_source/devices/");
const auto packagePmu = QStringLiteral("power");
const auto corePmu = QStringLiteral("power_core");

struct Alias {
    QString name;
    quint64 code;
    std::optional<Scope> scope = std::nullopt;
};

const Alias packageEvent{QStringLiteral("energy-pkg"), 2};
const Alias coreEvent{QStringLiteral("energy-core"), 1};
const std::array intelEvents{
    Alias{QStringLiteral("energy-cores"), 1, Scope::CorePlane},
    Alias{QStringLiteral("energy-gpu"), 4, Scope::Uncore},
    Alias{QStringLiteral("energy-ram"), 3, Scope::Dram},
    Alias{QStringLiteral("energy-psys"), 5, Scope::Platform},
};

std::optional<QList<int>> cpuList(const QByteArray& input, qsizetype knownCpus)
{
    QSet<int> seen;
    QList<int> cpus;
    for (const auto& item : input.trimmed().split(',')) {
        const auto bounds = item.split('-');
        const auto first = unsignedNumber<int>(bounds.first());
        const auto last = unsignedNumber<int>(bounds.last());
        if (bounds.size() > 2 || !first || !last || *first > *last
            || static_cast<qint64>(*last) - *first + 1 > knownCpus - cpus.size()) {
            return std::nullopt;
        }
        for (qint64 number = *first; number <= *last; ++number) {
            const auto cpu = static_cast<int>(number);
            if (seen.contains(cpu)) {
                return std::nullopt;
            }
            seen.insert(cpu);
            cpus.append(cpu);
        }
    }
    return cpus;
}

QMap<Domain, const Cpu*> representatives(const QList<int>& numbers, const Topology& topology,
                                         bool intel, bool physicalCore, Perf::DiscoveryScope scope)
{
    const bool strict = scope == Perf::DiscoveryScope::PackageAndCores;
    const bool verifiedPackage = scope != Perf::DiscoveryScope::All;
    QMap<int, QSet<int>> packageDies;
    bool packagesResolved = true;
    if (intel) {
        for (const auto& cpu : topology.cpus) {
            if (cpu.logical.physicalPackage && *cpu.logical.physicalPackage >= 0
                && (!verifiedPackage || cpu.packageFromSysfs)) {
                packageDies[*cpu.logical.physicalPackage].insert(cpu.die);
            } else {
                packagesResolved = false;
            }
        }
    }
    QMap<Domain, const Cpu*> domains;
    for (const int number : numbers) {
        const auto cpu = topology.cpus.constFind(number);
        if (cpu == topology.cpus.cend() || cpu->logical.number != number || !cpu->logical.physicalPackage) {
            return {};
        }
        const int package = *cpu->logical.physicalPackage;
        Domain domain{Scope::Package, package};
        if (physicalCore) {
            if (cpu->die < 0 || !cpu->logical.core || *cpu->logical.core < 0) {
                return {};
            }
            domain = {Scope::Core, package, cpu->die, *cpu->logical.core};
        } else if (intel) {
            if (cpu->die < 0) {
                return {};
            }
            // Offline CPUs can lose their topology. Normalize only a verified single die.
            if (!packagesResolved || packageDies.value(package).size() != 1) {
                domain = {Scope::Die, package, cpu->die};
            }
        }
        if (verifiedPackage && domain.scope == Scope::Die) {
            continue;
        }
        const bool usable = package >= 0 && topology.packages.contains(package)
            && cpu->logical.online == true && cpu->logical.directoryIdentity
            && (!verifiedPackage || cpu->packageFromSysfs)
            && (!strict || !physicalCore || cpu->coreFromSysfs);
        // A second representative contradicts the kernel PMU's one-per-domain mapping.
        const Cpu* representative = usable && !domains.contains(domain) ? &*cpu : nullptr;
        domains.insert(domain, representative);
    }
    return domains;
}

QByteArray readMetadata(const PolicyDirectory& directory, const QString& name, bool* denied)
{
    auto input = directory.read(name);
    if (denied && (input.errorNumber == EACCES || input.errorNumber == EPERM)) {
        *denied = true;
    }
    return std::move(input.data);
}

std::optional<long double> eventScale(const PolicyDirectory& directory, const Alias& alias, bool* denied)
{
    const auto spec = readMetadata(directory, alias.name, denied).trimmed();
    if (!spec.startsWith("event=") || readMetadata(directory, alias.name + QStringLiteral(".unit"), denied).trimmed() != "Joules") {
        return std::nullopt;
    }
    auto value = QByteArrayView(spec).sliced(6);
    int base = 10;
    if (value.startsWith("0x") || value.startsWith("0X")) {
        value = value.sliced(2);
        base = 16;
    }
    quint64 code{};
    const auto end = value.data() + value.size();
    const auto result = std::from_chars(value.data(), end, code, base);
    if (result.ec != std::errc{} || result.ptr != end || code != alias.code) {
        return std::nullopt;
    }
    bool valid = false;
    const auto scale = readMetadata(directory, alias.name + QStringLiteral(".scale"), denied).toDouble(&valid);
    return valid && std::isfinite(scale) && scale > 0 ? std::optional<long double>{scale} : std::nullopt;
}

Access failure(int error)
{
    switch (error) {
    case EACCES:
    case EPERM:
        return Access::Denied;
    case ENOENT:
    case ENODEV:
    case ENXIO:
    case ENOSYS:
    case EOPNOTSUPP:
        return Access::Missing;
    default:
        return Access::Error;
    }
}
}

bool perfCountRegressed(quint64 before, quint64 after)
{
    // Linux adds signed hardware deltas to the perf count. A negative delta
    // can underflow the accumulator and look like an unsigned increase.
    return after - before > static_cast<quint64>(std::numeric_limits<qint64>::max());
}

std::optional<double> perfWatts(const Counter& before, const Counter& after, long double joulesPerCount,
                                std::chrono::steady_clock::duration elapsed)
{
    using namespace std::chrono_literals;
    if (before.access != Access::Available || after.access != Access::Available
        || elapsed <= 0s || elapsed > 30s || !std::isfinite(joulesPerCount) || joulesPerCount <= 0
        || perfCountRegressed(before.value, after.value)
        || after.enabledNs <= before.enabledNs || after.runningNs <= before.runningNs
        || before.runningNs > before.enabledNs || after.runningNs > after.enabledNs
        || after.enabledNs - before.enabledNs != after.runningNs - before.runningNs) {
        return std::nullopt;
    }
    // Perf already accumulates the modular hardware deltas in its 64-bit count.
    const auto delta = after.value - before.value;
    const auto seconds = std::chrono::duration<long double>(elapsed).count();
    const auto watts = delta * joulesPerCount / seconds;
    if (!std::isfinite(watts) || watts > std::numeric_limits<double>::max()) {
        return std::nullopt;
    }
    return static_cast<double>(watts);
}

Perf::Perf(Reader reader) : m_reader(std::move(reader)) {}

Perf::OpenEvent::~OpenEvent()
{
    if (fd >= 0) {
        ::close(fd);
    }
}

QList<PerfEvent> Perf::discover(const QString& sysRoot, const Topology& topology, bool* metadataDenied,
                                DiscoveryScope scope)
{
    const bool intel = topology.vendor == QStringLiteral("GenuineIntel");
    const bool amd = topology.vendor == QStringLiteral("AuthenticAMD") || topology.vendor == QStringLiteral("HygonGenuine");
    const auto root = QFileInfo(sysRoot).canonicalFilePath();
    if ((!intel && !amd) || root.isEmpty()) {
        return {};
    }
    QList<PerfEvent> discovered;
    const auto native = root == QStringLiteral("/sys");
    const auto packagePath = root + eventSource + packagePmu;
    const auto corePath = root + eventSource + corePmu;
    const auto power = QFileInfo(packagePath).canonicalFilePath();
    const auto powerCore = QFileInfo(corePath).canonicalFilePath();
    if (!power.isEmpty() && power == powerCore) {
        return {};
    }
    const bool packageOnly = scope == DiscoveryScope::PackageOnly;
    const bool strict = scope == DiscoveryScope::PackageAndCores;
    std::optional<quint32> packageType;
    for (const bool physicalCore : {false, true}) {
        if (physicalCore && (packageOnly ? discovered.isEmpty() : intel && !strict)) {
            continue;
        }
        const auto& name = physicalCore ? corePmu : packagePmu;
        const auto& path = physicalCore ? powerCore : power;
        const auto& aliasPath = physicalCore ? corePath : packagePath;
        if (path != root + QStringLiteral("/devices/") + name && (native || path != aliasPath)) {
            continue;
        }
        const PolicyDirectory directory(path);
        // Check the sibling PMU type for a collision even if its events are excluded.
        const bool collisionOnly = physicalCore && (packageOnly || intel);
        auto* denied = collisionOnly ? nullptr : metadataDenied;
        const auto type = unsignedNumber<quint32>(readMetadata(directory, QStringLiteral("type"), denied));
        if (!directory.identity || !type || *type < PERF_TYPE_MAX) {
            continue;
        }
        if (!physicalCore) {
            packageType = type;
        } else if (type == packageType) {
            return {};
        }
        if (collisionOnly) {
            continue;
        }
        // Linux's RAPL PMU reserves every bit of config outside the 8-bit event code.
        const auto format = directory.child(QStringLiteral("format"));
        if (readMetadata(format, QStringLiteral("event"), metadataDenied).trimmed() != "config:0-7") {
            continue;
        }
        const auto cpus = cpuList(readMetadata(directory, QStringLiteral("cpumask"), metadataDenied), topology.cpus.size());
        if (!cpus) {
            continue;
        }
        const auto domains = representatives(*cpus, topology, intel, physicalCore, scope);
        if (domains.isEmpty()) {
            continue;
        }
        const auto events = directory.child(QStringLiteral("events"));
        const auto discoverAlias = [&](const Alias& alias) {
            // A per-die PMU exposes a representative for each die. Only a
            // known single die can identify the unqualified PSys endpoint.
            if (alias.scope == Scope::Platform
                && (domains.size() != 1 || domains.firstKey().scope != Scope::Package
                    || !topology.singleDiePackage())) {
                return;
            }
            const auto scale = eventScale(events, alias, metadataDenied);
            if (!scale) {
                return;
            }
            for (auto entry = domains.cbegin(); entry != domains.cend(); ++entry) {
                if (!*entry) {
                    continue;
                }
                PerfEvent event;
                event.domain = entry.key();
                if (alias.scope == Scope::Platform) {
                    event.domain = {Scope::Platform, -1};
                } else if (alias.scope) {
                    event.domain.scope = *alias.scope;
                }
                event.joulesPerCount = *scale;
                event.m_cpu = **entry;
                event.m_type = *type;
                event.m_config = alias.code;
                event.m_pmuName = name;
                event.m_pmuPath = path;
                event.m_pmuIdentity = *directory.identity;
                event.m_native = native;
                discovered.append(std::move(event));
            }
        };
        discoverAlias(physicalCore ? coreEvent : packageEvent);
        if (intel && scope == DiscoveryScope::All) {
            for (const auto& alias : intelEvents) {
                discoverAlias(alias);
            }
        }
    }
    std::ranges::sort(discovered, {}, &PerfEvent::domain);
    return discovered;
}

Counter Perf::read(const PerfEvent& event, InterruptPolicy interrupts)
{
    if (m_reader) {
        return m_reader(event);
    }
    if (!event.m_native) {
        return {Access::Missing};
    }
    auto cached = m_events.find(event.domain);
    if (cached != m_events.end() && cached->second.event != event) {
        m_events.erase(cached);
        cached = m_events.end();
    }
    if (cached == m_events.end()) {
        cached = m_events.try_emplace(event.domain, event).first;
        auto& opened = cached->second;
        perf_event_attr attr{};
        attr.size = sizeof(attr);
        attr.type = event.type();
        attr.config = event.config();
        attr.read_format = PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING;
        const auto fd = ::syscall(SYS_perf_event_open, &attr, -1, event.cpu(), -1, PERF_FLAG_FD_CLOEXEC);
        if (fd < 0) {
            const int error = errno;
            m_events.erase(cached);
            return {.access = failure(error), .errorNumber = error};
        }
        opened.fd = static_cast<int>(fd);
        const PolicyDirectory pmu(event.m_pmuPath);
        const PolicyDirectory cpu(QStringLiteral("/sys/devices/system/cpu/cpu%1").arg(event.cpu()));
        if (pmu.identity != event.m_pmuIdentity || cpu.identity != event.m_cpu.logical.directoryIdentity) {
            m_events.erase(cached);
            return {Access::Missing};
        }
    }

    std::array<quint64, 3> data{};
    ssize_t bytes;
    do {
        bytes = ::read(cached->second.fd, data.data(), sizeof(data));
    } while (bytes < 0 && errno == EINTR && interrupts == InterruptPolicy::Retry);
    if (bytes != static_cast<ssize_t>(sizeof(data)) || data[2] > data[1]) {
        const int error = bytes < 0 ? errno : 0;
        const auto status = bytes < 0 ? failure(error) : Access::Error;
        m_events.erase(cached);
        return {.access = status, .errorNumber = error};
    }
    return {Access::Available, data[0], data[1], data[2]};
}

void Perf::retain(const QList<PerfEvent>& active)
{
    // Both the event catalog and the cached descriptors are ordered by domain.
    auto candidate = active.cbegin();
    std::erase_if(m_events, [&](const auto& entry) {
        while (candidate != active.cend() && candidate->domain < entry.first) {
            ++candidate;
        }
        return candidate == active.cend() || *candidate != entry.second.event;
    });
}

void Perf::reset(const Domain& domain) noexcept
{
    m_events.erase(domain);
}

void Perf::reset() noexcept
{
    m_events.clear();
}

}
