#include "AmdRdpruProbe.h"

#include <cinttypes>
#include <cstdio>

#if defined(__linux__) && (defined(__x86_64__) || defined(__i386__))
#include <cerrno>
#include <climits>
#include <cpuid.h>
#include <memory>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#endif

namespace lhm::rdpru {
namespace {
constexpr unsigned CpuAuxMask = 0xfff; // Linux TSC_AUX reserves its low 12 bits for the CPU number.
constexpr std::uint64_t MaxPairNs = 100'000;
// A late sequential read can dominate the active time of a mostly idle CPU.
constexpr std::uint64_t MaxBusyPairNs = 2'000;
constexpr std::uint64_t MinCalibrationNs = 100'000;
constexpr std::uint64_t MaxCalibrationNs = 500'000;

enum class CounterProfile { Unsupported, Vermeer, Renoir };

CounterProfile counterProfile(const CpuAccess& access, SweepFailure& refusal) noexcept
{
    refusal = SweepFailure::ProfileNotMatched;
    const auto vendor = access.cpuid(0);
    // CPUID returns "AuthenticAMD" in EBX, EDX, ECX.
    if (vendor.ebx != 0x68747541 || vendor.edx != 0x69746e65 || vendor.ecx != 0x444d4163) {
        return CounterProfile::Unsupported;
    }
    if (vendor.eax < 6) {
        refusal = SweepFailure::CpuCapabilityAbsent;
        return CounterProfile::Unsupported;
    }

    const auto processor = access.cpuid(1);
    const auto baseFamily = (processor.eax >> 8) & 0xf;
    const auto family = baseFamily + ((processor.eax >> 20) & 0xff);
    const auto model = ((processor.eax >> 12) & 0xf0) | ((processor.eax >> 4) & 0xf);
    const auto stepping = processor.eax & 0xf;
    const bool vermeer = family == 0x19 && model == 0x21 && stepping == 0;
    const bool renoir = family == 0x17 && model == 0x60 && stepping == 1;
    if (baseFamily != 0xf || (!vermeer && !renoir) || (processor.ecx & (1u << 31)) != 0) {
        return CounterProfile::Unsupported;
    }

    refusal = SweepFailure::CpuCapabilityAbsent;
    if ((access.cpuid(6).ecx & 1u) == 0 || access.cpuid(0x80000000).eax < 0x80000008) {
        return CounterProfile::Unsupported;
    }
    const auto rdpru = access.cpuid(0x80000008);
    const bool supported = (rdpru.ebx & (1u << 4)) != 0 && (rdpru.edx >> 16) >= 1
        && (access.cpuid(0x80000001).edx & (1u << 27)) != 0 // RDTSCP
        && (access.cpuid(0x80000007).edx & (1u << 8)) != 0; // invariant TSC
    if (!supported) {
        return CounterProfile::Unsupported;
    }
    refusal = SweepFailure::None;
    return vermeer ? CounterProfile::Vermeer : CounterProfile::Renoir;
}

bool validPair(const RawRead& read, int cpu) noexcept
{
    return read.status == InstructionResult::Success
        && static_cast<unsigned>(cpu) <= CpuAuxMask
        && read.auxBefore == read.auxAfter
        && (read.auxBefore & CpuAuxMask) == static_cast<unsigned>(cpu)
        && read.rawAfterNs >= read.rawBeforeNs && read.rawAfterNs - read.rawBeforeNs <= MaxPairNs
        && read.tscAfter > read.tscBefore;
}

std::uint64_t midpoint(std::uint64_t start, std::uint64_t end) noexcept
{
    return start + (end - start) / 2;
}

std::uint64_t measuredReferenceHz(const RawRead& calibration, unsigned originalAux, const Sample& sample) noexcept
{
    if (!validPair(calibration, sample.cpu)
        || calibration.rawAfterNs - calibration.rawBeforeNs > MaxBusyPairNs || calibration.auxBefore != originalAux
        || calibration.mperf <= sample.mperf) {
        return 0;
    }
    const auto rawNs = midpoint(calibration.rawBeforeNs, calibration.rawAfterNs);
    const auto tsc = midpoint(calibration.tscBefore, calibration.tscAfter);
    if (rawNs <= sample.rawNs || tsc <= sample.tsc) {
        return 0;
    }
    const auto elapsedNs = rawNs - sample.rawNs;
    const auto deltaTsc = tsc - sample.tsc;
    // The short interval and 10 GHz ceiling bound the exact integer conversion below.
    if (elapsedNs < MinCalibrationNs || elapsedNs > MaxCalibrationNs || deltaTsc >= 10 * elapsedNs) {
        return 0;
    }
    const auto rate = static_cast<long double>(calibration.mperf - sample.mperf)
        / static_cast<long double>(deltaTsc);
    if (rate < 0.99L || rate > 1.01L) {
        return 0;
    }
    return deltaTsc * 1'000'000'000 / elapsedNs;
}
} // namespace

SweepResult sweep(std::span<const int> cpus, CpuAccess& access)
{
    SweepResult result;
    // Reserve before pinning. All operations between pinning and restoring are nonthrowing.
    result.samples.reserve(cpus.size());
    bool hasCapability = false;
    bool uncertain = false;
    auto refusal = SweepFailure::ProfileNotMatched;
    for (const int cpu : cpus) {
        if (!access.pin(cpu) || access.currentCpu() != cpu) {
            uncertain = true;
            continue;
        }
        const auto profile = counterProfile(access, refusal);
        if (access.currentCpu() != cpu) {
            uncertain = true;
            continue;
        }
        if (profile == CounterProfile::Unsupported) {
            continue;
        }
        hasCapability = true;
        result.counterReadAttempted = true;
        const auto read = access.read();
        if (access.currentCpu() != cpu) {
            uncertain = true;
            continue;
        }
        if (read.status == InstructionResult::Fault) {
            continue;
        }
        if (!validPair(read, cpu)) {
            uncertain = true;
            continue;
        }
        Sample sample{cpu, read.aperf, read.mperf, midpoint(read.rawBeforeNs, read.rawAfterNs),
                      midpoint(read.tscBefore, read.tscAfter), 0};
        // Busy Clock depends on a separately qualified MPERF reference.
        if (profile == CounterProfile::Vermeer && read.rawAfterNs - read.rawBeforeNs <= MaxBusyPairNs) {
            const auto calibration = access.calibrate(sample.rawNs);
            if (access.currentCpu() == cpu) {
                sample.referenceHz = measuredReferenceHz(calibration, read.auxBefore, sample);
            }
        }
        result.samples.push_back(sample);
    }
    if (!access.restore() || cpus.empty()) {
        return {SweepStatus::Error, {}, SweepFailure::ReadError, result.counterReadAttempted};
    }
    if (!result.samples.empty() || (hasCapability && uncertain)) {
        result.status = SweepStatus::Supported;
        result.failure = result.samples.empty() ? SweepFailure::ReadError : SweepFailure::None;
    } else if (!uncertain) {
        result.status = SweepStatus::Unsupported;
        result.failure = hasCapability ? SweepFailure::InstructionFault : refusal;
    }
    return result;
}

#if defined(__linux__) && (defined(__x86_64__) || defined(__i386__))
namespace {
sigjmp_buf instructionRecovery;
volatile sig_atomic_t instructionArmed = 0;

void handleInstructionFault(int signal, siginfo_t* info, void*)
{
    if (instructionArmed && info->si_code > 0) {
        siglongjmp(instructionRecovery, 1);
    }
    _exit(128 + signal);
}
} // namespace

InstructionResult tryInstructions(void (*operation)(void*) noexcept, void* context) noexcept
{
    struct sigaction handler{};
    struct sigaction previousIll{};
    struct sigaction previousSegv{};
    handler.sa_sigaction = handleInstructionFault;
    handler.sa_flags = SA_SIGINFO;
    sigemptyset(&handler.sa_mask);
    sigaddset(&handler.sa_mask, SIGILL);
    sigaddset(&handler.sa_mask, SIGSEGV);
    if (sigaction(SIGILL, &handler, &previousIll) != 0) {
        return InstructionResult::Error;
    }
    if (sigaction(SIGSEGV, &handler, &previousSegv) != 0) {
        sigaction(SIGILL, &previousIll, nullptr);
        return InstructionResult::Error;
    }

    sigset_t previousMask{};
    InstructionResult result = InstructionResult::Error;
    if (sigprocmask(SIG_UNBLOCK, &handler.sa_mask, &previousMask) == 0) {
        if (sigsetjmp(instructionRecovery, 1) == 0) {
            instructionArmed = 1;
            operation(context);
            result = InstructionResult::Success;
        } else {
            result = InstructionResult::Fault;
        }
        instructionArmed = 0;
        if (sigprocmask(SIG_SETMASK, &previousMask, nullptr) != 0) {
            result = InstructionResult::Error;
        }
    }
    const bool restoredSegv = sigaction(SIGSEGV, &previousSegv, nullptr) == 0;
    const bool restoredIll = sigaction(SIGILL, &previousIll, nullptr) == 0;
    return restoredSegv && restoredIll ? result : InstructionResult::Error;
}

namespace {
bool rawTime(std::uint64_t& ns) noexcept
{
    timespec time{};
    if (clock_gettime(CLOCK_MONOTONIC_RAW, &time) != 0) {
        return false;
    }
    ns = static_cast<std::uint64_t>(time.tv_sec) * 1'000'000'000 + static_cast<std::uint64_t>(time.tv_nsec);
    return true;
}

std::uint64_t combine(unsigned low, unsigned high) noexcept
{
    return (static_cast<std::uint64_t>(high) << 32) | low;
}

std::uint64_t rdtscp(unsigned& aux) noexcept
{
    unsigned low, high;
    asm volatile("rdtscp; lfence" : "=a"(low), "=d"(high), "=c"(aux) : : "memory");
    return combine(low, high);
}

std::uint64_t rdpru(unsigned selector) noexcept
{
    unsigned low, high;
    // Encode RDPRU directly for assemblers that predate the mnemonic.
    asm volatile("lfence; .byte 0x0f,0x01,0xfd; lfence" : "=a"(low), "=d"(high) : "c"(selector) : "memory");
    return combine(low, high);
}

void readInstructions(void* context) noexcept
{
    auto& read = *static_cast<RawRead*>(context);
    if (!rawTime(read.rawBeforeNs)) {
        return;
    }
    read.tscBefore = rdtscp(read.auxBefore);
    read.mperf = rdpru(0);
    read.aperf = rdpru(1);
    read.tscAfter = rdtscp(read.auxAfter);
    if (rawTime(read.rawAfterNs)) {
        read.status = InstructionResult::Success;
    }
}

struct FreeCpuSet {
    void operator()(cpu_set_t* mask) const noexcept { CPU_FREE(mask); }
};
using CpuSet = std::unique_ptr<cpu_set_t, FreeCpuSet>;

class NativeAccess final : public CpuAccess {
public:
    bool capture()
    {
        // A cpuset may allow only sparse CPUs above the fixed cpu_set_t range.
        for (; cpuCount <= static_cast<std::size_t>(INT_MAX); cpuCount *= 2) {
            bytes = CPU_ALLOC_SIZE(cpuCount);
            original.reset(CPU_ALLOC(cpuCount));
            if (!original) {
                return false;
            }
            CPU_ZERO_S(bytes, original.get());
            if (sched_getaffinity(0, bytes, original.get()) == 0) {
                scratch.reset(CPU_ALLOC(cpuCount));
                return static_cast<bool>(scratch);
            }
            if (errno != EINVAL) {
                return false;
            }
        }
        return false;
    }

    std::vector<int> allowedCpus() const
    {
        std::vector<int> cpus;
        for (std::size_t cpu = 0; cpu < cpuCount; ++cpu) {
            if (CPU_ISSET_S(cpu, bytes, original.get())) {
                cpus.push_back(static_cast<int>(cpu));
            }
        }
        return cpus;
    }

    bool pin(int cpu) noexcept override
    {
        CPU_ZERO_S(bytes, scratch.get());
        CPU_SET_S(static_cast<std::size_t>(cpu), bytes, scratch.get());
        return sched_setaffinity(0, bytes, scratch.get()) == 0;
    }

    int currentCpu() const noexcept override
    {
        return sched_getcpu();
    }

    CpuidRegisters cpuid(unsigned leaf) const noexcept override
    {
        CpuidRegisters result;
        __cpuid_count(leaf, 0, result.eax, result.ebx, result.ecx, result.edx);
        return result;
    }

    RawRead read() noexcept override
    {
        RawRead sample;
        const auto outcome = tryInstructions(readInstructions, &sample);
        if (outcome != InstructionResult::Success) {
            sample.status = outcome;
        }
        return sample;
    }

    RawRead calibrate(std::uint64_t rawNs) noexcept override
    {
        // Keep this CPU active briefly so its MPERF rate can be compared against TSC.
        // Bound the loop even if the clock stops advancing.
        for (int check = 0; check < 16'384; ++check) {
            std::uint64_t now = 0;
            if (!rawTime(now) || now < rawNs || now - rawNs > MaxCalibrationNs) {
                return {};
            }
            if (now - rawNs >= MinCalibrationNs) {
                return read();
            }
        }
        return {};
    }

    bool restore() noexcept override
    {
        CPU_ZERO_S(bytes, scratch.get());
        if (sched_setaffinity(0, bytes, original.get()) != 0 || sched_getaffinity(0, bytes, scratch.get()) != 0) {
            return false;
        }
        // Hotplug or a concurrent cpuset change can filter the restored mask in the kernel.
        const int restoredCount = CPU_COUNT_S(bytes, scratch.get());
        CPU_AND_S(bytes, scratch.get(), scratch.get(), original.get());
        return restoredCount > 0 && restoredCount == CPU_COUNT_S(bytes, scratch.get());
    }

private:
    std::size_t cpuCount = CPU_SETSIZE;
    std::size_t bytes = 0;
    CpuSet original;
    CpuSet scratch;
};
} // namespace
#endif

SweepResult sweepNative()
{
#if defined(__linux__) && (defined(__x86_64__) || defined(__i386__))
    if (__get_cpuid_max(0, nullptr) == 0) {
        return {SweepStatus::Unsupported, {}, SweepFailure::CpuCapabilityAbsent};
    }
    NativeAccess access;
    if (!access.capture()) {
        return {};
    }
    return sweep(access.allowedCpus(), access);
#else
    return {SweepStatus::Unsupported, {}, SweepFailure::CpuCapabilityAbsent};
#endif
}
} // namespace lhm::rdpru

#ifndef LHM_RDPRU_PROBE_NO_MAIN
int main()
{
    using namespace lhm::rdpru;
    const auto result = sweepNative();
    if (result.failure != SweepFailure::None) {
        const char* reason = "read_error";
        switch (result.failure) {
        case SweepFailure::ProfileNotMatched: reason = "profile_not_matched"; break;
        case SweepFailure::CpuCapabilityAbsent: reason = "cpu_capability_absent"; break;
        case SweepFailure::InstructionFault: reason = "instruction_fault"; break;
        case SweepFailure::ReadError:
        case SweepFailure::None: break;
        }
        return std::printf("RDPRU1 unavailable %s %d\n", reason, result.counterReadAttempted ? 1 : 0) > 0
            && std::fflush(stdout) == 0 ? 0 : 1;
    }
    std::puts("RDPRU1 supported");
    for (const auto& sample : result.samples) {
        std::printf("%d %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 "\n",
                    sample.cpu, sample.aperf, sample.mperf, sample.rawNs, sample.tsc, sample.referenceHz);
    }
    return std::fflush(stdout) == 0 ? 0 : 1;
}
#endif
