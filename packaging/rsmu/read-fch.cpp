#include <array>
#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <fstream>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
using Registers = std::array<std::uint32_t, 4>;
constexpr char frame[] = "/run/lhm-renoir-bclk/frame";
constexpr char suspendCount[] = "/sys/power/suspend_stats/success";

bool readRegisters(Registers& words)
{
    constexpr off_t fchBase = 0xfed80000;
    constexpr std::size_t pageSize = 4096;
    const int fd = open("/dev/mem", O_RDONLY | O_CLOEXEC | O_SYNC);
    if (fd < 0) {
        std::perror("open /dev/mem");
        return false;
    }
    void* const page = mmap(nullptr, pageSize, PROT_READ, MAP_SHARED, fd, fchBase);
    if (page == MAP_FAILED) {
        std::perror("mmap FCH");
        close(fd);
        return false;
    }
    close(fd);

    // Match the four aligned dword reads in the verified Vermeer FCH path.
    const auto* const registers = static_cast<const volatile std::uint32_t*>(page);
    words = {registers[0xe80 / 4], registers[0xeac / 4], registers[0xe10 / 4], registers[0xe08 / 4]};
    munmap(page, pageSize);
    return true;
}

int publish(const Registers& words, std::int64_t timestamp, int resumes)
{
    char staged[] = "/run/lhm-renoir-bclk/frame.XXXXXX";
    const int fd = mkstemp(staged);
    if (fd < 0) {
        std::perror("create FCH snapshot");
        return 1;
    }
    const auto [e80, eac, e10, e08] = words;
    const auto written = dprintf(fd, "LHM-FCH-1 %" PRId64 " %d %08" PRIx32 " %08" PRIx32 " %08" PRIx32 " %08" PRIx32 "\n",
                                 timestamp, resumes, e80, eac, e10, e08);
    const bool ready = written > 0 && fchmod(fd, 0644) == 0;
    const int closed = close(fd);
    if (ready && closed == 0 && rename(staged, frame) == 0) {
        return 0;
    }
    std::perror("publish FCH snapshot");
    unlink(staged);
    return 1;
}
}

int main(int argc, char** argv)
{
    const bool snapshot = argc == 2 && std::strcmp(argv[1], "--publish-renoir") == 0;
    if (argc != 1 && !snapshot) {
        return 2;
    }
    timespec sampled{};
    int resumes = -1;
    if (snapshot && (!(std::ifstream(suspendCount) >> resumes) || clock_gettime(CLOCK_BOOTTIME, &sampled) != 0)) {
        std::fputs("cannot identify the FCH snapshot time\n", stderr);
        return 1;
    }
    Registers words{};
    if (!readRegisters(words)) {
        return 1;
    }
    if (snapshot) {
        int current = -1;
        if (!(std::ifstream(suspendCount) >> current) || current != resumes) {
            return 1;
        }
        return publish(words, sampled.tv_sec * INT64_C(1000000000) + sampled.tv_nsec, resumes);
    }
    const auto [e80, eac, e10, e08] = words;
    return std::printf("%08" PRIx32 " %08" PRIx32 " %08" PRIx32 " %08" PRIx32 "\n",
                       e80, eac, e10, e08) < 0;
}
