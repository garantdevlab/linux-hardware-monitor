#include "sensors/RaplDiscovery.h"
#include "sensors/HardwareComponentDiscovery.h"
#include "sensors/SysfsInput.h"

#include <QDir>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSet>
#include <algorithm>
#include <array>
#include <cerrno>
#include <limits>
#include <tuple>
#include <utility>
#include <time.h>

namespace lhm::rapl {
namespace {
using namespace std::chrono_literals;

std::optional<std::chrono::nanoseconds> clockTime(clockid_t clock)
{
    timespec time{};
    if (::clock_gettime(clock, &time) != 0) {
        return std::nullopt;
    }
    return std::chrono::seconds(time.tv_sec) + std::chrono::nanoseconds(time.tv_nsec);
}

std::optional<std::chrono::nanoseconds> bootOffset()
{
    for (int attempt = 0; attempt < 3; ++attempt) {
        const auto before = clockTime(CLOCK_MONOTONIC);
        const auto boot = clockTime(CLOCK_BOOTTIME);
        const auto after = clockTime(CLOCK_MONOTONIC);
        if (!before || !boot || !after) {
            break;
        }
        if (*after - *before < 1ms) {
            return *boot - (*before + (*after - *before) / 2);
        }
    }
    return std::nullopt;
}
}

ResumeTracker::ResumeTracker(BootOffsetReader readBootOffset) : m_readBootOffset(std::move(readBootOffset)) {}

bool ResumeTracker::resumed(const QString& sysRoot)
{
    const auto offset = m_readBootOffset ? m_readBootOffset() : sysRoot == u"/sys" ? bootOffset() : std::nullopt;
    const auto input = sysfsInput::readFile(sysRoot + QStringLiteral("/power/suspend_stats/success"), 32);
    const auto count = sysfsInput::unsignedNumber<quint64>(input.data);
    const bool countChanged = count && std::exchange(m_suspendCount, count).value_or(*count) != *count;
    if (offset) {
        // The kernel can thaw our worker before it increments the sysfs count.
        // Use the clock change for both detection and deduplication when available.
        const auto previous = std::exchange(m_bootOffset, offset);
        return previous ? std::chrono::abs(*offset - *previous) >= 1ms : countChanged;
    }
    return countChanged;
}

namespace {
using sysfsInput::numbered;
using sysfsInput::readFile;
using sysfsInput::unsignedNumber;
constexpr int directoryFlags = O_PATH | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW;

class FileDescriptor {
public:
    explicit FileDescriptor(int fd) : m_fd(fd) {}
    ~FileDescriptor()
    {
        if (m_fd >= 0) {
            ::close(m_fd);
        }
    }
    FileDescriptor(const FileDescriptor&) = delete;
    FileDescriptor& operator=(const FileDescriptor&) = delete;

    [[nodiscard]] int get() const { return m_fd; }

private:
    const int m_fd;
};

Access accessFailure(int error)
{
    switch (error) {
    case EACCES:
    case EPERM:
        return Access::Denied;
    case ENOENT:
    case ENOTDIR:
    case ENODEV:
        return Access::Missing;
    default:
        return Access::Error;
    }
}

QString canonicalInside(const QString& root, const QString& path)
{
    const auto canonical = QFileInfo(path).canonicalFilePath();
    return !root.isEmpty() && canonical.startsWith(root + QLatin1Char('/')) ? canonical : QString{};
}

int openCanonicalDirectory(const QString& path)
{
    if (!path.startsWith(QLatin1Char('/')) || path != QDir::cleanPath(path)) {
        errno = EINVAL;
        return -1;
    }
    int directory = ::open("/", directoryFlags);
    if (directory < 0) {
        return -1;
    }
    // Follow no symlinks at open time, even if the canonical path changed
    // between discovery and opening the counter.
    for (const auto& part : path.split(QLatin1Char('/'), Qt::SkipEmptyParts)) {
        const int child = ::openat(directory, QFile::encodeName(part).constData(), directoryFlags);
        const int error = errno;
        ::close(directory);
        if (child < 0) {
            errno = error;
            return -1;
        }
        directory = child;
    }
    return directory;
}

struct Attribute {
    Access access;
    QByteArray data;
};

Attribute readAttribute(int directory, const char* name)
{
    const FileDescriptor input(::openat(directory, name, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW));
    if (input.get() < 0) {
        return {accessFailure(errno), {}};
    }
    struct stat stat{};
    if (::fstat(input.get(), &stat) < 0) {
        return {accessFailure(errno), {}};
    }
    if (!S_ISREG(stat.st_mode)) {
        return {Access::Error, {}};
    }
    std::array<char, 128> bytes;
    size_t size = 0;
    while (size < bytes.size()) {
        const auto count = ::read(input.get(), bytes.data() + size, bytes.size() - size);
        if (count == 0) {
            return {Access::Available, QByteArray(bytes.data(), static_cast<qsizetype>(size)).trimmed()};
        }
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            return {accessFailure(errno), {}};
        }
        size += static_cast<size_t>(count);
    }
    return {Access::Error, {}};
}

QStringList powercapZones(const QString& sysRoot)
{
    const auto root = QFileInfo(sysRoot).canonicalFilePath();
    const auto powercap = canonicalInside(root, sysRoot + QStringLiteral("/class/powercap"));
    if (powercap.isEmpty()) {
        return {};
    }
    static const QRegularExpression controller(QStringLiteral(
        "^(?:intel|amd)-rapl(?:-[a-z0-9]+)*(?::[0-9]+)*$"));
    QSet<QString> visited{powercap};
    QStringList current{powercap};
    QSet<QString> zones;
    // The ABI exposes flat class aliases and a controller/package/child
    // hierarchy. Canonical paths collapse aliases of the same zone.
    for (int depth = 0; depth < 3 && !current.isEmpty(); ++depth) {
        QStringList next;
        for (const auto& path : std::as_const(current)) {
            const QDir directory(path);
            for (const auto& entry : directory.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
                if (!controller.match(entry).hasMatch()) {
                    continue;
                }
                const auto target = canonicalInside(root, directory.filePath(entry));
                if (target.isEmpty()) {
                    continue;
                }
                if (entry.contains(QLatin1Char(':'))) {
                    zones.insert(target);
                }
                if (!visited.contains(target)) {
                    visited.insert(target);
                    next.append(target);
                }
            }
        }
        current = std::move(next);
    }
    auto paths = zones.values();
    std::ranges::sort(paths);
    return paths;
}

std::optional<Domain> packageDomain(const QByteArray& name, const Topology& topology)
{
    static const QRegularExpression packageName(QStringLiteral(
        "^package-(0|[1-9][0-9]*)(?:-die-(0|[1-9][0-9]*))?$"));
    const auto match = packageName.match(QString::fromLatin1(name));
    const auto package = unsignedNumber<int>(match.captured(1).toLatin1());
    if (!package || !topology.packages.contains(*package)) {
        return std::nullopt;
    }
    if (match.capturedLength(2) <= 0) {
        return Domain{Scope::Package, *package};
    }
    const auto die = unsignedNumber<int>(match.captured(2).toLatin1());
    if (!die || std::ranges::none_of(topology.cpus, [&](const Cpu& cpu) {
            return cpu.logical.physicalPackage == package && cpu.die == *die;
        })) {
        return std::nullopt;
    }
    return Domain{Scope::Die, *package, *die};
}

std::optional<Domain> platformDomain(const QByteArray& name, const QString& path, const Topology& topology)
{
    // Linux registers PSys as a top-level zone, even when the name carries
    // a package suffix. The suffix distinguishes kernel endpoints.
    if (QFileInfo(path).fileName().count(QLatin1Char(':')) != 1) {
        return std::nullopt;
    }
    if (name == "psys") {
        return Domain{Scope::Platform, -1};
    }
    if (const auto number = numbered(name, "psys-")) {
        // Without a second package or die, a corroborated suffix and the
        // unsuffixed perf endpoint identify the same platform scope.
        return Domain{Scope::Platform, topology.singleDiePackage() == number ? -1 : *number};
    }
    return std::nullopt;
}

std::optional<Scope> childScope(const QByteArray& name)
{
    if (name == "core") return Scope::CorePlane;
    if (name == "uncore") return Scope::Uncore;
    if (name == "dram") return Scope::Dram;
    return std::nullopt;
}

void readLimits(const QString& path, const Domain& domain, int directory, QList<PowercapLimit>& limits)
{
    const auto names = QDir(path).entryList({QStringLiteral("constraint_*_name")}, QDir::Files | QDir::NoSymLinks);
    for (const auto& file : names) {
        const auto index = numbered(file.chopped(5).toLatin1(), "constraint_");
        if (!index) {
            continue;
        }
        const auto stem = QByteArray("constraint_") + QByteArray::number(*index);
        const auto name = readAttribute(directory, (stem + "_name").constData()).data;
        if (name != "long_term" && name != "short_term") {
            continue;
        }
        const auto kind = name == "long_term" ? LimitKind::Pl1 : LimitKind::Pl2;
        const auto power = readAttribute(directory, (stem + "_power_limit_uw").constData());
        const auto window = readAttribute(directory, (stem + "_time_window_us").constData());
        if (power.access != Access::Available || window.access != Access::Available) {
            const auto access = power.access == Access::Denied || window.access == Access::Denied ? Access::Denied
                : power.access == Access::Error || window.access == Access::Error ? Access::Error : Access::Missing;
            limits.append({domain, kind, access});
            continue;
        }
        const auto powerUw = unsignedNumber<quint64>(power.data);
        const auto windowUs = unsignedNumber<qint64>(window.data);
        constexpr qint64 maxWindowUs = std::numeric_limits<qint64>::max() / 1000;
        if (!powerUw || !windowUs || *windowUs <= 0 || *windowUs > maxWindowUs) {
            limits.append({domain, kind, Access::Error});
            continue;
        }
        limits.append({domain, kind, Access::Available, *powerUw, *windowUs});
    }
}
}

std::optional<int> Topology::singleDiePackage() const
{
    if (packages.size() != 1 || cpus.isEmpty() || cpus.first().die < 0) {
        return std::nullopt;
    }
    const auto package = packages.firstKey();
    const auto die = cpus.first().die;
    if (std::ranges::all_of(cpus, [&](const Cpu& cpu) {
            return cpu.packageFromSysfs && cpu.logical.physicalPackage == package && cpu.die == die;
        })) {
        return package;
    }
    return std::nullopt;
}

Topology discoverTopology(const QString& sysRoot, const QString& procRoot)
{
    Topology result;
    const auto info = readProcessorInfo(procRoot);
    QMap<int, LogicalCpuTopology> logical;
    QSet<QString> vendors;
    for (auto it = info.cbegin(); it != info.cend(); ++it) {
        logical.insert(it.key(), {it.key(), it->package, it->core, std::nullopt});
        if (!it->vendor.isEmpty()) {
            vendors.insert(it->vendor);
        }
    }
    if (vendors.size() == 1) {
        result.vendor = *vendors.cbegin();
    }
    const auto root = QFileInfo(sysRoot).canonicalFilePath();
    const auto cpuRoot = canonicalInside(root, sysRoot + QStringLiteral("/devices/system/cpu"));
    const FileDescriptor rootDirectory(cpuRoot.isEmpty() ? -1 : openCanonicalDirectory(cpuRoot));
    if (rootDirectory.get() >= 0) {
        const QDir cpus(cpuRoot);
        const auto online = cpuList(readFile(QStringLiteral("online"), sysfsInput::attributeLimit, rootDirectory.get()));
        for (const auto& entry : cpus.entryList({QStringLiteral("cpu*")}, QDir::Dirs | QDir::NoSymLinks)) {
            const auto number = numbered(entry.toLatin1(), "cpu");
            if (!number) {
                continue;
            }
            const FileDescriptor cpuDirectory(::openat(rootDirectory.get(), QFile::encodeName(entry).constData(),
                                                       directoryFlags));
            struct stat stat{};
            if (cpuDirectory.get() < 0 || ::fstat(cpuDirectory.get(), &stat) != 0) {
                continue;
            }
            auto cpu = logical.value(*number, {*number, std::nullopt, std::nullopt, std::nullopt});
            cpu.directoryIdentity = {static_cast<quint64>(stat.st_dev), static_cast<quint64>(stat.st_ino)};
            const FileDescriptor topology(::openat(cpuDirectory.get(), "topology", directoryFlags));
            int die = -1;
            bool packageFromSysfs = false;
            bool coreFromSysfs = false;
            if (topology.get() >= 0) {
                if (const auto package = unsignedNumber<int>(readAttribute(topology.get(), "physical_package_id").data)) {
                    cpu.physicalPackage = package;
                    packageFromSysfs = true;
                }
                if (const auto core = unsignedNumber<int>(readAttribute(topology.get(), "core_id").data)) {
                    cpu.core = core;
                    coreFromSysfs = true;
                }
                die = unsignedNumber<int>(readAttribute(topology.get(), "die_id").data).value_or(-1);
            }
            if (online) {
                cpu.online = std::ranges::binary_search(*online, *number);
            } else if (const auto state = unsignedNumber<int>(readAttribute(cpuDirectory.get(), "online").data);
                       state && *state <= 1) {
                cpu.online = *state == 1;
            }
            logical.insert(*number, cpu);
            result.cpus.insert(*number, {cpu, die, packageFromSysfs, coreFromSysfs});
        }
    }
    for (const auto& cpu : std::as_const(logical)) {
        if (!result.cpus.contains(cpu.number)) {
            result.cpus.insert(cpu.number, {cpu});
        }
    }
    result.packages = processorPackages(sysRoot, info, logical, QStringLiteral("system-telemetry"));
    return result;
}

QList<PowercapEvent> discoverPowercap(const QString& sysRoot, const Topology& topology, bool* metadataDenied,
                                    QList<PowercapLimit>* limits)
{
    struct Zone {
        QString path;
        std::optional<Domain> domain;
        std::optional<Scope> child;
        quint64 maximum;
        quint64 device;
        quint64 inode;
        bool intel;
    };
    if (limits) {
        limits->clear();
    }
    QMap<QString, Domain> packageZones;
    QList<Zone> zones;
    const auto noteDenied = [metadataDenied](Access access) {
        if (metadataDenied && access == Access::Denied) {
            *metadataDenied = true;
        }
    };
    for (const auto& path : powercapZones(sysRoot)) {
        const FileDescriptor directory(openCanonicalDirectory(path));
        struct stat stat{};
        if (directory.get() < 0 || ::fstat(directory.get(), &stat) != 0) {
            noteDenied(accessFailure(errno));
            continue;
        }
        const auto nameInput = readAttribute(directory.get(), "name");
        noteDenied(nameInput.access);
        const auto& name = nameInput.data;
        auto domain = packageDomain(name, topology);
        const auto controller = QFileInfo(path).fileName().section(QLatin1Char(':'), 0, 0);
        const bool intel = topology.vendor == u"GenuineIntel"
            && (controller == u"intel-rapl" || controller == u"intel-rapl-mmio");
        if (!domain && intel) {
            domain = platformDomain(name, path, topology);
        }
        // AMD powercap reads the core MSR on the package's lead CPU. The
        // ABI does not identify that CPU or guarantee it stays the same.
        const auto child = intel ? childScope(name) : std::nullopt;
        if (!domain && !child) {
            continue;
        }
        if (intel && domain && (domain->scope == Scope::Package || domain->scope == Scope::Die)) {
            packageZones.insert(path, *domain);
        }
        const auto rangeInput = readAttribute(directory.get(), "max_energy_range_uj");
        noteDenied(rangeInput.access);
        zones.append({path, domain, child, unsignedNumber<quint64>(rangeInput.data).value_or(0),
                      static_cast<quint64>(stat.st_dev), static_cast<quint64>(stat.st_ino), intel});
    }
    QList<PowercapEvent> events;
    for (const auto& zone : std::as_const(zones)) {
        auto domain = zone.domain;
        if (!domain && zone.child) {
            const auto parent = packageZones.constFind(QFileInfo(zone.path).absolutePath());
            if (parent != packageZones.cend()) {
                domain = Domain{*zone.child, parent->package, parent->die};
            }
        }
        if (!domain) {
            continue;
        }
        if (zone.maximum > 0) {
            events.append({*domain, zone.path, zone.maximum, zone.device, zone.inode});
        }
        if (limits && zone.intel) {
            const FileDescriptor directory(openCanonicalDirectory(zone.path));
            struct stat stat{};
            if (directory.get() >= 0 && ::fstat(directory.get(), &stat) == 0
                && static_cast<quint64>(stat.st_dev) == zone.device && static_cast<quint64>(stat.st_ino) == zone.inode) {
                readLimits(zone.path, *domain, directory.get(), *limits);
            }
        }
    }
    std::ranges::sort(events, [](const PowercapEvent& left, const PowercapEvent& right) {
        return std::tie(left.domain, left.path) < std::tie(right.domain, right.path);
    });
    return events;
}

Counter readPowercap(const PowercapEvent& event, bool* invalidFormat)
{
    if (invalidFormat) {
        *invalidFormat = false;
    }
    const FileDescriptor directory(openCanonicalDirectory(event.path));
    if (directory.get() < 0) {
        return {accessFailure(errno)};
    }
    struct stat stat{};
    if (::fstat(directory.get(), &stat) != 0) {
        return {accessFailure(errno)};
    }
    if (static_cast<quint64>(stat.st_dev) != event.device || static_cast<quint64>(stat.st_ino) != event.inode) {
        return {Access::Missing};
    }
    const auto input = readAttribute(directory.get(), "energy_uj");
    if (input.access != Access::Available) {
        return {input.access};
    }
    const auto range = readAttribute(directory.get(), "max_energy_range_uj");
    if (range.access != Access::Available) {
        return {range.access};
    }
    const auto maximum = unsignedNumber<quint64>(range.data);
    if (!maximum || *maximum == 0) {
        if (invalidFormat) {
            *invalidFormat = !maximum;
        }
        return {Access::Error};
    }
    if (*maximum != event.maxEnergyUj) {
        return {Access::Missing};
    }
    const auto value = unsignedNumber<quint64>(input.data);
    if (invalidFormat) {
        *invalidFormat = !value;
    }
    return value && *value <= *maximum ? Counter{Access::Available, *value} : Counter{Access::Error};
}
}
