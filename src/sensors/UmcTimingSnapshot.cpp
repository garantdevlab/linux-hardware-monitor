#include "sensors/UmcTimingSnapshot.h"
#include "sensors/SysfsInput.h"

#include <QFile>
#include <QCoreApplication>
#include <QJsonDocument>
#include <QSysInfo>
#include <QMap>
#include <QStringList>
#include <QUuid>
#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace lhm {
namespace {
constexpr auto vermeerProfile = "profile vermeer-5950x-f19m21s0-b550-aorus-pro-v2-f18-ddr4-3600-ubuntu-7.0.0-43.43";
constexpr auto renoirProfile43 = "profile renoir-4800h-g713ic-329-ddr4-3200-ubuntu-7.0.0-43.43";
constexpr auto renoirProfile44 = "profile renoir-4800h-g713ic-329-ddr4-3200-ubuntu-7.0.0-44.44";
constexpr auto renoirDkmsProfile = "profile renoir-4800h-g713ic-329-ddr4-3200";
constexpr auto pinnacleProfile = "profile pinnacle-ridge-b350f-6203";
constexpr auto runDirectory = "/run";
constexpr uid_t snapshotOwner = 0;
constexpr auto legacyHeader = "LHM-UMC-SNAPSHOT 2";
constexpr auto extendedHeader = "LHM-UMC-SNAPSHOT 3";
constexpr qsizetype legacyWords = 6;
constexpr qsizetype extendedWords = 10;

bool trustedDirectory(int fd, uid_t owner)
{
    struct stat st{};
    return fd >= 0 && ::fstat(fd, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == owner
        && (st.st_mode & 0022) == 0;
}

std::optional<quint32> wordValue(const QByteArray& word)
{
    if (word.size() != 10 || !word.startsWith("0x")) {
        return std::nullopt;
    }
    const auto digits = word.sliced(2);
    if (!std::ranges::all_of(digits, [](char ch) {
        return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
    })) {
        return std::nullopt;
    }
    const auto value = digits.toUInt(nullptr, 16);
    return value == 0xffffffffU ? std::nullopt : std::optional{value};
}

std::optional<UmcTimingChannel> decode(const QByteArray& line, QByteArrayView prefix, bool extended, bool renoir)
{
    if (!line.startsWith(prefix)) {
        return std::nullopt;
    }
    const auto raw = line.sliced(prefix.size());
    const auto tokens = raw.split(' ');
    std::array<quint32, extendedWords> words{};
    if (tokens.size() != (extended ? extendedWords : legacyWords)) {
        return std::nullopt;
    }
    for (qsizetype i = 0; i < tokens.size(); ++i) {
        const auto word = wordValue(tokens[i]);
        if (!word) {
            return std::nullopt;
        }
        words[static_cast<size_t>(i)] = *word;
    }
    const auto [primary, secondary, config, refresh, rfc0, rfc1, tim2, tim3, tim4, refi] = words;
    const auto positive = [](quint32 value) -> std::optional<int> {
        return value ? std::optional{static_cast<int>(value)} : std::nullopt;
    };
    UmcTimingChannel channel{};
    channel.raw = raw;
    channel.cl = positive(primary & 63);
    channel.tras = positive((primary >> 8) & 127);
    channel.trcdrd = positive((primary >> 16) & 63);
    channel.trcdwr = positive((primary >> 24) & 63);
    if (!renoir && ((primary & ~0x3f3f7f3fU) || !channel.cl || !channel.tras || !channel.trcdrd || !channel.trcdwr)) {
        return std::nullopt;
    }
    channel.trp = positive((secondary >> 16) & 63);
    channel.trc = positive(secondary & 255);
    channel.ratioCode = positive(config & 127); // DRAM ratio encoding, not a measured clock.
    if (channel.ratioCode) {
        channel.gearDown = bool(config & (1U << 11));
        const auto command = (config >> 9) & 3U;
        if (command == 0 || command == 2) {
            channel.commandRate = command == 0 ? 1 : 2;
        }
    }
    const auto commonBankField = [&](int shift, quint32 mask) -> std::optional<int> {
        const auto first = (rfc0 >> shift) & mask;
        const auto second = (rfc1 >> shift) & mask;
        return first == second ? positive(first) : std::nullopt;
    };
    const auto bankFields = [&](int shift, quint32 mask) -> std::optional<Ddr4RefreshBanks> {
        const auto first = positive((rfc0 >> shift) & mask);
        const auto second = positive((rfc1 >> shift) & mask);
        if (first && second)
            return Ddr4RefreshBanks{*first, *second};
        return std::nullopt;
    };
    // No DIMM-to-bank mapping is assumed. Only the normal refresh mode can
    // support the unqualified tRFC row. Keep RFC2/4 as configured diagnostics.
    if (refresh && ((refresh >> 16) & 7U) == 0) {
        channel.trfc = commonBankField(0, 0x7ffU);
        channel.trfcBanks = bankFields(0, 0x7ffU);
    }
    channel.trfc2 = commonBankField(11, 0x7ffU);
    channel.trfc4 = commonBankField(22, 0x3ffU);
    channel.trfc2Banks = bankFields(11, 0x7ffU);
    channel.trfc4Banks = bankFields(22, 0x3ffU);
    if (extended) {
        channel.trrds = positive(tim2 & 0x1fU);
        channel.trrdl = positive((tim2 >> 8) & 0x1fU);
        channel.trtp = positive((tim2 >> 24) & 0x1fU);
        channel.tfaw = positive(tim3 & 0x7fU);
        channel.twtrs = positive((tim4 >> 8) & 0x1fU);
        channel.twtrl = positive((tim4 >> 16) & 0x7fU);
        channel.tcwl = positive(tim4 & 0x3fU);
        channel.trefi = positive(refi & 0xffffU);
    }
    return channel;
}

bool isRenoirProfile(const QByteArray& profile)
{
    return profile == renoirDkmsProfile || profile == renoirProfile43 || profile == renoirProfile44;
}

bool platformMatches(bool renoir)
{
    using sysfsInput::readFile;
    if (readFile(QStringLiteral("/sys/class/dmi/id/board_vendor")).data.trimmed()
            != (renoir ? "ASUSTeK COMPUTER INC." : "Gigabyte Technology Co., Ltd.")
        || readFile(QStringLiteral("/sys/class/dmi/id/board_name")).data.trimmed()
            != (renoir ? "G713IC" : "B550 AORUS PRO V2")
        || readFile(QStringLiteral("/sys/class/dmi/id/bios_version")).data.trimmed() != (renoir ? "G713IC.329" : "F18")) {
        return false;
    }
    QFile cpuInfo(QStringLiteral("/proc/cpuinfo"));
    if (!cpuInfo.open(QIODevice::ReadOnly)) {
        return false;
    }
    QMap<QByteArray, QByteArray> cpu;
    for (auto line = cpuInfo.readLine(8192); !line.trimmed().isEmpty(); line = cpuInfo.readLine(8192)) {
        const auto colon = line.indexOf(':');
        if (colon > 0) {
            cpu.insert(line.first(colon).trimmed(), line.sliced(colon + 1).trimmed());
        }
    }
    if (cpu.value("vendor_id") != "AuthenticAMD" || !cpu.contains("flags")
        || cpu.value("flags").split(' ').contains("hypervisor")) {
        return false;
    }
    if (renoir) {
        return cpu.value("cpu family") == "23" && cpu.value("model") == "96"
            && cpu.value("model name") == "AMD Ryzen 7 4800H with Radeon Graphics";
    }
    return cpu.value("cpu family") == "25" && cpu.value("model") == "33" && cpu.value("stepping") == "0"
        && cpu.value("model name") == "AMD Ryzen 9 5950X 16-Core Processor";
}
}

static QByteArray readTrustedFrame(const QString& run, uid_t owner, bool renoir = false, QByteArray* refusal = nullptr,
                                   bool pinnacle = false, const char* statusFile = nullptr)
{
    const auto report = [&](const char* reason) {
        if (refusal)
            *refusal = reason;
    };
    constexpr int directoryFlags = O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW;
    const int root = ::open(QFile::encodeName(run).constData(), directoryFlags);
    if (root < 0) {
        report(errno == ENOENT ? "runtime_directory_missing" : "runtime_directory_open_failed");
        return {};
    }
    const bool trustedRoot = trustedDirectory(root, owner);
    const int dir = trustedRoot ? ::openat(root, "lhm-umc", directoryFlags) : -1;
    const auto dirError = errno;
    ::close(root);
    if (dir < 0) {
        report(!trustedRoot ? "untrusted_runtime_directory"
            : dirError == ENOENT ? "snapshot_directory_missing" : "snapshot_directory_open_failed");
        return {};
    }
    int fd = -1;
    const bool trustedDir = trustedDirectory(dir, owner);
    if (trustedDir) {
        constexpr int flags = O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC;
        fd = ::openat(dir, statusFile ? statusFile : pinnacle ? "pinnacle-timings-v3" : renoir ? "renoir-timings-v3" : "timings-v3", flags);
        if (!statusFile && !renoir && !pinnacle && fd < 0 && errno == ENOENT) {
            fd = ::openat(dir, "timings-v2", flags);
        }
    }
    const auto fileError = errno;
    ::close(dir);
    if (fd < 0) {
        report(!trustedDir ? "untrusted_snapshot_directory"
            : fileError == ENOENT ? "snapshot_missing" : "snapshot_open_failed");
        return {};
    }
    QFile file;
    if (!file.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) {
        ::close(fd);
        report("snapshot_open_failed");
        return {};
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != owner || st.st_nlink != 1
        || (st.st_mode & 07777) != 0644 || st.st_size <= 0 || st.st_size > umcSnapshotLimit) {
        report("untrusted_snapshot_file");
        return {};
    }
    const auto data = file.read(umcSnapshotLimit + 1);
    if (data.size() != st.st_size)
        report("snapshot_read_failed");
    return data.size() == st.st_size ? data : QByteArray{};
}

std::optional<UmcTimingSnapshot> parseUmcTimingSnapshot(const QByteArray& data, const QByteArray& bootId)
{
    if (data.size() > umcSnapshotLimit) {
        return std::nullopt;
    }
    const auto lines = data.split('\n');
    const auto uuid = QUuid::fromString(QString::fromLatin1(bootId));
    if (uuid.isNull() || uuid.toString(QUuid::WithoutBraces).toLatin1() != bootId
        || lines.size() != 6 || !lines.last().isEmpty() || (lines[0] != legacyHeader && lines[0] != extendedHeader)
        || lines[1] != "boot-id " + bootId) {
        return std::nullopt;
    }
    const bool extended = lines[0] == extendedHeader;
    const bool renoir = isRenoirProfile(lines[2]);
    const bool pinnacle = lines[2] == pinnacleProfile;
    if ((renoir || pinnacle) ? !extended : lines[2] != vermeerProfile) {
        return std::nullopt;
    }
    const auto first = decode(lines[3], "umc0 ", extended, renoir);
    const auto second = decode(lines[4], "umc1 ", extended, renoir);
    if (!first || !second)
        return std::nullopt;
    return UmcTimingSnapshot{{*first, *second}, renoir, lines[2].sliced(8), extended ? 3 : 2, pinnacle};
}

std::optional<UmcTimingSnapshot> readUmcTimingSnapshot(const QString& run, uid_t owner, const QByteArray& bootId,
                                                      bool renoir)
{
    auto snapshot = parseUmcTimingSnapshot(readTrustedFrame(run, owner, renoir), bootId);
    if (snapshot && (snapshot->renoir != renoir || snapshot->pinnacle)) {
        return std::nullopt;
    }
    return snapshot;
}

QByteArray umcBootId()
{
    return sysfsInput::readFile(QStringLiteral("/proc/sys/kernel/random/boot_id")).data.trimmed();
}

QByteArray readHostUmcSnapshotFrame()
{
    const auto frame = readTrustedFrame(QString::fromLatin1(runDirectory), snapshotOwner);
    const auto snapshot = parseUmcTimingSnapshot(frame, umcBootId());
    return snapshot && !snapshot->renoir && !snapshot->pinnacle
        && sysfsInput::readFile(QStringLiteral("/proc/version_signature")).data.trimmed() == "Ubuntu 7.0.0-43.43-generic 7.0.14"
        && platformMatches(false) ? frame : QByteArray{};
}

std::optional<UmcTimingSnapshot> readHostRenoirUmcTimingSnapshot(QByteArray* refusal)
{
    const auto reject = [&](const char* reason) -> std::optional<UmcTimingSnapshot> {
        if (refusal)
            *refusal = reason;
        return std::nullopt;
    };
    if (!platformMatches(true))
        return reject("platform_mismatch");
    const auto data = readTrustedFrame(QString::fromLatin1(runDirectory), snapshotOwner, true, refusal);
    if (data.isEmpty()) {
        const auto availability = readHostRenoirUmcAvailability();
        if (refusal && !availability.isEmpty())
            *refusal = availability.value(QStringLiteral("reason")).toString().toLatin1();
        return std::nullopt;
    }
    const auto bootId = umcBootId();
    const auto lines = data.split('\n');
    if (lines.size() > 1 && lines[1].startsWith("boot-id ") && lines[1] != "boot-id " + bootId)
        return reject("boot_id_mismatch");
    auto snapshot = parseUmcTimingSnapshot(data, bootId);
    if (!snapshot)
        return reject("malformed_snapshot");
    if (!snapshot->renoir)
        return reject("snapshot_kernel_profile_mismatch");
    if (lines[2] != renoirDkmsProfile) {
        const auto signature = sysfsInput::readFile(QStringLiteral("/proc/version_signature")).data.trimmed();
        if (!((lines[2] == renoirProfile43 && signature == "Ubuntu 7.0.0-43.43-generic 7.0.14")
            || (lines[2] == renoirProfile44 && signature == "Ubuntu 7.0.0-44.44-generic 7.0.14"))) {
            return reject("snapshot_kernel_profile_mismatch");
        }
    }
    if (refusal)
        refusal->clear();
    return snapshot;
}

QJsonObject readRenoirUmcAvailability(const QString& run, uid_t owner, const QByteArray& bootId,
                                     const QString& kernelRelease)
{
    const auto data = readTrustedFrame(run, owner, true, nullptr, false, "renoir-status-v1.json");
    const auto value = QJsonDocument::fromJson(data).object();
    const QStringList reasons{QStringLiteral("kernel_headers_missing"), QStringLiteral("dkms_build_failed"),
        QStringLiteral("dkms_build_skipped"), QStringLiteral("dkms_unavailable"),
        QStringLiteral("dkms_autoinstall_disabled"), QStringLiteral("dkms_module_missing"),
        QStringLiteral("hardware_not_applicable"), QStringLiteral("collector_failed"),
        QStringLiteral("module_ready"), QStringLiteral("ready")};
    if (QUuid::fromString(QString::fromLatin1(bootId)).isNull()
        || value.value(QStringLiteral("schema_version")).toInt() != 1
        || value.value(QStringLiteral("boot_id")).toString().toLatin1() != bootId
        || value.value(QStringLiteral("kernel_release")).toString() != kernelRelease
        || !reasons.contains(value.value(QStringLiteral("reason")).toString()))
        return {};
    return value;
}

QJsonObject readHostRenoirUmcAvailability()
{
    if (!platformMatches(true))
        return {};
    return readRenoirUmcAvailability(QString::fromLatin1(runDirectory), snapshotOwner,
                                    umcBootId(), QSysInfo::kernelVersion());
}

QString renoirUmcAvailabilityDescription(const QJsonObject& availability)
{
    const auto tr = [](const char* text) { return QCoreApplication::translate("UmcTimingSnapshot", text); };
    const auto reason = availability.value(QStringLiteral("reason")).toString();
    const auto kernel = availability.value(QStringLiteral("kernel_release")).toString();
    if (reason == QStringLiteral("kernel_headers_missing")) {
        const auto package = availability.value(QStringLiteral("headers_package")).toString();
        return tr(QT_TRANSLATE_NOOP("UmcTimingSnapshot", "Memory timings are unavailable: headers for %1 are missing. Install %2, then rebuild the Renoir UMC module and restart its snapshot service."))
            .arg(kernel, package.isEmpty() ? tr(QT_TRANSLATE_NOOP("UmcTimingSnapshot", "the matching kernel headers")) : package);
    }
    if (reason == QStringLiteral("dkms_build_failed"))
        return tr(QT_TRANSLATE_NOOP("UmcTimingSnapshot", "Memory timings are unavailable: DKMS failed to build the Renoir UMC module for %1. See the DKMS build log.")).arg(kernel);
    if (reason == QStringLiteral("dkms_unavailable"))
        return tr(QT_TRANSLATE_NOOP("UmcTimingSnapshot", "Memory timings are unavailable: DKMS is not installed."));
    if (reason == QStringLiteral("dkms_autoinstall_disabled"))
        return tr(QT_TRANSLATE_NOOP("UmcTimingSnapshot", "Memory timings are unavailable: automatic DKMS installation is disabled."));
    if (reason == QStringLiteral("dkms_module_missing") || reason == QStringLiteral("dkms_build_skipped"))
        return tr(QT_TRANSLATE_NOOP("UmcTimingSnapshot", "Memory timings are unavailable: the Renoir UMC module is not installed for %1.")).arg(kernel);
    if (reason == QStringLiteral("hardware_not_applicable"))
        return tr(QT_TRANSLATE_NOOP("UmcTimingSnapshot", "This Renoir UMC reader does not apply to this hardware."));
    if (reason == QStringLiteral("collector_failed"))
        return tr(QT_TRANSLATE_NOOP("UmcTimingSnapshot", "Memory timings are unavailable: the Renoir UMC snapshot failed. See the snapshot service journal."));
    return {};
}

std::optional<UmcTimingSnapshot> readHostPinnacleUmcTimingSnapshot(QByteArray* refusal)
{
    // The source checks the CPU and board profile before entering this route.
    const auto signature = sysfsInput::readFile(QStringLiteral("/proc/version_signature")).data.trimmed();
    if (signature != "Ubuntu 7.0.0-43.43-generic 7.0.14" && signature != "Ubuntu 7.0.0-44.44-generic 7.0.14") {
        *refusal = "kernel_signature_not_qualified";
        return std::nullopt;
    }
    const auto frame = readTrustedFrame(QString::fromLatin1(runDirectory), snapshotOwner, false, refusal, true);
    if (frame.isEmpty())
        return std::nullopt;
    auto result = parseUmcTimingSnapshot(frame, umcBootId());
    if (!result || !result->pinnacle) {
        *refusal = "invalid_snapshot_profile_or_boot";
        return std::nullopt;
    }
    refusal->clear();
    return result;
}

QByteArray legacyUmcSnapshotFrame(const QByteArray& frame)
{
    auto lines = frame.split('\n');
    if (lines.size() > 2 && (isRenoirProfile(lines[2]) || lines[2] == pinnacleProfile)) {
        return {};
    }
    if (lines.first() == legacyHeader) {
        return frame;
    }
    if (lines.size() != 6 || lines.first() != extendedHeader) {
        return {};
    }
    lines[0] = legacyHeader;
    for (const auto index : {3, 4}) {
        auto tokens = lines[index].split(' ');
        if (tokens.size() != extendedWords + 1) {
            return {};
        }
        tokens.resize(legacyWords + 1);
        lines[index] = tokens.join(' ');
    }
    return lines.join('\n');
}

QString UmcTimingSnapshot::diagnostic() const
{
    const auto describe = [](int index, const UmcTimingChannel& channel) {
        const auto text = [](std::optional<int> value, QStringView suffix = u" T") {
            return value ? QString::number(*value).append(suffix) : QStringLiteral("—");
        };
        const auto bankText = [](const std::optional<Ddr4RefreshBanks>& banks) {
            return banks ? QStringLiteral("%1 / %2 T").arg(banks->bank260).arg(banks->bank264)
                         : QStringLiteral("—");
        };
        return QStringLiteral("UMC%1 · CL %2 · tRAS %3 · tRCDRD %4 · tRCDWR %5 · tRP %6 · tRC %7 · tRFC %8")
            .arg(index).arg(text(channel.cl), text(channel.tras), text(channel.trcdrd), text(channel.trcdwr),
                text(channel.trp), text(channel.trc), bankText(channel.trfcBanks))
            + QStringLiteral(" · RFC2 %1 · RFC4 %2 · Cmd %3 · GDM %4 · ratio code %5 · [%6]")
                .arg(bankText(channel.trfc2Banks), bankText(channel.trfc4Banks), text(channel.commandRate),
                     channel.gearDown ? QString::number(*channel.gearDown) : QStringLiteral("—"),
                     text(channel.ratioCode, {}), QString::fromLatin1(channel.raw))
            + QStringLiteral(" · tRRDS %1 · tRRDL %2 · tFAW %3 · tWTRS %4 · tWTRL %5 · tCWL %6 · tREFI %7 · tRTP %8")
                .arg(text(channel.trrds), text(channel.trrdl), text(channel.tfaw), text(channel.twtrs),
                     text(channel.twtrl), text(channel.tcwl), text(channel.trefi), text(channel.trtp));
    };
    return describe(0, channels[0]) + QLatin1Char('\n') + describe(1, channels[1]);
}
}
