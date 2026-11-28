#include "sensors/AtaSmartProtocol.h"
#include "tools/AtaSmartPages.h"

#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fcntl.h>
#include <linux/fs.h>
#include <poll.h>
#include <scsi/sg.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <unistd.h>

namespace {
using namespace lhm::ata;
using namespace std::chrono_literals;
using lhm::ata::pages::Page;
using Clock = std::chrono::steady_clock;

constexpr char blockClass[] = "/sys/class/block";
constexpr char socketDirectory[] = "/run/lhm-ata";
constexpr char socketFilename[] = "smart.sock";
constexpr int connection = STDIN_FILENO;

class Descriptor {
public:
    explicit Descriptor(int value) : fd(value) {}
    ~Descriptor()
    {
        if (fd >= 0) {
            ::close(fd);
        }
    }
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;
    const int fd;
};

template<typename T>
bool socketOption(int option, T& value)
{
    socklen_t size = sizeof(value);
    return ::getsockopt(connection, SOL_SOCKET, option, &value, &size) == 0 && size == sizeof(value);
}

bool authorizedConnection()
{
    int type = 0;
    int listening = 0;
    ucred peer{};
    sockaddr_un address{};
    socklen_t length = sizeof(address);
    constexpr auto pathOffset = offsetof(sockaddr_un, sun_path);
    if (::geteuid() != 0 || !socketOption(SO_TYPE, type) || type != SOCK_SEQPACKET
        || !socketOption(SO_ACCEPTCONN, listening) || listening
        || !socketOption(SO_PEERCRED, peer) || peer.uid == 0 || peer.pid <= 0
        || ::getsockname(connection, reinterpret_cast<sockaddr*>(&address), &length) != 0
        || address.sun_family != AF_UNIX || length != pathOffset + sizeof(systemSocket)
        || std::string_view(address.sun_path, length - pathOffset - 1) != systemSocket) {
        return false;
    }

    const Descriptor directory(::open(socketDirectory, O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    struct stat parent{}, socket{};
    return directory.fd >= 0 && ::fstat(directory.fd, &parent) == 0 && parent.st_uid == 0
        && !(parent.st_mode & (S_IWGRP | S_IWOTH))
        && ::fstatat(directory.fd, socketFilename, &socket, AT_SYMLINK_NOFOLLOW) == 0
        && S_ISSOCK(socket.st_mode) && (socket.st_mode & 07777) == 0600 && socket.st_uid == peer.uid;
}

std::optional<Request> readRequest()
{
    const auto deadline = Clock::now() + 100ms;
    pollfd input{connection, POLLIN, 0};
    for (;;) {
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
        const int ready = ::poll(&input, 1, static_cast<int>(std::max(left, 0ms).count()));
        if (ready == 0) {
            // v1 clients simply connect and read the full snapshot.
            return Request{PollMode::Full, Version::Legacy};
        }
        if (ready < 0 && errno == EINTR && Clock::now() < deadline) {
            continue;
        }
        if (ready <= 0 || !(input.revents & POLLIN)) {
            return std::nullopt;
        }
        std::array<char, maxRequestBytes> buffer{};
        const auto count = ::recv(connection, buffer.data(), buffer.size(), MSG_DONTWAIT | MSG_TRUNC);
        if (count <= 0 || static_cast<std::size_t>(count) > buffer.size()) {
            return std::nullopt;
        }
        return parsePollRequest({buffer.data(), static_cast<std::size_t>(count)});
    }
}

std::string attribute(int directory, const char* name)
{
    const Descriptor file(::openat(directory, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    std::array<char, 64> buffer;
    const auto size = file.fd >= 0 ? ::read(file.fd, buffer.data(), buffer.size()) : -1;
    if (size <= 0 || static_cast<std::size_t>(size) == buffer.size()) {
        return {};
    }
    std::string result(buffer.data(), static_cast<std::size_t>(size));
    if (const auto last = result.find_last_not_of(" \n"); last != std::string::npos) {
        result.resize(last + 1);
        return result;
    }
    return {};
}

template<typename T>
std::optional<T> number(std::string_view value)
{
    if (value.empty()) {
        return std::nullopt;
    }
    const auto end = value.data() + value.size();
    T result = 0;
    const auto parsed = std::from_chars(value.data(), end, result);
    return parsed.ec == std::errc{} && parsed.ptr == end ? std::optional{result} : std::nullopt;
}

bool nativeAta(std::string_view path, std::string_view name)
{
    if (!path.starts_with("/sys/devices/") || !path.ends_with(std::string("/block/") + std::string(name))) {
        return false;
    }
    // Native libata paths contain an ataN port. USB/SAT, virtual disks and partitions are outside this service.
    for (std::size_t port = path.find("/ata"); port != std::string_view::npos; port = path.find("/ata", port + 4)) {
        const auto end = path.find('/', port + 4);
        if (end != std::string_view::npos && number<unsigned>(path.substr(port + 4, end - port - 4))) {
            return true;
        }
    }
    return false;
}

enum class Command { Identify, LogDirectory, StatisticsPages, GeneralStatistics, SmartData };

std::optional<Page> readPage(int fd, Command command, Clock::time_point deadline)
{
    const auto timeLeft = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
    if (timeLeft <= 0ms) {
        return std::nullopt;
    }

    // SAT ATA PASS-THROUGH(16), PIO Data-In, T_DIR=1, BYT_BLOK=1, T_LENGTH=sector count.
    // Every permitted command transfers one 512-byte page from the drive.
    std::array<unsigned char, 16> cdb{0x85, 0x08, 0x0e};
    cdb[6] = 1;
    switch (command) {
    case Command::Identify:
        cdb[14] = 0xec;
        break;
    case Command::LogDirectory:
    case Command::StatisticsPages:
    case Command::GeneralStatistics:
        cdb[1] |= 1; // EXTEND
        cdb[8] = command == Command::LogDirectory ? 0 : 0x04;
        cdb[10] = command == Command::GeneralStatistics ? 1 : 0;
        cdb[14] = 0x2f;
        break;
    case Command::SmartData:
        cdb[4] = 0xd0; // SMART READ DATA
        cdb[10] = 0x4f;
        cdb[12] = 0xc2;
        cdb[14] = 0xb0;
        break;
    }

    Page page{};
    std::array<unsigned char, 64> sense{};
    sg_io_hdr_t io{};
    io.interface_id = 'S';
    io.dxfer_direction = SG_DXFER_FROM_DEV;
    io.cmd_len = static_cast<unsigned char>(cdb.size());
    io.mx_sb_len = static_cast<unsigned char>(sense.size());
    io.dxfer_len = static_cast<unsigned>(page.size());
    io.dxferp = page.data();
    io.cmdp = cdb.data();
    io.sbp = sense.data();
    io.timeout = static_cast<unsigned>(std::min(timeLeft, 1000ms).count());
    if (::ioctl(fd, SG_IO, &io) != 0 || io.status || io.host_status || io.driver_status
        || (io.info & SG_INFO_OK_MASK) != SG_INFO_OK || io.resid) {
        return std::nullopt;
    }
    return page;
}

std::optional<std::uint64_t> diskSequence(int fd)
{
    std::uint64_t result = 0;
    if (::ioctl(fd, BLKGETDISKSEQ, &result) != 0 || result == 0) {
        return std::nullopt;
    }
    return result;
}

PageState readStatistics(int fd, Clock::time_point deadline, Record& record)
{
    const auto directory = readPage(fd, Command::LogDirectory, deadline);
    if (!directory)
        return PageState::LogDirectoryReadFailed;
    if (!pages::hasStatisticsLog(*directory))
        return PageState::LogUnsupported;
    const auto supported = readPage(fd, Command::StatisticsPages, deadline);
    if (!supported)
        return PageState::SupportedPagesReadFailed;
    if (!pages::supportsGeneralStatistics(*supported))
        return PageState::Unsupported;
    const auto data = readPage(fd, Command::GeneralStatistics, deadline);
    if (!data)
        return PageState::ReadFailed;
    if (pages::littleEndian(*data, 0, 2) != 1 || (*data)[2] != 1)
        return PageState::InvalidPage;
    const auto counters = pages::statistics(*data);
    record.readSectors = counters.read;
    record.writtenSectors = counters.written;
    return PageState::Read;
}

std::string pageHex(const Page& page)
{
    constexpr std::string_view digits = "0123456789abcdef";
    std::string text;
    text.reserve(page.size() * 2);
    for (const auto byte : page) {
        text.push_back(digits[byte >> 4]);
        text.push_back(digits[byte & 0xfU]);
    }
    return text;
}

std::optional<Record> collectDevice(const std::filesystem::path& link, int devDirectory,
                                    Request request, Clock::time_point deadline)
{
    const auto name = link.filename().string();
    if (!name.starts_with("sd") || name.size() < 3 || name.size() > 8
        || name.find_first_not_of("abcdefghijklmnopqrstuvwxyz", 2) != std::string::npos) {
        return std::nullopt;
    }

    std::error_code error;
    const auto path = std::filesystem::canonical(link, error);
    if (error || !nativeAta(path.native(), name)) {
        return std::nullopt;
    }
    const Descriptor sys(::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    struct stat partition{};
    if (sys.fd < 0 || ::fstatat(sys.fd, "partition", &partition, AT_SYMLINK_NOFOLLOW) == 0 || errno != ENOENT
        || attribute(sys.fd, "device/vendor") != "ATA") {
        return std::nullopt;
    }

    const auto dev = attribute(sys.fd, "dev");
    const auto separator = dev.find(':');
    if (separator == std::string::npos) {
        return std::nullopt;
    }
    const auto majorId = number<std::uint32_t>(std::string_view(dev).substr(0, separator));
    const auto minorId = number<std::uint32_t>(std::string_view(dev).substr(separator + 1));
    const auto expectedSequence = number<std::uint64_t>(attribute(sys.fd, "diskseq"));
    if (!majorId || !minorId || !expectedSequence || *expectedSequence == 0) {
        return std::nullopt;
    }

    const Descriptor device(::openat(devDirectory, name.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    struct stat node{};
    int sectorBytes = 0;
    if (device.fd < 0 || ::fstat(device.fd, &node) != 0 || !S_ISBLK(node.st_mode)
        || major(node.st_rdev) != *majorId || minor(node.st_rdev) != *minorId
        || diskSequence(device.fd) != expectedSequence
        || ::ioctl(device.fd, BLKSSZGET, &sectorBytes) != 0 || sectorBytes < 512
        || (sectorBytes & (sectorBytes - 1))) {
        return std::nullopt;
    }

    const auto identify = readPage(device.fd, Command::Identify, deadline);
    const auto id = identify ? pages::identity(*identify) : std::nullopt;
    const auto* rule = id ? findRule(id->model, id->revision) : nullptr;
    if (!rule) {
        return std::nullopt;
    }

    Record record{.major = *majorId, .minor = *minorId, .diskSequence = *expectedSequence,
                  .logicalSectorBytes = static_cast<std::uint32_t>(sectorBytes),
                  .model = id->model, .serial = id->serial, .revision = id->revision};
    const bool full = request.mode == PollMode::Full;
    if (full)
        record.statisticsState = rule->deviceStatistics ? readStatistics(device.fd, deadline, record) : PageState::Unsupported;
    const bool diagnostics = request.version == Version::Diagnostics;
    const bool readTemperature = request.version != Version::Legacy && rule->temperatureAttribute;
    const bool readRawWrite = full && rule->rawWriteAttribute;
    const bool readBadBlocks = (request.version == Version::BadBlocks || diagnostics) && rule->badBlockAttribute;
    const bool wantsSmart = readTemperature || readRawWrite || readBadBlocks || diagnostics;
    if (wantsSmart && !pages::smartEnabled(*identify)) {
        record.smartPageState = ((*identify)[164] & 1U) ? PageState::Disabled : PageState::Unsupported;
    } else if (wantsSmart) {
        record.smartPageState = PageState::ReadFailed;
        if (const auto data = readPage(device.fd, Command::SmartData, deadline)) {
            const bool valid = pages::littleEndian(*data, 0, 2) != 0 && pages::validChecksum(*data);
            record.smartPageState = valid ? PageState::Read : PageState::InvalidPage;
            if (valid && diagnostics)
                record.smartPageHex = pageHex(*data);
            if (readTemperature) {
                const auto sampleTime = std::time(nullptr);
                const auto raw = pages::rawAttribute(*data, rule->temperatureAttribute);
                if (sampleTime > 0 && raw && temperatureCelsius(*rule, *raw)) {
                    record.temperatureRaw = raw;
                    record.temperatureSampledSeconds = static_cast<std::uint64_t>(sampleTime);
                }
            }
            if (readRawWrite) {
                record.rawWrite = pages::rawAttribute(*data, rule->rawWriteAttribute);
            }
            if (readBadBlocks) {
                if (const auto raw = pages::rawAttribute(*data, rule->badBlockAttribute)) {
                    record.badBlocks = decodeBadBlocks(*rule, *raw);
                }
            }
        }
    }
    const auto sampled = std::time(nullptr);
    if (sampled <= 0 || diskSequence(device.fd) != expectedSequence
        || number<std::uint64_t>(attribute(sys.fd, "diskseq")) != expectedSequence) {
        return std::nullopt;
    }
    record.sampledSeconds = static_cast<std::uint64_t>(sampled);
    if (record.temperatureSampledSeconds > record.sampledSeconds) {
        record.temperatureRaw.reset();
        record.temperatureSampledSeconds = 0;
    }
    return record;
}

std::vector<Record> collect(Request request)
{
    const Descriptor dev(::open("/dev", O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    std::vector<Record> records;
    if (dev.fd < 0) {
        return records;
    }
    const auto deadline = Clock::now() + 2500ms;
    std::error_code error;
    const std::filesystem::directory_iterator end;
    for (std::filesystem::directory_iterator entry(blockClass, error); !error && entry != end
         && records.size() < maxRecords && Clock::now() < deadline; entry.increment(error)) {
        if (auto record = collectDevice(entry->path(), dev.fd, request, deadline)) {
            records.push_back(std::move(*record));
        }
    }
    return records;
}
}

int main(int argc, char**)
{
    if (argc != 1 || !authorizedConnection()) {
        return EXIT_FAILURE;
    }
    const auto request = readRequest();
    if (!request) {
        return EXIT_FAILURE;
    }
    const auto frame = encode(collect(*request), request->version);
    if (frame.empty() || frame.size() > maxFrameBytes
        || ::send(connection, frame.data(), frame.size(), MSG_NOSIGNAL | MSG_DONTWAIT)
            != static_cast<ssize_t>(frame.size())) {
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
