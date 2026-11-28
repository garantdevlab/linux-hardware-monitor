#include "sensors/CpuPlatformNative.h"

#if defined(__linux__)
#include <cerrno>
#include <memory>
#include <sched.h>
#include <utility>

#if defined(__x86_64__) || defined(__i386__)
#include <asm/prctl.h>
#include <cpuid.h>
#include <sys/syscall.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#if defined(SYS_arch_prctl) && defined(ARCH_GET_CPUID)
#define LHM_NATIVE_CPUID
#endif
#endif
#endif

namespace lhm {
namespace {
#if defined(__linux__)
constexpr int maxCpuCount = 65'536;

struct FreeCpuMask {
    void operator()(cpu_set_t* mask) const noexcept { CPU_FREE(mask); }
};
using CpuMask = std::unique_ptr<cpu_set_t, FreeCpuMask>;

struct Affinity {
    std::size_t capacity = 0;
    std::size_t bytes = 0;
    CpuMask mask;
};

bool readAffinity(const CpuMask& mask, std::size_t bytes)
{
    CPU_ZERO_S(bytes, mask.get());
    return sched_getaffinity(0, bytes, mask.get()) == 0;
}

Affinity captureAffinity()
{
    for (std::size_t capacity = CPU_SETSIZE; capacity <= maxCpuCount; capacity *= 2) {
        const auto bytes = CPU_ALLOC_SIZE(capacity);
        CpuMask mask(CPU_ALLOC(capacity));
        if (!mask) {
            break;
        }
        if (readAffinity(mask, bytes)) {
            if (CPU_COUNT_S(bytes, mask.get()) > 0) {
                return {capacity, bytes, std::move(mask)};
            }
            break;
        }
        if (errno != EINVAL) {
            break;
        }
    }
    return {};
}
#endif

#if defined(LHM_NATIVE_CPUID)
constexpr unsigned hypervisorLeaf = 0x40000000;
constexpr unsigned nativeModelLeaf = 0x1a;

struct CpuidRegisters {
    unsigned eax;
    unsigned ebx;
    unsigned ecx;
    unsigned edx;
};

CpuidRegisters cpuid(unsigned leaf)
{
    CpuidRegisters result;
    __cpuid_count(leaf, 0, result.eax, result.ebx, result.ecx, result.edx);
    return result;
}

bool cpuidEnabled()
{
    // Linux reports the current thread's setting as the syscall return value.
    return syscall(SYS_arch_prctl, ARCH_GET_CPUID, 0UL) == 1;
}

QString vendorString(unsigned first, unsigned second, unsigned third)
{
    const unsigned words[] = {first, second, third};
    auto size = static_cast<qsizetype>(sizeof(words));
    const auto* bytes = reinterpret_cast<const char*>(words); // x86 CPUID packs ASCII low byte first.
    while (size > 0 && bytes[size - 1] == '\0') {
        --size;
    }
    for (qsizetype i = 0; i < size; ++i) {
        if (bytes[i] < ' ' || bytes[i] > '~') {
            return {};
        }
    }
    return QString::fromLatin1(bytes, size);
}

CpuCpuidData readPinnedCpuid()
{
#if defined(__i386__)
    // On 32-bit x86 this also checks whether the EFLAGS ID bit is writable.
    if (__get_cpuid_max(0, nullptr) == 0) {
        return {};
    }
#endif
    const auto limits = cpuid(0);
    CpuCpuidData result;
    result.vendorId = vendorString(limits.ebx, limits.edx, limits.ecx);
    if (limits.eax < 1 || limits.eax >= hypervisorLeaf) {
        return result;
    }

    const auto version = cpuid(1);
    if (version.eax != 0) {
        result.signature = version.eax;
    }
    result.hypervisor = (version.ecx & (1u << 31)) != 0;
    if (*result.hypervisor) {
        const auto hypervisor = cpuid(hypervisorLeaf);
        const auto vendor = vendorString(hypervisor.ebx, hypervisor.ecx, hypervisor.edx);
        // Legacy KVM reports EAX=0 with the KVM signature on this leaf.
        if ((hypervisor.eax >= hypervisorLeaf && hypervisor.eax < 0x80000000u)
            || (hypervisor.eax == 0 && vendor == u"KVMKVMKVM")) {
            result.hypervisorVendor = vendor;
        }
    }

    // Intel SDM Vol. 1, Table 21-61. The leaf also exists on some non-hybrid packages.
    if (result.vendorId == u"GenuineIntel" && limits.eax >= nativeModelLeaf) {
        const auto nativeModel = cpuid(nativeModelLeaf).eax;
        if (nativeModel != 0) {
            result.nativeCoreType = static_cast<quint8>(nativeModel >> 24);
        }
    }
    return result;
}

bool matchesAffinity(const Affinity& original, const CpuMask& scratch)
{
    return readAffinity(scratch, original.bytes)
        && CPU_EQUAL_S(original.bytes, scratch.get(), original.mask.get());
}

bool pinnedTo(int cpu, std::size_t bytes, const CpuMask& scratch)
{
    return readAffinity(scratch, bytes) && CPU_COUNT_S(bytes, scratch.get()) == 1
        && CPU_ISSET_S(static_cast<std::size_t>(cpu), bytes, scratch.get()) && sched_getcpu() == cpu;
}

QMap<int, CpuCpuidData> queryAllowedCpus(const QList<int>& cpus, const Affinity& allowed)
{
    CpuMask scratch(CPU_ALLOC(allowed.capacity));
    if (!scratch || !matchesAffinity(allowed, scratch) || !cpuidEnabled()) {
        return {};
    }

    const auto bytes = allowed.bytes;
    QMap<int, CpuCpuidData> result;
    for (const int cpu : cpus) {
        if (cpu < 0 || result.contains(cpu)) {
            continue;
        }
        const auto index = static_cast<std::size_t>(cpu);
        if (!CPU_ISSET_S(index, bytes, allowed.mask.get())) {
            continue;
        }

        CPU_ZERO_S(bytes, scratch.get());
        CPU_SET_S(index, bytes, scratch.get());
        if (sched_setaffinity(0, bytes, scratch.get()) != 0 || !pinnedTo(cpu, bytes, scratch)) {
            return {};
        }
        auto data = readPinnedCpuid();
        if (!pinnedTo(cpu, bytes, scratch) || sched_setaffinity(0, bytes, allowed.mask.get()) != 0
            || !matchesAffinity(allowed, scratch)) {
            return {};
        }
        result.insert(cpu, std::move(data));
    }
    return result;
}
#endif
}

CpuField<QList<int>> readCpuPlatformAffinity()
{
#if defined(__linux__)
    const auto affinity = captureAffinity();
    if (affinity.mask) {
        QList<int> cpus;
        cpus.reserve(CPU_COUNT_S(affinity.bytes, affinity.mask.get()));
        for (std::size_t cpu = 0; cpu < affinity.capacity; ++cpu) {
            if (CPU_ISSET_S(cpu, affinity.bytes, affinity.mask.get())) {
                cpus.append(static_cast<int>(cpu));
            }
        }
        return {std::move(cpus), CpuFieldOrigin::Affinity};
    }
#endif
    return {};
}

QMap<int, CpuCpuidData> readCpuPlatformCpuid(const QList<int>& cpus)
{
#if defined(LHM_NATIVE_CPUID)
    if (cpus.isEmpty() || cpus.size() > maxCpuCount || !cpuidEnabled()) {
        return {};
    }
    const auto allowed = captureAffinity();
    if (!allowed.mask) {
        return {};
    }
    QMap<int, CpuCpuidData> result;
    try {
        // The worker inherits the caller's mask. Only the worker is pinned, and it
        // exits even if the kernel no longer permits restoring the inherited mask.
        std::thread worker([&] { result = queryAllowedCpus(cpus, allowed); });
        worker.join();
    } catch (const std::system_error&) {
        return {};
    }
    const CpuMask scratch(CPU_ALLOC(allowed.capacity));
    if (scratch && matchesAffinity(allowed, scratch)) {
        return result;
    }
#else
    Q_UNUSED(cpus);
#endif
    return {};
}
}
