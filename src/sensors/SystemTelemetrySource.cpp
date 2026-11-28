#include "sensors/SystemTelemetrySource.h"

#include <QJsonArray>
#include "sensors/HardwareComponentDiscovery.h"
#include "sensors/PmFormatCatalog.h"
#include "sensors/RaplIpcClient.h"
#include "sensors/SysfsInput.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMap>
#include <QSet>
#include <QStringList>
#include <algorithm>
#include <array>
#include <cmath>
#include <fcntl.h>
#include <limits>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace lhm {
QMap<int, std::optional<CpuTimeCounters>> parseCpuTimeCounters(const sysfsInput::Input& file)
{
    QMap<int, std::optional<CpuTimeCounters>> rows;
    for (const auto& line : file.data.split('\n')) {
        if (!line.startsWith("cpu")) {
            continue;
        }
        const auto fields = line.simplified().split(' ');
        const auto cpu = fields.first() == "cpu" ? std::optional{-1} : sysfsInput::numbered(fields.first(), "cpu");
        if (!cpu) {
            continue;
        }
        std::array<std::optional<quint64>, 10> ticks{};
        const auto count = std::min<qsizetype>(fields.size() - 1, static_cast<qsizetype>(ticks.size()));
        bool valid = count >= 4 && !rows.contains(*cpu);
        for (qsizetype i = 0; i < count; ++i) {
            auto& tick = ticks[static_cast<size_t>(i)];
            tick = sysfsInput::unsignedNumber<quint64>(fields[i + 1]);
            valid &= tick.has_value();
        }
        rows.insert(*cpu, valid ? std::optional{CpuTimeCounters{
            *ticks[0], *ticks[1], *ticks[2], *ticks[3], ticks[4], ticks[5], ticks[6], ticks[7], ticks[8], ticks[9]}}
            : std::nullopt);
    }
    return rows;
}


std::optional<CpuActivityDelta> cpuActivityDelta(const CpuTimeCounters& previous, const CpuTimeCounters& current)
{
    const auto fields = [](const CpuTimeCounters& values) {
        return std::array<std::optional<quint64>, 10>{values.user, values.nice, values.system, values.idle,
            values.ioWait, values.irq, values.softIrq, values.steal, values.guest, values.guestNice};
    };
    const auto before = fields(previous);
    const auto after = fields(current);
    std::array<quint64, 8> deltas{};
    for (std::size_t i = 0; i < before.size(); ++i) {
        if (before[i].has_value() != after[i].has_value() || (before[i] && *after[i] < *before[i])) {
            return std::nullopt;
        }
        if (i < deltas.size() && before[i]) {
            deltas[i] = *after[i] - *before[i];
        }
    }
    // Subtract as integers, then use a wide accumulator to avoid overflowing
    // the sum. Guest counters are validated above but already included.
    const long double busy = static_cast<long double>(deltas[0]) + deltas[1] + deltas[2]
        + deltas[5] + deltas[6] + deltas[7];
    const long double idle = static_cast<long double>(deltas[3]) + deltas[4];
    return CpuActivityDelta{busy, busy + idle};
}

namespace {
constexpr qsizetype statLimit = 4 * 1024 * 1024;
constexpr qsizetype memInfoLimit = 128 * 1024;
constexpr quint64 bytesPerKiB = 1024;
constexpr int allCpus = -1;

using sysfsInput::Input;
using sysfsInput::PolicyDirectory;
using sysfsInput::numbered;
using sysfsInput::readFile;
using sysfsInput::unsignedNumber;

QMap<QByteArray, std::optional<quint64>> memoryFields(const Input& file)
{
    constexpr std::array<QByteArrayView, 12> known{
        "MemTotal", "MemFree", "MemAvailable", "Buffers", "Cached", "SReclaimable", "Shmem",
        "SwapTotal", "SwapFree", "SwapCached", "CommitLimit", "Committed_AS"
    };
    QMap<QByteArray, std::optional<quint64>> fields;
    for (const auto& line : file.data.split('\n')) {
        const auto colon = line.indexOf(':');
        const auto key = colon >= 0 ? line.first(colon).trimmed() : line.simplified().split(' ').first();
        if (std::ranges::find(known, QByteArrayView(key)) == known.end()) {
            continue;
        }
        const auto parts = line.sliced(colon + 1).simplified().split(' ');
        const bool valid = colon >= 0 && !fields.contains(key) && parts.size() == 2 && parts.last() == "kB";
        const auto kiB = valid ? unsignedNumber<quint64>(parts.first()) : std::nullopt;
        fields.insert(key, kiB && *kiB <= std::numeric_limits<quint64>::max() / bytesPerKiB
            ? std::optional{*kiB * bytesPerKiB} : std::nullopt);
    }
    return fields;
}

QString policyPath(const QString& cpuRoot, int policy)
{
    return cpuRoot + QStringLiteral("/cpufreq/policy%1").arg(policy);
}

QString cpuListKey(const QList<int>& cpus)
{
    QStringList numbers;
    numbers.reserve(cpus.size());
    for (const int cpu : cpus) {
        numbers.append(QString::number(cpu));
    }
    return numbers.join(QLatin1Char(','));
}

struct SampleTime {
    std::chrono::steady_clock::time_point monotonic = std::chrono::steady_clock::now();
    QDateTime wall = QDateTime::currentDateTimeUtc();
};

SensorReading rawReading(const QString& unit, SensorStatus status, const SampleTime& time,
                         std::optional<RawSensorReading> value)
{
    SensorReading reading{std::nullopt, unit, {}, status};
    if (value) {
        reading.status = SensorStatus::Fresh;
        reading.receivedAt = time.wall;
        reading.sampledAt = time.monotonic;
        reading.raw = std::move(value);
    }
    return reading;
}
}

SystemTelemetrySource::SystemTelemetrySource(QString procRoot, QString sysRoot,
                                             std::chrono::milliseconds cppcMinimumInterval,
                                             CpuRdpruTelemetry::Reader rdpruReader, QString pmFramePath,
                                             std::optional<UmcTimingSnapshot> umcSnapshot,
                                             std::optional<MemoryModuleInventory> memoryModules)
    : m_procRoot(QDir::cleanPath(procRoot)), m_sysRoot(QDir::cleanPath(sysRoot)),
      m_cppcMinimumInterval(cppcMinimumInterval),
      m_memoryModules(std::move(memoryModules)),
      m_umcSnapshot(std::move(umcSnapshot)),
      m_pmFrameReader(pmFramePath.isEmpty() && m_procRoot == u"/proc" && m_sysRoot == u"/sys"
                         ? smu::PmFrameReader::DefaultPath.toString() : std::move(pmFramePath),
                     m_sysRoot, m_procRoot),
      m_rdpru(rdpruReader ? std::move(rdpruReader)
                        : m_procRoot == u"/proc" && m_sysRoot == u"/sys"
                            ? CpuRdpruTelemetry::Reader(CpuRdpruTelemetry::readNative)
                            : CpuRdpruTelemetry::Reader{}, m_sysRoot)
{
}

QString SystemTelemetrySource::sourceId() const
{
    return QStringLiteral("system-telemetry");
}

std::chrono::milliseconds SystemTelemetrySource::pollInterval() const
{
    return std::chrono::milliseconds{1000};
}

SystemTelemetrySource::CpuDirectories SystemTelemetrySource::cpuDirectories(const QString& cpuRoot)
{
    const QDir dir(cpuRoot);
    CpuDirectories identities;
    for (const auto& entry : dir.entryList({QStringLiteral("cpu*")}, QDir::Dirs | QDir::NoSymLinks)) {
        if (const auto cpu = numbered(entry.toLatin1(), "cpu")) {
            struct stat info{};
            const auto path = dir.filePath(entry);
            if (::lstat(QFile::encodeName(path).constData(), &info) == 0 && S_ISDIR(info.st_mode)) {
                identities.insert(*cpu, {{static_cast<quint64>(info.st_dev), static_cast<quint64>(info.st_ino)},
                    unsignedNumber<int>(readFile(path + QStringLiteral("/topology/physical_package_id")).data),
                    unsignedNumber<int>(readFile(path + QStringLiteral("/topology/core_id")).data),
                    unsignedNumber<int>(readFile(path + QStringLiteral("/topology/die_id")).data)});
            }
        }
    }
    return identities;
}

SystemTelemetrySource::CpuSiblingMasks SystemTelemetrySource::cpuSiblingMasks(const QString& cpuRoot,
                                                                              const CpuDirectories& directories)
{
    CpuSiblingMasks masks;
    for (const int cpu : directories.keys()) {
        const auto path = cpuRoot + QStringLiteral("/cpu%1/topology/").arg(cpu);
        auto siblings = cpuList(readFile(path + QStringLiteral("core_cpus_list")));
        if (!siblings || siblings->isEmpty()) {
            siblings = cpuList(readFile(path + QStringLiteral("thread_siblings_list")));
        }
        if (siblings && !siblings->isEmpty()) {
            masks.insert(cpu, std::move(*siblings));
        }
    }
    return masks;
}

static bool isPinnacleUmcAuditStand(const QString& sysRoot, const QString& procRoot)
{
    const auto dmi = sysRoot + QStringLiteral("/class/dmi/id/");
    if (readFile(dmi + QStringLiteral("board_vendor")).data.trimmed() != "ASUSTeK COMPUTER INC."
        || readFile(dmi + QStringLiteral("board_name")).data.trimmed() != "ROG STRIX B350-F GAMING"
        || readFile(dmi + QStringLiteral("bios_version")).data.trimmed() != "6203") {
        return false;
    }
    const auto processors = parseProcessorInfo(readFile(procRoot + QStringLiteral("/cpuinfo"), processorInfoLimit), true);
    return !processors.isEmpty() && std::ranges::all_of(processors, [](const auto& cpu) {
        return cpu.vendor == u"AuthenticAMD" && cpu.family == 0x17 && cpu.modelId == 0x08 && cpu.stepping == 2
            && !cpu.flags.isEmpty() && !cpu.flags.contains(QStringLiteral("hypervisor"));
    });
}

QList<SensorMetadata> SystemTelemetrySource::discover()
{
    const auto cpuRoot = m_sysRoot + QStringLiteral("/devices/system/cpu");
    m_catalogUpdated = false;
    const auto counters = parseCpuTimeCounters(readFile(m_procRoot + QStringLiteral("/stat"), statLimit));
    auto directories = cpuDirectories(cpuRoot);
    m_siblingMasks = cpuSiblingMasks(cpuRoot, directories);
    discoverCatalog(counters.keys(), cpuList(readFile(cpuRoot + QStringLiteral("/online"))),
                    std::move(directories));
    readPolicies(false);
    refreshCoreCatalog();
    m_pinnacleUmcAuditStand = isPinnacleUmcAuditStand(m_sysRoot, m_procRoot);
    if (!m_memoryModules && m_procRoot == u"/proc" && m_sysRoot == u"/sys") {
        m_memoryModules = readMemoryModuleInventory();
        if (m_pinnacleUmcAuditStand) {
            m_umcSnapshot = readHostPinnacleUmcTimingSnapshot(&m_pinnacleUmcRefusal);
        } else {
            m_umcSnapshot = readHostRenoirUmcTimingSnapshot(&m_umcRefusal);
            if (!m_umcSnapshot)
                readVermeerUmc();
        }
    }
    readMemory(false);
    m_lastCppcPoll.reset();
    m_cppc = {};
    m_idle = CpuIdleTelemetry{};
    m_rdpru.reset();
    m_cppc.read(cpuRoot, m_cpuTopology, m_cpuComponents, false, m_catalogUpdated);
    m_idle.read(cpuRoot, m_cpuTopology, m_cpuComponents, false, m_catalogUpdated);
    m_rdpru.read(m_cpuTopology, m_cpuComponents, false, m_catalogUpdated);
    m_catalogUpdated = false;
    return catalog();
}

void SystemTelemetrySource::discoverCatalog(const QList<int>& statCpus, std::optional<QList<int>> online,
                                            CpuDirectories directories)
{
    const auto info = readProcessorInfo(m_procRoot);
    m_intelCpu = std::ranges::any_of(info, [](const auto& cpu) { return cpu.vendor == u"GenuineIntel"; })
        && std::ranges::none_of(info, [](const auto& cpu) {
            return !cpu.vendor.isEmpty() && cpu.vendor != u"GenuineIntel";
        });
    QSet<int> cpus;
    for (const int cpu : directories.keys()) {
        cpus.insert(cpu);
    }
    for (const int cpu : statCpus) {
        if (cpu != allCpus) {
            cpus.insert(cpu);
        }
    }
    for (const int cpu : info.keys()) {
        cpus.insert(cpu);
    }
    if (online) {
        cpus.unite(QSet<int>(online->cbegin(), online->cend()));
    }
    if (const auto present = cpuList(readFile(m_sysRoot + QStringLiteral("/devices/system/cpu/present")))) {
        cpus.unite(QSet<int>(present->cbegin(), present->cend()));
    }

    QMap<int, LogicalCpuTopology> topology;
    for (const int cpu : std::as_const(cpus)) {
        const auto proc = info.value(cpu);
        const auto directory = directories.constFind(cpu);
        const auto identity = directory == directories.cend() ? std::nullopt : std::optional{directory->identity};
        auto package = directory != directories.cend() && directory->package ? directory->package : proc.package;
        auto core = directory != directories.cend() && directory->core ? directory->core : proc.core;
        const auto previous = m_cpuTopology.constFind(cpu);
        // Linux can remove topology attributes when a CPU goes offline.
        // Retain the association only while the CPU directory is the same.
        if (identity && previous != m_cpuTopology.cend() && previous->directoryIdentity == identity) {
            if (!package) {
                package = previous->physicalPackage;
            }
            if (!core) {
                core = previous->core;
            }
        }
        topology.insert(cpu, {cpu, package, core, online ? std::optional{std::ranges::binary_search(*online, cpu)}
                                                         : std::nullopt, identity});
    }
    const auto packages = processorPackages(m_sysRoot, info, topology);
    const auto component = [&](std::optional<int> package) -> SensorComponent {
        if (!package) {
            return {QStringLiteral("cpu"), {}, SensorComponentKind::Processor, false, {},
                    {"SystemTelemetrySource", QT_TRANSLATE_NOOP("SystemTelemetrySource", "System CPU")}};
        }
        return packages.value(*package);
    };

    QList<SensorMetadata> catalog;
    const auto systemPackage = commonPackage(topology.keys(), topology);
    const auto add = [&](QString key, QString channel, QString quantity, QString original, QString unit,
                         QString originalUnit, SensorComponent group, LocalizedText label) -> SensorMetadata& {
        catalog.append({{sourceId(), std::move(key), std::move(channel), std::move(quantity)}, {}, group.name,
                        sourceId(), std::move(original), std::move(unit), std::move(originalUnit),
                        std::move(group), true, std::move(label)});
        return catalog.last();
    };
    const auto load = [&](QString key, QString channel, SensorComponent group, LocalizedText label) -> SensorMetadata& {
        auto& item = add(std::move(key), channel, QStringLiteral("utilization"), QStringLiteral("/proc/stat · ") + channel,
                         QStringLiteral("%"), QStringLiteral("USER_HZ"), std::move(group), std::move(label));
        item.catalogOnly = false;
        return item;
    };
    if (!cpus.isEmpty() || statCpus.contains(allCpus)) {
        const auto group = component(systemPackage);
        auto& total = load(QStringLiteral("cpu"), QStringLiteral("cpu"), group,
            {"SystemTelemetrySource", QT_TRANSLATE_NOOP("SystemTelemetrySource", "Total CPU utilization")});
        total.placement = SensorPlacement{group, SensorDisplayGroup::Automatic, true};
        cpus.insert(allCpus);
    }
    m_maxThreadUtilization.reset();
    if (topology.size() > 1) {
        const auto group = component(systemPackage);
        auto& peak = load(QStringLiteral("cpu"), QStringLiteral("max-thread-utilization"), group,
            {"SystemTelemetrySource", QT_TRANSLATE_NOOP("SystemTelemetrySource", "Maximum CPU/thread utilization")});
        peak.originalName = QStringLiteral("/proc/stat · cpuN");
        peak.placement = SensorPlacement{group, SensorDisplayGroup::Automatic, true};
        peak.userDescription = {"SystemTelemetrySource", QT_TRANSLATE_NOOP("SystemTelemetrySource",
            "Highest utilization among the online logical CPUs in the current sample window.")};
        m_maxThreadUtilization = catalog.takeLast();
    }
    for (const auto& cpu : std::as_const(topology)) {
        load(QStringLiteral("cpu/%1").arg(cpu.number), QStringLiteral("cpu%1").arg(cpu.number),
             component(cpu.physicalPackage),
             {"SystemTelemetrySource", QT_TRANSLATE_NOOP("SystemTelemetrySource", "Logical CPU %1"),
              QString::number(cpu.number)}).logicalCpu = cpu;
    }

    m_cpuComponents.clear();
    m_cpuComponents.insert(allCpus, component(std::nullopt));
    for (const auto& cpu : std::as_const(topology)) {
        if (cpu.physicalPackage && !m_cpuComponents.contains(*cpu.physicalPackage)) {
            m_cpuComponents.insert(*cpu.physicalPackage, component(cpu.physicalPackage));
        }
    }
    discoverCores(topology, directories);
    m_cpuTopology = std::move(topology);
    m_catalog = std::move(catalog);
    m_knownCpus = std::move(cpus);
    m_online = std::move(online);
    m_cpuDirectories = std::move(directories);
    m_baselines.clear();
    m_lastStatCpus.reset();
}

QList<SensorMetadata> SystemTelemetrySource::catalog() const
{
    auto result = m_catalog;
    if (m_maxThreadUtilization) {
        result.append(*m_maxThreadUtilization);
    }
    result.append(m_frequencyCatalog.values());
    result.append(m_coreCatalog);
    result.append(m_memoryCatalog);
    result.append(m_cppc.catalog());
    result.append(m_idle.catalog());
    result.append(m_rdpru.catalog());
    return result;
}

QList<SensorSample> SystemTelemetrySource::readMemory(bool sample, bool experimentalEnabled)
{
    struct Channel {
        const char* key;
        const char* label;
        const char* description;
        const char* origin = nullptr;
    };
    static constexpr Channel ramUsage[] = {
        {"MemTotal", QT_TRANSLATE_NOOP("SystemTelemetrySource", "Total"),
            QT_TRANSLATE_NOOP("MemoryPresentation", "Usable RAM reported by Linux (MemTotal), excluding reserved memory.")},
        {"used", QT_TRANSLATE_NOOP("SystemTelemetrySource", "Used"),
            QT_TRANSLATE_NOOP("MemoryPresentation", "Estimated used RAM = MemTotal − MemAvailable."), "MemTotal / MemAvailable"},
        {"MemAvailable", QT_TRANSLATE_NOOP("SystemTelemetrySource", "Available"),
            QT_TRANSLATE_NOOP("MemoryPresentation", "Estimated RAM for new applications without swapping, including reclaimable memory.")},
        {"MemFree", QT_TRANSLATE_NOOP("SystemTelemetrySource", "Free"),
            QT_TRANSLATE_NOOP("MemoryPresentation", "Completely unused RAM (MemFree). Available RAM also includes reclaimable memory.")},
        {"utilization", QT_TRANSLATE_NOOP("SystemTelemetrySource", "Usage (%)"),
            QT_TRANSLATE_NOOP("MemoryPresentation", "Estimated RAM usage = (MemTotal − MemAvailable) / MemTotal × 100."), "MemTotal / MemAvailable"},
    };
    static constexpr Channel virtualMemory[] = {
        {"Committed_AS", QT_TRANSLATE_NOOP("SystemTelemetrySource", "Committed"),
            QT_TRANSLATE_NOOP("MemoryPresentation", "Memory promised to applications (Committed_AS), including pages they have yet to use.")},
        {"CommitAvailable", QT_TRANSLATE_NOOP("SystemTelemetrySource", "Available"),
            QT_TRANSLATE_NOOP("MemoryPresentation", "Remaining commit budget = max(0, CommitLimit − Committed_AS). The kernel enforces CommitLimit in strict overcommit mode."), "CommitLimit / Committed_AS"},
        {"commit-utilization", QT_TRANSLATE_NOOP("SystemTelemetrySource", "Virtual memory load"),
            QT_TRANSLATE_NOOP("MemoryPresentation", "Share of the commit limit = Committed_AS / CommitLimit × 100. In non-strict overcommit modes this can exceed 100%."), "CommitLimit / Committed_AS"},
    };
    static constexpr Channel ramCache[] = {
        {"Cached", QT_TRANSLATE_NOOP("SystemTelemetrySource", "Page Cache"),
            QT_TRANSLATE_NOOP("MemoryPresentation", "File pages kept in RAM (Cached), including tmpfs and shared memory. This overlaps with Shmem.")},
        {"Buffers", QT_TRANSLATE_NOOP("SystemTelemetrySource", "Buffers"),
            QT_TRANSLATE_NOOP("MemoryPresentation", "Kernel buffers for block-device data (Buffers).")},
        {"SReclaimable", QT_TRANSLATE_NOOP("SystemTelemetrySource", "Reclaimable slab"),
            QT_TRANSLATE_NOOP("MemoryPresentation", "Kernel object caches that can be partly freed under memory pressure (SReclaimable).")},
        {"Shmem", QT_TRANSLATE_NOOP("SystemTelemetrySource", "Shared memory"),
            QT_TRANSLATE_NOOP("MemoryPresentation", "RAM used by tmpfs and shared memory (Shmem). These pages can also appear in Cached.")},
    };
    static constexpr Channel swapUsage[] = {
        {"SwapTotal", QT_TRANSLATE_NOOP("SystemTelemetrySource", "Total"),
            QT_TRANSLATE_NOOP("MemoryPresentation", "Total swap capacity enabled in Linux (SwapTotal). Zero means no active swap.")},
        {"used", QT_TRANSLATE_NOOP("SystemTelemetrySource", "Used"),
            QT_TRANSLATE_NOOP("MemoryPresentation", "Occupied swap space = SwapTotal − SwapFree."), "SwapTotal / SwapFree"},
        {"SwapFree", QT_TRANSLATE_NOOP("SystemTelemetrySource", "Free"),
            QT_TRANSLATE_NOOP("MemoryPresentation", "Unused space in active swap areas (SwapFree).")},
        {"utilization", QT_TRANSLATE_NOOP("SystemTelemetrySource", "Usage (%)"),
            QT_TRANSLATE_NOOP("MemoryPresentation", "Used swap / total swap × 100. Empty swap shows 0%; without active swap the percentage is unavailable."), "SwapTotal / SwapFree"},
        {"SwapCached", QT_TRANSLATE_NOOP("SystemTelemetrySource", "Swap cache"),
            QT_TRANSLATE_NOOP("MemoryPresentation", "Pages in RAM that still have a copy in swap (SwapCached). This overlaps with used swap.")},
    };

    const auto file = readFile(m_procRoot + QStringLiteral("/meminfo"), memInfoLimit);
    const SampleTime time;
    const auto fields = memoryFields(file);
    const auto keys = fields.keys();
    const auto source = sourceId();
    const auto hasGroup = [&](QStringView key) {
        return std::ranges::any_of(m_memoryCatalog, [&](const auto& item) { return item.id.component == key; });
    };
    const auto add = [&](const SensorComponent& group, const QString& quantity, const auto& channels) {
        int order = 0;
        for (const auto& channel : channels) {
            const auto key = QString::fromLatin1(channel.key);
            const bool percent = key == u"utilization" || key == u"commit-utilization";
            const auto origin = channel.origin ? QString::fromLatin1(channel.origin) : key;
            SensorMetadata item{{source, group.key, key, quantity}, {}, {}, source,
                QStringLiteral("/proc/meminfo · ") + origin, percent ? QStringLiteral("%") : QStringLiteral("B"),
                QStringLiteral("kB"), group, false, {"SystemTelemetrySource", channel.label}};
            item.userDescription = {"MemoryPresentation", channel.description};
            item.displayOrder = order++;
            m_memoryCatalog.append(std::move(item));
        }
        m_catalogUpdated = true;
    };
    const bool hasModules = m_memoryModules && !m_memoryModules->summary.isEmpty();
    if (!hasGroup(u"ram") && (hasModules
        || std::ranges::any_of(keys, [](const QByteArray& key) { return !key.startsWith("Swap"); }))) {
        const auto ram = systemMemoryComponent(hasModules ? m_memoryModules->summary : QString{});
        add(ram, QStringLiteral("memory-usage"), ramUsage);
        add(ram, QStringLiteral("memory-virtual"), virtualMemory);
        add(ram, QStringLiteral("memory-cache"), ramCache);
        addMemoryTimings(ram);
    }
    if (!hasGroup(u"swap") && std::ranges::any_of(keys, [](const QByteArray& key) { return key.startsWith("Swap"); })) {
        const SensorComponent swap{QStringLiteral("swap"), {}, SensorComponentKind::Swap, false, {},
            {"SystemTelemetrySource", QT_TRANSLATE_NOOP("SystemTelemetrySource", "Swap")}};
        add(swap, QStringLiteral("memory"), swapUsage);
    }
    if (!sample) {
        return {};
    }

    struct Amount {
        std::optional<quint64> bytes = std::nullopt;
        SensorStatus status = SensorStatus::Unavailable;
    };
    const auto field = [&](const QByteArray& key) -> Amount {
        if (file.status != SensorStatus::Fresh) {
            return {std::nullopt, file.status};
        }
        const auto found = fields.constFind(key);
        if (found == fields.cend()) {
            return {};
        }
        return {*found, found->has_value() ? SensorStatus::Fresh : SensorStatus::Error};
    };
    const auto remaining = [](const Amount& total, const Amount& part, bool allowOvercommit = false) -> Amount {
        if (total.status == SensorStatus::Error || part.status == SensorStatus::Error) {
            return {std::nullopt, SensorStatus::Error};
        }
        if (!total.bytes || !part.bytes) {
            return {};
        }
        if (!allowOvercommit && *part.bytes > *total.bytes) {
            return {std::nullopt, SensorStatus::Error};
        }
        return {*total.bytes - std::min(*total.bytes, *part.bytes), SensorStatus::Fresh};
    };
    const auto ramTotal = field("MemTotal");
    const auto swapTotal = field("SwapTotal");
    const auto ramUsed = remaining(ramTotal, field("MemAvailable"));
    const auto swapUsed = remaining(swapTotal, field("SwapFree"));
    const auto commitLimit = field("CommitLimit");
    const auto committed = field("Committed_AS");
    const auto commitAvailable = remaining(commitLimit, committed, true);
    QList<SensorSample> samples;
    samples.reserve(m_memoryCatalog.size());
    const bool usesUmcRate = m_pinnacleUmcAuditStand || (m_umcSnapshot && (m_umcSnapshot->renoir || m_umcSnapshot->pinnacle));
    const auto frame = !hasGroup(u"ram") || usesUmcRate ? std::nullopt : m_pmFrameReader.read();
    for (const auto& item : std::as_const(m_memoryCatalog)) {
        if (item.id.channel == u"current-ddr-rate") {
            if (auto rate = readMemoryDataRate(item, frame, time.wall, time.monotonic))
                samples.append({item.id, std::move(*rate)});
            continue;
        }
        if (item.staticReading) {
            // Snapshot values remain valid within this boot, including after a mode change.
            if (item.eligibility.qualification == telemetry::SensorQualification::ExperimentalApproved
                && item.eligibility.permitsPolling(experimentalEnabled)
                && item.staticReading->isFresh()) {
                samples.append({item.id, *item.staticReading});
            }
            continue;
        }
        if (item.id.channel == u"memory-ratio") {
            if (!experimentalEnabled) {
                using namespace Qt::StringLiterals;
                m_memoryRatioDiagnostic = {{u"status"_s, u"experimental_disabled"_s},
                    {u"request_attempted"_s, false}, {u"unit"_s, u"×"_s}};
                continue;
            }
            if (frame) {
                using namespace Qt::StringLiterals;
                m_memoryRatioDiagnostic = {{u"source"_s, u"smu_pm_00380805_p51_and_fch_bclk"_s},
                    {u"request_attempted"_s, true}, {u"unit"_s, u"×"_s},
                    {u"memclk_mhz"_s, frame->table && frame->table->memoryMHz
                        ? QJsonValue(*frame->table->memoryMHz) : QJsonValue(QJsonValue::Null)},
                    {u"reference_mhz"_s, frame->baseClockMHz ? QJsonValue(*frame->baseClockMHz) : QJsonValue(QJsonValue::Null)},
                    {u"reference_origin"_s, u"fch_register_decode"_s},
                    {u"memclk_origin"_s, u"smu_pm_table"_s}, {u"sampled_at"_s, frame->receivedAt.toString(Qt::ISODateWithMs)},
                    {u"status"_s, frame->failure ? QString::fromLatin1(frame->failure) : !frame->table
                        ? u"no_decoded_frame"_s : !frame->table->memoryMHz ? u"memclk_field_unavailable"_s
                        : u"memory_reference_not_qualified"_s}};
                SensorReading reading{std::nullopt, item.unit, {}, SensorStatus::Unavailable};
                // This Vermeer profile qualifies the 100 MHz FCH reference for memory.
                if (frame->baseClockMHz == 100.0 && frame->table && frame->table->memoryMHz) {
                    reading.value = *frame->table->memoryMHz / *frame->baseClockMHz;
                    m_memoryRatioDiagnostic.insert(u"value"_s, *reading.value);
                    m_memoryRatioDiagnostic.insert(u"status"_s, u"read"_s);
                    reading.receivedAt = frame->receivedAt;
                    reading.sampledAt = frame->sampledAt;
                    reading.status = SensorStatus::Fresh;
                }
                samples.append({item.id, std::move(reading)});
            }
            continue;
        }
        const bool swap = item.id.component == u"swap";
        const auto& groupUsed = swap ? swapUsed : ramUsed;
        if (item.unit == u"%") {
            const bool virtualUsage = item.id.channel == u"commit-utilization";
            const auto& total = virtualUsage ? commitLimit : (swap ? swapTotal : ramTotal);
            const auto& usage = virtualUsage ? committed : groupUsed;
            SensorReading reading{std::nullopt, item.unit, {}, virtualUsage ? commitAvailable.status : groupUsed.status};
            if (reading.status == SensorStatus::Fresh && total.bytes && *total.bytes > 0 && usage.bytes) {
                reading.value = static_cast<double>(100.0L * *usage.bytes / *total.bytes);
                reading.receivedAt = time.wall;
                reading.sampledAt = time.monotonic;
            } else if (reading.status == SensorStatus::Fresh) {
                reading.status = SensorStatus::Unavailable;
            }
            samples.append({item.id, std::move(reading)});
        } else {
            auto amount = groupUsed;
            if (item.id.channel == u"CommitAvailable") {
                amount = commitAvailable;
            } else if (item.id.channel != u"used") {
                amount = field(item.id.channel.toLatin1());
            }
            const auto raw = amount.bytes ? std::optional<RawSensorReading>{MemoryBytes{*amount.bytes}} : std::nullopt;
            auto reading = rawReading(item.unit, amount.status, time, raw);
            const auto& capacity = swap ? swapTotal.bytes : ramTotal.bytes;
            if (capacity.value_or(0) > 0 && item.id.quantity != u"memory-virtual") {
                reading.hardwareScale = SensorScaleCandidate{0, static_cast<long double>(*capacity), item.unit,
                    swap ? SensorScaleOrigin::SwapCapacity : SensorScaleOrigin::RamCapacity};
            }
            samples.append({item.id, std::move(reading)});
        }
    }
    return samples;
}

std::optional<SensorReading> SystemTelemetrySource::readMemoryDataRate(const SensorMetadata& item,
    const std::optional<smu::PmFrame>& frame, const QDateTime& wall, std::chrono::steady_clock::time_point sampledAt)
{
    using namespace Qt::StringLiterals;
    if (!frame && m_memoryRateDiagnostic.value(u"origin"_s) == u"smu_pm_table"_s)
        return std::nullopt; // The live publication has already supplied a sample.

    SensorReading reading{std::nullopt, item.unit, {}, SensorStatus::Unavailable};
    m_memoryRateDiagnostic = {{u"field"_s, item.id.channel}, {u"unit"_s, item.unit},
        {u"request_attempted"_s, frame.has_value() || m_umcSnapshot.has_value() || m_memoryModules.has_value()}};
    if (frame && frame->status == SensorStatus::Fresh && frame->baseClockMHz == 100.0
        && frame->table && frame->table->memoryMHz) {
        reading.value = 2.0 * *frame->table->memoryMHz;
        reading.receivedAt = frame->receivedAt;
        reading.sampledAt = frame->sampledAt;
        reading.detail = {"MemoryPresentation", QT_TRANSLATE_NOOP("MemoryPresentation",
            "Live SMU reading. The DDR transfer rate is twice the memory clock (MEMCLK).")};
        m_memoryRateDiagnostic.insert(u"origin"_s, u"smu_pm_table"_s);
        m_memoryRateDiagnostic.insert(u"api"_s, u"smu_pm_00380805_p51"_s);
        m_memoryRateDiagnostic.insert(u"memclk_mhz"_s, *frame->table->memoryMHz);
    } else {
        const auto ratio = std::ranges::find_if(m_memoryCatalog,
            [](const SensorMetadata& row) { return row.id.channel == u"memory-ratio"; });
        if (ratio != m_memoryCatalog.end() && ratio->staticReading && ratio->staticReading->isFresh()
            && ratio->staticReading->value && m_umcSnapshot) {
            reading.value = std::round(200.0 * *ratio->staticReading->value);
            reading.detail = {"MemoryPresentation", QT_TRANSLATE_NOOP("MemoryPresentation",
                "Rate configured on both memory controller channels in the current boot, using the nominal reference clock.")};
            m_memoryRateDiagnostic.insert(u"origin"_s, u"controller_snapshot"_s);
            m_memoryRateDiagnostic.insert(u"api"_s, m_umcSnapshot->pinnacle ? u"pinnacle_umc_v3"_s : u"renoir_umc_v3"_s);
            m_memoryRateDiagnostic.insert(u"reference_mhz"_s, 100.0);
        } else if (m_memoryModules && m_memoryModules->configuredSpeedMTs) {
            reading.value = *m_memoryModules->configuredSpeedMTs;
            reading.detail = {"MemoryPresentation", QT_TRANSLATE_NOOP("MemoryPresentation",
                "Rate configured in SMBIOS Type 17. This fallback is reported by the firmware.")};
            m_memoryRateDiagnostic.insert(u"origin"_s, u"firmware"_s);
            m_memoryRateDiagnostic.insert(u"api"_s, u"udev_smbios_type17"_s);
        }
        if (reading.value) {
            reading.receivedAt = wall;
            reading.sampledAt = sampledAt;
        }
        if (frame)
            m_memoryRateDiagnostic.insert(u"live_source_status"_s, frame->failure ? QString::fromLatin1(frame->failure)
                : !frame->table || !frame->table->memoryMHz ? u"memclk_field_unavailable"_s : u"memory_reference_not_qualified"_s);
    }
    if (reading.value) {
        reading.status = SensorStatus::Fresh;
        m_memoryRateDiagnostic.insert(u"sampled_at"_s, reading.receivedAt.toString(Qt::ISODateWithMs));
    }
    m_memoryRateDiagnostic.insert(u"status"_s, reading.value ? u"read"_s : u"no_shared_memory_rate"_s);
    m_memoryRateDiagnostic.insert(u"value"_s, reading.value ? QJsonValue(*reading.value) : QJsonValue(QJsonValue::Null));
    return reading;
}

void SystemTelemetrySource::addMemoryTimings(const SensorComponent& ram)
{
    struct Timing {
        const char* channel;
        const char* label;
        const char* unit;
        const char* description;
        std::optional<int> UmcTimingChannel::*field = nullptr;
        std::optional<Ddr4RefreshBanks> UmcTimingChannel::*banks = nullptr;
    };
    static constexpr auto refreshBanksDescription = QT_TRANSLATE_NOOP("MemoryPresentation",
        "Configured DDR4 refresh timing in memory clock cycles (T), in UMC bank order 0x260 / 0x264. The active bank is unknown.");
    static constexpr Timing timings[] = {
        {"current-ddr-rate", QT_TRANSLATE_NOOP("SystemTelemetrySource", "Current memory speed"), "MT/s",
            QT_TRANSLATE_NOOP("MemoryPresentation", "Effective DDR transfer rate in millions of transfers per second.")},
        {"memclk", QT_TRANSLATE_NOOP("SystemTelemetrySource", "Memory clock (MEMCLK, calculated)"), "MHz",
            QT_TRANSLATE_NOOP("MemoryPresentation", "Configured memory clock in MHz, calculated as half the SMBIOS DDR rate in MT/s. DDR transfers twice per clock cycle.")},
        {"memory-ratio", QT_TRANSLATE_NOOP("SystemTelemetrySource", "Memory clock multiplier"), "×",
            QT_TRANSLATE_NOOP("MemoryPresentation", "Calculated clock multiplier = MEMCLK from the SMU / verified memory reference clock, both in MHz.")},
        {"tCAS", "tCAS (CL)", "T",
            QT_TRANSLATE_NOOP("MemoryPresentation", "CAS read latency from the column read command to the first data, in memory clock cycles (T)."), &UmcTimingChannel::cl},
        {"tRCDRD", QT_TRANSLATE_NOOP("SystemTelemetrySource", "tRCDRD (read)"), "T",
            QT_TRANSLATE_NOOP("MemoryPresentation", "Minimum delay from opening a row to a read command, in memory clock cycles (T)."), &UmcTimingChannel::trcdrd},
        {"tRCDWR", QT_TRANSLATE_NOOP("SystemTelemetrySource", "tRCDWR (write)"), "T",
            QT_TRANSLATE_NOOP("MemoryPresentation", "Minimum delay from opening a row to a write command, in memory clock cycles (T)."), &UmcTimingChannel::trcdwr},
        {"tRP", "tRP", "T",
            QT_TRANSLATE_NOOP("MemoryPresentation", "Minimum precharge time before opening another row in the same bank, in memory clock cycles (T)."), &UmcTimingChannel::trp},
        {"tRAS", "tRAS", "T",
            QT_TRANSLATE_NOOP("MemoryPresentation", "Minimum time a row stays open before precharge, in memory clock cycles (T)."), &UmcTimingChannel::tras},
        {"tRC", "tRC", "T",
            QT_TRANSLATE_NOOP("MemoryPresentation", "Minimum interval between row activations in the same bank, in memory clock cycles (T)."), &UmcTimingChannel::trc},
        {"tRFC", "tRFC", "T",
            QT_TRANSLATE_NOOP("MemoryPresentation", "DDR4 refresh cycle time at 1× refresh rate, in memory clocks (T). If two values are shown, they are tRFC1 from UMC registers 0x260 / 0x264 in that order. The active bank is unknown."), &UmcTimingChannel::trfc, &UmcTimingChannel::trfcBanks},
        {"command-rate", QT_TRANSLATE_NOOP("SystemTelemetrySource", "Command Rate"), "T",
            QT_TRANSLATE_NOOP("MemoryPresentation", "Controller command timing (Cmd2T) in memory clocks. Code 00 gives 1T, code 10 gives 2T. Gear Down Mode is a separate setting."), &UmcTimingChannel::commandRate},
    };
    static constexpr Timing secondary[] = {
        {"tRRDS", "tRRDS", "T",
            QT_TRANSLATE_NOOP("MemoryPresentation", "Minimum interval between row activations in different bank groups, in memory clock cycles (T)."), &UmcTimingChannel::trrds},
        {"tRRDL", "tRRDL", "T",
            QT_TRANSLATE_NOOP("MemoryPresentation", "Minimum interval between row activations in different banks of the same bank group, in memory clock cycles (T)."), &UmcTimingChannel::trrdl},
        {"tFAW", "tFAW", "T",
            QT_TRANSLATE_NOOP("MemoryPresentation", "Window allowing at most four row activations in a rank, in memory clock cycles (T)."), &UmcTimingChannel::tfaw},
        {"tWTRS", "tWTRS", "T",
            QT_TRANSLATE_NOOP("MemoryPresentation", "Minimum delay from a write burst to a read in a different bank group, in memory clock cycles (T)."), &UmcTimingChannel::twtrs},
        {"tWTRL", "tWTRL", "T",
            QT_TRANSLATE_NOOP("MemoryPresentation", "Minimum delay from a write burst to a read in the same bank group, in memory clock cycles (T)."), &UmcTimingChannel::twtrl},
        {"tCWL", "tCWL", "T",
            QT_TRANSLATE_NOOP("MemoryPresentation", "CAS write latency from the write command to the first write data, in memory clock cycles (T)."), &UmcTimingChannel::tcwl},
        {"tREFI", "tREFI", "T",
            QT_TRANSLATE_NOOP("MemoryPresentation", "Average interval between DRAM refresh commands, in memory clock cycles (T)."), &UmcTimingChannel::trefi},
        {"tRTP", "tRTP", "T",
            QT_TRANSLATE_NOOP("MemoryPresentation", "Minimum delay from a read command to precharge, in memory clock cycles (T)."), &UmcTimingChannel::trtp},
        {"tRFC2", "tRFC2", "T", refreshBanksDescription, nullptr, &UmcTimingChannel::trfc2Banks},
        {"tRFC4", "tRFC4", "T", refreshBanksDescription, nullptr, &UmcTimingChannel::trfc4Banks},
    };

    const auto source = sourceId();
    const auto speed = m_memoryModules ? m_memoryModules->configuredSpeedMTs : std::nullopt;
    const auto append = [&](const auto& rows, const QString& quantity) {
        int order = 0;
        const bool pinnacle = m_umcSnapshot && m_umcSnapshot->pinnacle;
        for (const auto& timing : rows) {
            const auto channel = QString::fromLatin1(timing.channel);
            const auto unit = QString::fromUtf8(timing.unit);
            const bool clock = channel == u"memclk";
            SensorMetadata item{{source, ram.key, channel, quantity}, channel, {}, source,
                clock ? QStringLiteral("MEMORY_DEVICE_*_CONFIGURED_SPEED_MTS") : QString{},
                unit, clock ? QStringLiteral("MT/s") : unit, ram};
            item.localizedName = {"SystemTelemetrySource", timing.label};
            item.userDescription = {"MemoryPresentation", timing.description};
            item.displayOrder = order++;
            if (channel == u"current-ddr-rate") {
                item.originalName = QStringLiteral("SMU / UMC / SMBIOS Type 17");
                item.decimalPlaces = 0;
                m_memoryCatalog.append(std::move(item));
                continue;
            }
            if (!clock) {
                item.eligibility = {telemetry::SensorQualification::ExperimentalApproved, true,
                    telemetry::Qualification::Confirmed};
                item.semanticCaveat = {"SensorTreeModel", QT_TRANSLATE_NOOP("SensorTreeModel",
                    "Experimental reading. Its accuracy may depend on the hardware, firmware and data source.")};
                if (m_umcSnapshot) {
                    item.readMethod = {QStringLiteral("amd-umc/") + QString::fromLatin1(m_umcSnapshot->profile),
                                       QString::number(m_umcSnapshot->formatRevision)};
                }
            }
            if (channel == u"memory-ratio") {
                item.decimalPlaces = 2;
                if (m_umcSnapshot && m_umcSnapshot->renoir) {
                    // Qualify only the DDR4-3200 setting verified on both G713IC channels.
                    constexpr int ddr4_3200RatioCode = 0x30;
                    constexpr int ddr4_3200Rate = 3200;
                    const auto& [first, second] = m_umcSnapshot->channels;
                    item.originalName = QStringLiteral("Renoir UMC · DRAM configuration [6:0]");
                    item.userDescription = {"MemoryPresentation", QT_TRANSLATE_NOOP("MemoryPresentation",
                        "Configured memory clock multiplier from both memory controllers at the nominal 100 MHz reference. A dash means the DDR4-3200 setting could not be verified on both channels.")};
                    item.detail = {"SystemTelemetrySource", QT_TRANSLATE_NOOP("SystemTelemetrySource", "Current boot UMC snapshot\n%1"),
                                   m_umcSnapshot->diagnostic()};
                    item.staticReading = SensorReading{std::nullopt, item.unit, {}, SensorStatus::Unavailable};
                    item.staticReading->thresholdComparable = false;
                    if (first.ratioCode == ddr4_3200RatioCode && second.ratioCode == ddr4_3200RatioCode
                        && (!speed || speed == ddr4_3200Rate)) {
                        item.staticReading->value = ddr4_3200Rate / (2.0 * 100.0);
                        item.staticReading->status = SensorStatus::Fresh;
                    }
                } else if (pinnacle || m_pinnacleUmcAuditStand) {
                    item.originalName = QStringLiteral("AMD UMC");
                    item.userDescription = {};
                    item.staticReading = SensorReading{std::nullopt, item.unit, {}, SensorStatus::Unavailable};
                    item.staticReading->thresholdComparable = false;
                    if (pinnacle) {
                        const auto& [first, second] = m_umcSnapshot->channels;
                        item.originalName = QStringLiteral("Pinnacle Ridge UMC · DRAM configuration [5:0]");
                        item.userDescription = {"MemoryPresentation", QT_TRANSLATE_NOOP("MemoryPresentation",
                            "Configured multiplier from both UMC divider codes (code ÷ 3). The 100 MHz reference is nominal.")};
                        if (first.ratioCode && first.ratioCode == second.ratioCode && *first.ratioCode < 64) {
                            const auto ratio = *first.ratioCode / 3.0;
                            if (!speed || std::abs(*speed - ratio * 200) <= 0.5) {
                                item.staticReading->value = ratio;
                                item.staticReading->status = SensorStatus::Fresh;
                            }
                        }
                        item.eligibility.enabledByDefault = item.staticReading->isFresh();
                    }
                } else {
                    item.originalName = QStringLiteral("SMU PM Table 0x00380805 · p[51] / FCH BCLK");
                    if (const auto* format = smu::pm::builtinCatalog().resolve(smu::pm::vermeerKey).format) {
                        item.readMethod = {QStringLiteral("rsmu-pm/00380805/fch-bclk"),
                                           QString::number(format->formatRevision)};
                    }
                }
                m_memoryCatalog.append(std::move(item));
                continue;
            }
            item.staticReading = SensorReading{std::nullopt, item.unit, {}, SensorStatus::Unavailable};
            if (clock && speed) {
                item.staticReading->value = *speed / 2.0;
                item.staticReading->status = SensorStatus::Fresh;
                item.detail = {"SystemTelemetrySource", QT_TRANSLATE_NOOP("SystemTelemetrySource",
                    "Configured DDR speed from SMBIOS Type 17 (udev) is %1 MT/s. MEMCLK is half that rate."), QString::number(*speed)};
            }
            if (m_umcSnapshot && (timing.field || timing.banks)) {
                const bool renoir = m_umcSnapshot->renoir;
                const bool experimental = pinnacle || (!renoir && timing.field != &UmcTimingChannel::cl
                    && timing.field != &UmcTimingChannel::tras);
                const auto detail = experimental
                    ? QT_TRANSLATE_NOOP("SystemTelemetrySource",
                        "Experimental UMC read. Separate comparison with reference has not been performed.\n%1")
                    : QT_TRANSLATE_NOOP("SystemTelemetrySource", "Current boot UMC snapshot\n%1");
                item.detail = {"SystemTelemetrySource", detail, m_umcSnapshot->diagnostic()};
                if (renoir) {
                    item.originalName = QStringLiteral("Renoir UMC · renoir-timings-v3");
                    item.staticReading->detail = {"MemoryPresentation", QT_TRANSLATE_NOOP("MemoryPresentation",
                        "Experimental Renoir timing from a snapshot taken during the current boot. A dash means no shared value is available for both memory channels.")};
                    item.staticReading->thresholdComparable = false;
                }
                if (pinnacle) {
                    item.originalName = QStringLiteral("Pinnacle Ridge UMC · pinnacle-timings-v3");
                    item.staticReading->thresholdComparable = false;
                }
                const auto& [first, second] = m_umcSnapshot->channels;
                const auto value = timing.field ? first.*timing.field : std::nullopt;
                const auto banks = timing.banks ? first.*timing.banks : std::nullopt;
                if (value && value == second.*timing.field) {
                    item.staticReading->value = *value;
                    item.staticReading->status = SensorStatus::Fresh;
                } else if (banks && banks == second.*timing.banks) {
                    item.staticReading->raw = *banks;
                    item.staticReading->status = SensorStatus::Fresh;
                    item.staticReading->thresholdComparable = false;
                    if (timing.field == &UmcTimingChannel::trfc) {
                        item.detail = {"SystemTelemetrySource", QT_TRANSLATE_NOOP("SystemTelemetrySource",
                            "tRFC for banks 0x260 / 0x264. The active bank has not been verified.\n%1"),
                            m_umcSnapshot->diagnostic()};
                    }
                }
                item.eligibility.enabledByDefault = pinnacle && item.staticReading->isFresh();
            }
            m_memoryCatalog.append(std::move(item));
        }
    };
    append(timings, QStringLiteral("memory-timings"));
    append(secondary, QStringLiteral("memory-secondary-timings"));
}

void SystemTelemetrySource::discoverCores(const QMap<int, LogicalCpuTopology>& topology, const CpuDirectories& directories)
{
    QMap<std::pair<int, int>, PhysicalCpuCore> cores;
    QList<LogicalCpuTopology> unresolved;
    for (auto cpu : topology) {
        if (cpu.physicalPackage && cpu.core) {
            const auto key = std::pair{*cpu.physicalPackage, *cpu.core};
            auto core = cores.find(key);
            if (core == cores.end()) {
                core = cores.insert(key, {*cpu.physicalPackage, *cpu.core});
            }
            cpu.online.reset();
            core->members.append(cpu);
        } else {
            unresolved.append(cpu);
        }
    }
    QSet<int> claimed;
    QSet<std::pair<int, int>> conflicts;
    for (auto core = cores.begin(); core != cores.end(); ++core) {
        QSet<int> expected;
        std::optional<int> die;
        const auto previous = m_cores.constFind(core.key());
        for (const auto& cpu : core->members) {
            // The existing physical sensor ID carries package and core. If
            // that pair names several dies, it cannot identify any one core.
            if (m_intelCpu) {
                const auto directory = directories.constFind(cpu.number);
                if (directory != directories.cend() && directory->die) {
                    core->consistent &= !die || die == directory->die;
                    die = directory->die;
                } else if (m_cpuDirectories.contains(cpu.number) && cpu.directoryIdentity == m_cpuDirectories.value(cpu.number).identity) {
                    const auto previousDie = m_cpuDirectories.value(cpu.number).die;
                    core->consistent &= !previousDie || !die || die == previousDie;
                    if (previousDie)
                        die = previousDie;
                }
            }
            expected.insert(cpu.number);
            if (previous != m_cores.cend() && previous->consistent && cpu.directoryIdentity
                && previous->members.contains(cpu)) {
                for (const int sibling : previous->cpus) {
                    const auto known = topology.constFind(sibling);
                    if (known == topology.cend()
                        || ((!known->physicalPackage || known->physicalPackage == core->package)
                            && (!known->core || known->core == core->core))) {
                        expected.insert(sibling);
                    }
                }
            }
            const auto siblings = m_siblingMasks.constFind(cpu.number);
            if (siblings == m_siblingMasks.cend()) {
                continue;
            }
            // A sibling mask can omit an offline CPU. A mask that disagrees
            // about an online sibling or the package/core is ambiguous.
            core->consistent &= siblings->contains(cpu.number);
            if (topology.value(cpu.number).online != false) {
                for (const auto& other : core->members) {
                    if (topology.value(other.number).online != false && !siblings->contains(other.number)) {
                        core->consistent = false;
                    }
                }
            }
            expected.unite(QSet<int>(siblings->cbegin(), siblings->cend()));
        }
        for (const int sibling : std::as_const(expected)) {
            claimed.insert(sibling);
            const auto known = topology.constFind(sibling);
            if (known != topology.cend()
                && ((known->physicalPackage && known->physicalPackage != core->package)
                    || (known->core && known->core != core->core))) {
                core->consistent = false;
                if (known->physicalPackage && known->core) {
                    conflicts.insert({*known->physicalPackage, *known->core});
                }
            }
        }
        core->cpus = expected.values();
        std::ranges::sort(core->cpus);
    }
    for (auto core = cores.begin(); core != cores.end(); ++core) {
        // An unassigned CPU can be a hidden sibling on a cold start. Use
        // only cores whose membership can be established without it.
        if (conflicts.contains(core.key()) || std::ranges::any_of(unresolved, [&](const LogicalCpuTopology& cpu) {
            return !claimed.contains(cpu.number) && (!cpu.physicalPackage || cpu.physicalPackage == core->package)
                && (!cpu.core || cpu.core == core->core);
        })) {
            core->consistent = false;
        }
    }
    m_cores = std::move(cores);
}

void SystemTelemetrySource::refreshCoreCatalog()
{
    QHash<int, const SensorMetadata*> policiesByCpu;
    m_corePolicyByCpu.clear();
    for (const auto& metadata : std::as_const(m_frequencyCatalog)) {
        if (!metadata.catalogOnly) {
            for (const int cpu : *metadata.frequencyPolicy->relatedCpus) {
                policiesByCpu.insert(cpu, &metadata);
                m_corePolicyByCpu.insert(cpu, metadata.id);
            }
        }
    }

    QList<SensorMetadata> result;
    const auto source = sourceId();
    for (auto core : std::as_const(m_cores)) {
        const auto group = m_cpuComponents.value(core.package);
        const auto key = QStringLiteral("cpu-package/%1/core/%2").arg(core.package).arg(core.core);
        const auto coreNumber = QString::number(core.core);
        const auto threads = cpuListKey(core.cpus).replace(QLatin1Char(','), QStringLiteral(", "));
        const LocalizedText coreLabel{"SystemTelemetrySource", QT_TRANSLATE_NOOP("SystemTelemetrySource", "Core %1"), coreNumber};
        const auto add = [&](const QString& quantity, const QString& original, const QString& unit, const QString& originalUnit,
                             const LocalizedText& label, const char* detail) {
            result.append({{source, key, QStringLiteral("core"), quantity}, {}, group.name, source, original, unit,
                originalUnit, group, false, label, std::nullopt, std::nullopt, core,
                {"SystemTelemetrySource", detail, threads}});
        };
        const bool completeTopology = core.consistent && core.cpus.size() == core.members.size();
        const char* topologyDetail = QT_TRANSLATE_NOOP("SystemTelemetrySource",
            "Complete, consistent core topology is required. Threads · %1");
        add(QStringLiteral("core-utilization"), QStringLiteral("/proc/stat"), QStringLiteral("%"), QStringLiteral("USER_HZ"),
            coreLabel, completeTopology
                ? QT_TRANSLATE_NOOP("SystemTelemetrySource", "Sum of busy and total ticks over all core threads · %1")
                : topologyDetail);

        QSet<SensorId> seen;
        QStringList origins;
        bool covered = completeTopology;
        for (const int cpu : core.cpus) {
            const auto* policy = policiesByCpu.value(cpu);
            covered &= policy != nullptr;
            if (policy && !seen.contains(policy->id)) {
                seen.insert(policy->id);
                core.policies.append(*policy->frequencyPolicy);
                origins.append(policy->id.component);
            }
        }
        auto frequencyLabel = coreLabel;
        const char* detail = QT_TRANSLATE_NOOP("SystemTelemetrySource",
            "CPUFreq is unavailable until every core thread has a confirmed policy · %1");
        if (covered && core.policies.size() == 1) {
            detail = QT_TRANSLATE_NOOP("SystemTelemetrySource",
                "CPUFreq reported by one policy. The effective core clock can differ. Threads · %1");
        } else if (covered) {
            frequencyLabel.source = QT_TRANSLATE_NOOP("SystemTelemetrySource", "Core %1 · Thread-average CPUFreq");
            detail = QT_TRANSLATE_NOOP("SystemTelemetrySource",
                "Mean CPUFreq across all core threads. The effective core clock can differ. Threads · %1");
        }
        QString original = QStringLiteral("scaling_cur_freq");
        if (!origins.isEmpty()) {
            original += QStringLiteral(" · ") + origins.join(QStringLiteral(", "));
        }
        add(QStringLiteral("core-frequency"), original, QStringLiteral("MHz"), QStringLiteral("kHz"),
            frequencyLabel, completeTopology ? detail : topologyDetail);
    }
    m_coreCatalog = std::move(result);
}

QList<SensorSample> SystemTelemetrySource::readPolicies(bool sample)
{
    struct PolicySnapshot {
        CpuFrequencyPolicyTopology topology;
        bool verified = false;
        SensorReading reading;
    };

    const auto cpuRoot = m_sysRoot + QStringLiteral("/devices/system/cpu");
    const QDir policyDir(cpuRoot + QStringLiteral("/cpufreq"));
    QHash<int, int> owners;
    QList<PolicySnapshot> snapshots;
    for (const auto& entry : policyDir.entryList({QStringLiteral("policy*")}, QDir::Dirs | QDir::NoSymLinks)) {
        const auto number = numbered(entry.toLatin1(), "policy");
        if (!number) {
            continue;
        }
        const PolicyDirectory directory(policyPath(cpuRoot, *number));
        const auto relatedFile = directory.read(QStringLiteral("related_cpus"));
        auto related = cpuList(relatedFile);
        bool verified = related && !related->isEmpty();
        auto affected = cpuList(directory.read(QStringLiteral("affected_cpus")));
        const auto namedAttribute = [&](const QString& attribute) {
            const auto input = directory.read(attribute);
            return input.status == SensorStatus::Fresh ? input.data.trimmed() : QByteArray{};
        };
        const auto driverName = [&] {
            const auto value = namedAttribute(QStringLiteral("scaling_driver"));
            return value == "intel_pstate" || value == "intel_cpufreq" || value == "acpi-cpufreq"
                ? QString::fromLatin1(value) : QString{};
        };
        auto driver = verified && m_intelCpu ? driverName() : QString{};
        SensorReading reading{std::nullopt, QStringLiteral("MHz"), {}, SensorStatus::Unavailable};
        if (sample && verified) {
            const auto limit = [&](const QString& name) -> std::optional<quint64> {
                const auto value = unsignedNumber<quint32>(directory.read(name).data);
                return value && *value > 0 ? std::optional<quint64>{*value} : std::nullopt;
            };
            const auto online = [&](int cpu) { return std::ranges::binary_search(*m_online, cpu); };
            const auto onlineCount = m_online ? std::ranges::count_if(*related, online) : related->size();
            const bool consistent = !affected || (std::ranges::includes(*related, *affected)
                && (!m_online || (affected->size() == onlineCount && std::ranges::all_of(*affected, online))));
            const bool offline = onlineCount == 0 || (affected && affected->isEmpty());
            CpuFrequencyDetails details;
            details.driver = driver;
            if (!consistent) {
                affected.reset();
            } else if (!offline) {
                const auto current = directory.read(QStringLiteral("scaling_cur_freq"));
                const SampleTime time;
                reading.status = current.status;
                if (current.status == SensorStatus::Fresh) {
                    const auto kHz = unsignedNumber<quint32>(current.data);
                    if (!kHz) {
                        reading.status = SensorStatus::Error;
                    } else if (*kHz == 0) {
                        reading.status = SensorStatus::Unavailable;
                    } else {
                        reading.value = static_cast<double>(*kHz) / 1000.0;
                        reading.raw = CpuFrequencyKHz{*kHz};
                        reading.receivedAt = time.wall;
                        reading.sampledAt = time.monotonic;
                    }
                }
                if (!driver.isEmpty()) {
                    details.hardwareCurrentKHz = limit(QStringLiteral("cpuinfo_cur_freq"));
                    details.hardwareAverageKHz = limit(QStringLiteral("cpuinfo_avg_freq"));
                    if (driver != u"acpi-cpufreq" && limit(QStringLiteral("base_frequency"))) {
                        details.intelHwpEnabled = true;
                    }
                    const auto userspaceGovernor = [&] {
                        return namedAttribute(QStringLiteral("scaling_governor")) == "userspace";
                    };
                    if (driver != u"intel_pstate" && userspaceGovernor()) {
                        const auto request = limit(QStringLiteral("scaling_setspeed"));
                        if (userspaceGovernor())
                            details.requestedKHz = request;
                    }
                }
            }
            auto scalingMin = limit(QStringLiteral("scaling_min_freq"));
            auto scalingMax = limit(QStringLiteral("scaling_max_freq"));
            auto driverMin = limit(QStringLiteral("cpuinfo_min_freq"));
            auto driverMax = limit(QStringLiteral("cpuinfo_max_freq"));
            if (scalingMin && scalingMax && *scalingMin > *scalingMax) {
                scalingMin.reset();
                scalingMax.reset();
            }
            if (driverMin && driverMax && *driverMin > *driverMax) {
                driverMin.reset();
                driverMax.reset();
            }
            if (cpuList(directory.read(QStringLiteral("related_cpus"))) == related
                && (!m_intelCpu || driverName() == driver)) {
                details.affectedCpus = affected;
                details.scalingMinKHz = scalingMin;
                details.scalingMaxKHz = scalingMax;
                details.driverMinKHz = driverMin;
                details.driverMaxKHz = driverMax;
                reading.frequencyDetails = std::move(details);
            } else {
                // A frequency and its interpretation must come from the same policy.
                reading = {std::nullopt, QStringLiteral("MHz"), {}, SensorStatus::Unavailable};
                related.reset();
                verified = false;
            }
        } else if (sample && (relatedFile.status == SensorStatus::Error
                              || (relatedFile.status == SensorStatus::Fresh && !related))) {
            reading.status = SensorStatus::Error;
        }
        auto identity = directory.identity;
        if (!verified) {
            // Keep a confirmed row through an unreadable membership file.
            // Reading resumes only after the current membership is verified.
            const auto previous = m_frequencyCatalog.constFind(*number);
            if (previous != m_frequencyCatalog.cend() && !previous->catalogOnly
                && (!identity || identity == previous->frequencyPolicy->directoryIdentity)) {
                related = previous->frequencyPolicy->relatedCpus;
                identity = previous->frequencyPolicy->directoryIdentity;
                driver = previous->frequencyPolicy->driver;
            }
        }

        CpuFrequencyPolicyTopology topology{*number, related, affected, identity};
        topology.driver = std::move(driver);
        if (related) {
            for (const int cpu : *related) {
                const auto member = m_cpuTopology.constFind(cpu);
                if (member != m_cpuTopology.cend()) {
                    auto physical = *member;
                    physical.online.reset();
                    topology.members.append(physical);
                }
                if (verified) {
                    ++owners[cpu];
                }
            }
        }

        snapshots.append({std::move(topology), verified, std::move(reading)});
    }

    QMap<int, SensorMetadata> next;
    QList<SensorSample> samples;
    const auto source = sourceId();
    for (auto& snapshot : snapshots) {
        const auto& policy = snapshot.topology;
        const auto& related = policy.relatedCpus;
        // A Linux CPU belongs to at most one policy. Suppress ambiguous masks.
        const bool visible = related && !related->isEmpty() && std::ranges::all_of(*related, [&](int cpu) {
            return owners.value(cpu) == (snapshot.verified ? 1 : 0);
        });
        const auto number = QString::number(policy.number);
        const auto members = visible ? cpuListKey(*related) : QString{};
        const auto package = related ? commonPackage(*related, m_cpuTopology) : std::nullopt;
        const auto group = m_cpuComponents.value(package.value_or(allCpus));
        const auto key = visible ? members : QStringLiteral("policy") + number;
        const SensorId id{source, QStringLiteral("cpu-policy/") + key, QStringLiteral("scaling_cur_freq"),
                          QStringLiteral("frequency")};
        LocalizedText label{"SystemTelemetrySource", QT_TRANSLATE_NOOP("SystemTelemetrySource", "CPUFreq policy %1"), number};
        if (visible) {
            label.source = related->size() == 1 ? QT_TRANSLATE_NOOP("SystemTelemetrySource", "CPU %1")
                : QT_TRANSLATE_NOOP("SystemTelemetrySource", "Shared policy (CPUs %1)");
            label.argument = QString(members).replace(QLatin1Char(','), QStringLiteral(", "));
        }
        const auto previous = m_frequencyCatalog.constFind(policy.number);
        m_catalogUpdated |= previous == m_frequencyCatalog.cend() || previous->id != id
            || !previous->frequencyPolicy->sameIdentity(policy);
        next.insert(policy.number, {id, {}, group.name, source, QStringLiteral("policy%1/scaling_cur_freq").arg(number),
            QStringLiteral("MHz"), QStringLiteral("kHz"), group, !visible, std::move(label), std::nullopt, policy});
        if (sample && visible) {
            samples.append({id, std::move(snapshot.reading)});
        }
    }
    m_catalogUpdated |= next.size() != m_frequencyCatalog.size();
    m_frequencyCatalog = std::move(next);
    return samples;
}

std::optional<QList<SensorMetadata>> SystemTelemetrySource::takeUpdatedCatalog()
{
    return std::exchange(m_catalogUpdated, false) ? std::optional{catalog()} : std::nullopt;
}

void SystemTelemetrySource::appendCoreReadings(QList<SensorSample>& samples, const QHash<int, qsizetype>& threadRows,
                                               const QList<SensorSample>& policies) const
{
    QHash<SensorId, const SensorReading*> policyReadings;
    for (const auto& sample : policies) {
        policyReadings.insert(sample.id, &sample.reading);
    }
    for (const auto& metadata : m_coreCatalog) {
        const auto& core = *metadata.physicalCore;
        SensorReading result{std::nullopt, metadata.unit, {}, SensorStatus::Unavailable};
        const bool load = metadata.id.quantity == QLatin1StringView("core-utilization");
        long double sum = 0;
        long double total = 0;
        bool complete = core.consistent && core.cpus.size() == core.members.size();
        bool limitsComplete = complete && !load;
        CpuFrequencyRange range{std::numeric_limits<quint64>::max(), 0};
        if (complete) {
            for (const int cpu : core.cpus) {
                const auto row = threadRows.constFind(cpu);
                const auto* input = load ? (row != threadRows.cend() ? &samples[*row].reading : nullptr)
                    : policyReadings.value(m_corePolicyByCpu.value(cpu));
                if (!load) {
                    const auto* limits = input && input->frequencyDetails ? &*input->frequencyDetails : nullptr;
                    if (limits && limits->scalingMinKHz && limits->scalingMaxKHz
                        && *limits->scalingMinKHz <= *limits->scalingMaxKHz) {
                        range.minimumKHz = std::min(range.minimumKHz, *limits->scalingMinKHz);
                        range.maximumKHz = std::max(range.maximumKHz, *limits->scalingMaxKHz);
                    } else {
                        limitsComplete = false;
                    }
                }
                if (!input || !input->isFresh() || !input->sampledAt) {
                    complete = false;
                    if (input && input->status == SensorStatus::Error) {
                        result.status = SensorStatus::Error;
                    }
                    continue;
                }
                if (load) {
                    if (!input->activity || (result.sampledAt && result.sampledAt != input->sampledAt)) {
                        complete = false;
                        continue;
                    }
                    sum += input->activity->busy;
                    total += input->activity->total;
                } else if (const auto* raw = input->raw ? std::get_if<CpuFrequencyKHz>(&*input->raw) : nullptr) {
                    // One vote per logical thread. A shared policy contributes
                    // its same value to every member and is only read once.
                    sum += raw->value;
                    total += 1;
                } else {
                    complete = false;
                    continue;
                }
                if (!result.sampledAt || input->sampledAt < result.sampledAt) {
                    result.sampledAt = input->sampledAt;
                    result.receivedAt = input->receivedAt;
                }
            }
        }
        if (limitsComplete && range.minimumKHz <= range.maximumKHz) {
            result.coreFrequencyRange = range;
        }
        if (complete && total > 0) {
            result.value = static_cast<double>(sum / total * (load ? 100.0L : 0.001L));
            result.status = SensorStatus::Fresh;
            if (load) {
                result.activity = CpuActivityDelta{sum, total};
            }
        } else {
            result.sampledAt.reset();
            result.receivedAt = {};
        }
        samples.append({metadata.id, std::move(result)});
    }
}

SensorReading SystemTelemetrySource::utilization(int cpu, const CpuTimeCounters& counters, const QDateTime& wall,
                                                std::chrono::steady_clock::time_point time)
{
    SensorReading reading{std::nullopt, QStringLiteral("%"), wall, SensorStatus::Unavailable, false, time, counters};
    const auto found = m_baselines.constFind(cpu);
    const auto previous = found == m_baselines.cend() ? std::nullopt : std::optional{*found};
    m_baselines.insert(cpu, {counters, time});
    if (!previous || time <= previous->time) {
        return reading;
    }

    const auto activity = cpuActivityDelta(previous->counters, counters);
    if (!activity) {
        reading.status = SensorStatus::Error;
        return reading;
    }
    if (activity->total > 0) {
        reading.value = static_cast<double>(std::clamp(100.0L * activity->busy / activity->total, 0.0L, 100.0L));
        reading.activity = activity;
        reading.status = SensorStatus::Fresh;
    }
    return reading;
}

void SystemTelemetrySource::readVermeerUmc()
{
    using namespace Qt::StringLiterals;
    using enum rapl::ipc::Status;
    const auto reply = rapl::ipc::pollUmcConfigured();
    switch (reply.status) {
    case Ok: {
        auto snapshot = parseUmcTimingSnapshot(reply.frame, umcBootId());
        if (snapshot && !snapshot->renoir && !snapshot->pinnacle)
            m_umcSnapshot = std::move(snapshot);
        m_umcIpcResult = m_umcSnapshot ? u"read"_s : u"snapshot_invalid_or_boot_mismatch"_s;
        break;
    }
    case Unavailable: m_umcIpcResult = u"helper_or_snapshot_unavailable"_s; break;
    case Denied: m_umcIpcResult = u"access_denied"_s; break;
    case Busy: m_umcIpcResult = u"temporarily_busy"_s; break;
    case ProtocolError: m_umcIpcResult = u"protocol_error"_s; break;
    case TimedOut: m_umcIpcResult = u"timeout"_s; break;
    case IoError: m_umcIpcResult = u"io_error"_s; break;
    }
}

QList<telemetry::QueryObservation> SystemTelemetrySource::memoryDiagnostics() const
{
    using namespace Qt::StringLiterals;
    QList<telemetry::QueryObservation> observations;
    const auto memory = [this](QStringView channel) -> std::optional<SensorId> {
        const auto row = std::ranges::find_if(m_memoryCatalog, [channel](const auto& item) {
            return item.id.channel == channel;
        });
        return row == m_memoryCatalog.end() ? std::nullopt : std::optional{row->id};
    };
    if (const auto current = memory(u"current-ddr-rate"); current && !m_memoryRateDiagnostic.isEmpty())
        observations.append({m_memoryRateDiagnostic, current});
    if (!m_memoryModules && !m_umcSnapshot && !m_pinnacleUmcAuditStand)
        return observations;

    const auto speed = m_memoryModules ? m_memoryModules->configuredSpeedMTs : std::nullopt;
    observations.append({{{u"field"_s, u"configured_ddr_rate"_s}, {u"api"_s, u"udev_smbios_type17"_s},
        {u"origin"_s, u"firmware"_s}, {u"request_attempted"_s, m_memoryModules.has_value()}, {u"unit"_s, u"MT/s"_s},
        {u"status"_s, speed ? u"read"_s : u"configured_rates_missing_or_inconsistent"_s},
        {u"value"_s, speed ? QJsonValue(static_cast<qint64>(*speed)) : QJsonValue(QJsonValue::Null)}}});
    observations.append({{{u"field"_s, u"memclk"_s}, {u"api"_s, u"configured_ddr_rate_divided_by_two"_s},
        {u"origin"_s, u"calculation"_s}, {u"request_attempted"_s, speed.has_value()}, {u"unit"_s, u"MHz"_s},
        {u"status"_s, speed ? u"read"_s : u"configured_rate_unavailable"_s},
        {u"value"_s, speed ? QJsonValue(*speed / 2.0) : QJsonValue(QJsonValue::Null)}}, memory(u"memclk")});

    QJsonObject snapshot{{u"field"_s, u"active_memory_timings"_s}, {u"api"_s, u"qualified_umc_snapshot"_s},
        {u"qualification"_s, u"experimental"_s},
        {u"origin"_s, u"controller_snapshot"_s}, {u"unit"_s, u"memory_clock_cycles"_s},
        {u"request_attempted"_s, m_umcSnapshot.has_value() || !m_umcIpcResult.isEmpty() || !m_pinnacleUmcRefusal.isEmpty()},
        {u"renoir_snapshot_result"_s, QString::fromLatin1(m_umcRefusal)},
        {u"status"_s, m_umcSnapshot ? u"read"_s : u"no_accepted_controller_snapshot"_s}};
    if (!m_umcIpcResult.isEmpty())
        snapshot.insert(u"vermeer_ipc_result"_s, m_umcIpcResult);
    auto ratio = m_memoryRatioDiagnostic;
    if (m_pinnacleUmcAuditStand && !m_umcSnapshot) {
        snapshot.insert(u"pinnacle_snapshot_result"_s, m_pinnacleUmcRefusal.isEmpty()
            ? u"hardware_validation_required"_s : QString::fromLatin1(m_pinnacleUmcRefusal));
        snapshot.insert(u"blocked_stage"_s, u"controller_snapshot_publication"_s);
        snapshot.insert(u"candidate_transport"_s, u"amd_smn_read"_s);
        ratio = {{u"status"_s, u"no_qualified_ratio_input"_s}, {u"reason"_s, u"pinnacle_umc_divider_not_validated"_s},
            {u"candidate_input"_s, u"umc_dram_configuration"_s}, {u"request_attempted"_s, false}, {u"unit"_s, u"×"_s}};
    }
    if (m_umcSnapshot) {
        const auto& umc = *m_umcSnapshot;
        snapshot.insert(u"profile"_s, QString::fromLatin1(umc.profile));
        snapshot.insert(u"format_revision"_s, umc.formatRevision);
        snapshot.insert(u"decoder"_s, umc.pinnacle ? u"pinnacle_umc_v3"_s : umc.renoir ? u"renoir_umc_v3"_s
            : umc.formatRevision == 3 ? u"vermeer_umc_v3"_s : u"vermeer_umc_v2"_s);
        snapshot.insert(u"decoder_revision"_s, umc.pinnacle ? 1 : 2);
        if (umc.pinnacle) {
            snapshot.insert(u"transport"_s, u"amd_smn_read"_s);
            snapshot.insert(u"snapshot_sha256"_s, QString::fromLatin1(QCryptographicHash::hash(
                umc.channels[0].raw + '\n' + umc.channels[1].raw, QCryptographicHash::Sha256).toHex()));
            snapshot.insert(u"register_offsets"_s, QJsonArray{u"0x204"_s, u"0x208"_s, u"0x200"_s, u"0x12c"_s,
                u"0x260"_s, u"0x264"_s, u"0x20c"_s, u"0x210"_s, u"0x214"_s, u"0x230"_s});
        }
        QJsonArray channels;
        QJsonArray rawChannels;
        for (const auto& channel : umc.channels) {
            QJsonObject fields{{u"channel"_s, channels.size()}};
            const std::pair<QStringView, std::optional<int> UmcTimingChannel::*> timings[]{
                {u"cl", &UmcTimingChannel::cl}, {u"tras", &UmcTimingChannel::tras},
                {u"trcdrd", &UmcTimingChannel::trcdrd}, {u"trcdwr", &UmcTimingChannel::trcdwr},
                {u"trp", &UmcTimingChannel::trp}, {u"trc", &UmcTimingChannel::trc},
                {u"command_rate", &UmcTimingChannel::commandRate}, {u"ratio_code", &UmcTimingChannel::ratioCode},
                {u"trfc", &UmcTimingChannel::trfc}, {u"trfc2", &UmcTimingChannel::trfc2},
                {u"trfc4", &UmcTimingChannel::trfc4}, {u"trrds", &UmcTimingChannel::trrds},
                {u"trrdl", &UmcTimingChannel::trrdl}, {u"tfaw", &UmcTimingChannel::tfaw},
                {u"twtrs", &UmcTimingChannel::twtrs}, {u"twtrl", &UmcTimingChannel::twtrl},
                {u"tcwl", &UmcTimingChannel::tcwl}, {u"trefi", &UmcTimingChannel::trefi},
                {u"trtp", &UmcTimingChannel::trtp}};
            for (const auto& [name, field] : timings)
                fields.insert(name.toString(), channel.*field ? QJsonValue(*(channel.*field)) : QJsonValue(QJsonValue::Null));
            if (channel.gearDown)
                fields.insert(u"gear_down"_s, *channel.gearDown);
            const std::pair<QStringView, std::optional<Ddr4RefreshBanks>> bankTimings[]{
                {u"trfc_banks", channel.trfcBanks}, {u"trfc2_banks", channel.trfc2Banks},
                {u"trfc4_banks", channel.trfc4Banks}};
            for (const auto& [name, banks] : bankTimings) {
                if (banks)
                    fields.insert(name.toString(), QJsonObject{{u"0x260"_s, banks->bank260}, {u"0x264"_s, banks->bank264}});
            }
            channels.append(fields);
            QJsonArray words;
            for (const auto& word : channel.raw.split(' '))
                words.append(QString::fromLatin1(word));
            rawChannels.append(words);
        }
        snapshot.insert(u"channels"_s, channels);
        snapshot.insert(u"channels_raw_words"_s, rawChannels);
        if (umc.renoir || umc.pinnacle) {
            const auto row = std::ranges::find_if(m_memoryCatalog, [](const auto& item) {
                return item.id.channel == u"memory-ratio";
            });
            const auto value = row != m_memoryCatalog.cend() && row->staticReading
                ? row->staticReading->value : std::nullopt;
            ratio = {{u"api"_s, umc.pinnacle ? u"pinnacle_umc_configured_ratio"_s : u"renoir_umc_configured_ratio"_s},
                {u"origin"_s, u"calculation"_s}, {u"reference_mhz"_s, 100.0},
                {u"reference_origin"_s, u"nominal_profile_reference"_s},
                {u"controller_ratio_codes"_s, QJsonArray{channels.at(0).toObject().value(u"ratio_code"_s),
                                                       channels.at(1).toObject().value(u"ratio_code"_s)}},
                {u"status"_s, value ? u"read"_s : u"controller_ratio_codes_or_configured_rate_unqualified"_s},
                {u"value"_s, value ? QJsonValue(*value) : QJsonValue(QJsonValue::Null)},
                {u"request_attempted"_s, true}, {u"unit"_s, u"×"_s}};
            if (umc.pinnacle) {
                ratio.insert(u"formula"_s, u"controller_code / 3"_s);
                ratio.insert(u"divider_register"_s, u"UMC+0x200[5:0]"_s);
                ratio.insert(u"configured_rate_mts"_s, speed ? QJsonValue(static_cast<qint64>(*speed)) : QJsonValue(QJsonValue::Null));
                ratio.insert(u"nominal_memclk_mhz"_s, value ? QJsonValue(*value * 100.0) : QJsonValue(QJsonValue::Null));
            }
        }
        if (umc.pinnacle) {
            for (const auto& item : m_memoryCatalog) {
                if ((item.id.quantity != u"memory-timings" && item.id.quantity != u"memory-secondary-timings")
                    || item.id.channel == u"memory-ratio" || item.id.channel == u"memclk" || !item.staticReading)
                    continue;
                const auto& reading = *item.staticReading;
                QJsonObject field{{u"field"_s, item.id.channel}, {u"api"_s, u"pinnacle_umc_v3"_s},
                    {u"origin"_s, u"controller_snapshot"_s}, {u"qualification"_s, u"experimental"_s},
                    {u"request_attempted"_s, true}, {u"unit"_s, item.unit},
                    {u"status"_s, reading.isFresh() ? u"read"_s : u"no_shared_decoded_value"_s}};
                if (reading.value)
                    field.insert(u"value"_s, *reading.value);
                if (reading.raw) {
                    if (const auto* banks = std::get_if<Ddr4RefreshBanks>(&*reading.raw))
                        field.insert(u"banks"_s, QJsonObject{{u"0x260"_s, banks->bank260}, {u"0x264"_s, banks->bank264}});
                }
                observations.append({std::move(field), item.id});
            }
        }
    }
    if (ratio.isEmpty())
        ratio = {{u"status"_s, u"no_qualified_ratio_input"_s}, {u"request_attempted"_s, false}};
    ratio.insert(u"field"_s, u"memory_multiplier"_s);
    ratio.insert(u"qualification"_s, u"experimental"_s);
    observations.append({std::move(snapshot)});
    observations.append({std::move(ratio), memory(u"memory-ratio")});
    observations.append({{{u"field"_s, u"spd"_s}, {u"request_attempted"_s, false},
        {u"status"_s, u"no_configured_spd_reader"_s}}});
    return observations;
}

std::optional<telemetry::SourceObservation> SystemTelemetrySource::telemetryObservation() const
{
    telemetry::SourceObservation result;
    result.queries = m_rdpru.diagnostics();
    result.queries.append(memoryDiagnostics());
    return result.queries.isEmpty() ? std::nullopt : std::optional{std::move(result)};
}

QList<SensorSample> SystemTelemetrySource::read()
{
    return readForMode(true);
}

QList<SensorSample> SystemTelemetrySource::readForMode(bool experimentalEnabled)
{
    const auto started = std::chrono::steady_clock::now();
    const auto cpuRoot = m_sysRoot + QStringLiteral("/devices/system/cpu");
    const auto onlinePath = cpuRoot + QStringLiteral("/online");
    const auto beforeOnline = cpuList(readFile(onlinePath));
    const auto beforeDirectories = cpuDirectories(cpuRoot);
    const auto stat = readFile(m_procRoot + QStringLiteral("/stat"), statLimit);
    const SampleTime statTime;
    const auto online = cpuList(readFile(onlinePath));
    const auto counters = parseCpuTimeCounters(stat);
    auto directories = cpuDirectories(cpuRoot);
    const auto statCpus = counters.keys();
    const bool stableTopology = online == beforeOnline && directories == beforeDirectories;
    const bool directoriesChanged = directories != m_cpuDirectories;
    if (stableTopology) {
        auto masks = cpuSiblingMasks(cpuRoot, directories);
        const bool masksChanged = masks != m_siblingMasks;
        m_siblingMasks = std::move(masks);
        if (online != m_online || directoriesChanged || masksChanged
            || std::ranges::any_of(statCpus, [&](int cpu) { return !m_knownCpus.contains(cpu); })) {
            discoverCatalog(statCpus, online, std::move(directories));
            m_catalogUpdated = true;
        }
    }
    // A new directory can reuse the same CPU number. Wait for a subsequent
    // snapshot before accepting it as a baseline.
    const bool validSnapshot = stableTopology && !directoriesChanged;
    if (!validSnapshot) {
        m_baselines.clear();
    } else if (statCpus != m_lastStatCpus) {
        m_baselines.remove(allCpus);
        m_lastStatCpus = statCpus;
    }
    bool refreshTimings = false;
    if (m_pinnacleUmcAuditStand && m_procRoot == u"/proc" && m_sysRoot == u"/sys") {
        auto snapshot = readHostPinnacleUmcTimingSnapshot(&m_pinnacleUmcRefusal);
        refreshTimings = snapshot.has_value() != m_umcSnapshot.has_value()
            || (snapshot && (snapshot->channels[0].raw != m_umcSnapshot->channels[0].raw
                            || snapshot->channels[1].raw != m_umcSnapshot->channels[1].raw));
        if (refreshTimings)
            m_umcSnapshot = std::move(snapshot);
    } else if (m_umcIpcResult == u"temporarily_busy" && m_umcRetries < 5) {
        ++m_umcRetries;
        readVermeerUmc();
        refreshTimings = m_umcSnapshot.has_value();
    }
    if (refreshTimings) {
        const auto ram = systemMemoryComponent(m_memoryModules ? m_memoryModules->summary : QString{});
        m_memoryCatalog.removeIf([](const SensorMetadata& item) {
            return item.id.quantity == u"memory-timings" || item.id.quantity == u"memory-secondary-timings";
        });
        addMemoryTimings(ram);
        m_catalogUpdated = true;
    }
    auto memory = readMemory(true, experimentalEnabled);
    QList<SensorSample> samples;
    samples.reserve(m_catalog.size() + m_frequencyCatalog.size() + m_coreCatalog.size() + memory.size());
    QHash<int, qsizetype> threadRows;
    for (const auto& metadata : std::as_const(m_catalog)) {
        SensorStatus status = SensorStatus::Unavailable;
        const int cpu = metadata.logicalCpu ? metadata.logicalCpu->number : allCpus;
        if (metadata.logicalCpu) {
            threadRows.insert(cpu, samples.size());
        }
        const auto entry = counters.constFind(cpu);
        const bool eligible = validSnapshot && (!metadata.logicalCpu || metadata.logicalCpu->online != false);
        if (eligible && entry != counters.cend()) {
            if (*entry) {
                samples.append({metadata.id, utilization(cpu, **entry, statTime.wall, statTime.monotonic)});
                continue;
            }
            status = SensorStatus::Error;
        } else if (eligible && stat.status == SensorStatus::Error) {
            status = SensorStatus::Error;
        }
        m_baselines.remove(cpu);
        samples.append({metadata.id, SensorReading{std::nullopt, metadata.unit, {}, status}});
    }
    if (m_maxThreadUtilization) {
        SensorReading peak{std::nullopt, m_maxThreadUtilization->unit, {}, SensorStatus::Unavailable};
        for (const auto& cpu : m_cpuTopology) {
            if (cpu.online == false) {
                continue;
            }
            const auto row = threadRows.constFind(cpu.number);
            if (row == threadRows.cend() || !samples.at(*row).reading.isFresh()) {
                peak.value.reset();
                break;
            }
            const auto value = *samples.at(*row).reading.value;
            peak.value = std::max(peak.value.value_or(value), value);
        }
        if (peak.value) {
            peak.status = SensorStatus::Fresh;
            peak.receivedAt = statTime.wall;
            peak.sampledAt = statTime.monotonic;
        }
        samples.append({m_maxThreadUtilization->id, std::move(peak)});
    }
    QList<SensorSample> policies;
    if (stableTopology) {
        policies = readPolicies(true);
        if (m_catalogUpdated) {
            refreshCoreCatalog();
        }
    } else {
        for (const auto& policy : std::as_const(m_frequencyCatalog)) {
            if (!policy.catalogOnly) {
                policies.append({policy.id, SensorReading{std::nullopt, policy.unit, {}, SensorStatus::Unavailable}});
            }
        }
    }
    appendCoreReadings(samples, threadRows, policies);
    samples.append(std::move(policies));
    samples.append(std::move(memory));
    if (stableTopology) {
        auto idle = m_idle.read(cpuRoot, m_cpuTopology, m_cpuComponents, validSnapshot, m_catalogUpdated);
        auto clocks = validSnapshot ? m_rdpru.read(m_cpuTopology, m_cpuComponents, true, m_catalogUpdated)
                                    : QList<SensorSample>{};
        QList<SensorSample> cppc;
        // On the fastest UI setting (500 ms), run the more costly CPPC sweep
        // every other poll. Omitted samples keep their original timestamp and stats.
        // A new catalog restarts freshness tracking, so include every reading.
        if (m_catalogUpdated || !m_lastCppcPoll || started - *m_lastCppcPoll >= m_cppcMinimumInterval) {
            cppc = m_cppc.read(cpuRoot, m_cpuTopology, m_cpuComponents, validSnapshot, m_catalogUpdated);
            m_lastCppcPoll = started;
        }
        const bool detailed = !m_cppc.catalog().isEmpty() || !m_idle.catalog().isEmpty() || !m_rdpru.catalog().isEmpty();
        if (validSnapshot && (!detailed || (cpuList(readFile(onlinePath)) == online
                                            && cpuDirectories(cpuRoot) == m_cpuDirectories))) {
            samples.append(std::move(cppc));
            samples.append(std::move(idle));
            samples.append(std::move(clocks));
            return samples;
        }
    }
    m_lastCppcPoll.reset();
    samples.append(m_cppc.unavailable());
    samples.append(m_idle.unavailable());
    samples.append(m_rdpru.unavailable());
    return samples;
}
}
