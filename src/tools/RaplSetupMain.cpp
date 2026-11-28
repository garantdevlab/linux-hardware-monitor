#include "tools/RaplSetup.h"

#include <array>
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {
using lhm::rapl::setup::Systemd;

std::optional<std::string> systemctl(Systemd action)
{
    constexpr auto program = "/usr/bin/systemctl";
    std::array<const char*, 10> args{program, "--system", "--no-pager", "--no-ask-password"};
    switch (action) {
    case Systemd::Reload:
        args[4] = "daemon-reload";
        break;
    case Systemd::InspectSocket:
    case Systemd::InspectService:
        args[4] = "show";
        args[5] = "--all";
        args[6] = "--property=FragmentPath";
        args[7] = "--property=DropInPaths";
        args[8] = action == Systemd::InspectSocket ? "lhm-rapl-helper.socket" : "lhm-rapl-helper.service";
        break;
    case Systemd::EnableSocket:
        args[4] = "add-wants";
        args[5] = "sockets.target";
        args[6] = "lhm-rapl-helper.socket";
        break;
    case Systemd::StartSocket:
        args[4] = "start";
        args[5] = "lhm-rapl-helper.socket";
        break;
    }
    std::array<char*, args.size()> argv{};
    for (std::size_t i = 0; i < args.size(); ++i) {
        argv[i] = const_cast<char*>(args[i]);
    }
    char path[] = "PATH=/usr/sbin:/usr/bin";
    char locale[] = "LC_ALL=C";
    char* envp[]{path, locale, nullptr};
    int output[2];
    if (::pipe2(output, O_CLOEXEC) != 0) {
        return std::nullopt;
    }
    const pid_t child = ::fork();
    if (child == 0) {
        ::close(output[0]);
        if (::dup2(output[1], STDOUT_FILENO) < 0) {
            ::_exit(1);
        }
        ::close(output[1]);
        ::execve(program, argv.data(), envp);
        ::_exit(1);
    }
    ::close(output[1]);
    std::string result;
    bool valid = child > 0;
    while (valid) {
        std::array<char, 1024> bytes{};
        const auto size = ::read(output[0], bytes.data(), bytes.size());
        if (size == 0) {
            break;
        }
        if (size < 0 && errno == EINTR) {
            continue;
        }
        valid = size > 0 && result.size() + static_cast<std::size_t>(size) <= 8192;
        if (valid) {
            result.append(bytes.data(), static_cast<std::size_t>(size));
        }
    }
    ::close(output[0]);
    if (child < 0) {
        return std::nullopt;
    }
    int status{};
    pid_t waited;
    do {
        waited = ::waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    return valid && waited == child && WIFEXITED(status) && WEXITSTATUS(status) == 0
        ? std::optional{std::move(result)} : std::nullopt;
}
}

int main(int argc, char**)
{
    using namespace lhm::rapl::setup;
    const auto uid = std::getenv("PKEXEC_UID");
    if (argc != 1 || ::getuid() != 0 || ::geteuid() != 0 || !uid) {
        return static_cast<int>(Result::InvalidCaller);
    }
    const auto caller = parseUid(uid);
    if (!caller) {
        return static_cast<int>(Result::InvalidCaller);
    }
    ::umask(0022);
    return static_cast<int>(configure("/", *caller, 0, systemctl));
}
