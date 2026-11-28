#include "sensors/RaplDiscovery.h"
#include "sensors/RaplPerf.h"

#include <QFile>
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <limits>
#include <linux/capability.h>
#include <optional>
#include <string_view>
#include <time.h>
#include <unistd.h>
#include <utility>

namespace {
namespace rapl = lhm::rapl;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr int usageError = 2;
constexpr int accessDenied = 3;
constexpr int noPackage = 4;
constexpr int captureError = 5;
constexpr int credentialsError = 6;
constexpr int timedOut = 124;
constexpr int sampleCount = 5;
constexpr quint64 perfmon = quint64{1} << CAP_PERFMON;
volatile std::sig_atomic_t stopping = 0;

void requestStop(int)
{
    stopping = 1;
}

void enforceDeadline(int)
{
    ::_exit(timedOut);
}

QByteArray statusField(const QList<QByteArray>& lines, const QByteArray& key)
{
    const auto prefix = key + ':';
    for (const auto& line : lines) {
        if (line.startsWith(prefix)) {
            return line.sliced(prefix.size()).trimmed();
        }
    }
    return {};
}

bool reportCredentials()
{
    const auto uid = ::getuid();
    const auto euid = ::geteuid();
    std::cout << "UID=" << uid << " EUID=" << euid << '\n';
    QFile status(QStringLiteral("/proc/self/status"));
    if (!status.open(QIODevice::ReadOnly)) {
        return false;
    }
    const auto lines = status.readAll().split('\n');
    const auto noNewPrivs = statusField(lines, "NoNewPrivs");
    std::cout << "NoNewPrivs=" << noNewPrivs.constData() << '\n';

    const std::array names{"CapEff", "CapPrm", "CapAmb", "CapBnd", "CapInh"};
    std::array<quint64, names.size()> masks{};
    bool valid = noNewPrivs == "0" || noNewPrivs == "1";
    for (std::size_t index = 0; index < names.size(); ++index) {
        const auto field = statusField(lines, names[index]);
        bool parsed = false;
        masks[index] = field.toULongLong(&parsed, 16);
        valid = valid && parsed && field.size() == 16;
        std::cout << names[index] << '=' << field.constData() << '\n';
    }
    std::array<char, 64> ns{};
    const auto length = ::readlink("/proc/self/ns/user", ns.data(), ns.size() - 1);
    const std::string_view userNamespace(ns.data());
    if (length <= 7 || !userNamespace.starts_with("user:[") || !userNamespace.ends_with(']')
        || !std::ranges::all_of(userNamespace.substr(6, userNamespace.size() - 7),
                                [](char character) { return character >= '0' && character <= '9'; })) {
        valid = false;
    }
    const auto [effective, permitted, ambient, bounding, inheritable] = masks;
    std::cout << "user_namespace=" << userNamespace << '\n'
              << "cap_perfmon_effective=" << ((effective & perfmon) != 0) << std::endl;

    // A normal user may have a broad bounding set. A capability-bearing run
    // must match the isolated launch profile before it can open any event.
    const bool ordinary = effective == 0 && permitted == 0 && ambient == 0 && inheritable == 0;
    const auto* expectedNamespace = std::getenv("LHM_RAPL_EXPECTED_USER_NS");
    const bool isolated = noNewPrivs == "1" && effective == perfmon && permitted == perfmon
                       && ambient == perfmon && bounding == perfmon && inheritable == perfmon
                       && expectedNamespace && userNamespace == expectedNamespace;
    return valid && uid != 0 && euid == uid && (ordinary || isolated) && std::cout.good();
}

struct Package {
    rapl::Topology topology;
    rapl::PerfEvent event;

    friend bool operator==(const Package&, const Package&) = default;
};

std::optional<Package> discoverPackage(bool* metadataDenied = nullptr)
{
    const auto sys = QStringLiteral("/sys");
    auto topology = rapl::discoverTopology(sys, QStringLiteral("/proc"));
    const auto events = rapl::Perf::discover(sys, topology, metadataDenied, rapl::Perf::DiscoveryScope::PackageOnly);
    if (topology.packages.size() != 1 || events.size() != 1) {
        return std::nullopt;
    }
    return Package{std::move(topology), events.front()};
}

int stopStatus(Clock::time_point deadline)
{
    if (stopping) {
        std::cout << "status=terminated signal=SIGTERM" << std::endl;
        return 128 + SIGTERM;
    }
    if (Clock::now() >= deadline) {
        std::cout << "status=timeout" << std::endl;
        return timedOut;
    }
    return 0;
}

int waitUntil(Clock::time_point next)
{
    while (!stopping) {
        const auto remaining = next - Clock::now();
        if (remaining <= Clock::duration::zero()) {
            break;
        }
        const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(remaining);
        const auto nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(remaining - seconds);
        const timespec timeout{static_cast<time_t>(seconds.count()), static_cast<long>(nanos.count())};
        if (::nanosleep(&timeout, nullptr) != 0 && errno != EINTR) {
            return errno;
        }
    }
    return 0;
}

int measure(const Package& package, Clock::time_point deadline)
{
    struct Sample {
        rapl::Counter counter;
        Clock::time_point time;
    };
    const auto& event = package.event;
    rapl::Perf perf;
    std::optional<Sample> previous;
    int validWindows = 0;
    for (int index = 0; index < sampleCount; ++index) {
        if (previous) {
            if (const auto error = waitUntil(std::min(previous->time + 2s, deadline))) {
                std::cout << "status=wait_error errno=" << error << std::endl;
                return captureError;
            }
        }
        if (const auto code = stopStatus(deadline)) {
            return code;
        }
        if (discoverPackage() != package) {
            std::cout << "status=topology_changed sample=" << index << std::endl;
            return captureError;
        }
        if (const auto code = stopStatus(deadline)) {
            return code;
        }
        const Sample sample{perf.read(event, rapl::Perf::InterruptPolicy::Return), Clock::now()};
        if (const auto code = stopStatus(deadline)) {
            return code;
        }
        const auto& counter = sample.counter;
        if (counter.access != rapl::Access::Available) {
            const bool denied = counter.access == rapl::Access::Denied;
            std::cout << "status=" << (denied ? "access_denied" : "counter_unavailable")
                      << " errno=" << counter.errorNumber << " sample=" << index << std::endl;
            return denied ? accessDenied : captureError;
        }
        if (discoverPackage() != package) {
            std::cout << "status=topology_changed sample=" << index << std::endl;
            return captureError;
        }
        if (const auto code = stopStatus(deadline)) {
            return code;
        }

        std::cout << "sample=" << index << " count=" << counter.value
                  << " time_enabled_ns=" << counter.enabledNs << " time_running_ns=" << counter.runningNs
                  << " monotonic_ns=" << std::chrono::duration_cast<std::chrono::nanoseconds>(sample.time.time_since_epoch()).count();
        if (!previous) {
            std::cout << " status=baseline";
        } else if (const auto watts = rapl::perfWatts(previous->counter, counter, event.joulesPerCount,
                                                    sample.time - previous->time)) {
            ++validWindows;
            std::cout << " status=ok watts=" << std::setprecision(12) << *watts;
        } else {
            std::cout << " status=discarded reason=invalid_delta";
        }
        std::cout << std::endl;
        if (const auto code = stopStatus(deadline)) {
            return code;
        }
        if (!std::cout) {
            return captureError;
        }
        previous = sample;
    }
    const bool complete = validWindows == sampleCount - 1;
    std::cout << "status=" << (complete ? "complete" : "incomplete")
              << " valid_windows=" << validWindows << std::endl;
    if (const auto code = stopStatus(deadline)) {
        return code;
    }
    return complete && std::cout.good() ? 0 : captureError;
}
}

int main(int argc, char* argv[])
{
    if (argc != 2 || std::string_view(argv[1]) != "--package-only") {
        std::cerr << "Usage: lhm-rapl-probe --package-only\n";
        return usageError;
    }
    const auto deadline = Clock::now() + 12s;
    struct sigaction action{};
    action.sa_handler = requestStop;
    ::sigemptyset(&action.sa_mask);
    if (::sigaction(SIGTERM, &action, nullptr) != 0) {
        std::cout << "status=signal_setup_error errno=" << errno << std::endl;
        return captureError;
    }
    action.sa_handler = enforceDeadline;
    sigset_t signalMask;
    ::sigemptyset(&signalMask);
    ::sigaddset(&signalMask, SIGTERM);
    ::sigaddset(&signalMask, SIGALRM);
    if (::sigaction(SIGALRM, &action, nullptr) != 0 || ::sigprocmask(SIG_UNBLOCK, &signalMask, nullptr) != 0) {
        std::cout << "status=signal_setup_error errno=" << errno << std::endl;
        return captureError;
    }
    // Bound the process even if it stalls inside a read or writing diagnostics.
    ::alarm(13);
    if (!reportCredentials()) {
        std::cout << "status=credentials_rejected" << std::endl;
        return credentialsError;
    }

    bool metadataDenied = false;
    const auto package = discoverPackage(&metadataDenied);
    if (const auto code = stopStatus(deadline)) {
        return code;
    }
    if (!package) {
        std::cout << "status=pmu_unavailable reason="
                  << (metadataDenied ? "metadata_denied" : "no_unique_package") << std::endl;
        return noPackage;
    }
    const auto& event = package->event;
    std::cout << "status=pmu_available pmu=" << event.pmuName().toStdString()
              << " event=energy-pkg package=" << event.domain.package << " cpu=" << event.cpu()
              << " type=" << event.type() << " config=0x" << std::hex << event.config() << std::dec
              << " scale_j_per_count=" << std::setprecision(std::numeric_limits<long double>::max_digits10)
              << event.joulesPerCount << std::endl;
    if (!std::cout) {
        return captureError;
    }
    return measure(*package, deadline);
}
