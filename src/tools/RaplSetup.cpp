#include "tools/RaplSetup.h"

#include <array>
#include <cerrno>
#include <charconv>
#include <fcntl.h>
#include <limits>
#include <string_view>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace lhm::rapl::setup {
namespace {
constexpr char socketUnit[] = "lhm-rapl-helper.socket";
constexpr char serviceUnit[] = "lhm-rapl-helper.service";
constexpr char socketDropin[] = "lhm-rapl-helper.socket.d";
constexpr char serviceDropin[] = "lhm-rapl-helper.service.d";
constexpr char conf[] = "10-authorized-uid.conf";
constexpr std::string_view helperCommand = "ExecStart=/usr/libexec/linux-hw-monitor/lhm-rapl-helper --system --allow-uid ";

class Fd {
public:
    explicit Fd(int descriptor) : value(descriptor) {}
    ~Fd() { if (value >= 0) { ::close(value); } }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    const int value;
};

bool trusted(int fd, uid_t owner, mode_t type)
{
    struct stat info{};
    return fd >= 0 && ::fstat(fd, &info) == 0 && (info.st_mode & S_IFMT) == type
        && info.st_uid == owner && (info.st_mode & (S_IWGRP | S_IWOTH)) == 0;
}

Fd directory(int parent, const char* name, uid_t owner)
{
    const int fd = ::openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd >= 0 && !trusted(fd, owner, S_IFDIR)) {
        ::close(fd);
        errno = EPERM;
        return Fd{-1};
    }
    return Fd{fd};
}

bool packagedFile(int dir, const char* name, uid_t owner, bool program = false)
{
    struct stat info{};
    return ::fstatat(dir, name, &info, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(info.st_mode)
        && info.st_uid == owner && (info.st_mode & (S_IWGRP | S_IWOTH | S_ISUID | S_ISGID)) == 0
        && (!program || (info.st_mode & S_IXUSR) != 0);
}

struct Binding {
    bool valid;
    std::optional<uid_t> uid = std::nullopt;
};

Binding readBinding(int dir, std::string_view leader, uid_t owner, bool service = false)
{
    const Fd file{::openat(dir, conf, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC)};
    if (file.value < 0) {
        return {errno == ENOENT};
    }
    if (!trusted(file.value, owner, S_IFREG)) {
        return {false};
    }
    std::array<char, 512> buffer{};
    const auto size = ::read(file.value, buffer.data(), buffer.size());
    if (size <= 0 || static_cast<std::size_t>(size) >= buffer.size()) {
        return {false};
    }
    auto line = std::string_view(buffer.data(), static_cast<std::size_t>(size));
    if (!line.starts_with(leader) || !line.ends_with('\n')) {
        return {false};
    }
    line.remove_prefix(leader.size());
    line.remove_suffix(1);
    constexpr std::string_view includeCores = " --include-cores";
    if (service && line.ends_with(includeCores)) {
        line.remove_suffix(includeCores.size());
    }
    const auto uid = parseUid(std::string(line));
    return {uid.has_value(), uid};
}

bool writeBinding(int dir, const std::string& value)
{
    // The temporary file and destination are both in the already opened
    // administrator-owned directory. Linking publishes the complete file
    // atomically, and never replaces an existing administrator binding.
    const auto base = "/proc/self/fd/" + std::to_string(dir) + '/';
    auto temporary = base + ".lhm-rapl-XXXXXX";
    const Fd file{::mkostemp(temporary.data(), O_CLOEXEC)};
    if (file.value < 0) {
        return false;
    }
    const auto name = temporary.c_str() + base.size();
    const bool published = ::write(file.value, value.data(), value.size()) == static_cast<ssize_t>(value.size())
        && ::fchmod(file.value, 0644) == 0 && ::fsync(file.value) == 0
        && ::linkat(dir, name, dir, conf, 0) == 0;
    const bool removed = ::unlinkat(dir, name, 0) == 0;
    return published && removed && ::fsync(dir) == 0;
}

enum class Socket { Absent, Owned, OtherUser, Invalid };

Socket socketState(int run, uid_t administrator, uid_t caller)
{
    const auto dir = directory(run, "lhm-rapl", administrator);
    if (dir.value < 0) {
        return errno == ENOENT ? Socket::Absent : Socket::Invalid;
    }
    struct stat info{};
    if (::fstatat(dir.value, "rapl.sock", &info, AT_SYMLINK_NOFOLLOW) != 0) {
        return errno == ENOENT ? Socket::Absent : Socket::Invalid;
    }
    if (!S_ISSOCK(info.st_mode)) {
        return Socket::Invalid;
    }
    if (info.st_uid != caller) {
        return Socket::OtherUser;
    }
    return (info.st_mode & 07777) == 0600 ? Socket::Owned : Socket::Invalid;
}

std::optional<std::string_view> property(std::string_view text, std::string_view key)
{
    while (!text.empty()) {
        const auto end = text.find('\n');
        const auto line = text.substr(0, end);
        if (line.starts_with(key)) {
            return line.substr(key.size());
        }
        if (end == text.npos) {
            break;
        }
        text.remove_prefix(end + 1);
    }
    return std::nullopt;
}

bool standardUnit(const std::string& properties, std::string_view name, std::string_view dropin)
{
    const auto fragment = property(properties, "FragmentPath=");
    const auto dropins = property(properties, "DropInPaths=");
    const auto prefix = std::string("/lib/systemd/system/") + std::string(name);
    const auto managedDropin = std::string("/etc/systemd/system/") + std::string(dropin) + '/' + conf;
    return fragment && (*fragment == "/usr" + prefix || *fragment == prefix)
        && dropins && (dropins->empty() || *dropins == managedDropin);
}
}

std::optional<uid_t> parseUid(const std::string& text)
{
    uid_t uid{};
    const auto end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, uid);
    return result.ec == std::errc{} && result.ptr == end && uid != 0 && uid != std::numeric_limits<uid_t>::max()
        ? std::optional{uid} : std::nullopt;
}

Result configure(const std::string& root, uid_t caller, uid_t administrator, const Manager& manager)
{
    if (caller == 0 || caller == std::numeric_limits<uid_t>::max()) {
        return Result::InvalidCaller;
    }
    const auto top = directory(AT_FDCWD, root.c_str(), administrator);
    const auto run = directory(top.value, "run", administrator);
    if (top.value < 0 || run.value < 0) {
        return Result::ConfigurationFailed;
    }
    const Fd lock{::openat(run.value, "lhm-rapl-setup.lock",
                           O_RDONLY | O_CREAT | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC, 0600)};
    if (!trusted(lock.value, administrator, S_IFREG)) {
        return Result::ConfigurationFailed;
    }
    if (::flock(lock.value, LOCK_EX | LOCK_NB) != 0) {
        return errno == EWOULDBLOCK ? Result::Busy : Result::ConfigurationFailed;
    }

    const auto etc = directory(top.value, "etc", administrator);
    const auto systemd = etc.value >= 0 ? directory(etc.value, "systemd", administrator) : Fd{-1};
    const auto settings = systemd.value >= 0 ? directory(systemd.value, "system", administrator) : Fd{-1};
    if (settings.value < 0) {
        return Result::ConfigurationFailed;
    }
    constexpr char socketWants[] = "sockets.target.wants";
    const auto existingWants = directory(settings.value, socketWants, administrator);
    if (existingWants.value < 0 && errno != ENOENT) {
        return Result::CustomConfiguration;
    }
    constexpr std::string_view socketLeader = "[Socket]\nSocketUser=";
    const auto serviceLeader = "[Service]\nExecStart=\n" + std::string(helperCommand);
    const auto existing = [&](const char* name, std::string_view leader, bool service) {
        const auto dir = directory(settings.value, name, administrator);
        return dir.value >= 0 ? readBinding(dir.value, leader, administrator, service) : Binding{errno == ENOENT};
    };
    const auto socketConfig = existing(socketDropin, socketLeader, false);
    const auto serviceConfig = existing(serviceDropin, serviceLeader, true);
    const auto socket = socketState(run.value, administrator, caller);
    for (const auto& binding : {socketConfig, serviceConfig}) {
        if (binding.uid && binding.uid != caller) {
            return Result::OtherUser;
        }
    }
    if (socket == Socket::OtherUser) {
        return Result::OtherUser;
    }
    if (!socketConfig.valid || !serviceConfig.valid || socket == Socket::Invalid) {
        return Result::CustomConfiguration;
    }

    const auto usr = directory(top.value, "usr", administrator);
    const auto lib = usr.value >= 0 ? directory(usr.value, "lib", administrator) : Fd{-1};
    const auto libexec = usr.value >= 0 ? directory(usr.value, "libexec", administrator) : Fd{-1};
    const auto programs = libexec.value >= 0 ? directory(libexec.value, "linux-hw-monitor", administrator) : Fd{-1};
    const auto vendorSystemd = lib.value >= 0 ? directory(lib.value, "systemd", administrator) : Fd{-1};
    const auto units = vendorSystemd.value >= 0 ? directory(vendorSystemd.value, "system", administrator) : Fd{-1};
    if (programs.value < 0 || units.value < 0 || !packagedFile(programs.value, "lhm-rapl-helper", administrator, true)
        || !packagedFile(units.value, socketUnit, administrator) || !packagedFile(units.value, serviceUnit, administrator)) {
        return Result::PackageRequired;
    }
    if (!manager(Systemd::Reload)) {
        return Result::ActivationFailed;
    }
    const auto loadedSocket = manager(Systemd::InspectSocket);
    const auto loadedService = manager(Systemd::InspectService);
    if (!loadedSocket || !loadedService) {
        return Result::ActivationFailed;
    }
    if (!standardUnit(*loadedSocket, socketUnit, socketDropin) || !standardUnit(*loadedService, serviceUnit, serviceDropin)) {
        return Result::CustomConfiguration;
    }

    const auto ensureBinding = [&](const char* name, std::string_view leader, const Binding& binding) {
        if (binding.uid) {
            return true;
        }
        if (::mkdirat(settings.value, name, 0755) != 0 && errno != EEXIST) {
            return false;
        }
        const auto dir = directory(settings.value, name, administrator);
        return dir.value >= 0 && ::fsync(settings.value) == 0
            && writeBinding(dir.value, std::string(leader) + std::to_string(caller) + '\n');
    };
    if (!ensureBinding(socketDropin, socketLeader, socketConfig)
        || !ensureBinding(serviceDropin, serviceLeader, serviceConfig)) {
        return Result::ConfigurationFailed;
    }
    if ((!socketConfig.uid || !serviceConfig.uid) && !manager(Systemd::Reload)) {
        return Result::ActivationFailed;
    }
    if (!manager(Systemd::EnableSocket)) {
        return Result::ActivationFailed;
    }
    const auto wants = directory(settings.value, socketWants, administrator);
    std::array<char, 256> target{};
    const auto length = wants.value >= 0 ? ::readlinkat(wants.value, socketUnit, target.data(), target.size()) : -1;
    const auto link = length > 0 ? std::string_view(target.data(), static_cast<std::size_t>(length)) : std::string_view{};
    if ((link != "/usr/lib/systemd/system/lhm-rapl-helper.socket" && link != "/lib/systemd/system/lhm-rapl-helper.socket")
        || ::fsync(wants.value) != 0 || ::fsync(settings.value) != 0 || !manager(Systemd::StartSocket)
        || socketState(run.value, administrator, caller) != Socket::Owned) {
        return Result::ActivationFailed;
    }
    return Result::Ready;
}
}
