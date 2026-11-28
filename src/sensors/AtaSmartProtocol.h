#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace lhm::ata {

inline constexpr char systemSocket[] = "/run/lhm-ata/smart.sock";
inline constexpr std::size_t maxRecords = 16;
inline constexpr std::size_t maxRequestBytes = 32;
inline constexpr std::size_t smartPageBytes = 512;
inline constexpr std::size_t maxFrameBytes = 4096 + maxRecords * (2 * smartPageBytes + 8);

enum class PollMode { Full, Temperature };
enum class Version { Legacy, Temperature, BadBlocks, Diagnostics };
enum class PageState {
    NotRequested, Read, Unsupported, Disabled, ReadFailed, InvalidPage,
    LogDirectoryReadFailed, LogUnsupported, SupportedPagesReadFailed
};
struct Request {
    PollMode mode;
    Version version;
    friend bool operator==(const Request&, const Request&) = default;
};
enum class TemperatureLayout { LowByte, LowWord };

struct Rule {
    bool deviceStatistics;
    unsigned rawWriteAttribute;
    unsigned temperatureAttribute;
    TemperatureLayout temperatureLayout;
    unsigned badBlockAttribute = 0;
};

struct BadBlocks {
    std::optional<std::uint16_t> early = std::nullopt;
    std::optional<std::uint16_t> late = std::nullopt;
    friend bool operator==(const BadBlocks&, const BadBlocks&) = default;
};

struct Record {
    std::uint32_t major = 0;
    std::uint32_t minor = 0;
    std::uint64_t diskSequence = 0;
    std::uint64_t sampledSeconds = 0;
    std::uint32_t logicalSectorBytes = 0;
    std::string model = {};
    std::string serial = {};
    std::string revision = {};
    std::optional<std::uint64_t> readSectors = std::nullopt;
    std::optional<std::uint64_t> writtenSectors = std::nullopt;
    std::optional<std::uint64_t> rawWrite = std::nullopt;
    std::optional<std::uint64_t> temperatureRaw = std::nullopt;
    std::uint64_t temperatureSampledSeconds = 0;
    BadBlocks badBlocks = {};
    PageState smartPageState = PageState::NotRequested;
    PageState statisticsState = PageState::NotRequested;
    std::string smartPageHex = {};
    friend bool operator==(const Record&, const Record&) = default;
};

enum class Status { Ok, Unavailable, Denied, Error };
struct Reply {
    Status status;
    std::vector<Record> records = {};
    bool supportsTemperature = false;
    bool supportsBadBlocks = false;
    bool supportsDiagnostics = false;
    bool requestAttempted = true;
};

const Rule* findRule(std::string_view model, std::string_view revision);
std::string_view pageStateCode(PageState state);
std::optional<int> temperatureCelsius(const Rule& rule, std::uint64_t raw);
BadBlocks decodeBadBlocks(const Rule& rule, std::uint64_t raw);
std::optional<std::uint64_t> checkedBytes(std::uint64_t count, std::uint64_t multiplier);
std::string_view pollRequest(Request request);
std::optional<Request> parsePollRequest(std::string_view request);
std::string encode(std::span<const Record> records, Version version = Version::Temperature);
std::optional<std::vector<Record>> decode(std::string_view frame, Version* version = nullptr);

}
