#pragma once

#include <cstdint>
#include <span>
#include <vector>

namespace lhm::rdpru {
struct CpuidRegisters {
    unsigned eax = 0;
    unsigned ebx = 0;
    unsigned ecx = 0;
    unsigned edx = 0;
};

enum class InstructionResult { Success, Fault, Error };

struct RawRead {
    InstructionResult status = InstructionResult::Error;
    std::uint64_t aperf = 0;
    std::uint64_t mperf = 0;
    std::uint64_t rawBeforeNs = 0;
    std::uint64_t rawAfterNs = 0;
    std::uint64_t tscBefore = 0;
    std::uint64_t tscAfter = 0;
    unsigned auxBefore = 0;
    unsigned auxAfter = 0;
};

class CpuAccess {
public:
    virtual ~CpuAccess() = default;

    virtual bool pin(int cpu) noexcept = 0;
    virtual int currentCpu() const noexcept = 0;
    virtual CpuidRegisters cpuid(unsigned leaf) const noexcept = 0;
    virtual RawRead read() noexcept = 0;
    virtual RawRead calibrate(std::uint64_t rawNs) noexcept = 0;
    virtual bool restore() noexcept = 0;
};

enum class SweepStatus { Supported, Unsupported, Error };
enum class SweepFailure { None, ProfileNotMatched, CpuCapabilityAbsent, InstructionFault, ReadError };

struct Sample {
    int cpu;
    std::uint64_t aperf;
    std::uint64_t mperf;
    std::uint64_t rawNs;
    std::uint64_t tsc;
    std::uint64_t referenceHz;
};

struct SweepResult {
    SweepStatus status = SweepStatus::Error;
    std::vector<Sample> samples;
    SweepFailure failure = SweepFailure::ReadError;
    bool counterReadAttempted = false;
};

SweepResult sweep(std::span<const int> cpus, CpuAccess& access);
SweepResult sweepNative();

#if defined(__linux__) && (defined(__x86_64__) || defined(__i386__))
// For this single-threaded helper. The callback must use only trivial local objects.
InstructionResult tryInstructions(void (*operation)(void*) noexcept, void* context) noexcept;
#endif
} // namespace lhm::rdpru
