#include "sensors/AtaSmartProtocol.h"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <limits>

namespace lhm::ata {
namespace {
constexpr std::string_view legacyHeader = "LHM-ATA-1\n";
constexpr std::string_view temperatureHeader = "LHM-ATA-2\n";
constexpr std::string_view badBlocksHeader = "LHM-ATA-3\n";
constexpr std::string_view diagnosticsHeader = "LHM-ATA-4\n";
constexpr std::string_view fullRequest = "LHM-ATA-2 FULL\n";
constexpr std::string_view temperatureRequest = "LHM-ATA-2 TEMPERATURE\n";
constexpr std::string_view badBlocksRequest = "LHM-ATA-3 FULL\n";
constexpr std::string_view diagnosticsRequest = "LHM-ATA-4 FULL\n";
static_assert(fullRequest.size() <= maxRequestBytes && temperatureRequest.size() <= maxRequestBytes
    && badBlocksRequest.size() <= maxRequestBytes && diagnosticsRequest.size() <= maxRequestBytes);
constexpr std::array<std::string_view, 9> pageStates{"not_requested", "read", "unsupported_request", "smart_disabled",
    "page_read_failed", "invalid_page", "log_directory_read_failed", "statistics_log_unsupported", "supported_pages_read_failed"};
constexpr std::uint64_t maxAtaCounter = (std::uint64_t{1} << 48) - 1;

struct Model {
    std::string_view model;
    std::string_view revision;
    Rule rule;
};

constexpr std::array models{
    Model{"SSDPR-CL100-960-G3", "SBFMLA.5", {true, 0, 194, TemperatureLayout::LowWord, 170}},
    Model{"KINGSTON SA400S37120G", "SBFKB1D1", {true, 233, 194, TemperatureLayout::LowWord, 170}},
    Model{"KINGSTON SUV400S37120G", "0C3J96R9", {true, 0, 194, TemperatureLayout::LowWord}},
    Model{"Samsung SSD 850 EVO 250GB", "EMT03B6Q", {false, 241, 190, TemperatureLayout::LowByte}},
};

bool validText(std::string_view value, std::size_t limit)
{
    return !value.empty() && value.size() <= limit && value.front() != ' ' && value.back() != ' '
        && std::ranges::all_of(value, [](char ch) { return ch >= ' ' && ch <= '~'; });
}

bool validCounter(const std::optional<std::uint64_t>& value, bool supported)
{
    return !value || (supported && *value <= maxAtaCounter);
}

bool validTemperature(const Record& row, const Rule& rule)
{
    if (!row.temperatureRaw) {
        return row.temperatureSampledSeconds == 0;
    }
    return temperatureCelsius(rule, *row.temperatureRaw).has_value() && row.temperatureSampledSeconds > 0
        && row.temperatureSampledSeconds <= row.sampledSeconds;
}

bool validSmartPage(const Record& row)
{
    if (row.smartPageState != PageState::Read)
        return row.smartPageHex.empty();
    const auto page = std::string_view(row.smartPageHex);
    if (page.size() != 2 * smartPageBytes || page.starts_with("0000"))
        return false;
    unsigned sum = 0;
    for (std::size_t i = 0; i < page.size(); i += 2) {
        unsigned byte = 0;
        const auto first = page.data() + i;
        const auto parsed = std::from_chars(first, first + 2, byte, 16);
        if (parsed.ec != std::errc{} || parsed.ptr != first + 2)
            return false;
        sum += byte;
    }
    return sum % 256 == 0;
}

bool validRecord(const Record& row, std::span<const Record> previous)
{
    const auto* rule = findRule(row.model, row.revision);
    return rule && row.major != 0 && row.diskSequence != 0 && row.sampledSeconds != 0
        && row.logicalSectorBytes >= 512 && row.logicalSectorBytes <= 65536 && std::has_single_bit(row.logicalSectorBytes)
        && validText(row.model, 40) && validText(row.serial, 20) && validText(row.revision, 8)
        && validCounter(row.readSectors, rule->deviceStatistics)
        && validCounter(row.writtenSectors, rule->deviceStatistics)
        && validCounter(row.rawWrite, rule->rawWriteAttribute != 0)
        && validTemperature(row, *rule)
        && validSmartPage(row)
        && (rule->badBlockAttribute || (!row.badBlocks.early && !row.badBlocks.late))
        && std::ranges::none_of(previous, [&](const Record& item) {
            return item.diskSequence == row.diskSequence || (item.major == row.major && item.minor == row.minor);
        });
}

template<typename UInt>
bool parseNumber(std::string_view text, UInt& value)
{
    const auto end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, value);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

template<typename UInt>
bool parseCounter(std::string_view text, std::optional<UInt>& value)
{
    return text == "-" || parseNumber(text, value.emplace());
}

std::optional<Record> parseRecord(std::string_view line, Version version)
{
    std::array<std::string_view, 18> fields{};
    const std::size_t count = version == Version::Diagnostics ? 18 : version == Version::BadBlocks ? 15
        : version == Version::Temperature ? 13 : 11;
    for (std::size_t index = 0; index < count - 1; ++index) {
        const auto tab = line.find('\t');
        if (tab == std::string_view::npos) {
            return std::nullopt;
        }
        fields[index] = line.substr(0, tab);
        line.remove_prefix(tab + 1);
    }
    fields[count - 1] = line;
    Record row;
    if (!parseNumber(fields[0], row.major) || !parseNumber(fields[1], row.minor)
        || !parseNumber(fields[2], row.diskSequence) || !parseNumber(fields[3], row.sampledSeconds)
        || !parseNumber(fields[4], row.logicalSectorBytes)
        || !parseCounter(fields[8], row.readSectors) || !parseCounter(fields[9], row.writtenSectors)
        || !parseCounter(fields[10], row.rawWrite)) {
        return std::nullopt;
    }
    if (version != Version::Legacy && (!parseCounter(fields[11], row.temperatureRaw)
        || !parseNumber(fields[12], row.temperatureSampledSeconds))) {
        return std::nullopt;
    }
    if ((version == Version::BadBlocks || version == Version::Diagnostics) && (!parseCounter(fields[13], row.badBlocks.early)
        || !parseCounter(fields[14], row.badBlocks.late))) {
        return std::nullopt;
    }
    if (version == Version::Diagnostics) {
        unsigned smart = 0, statistics = 0;
        if (!parseNumber(fields[15], smart) || smart >= pageStates.size()
            || !parseNumber(fields[16], statistics) || statistics >= pageStates.size())
            return std::nullopt;
        row.smartPageState = static_cast<PageState>(smart);
        row.statisticsState = static_cast<PageState>(statistics);
        if (fields[17] != "-")
            row.smartPageHex = fields[17];
    }
    row.model = fields[5];
    row.serial = fields[6];
    row.revision = fields[7];
    return row;
}

}

const Rule* findRule(std::string_view model, std::string_view revision)
{
    const auto match = std::ranges::find_if(models, [&](const Model& candidate) {
        return candidate.model == model && candidate.revision == revision;
    });
    return match == models.end() ? nullptr : &match->rule;
}

std::string_view pageStateCode(PageState state)
{
    return pageStates.at(static_cast<std::size_t>(state));
}

std::optional<int> temperatureCelsius(const Rule& rule, std::uint64_t raw)
{
    if (rule.temperatureAttribute == 0 || raw > maxAtaCounter) {
        return std::nullopt;
    }
    // In the audited 194 layout the other two words store temperature history.
    // Read only the first word (194) or the first byte (850 EVO, 190).
    const auto current = raw & (rule.temperatureLayout == TemperatureLayout::LowWord ? 0xffffU : 0xffU);
    if (current == 0 || current >= 128) {
        return std::nullopt;
    }
    return static_cast<int>(current);
}

BadBlocks decodeBadBlocks(const Rule& rule, std::uint64_t raw)
{
    if (rule.badBlockAttribute == 0 || raw > maxAtaCounter) {
        return {};
    }
    // The verified layouts agree on bytes 5:4. Require zero in bytes 3:2
    // before decoding the early count, which is wider on some Phison models.
    return {(raw & 0xffff0000ULL) == 0 ? std::optional{static_cast<std::uint16_t>(raw)} : std::nullopt,
            static_cast<std::uint16_t>(raw >> 32)};
}

std::optional<std::uint64_t> checkedBytes(std::uint64_t count, std::uint64_t multiplier)
{
    if (multiplier == 0 || count > std::numeric_limits<std::uint64_t>::max() / multiplier) {
        return std::nullopt;
    }
    return count * multiplier;
}

std::string_view pollRequest(Request request)
{
    switch (request.version) {
    case Version::Legacy: return {};
    case Version::Temperature: return request.mode == PollMode::Temperature ? temperatureRequest : fullRequest;
    case Version::BadBlocks: return request.mode == PollMode::Full ? badBlocksRequest : std::string_view{};
    case Version::Diagnostics: return request.mode == PollMode::Full ? diagnosticsRequest : std::string_view{};
    }
    return {};
}

std::optional<Request> parsePollRequest(std::string_view request)
{
    if (request == fullRequest) {
        return Request{PollMode::Full, Version::Temperature};
    }
    if (request == temperatureRequest) {
        return Request{PollMode::Temperature, Version::Temperature};
    }
    if (request == badBlocksRequest) {
        return Request{PollMode::Full, Version::BadBlocks};
    }
    if (request == diagnosticsRequest)
        return Request{PollMode::Full, Version::Diagnostics};
    return std::nullopt;
}

std::string encode(std::span<const Record> records, Version version)
{
    if (records.size() > maxRecords) {
        return {};
    }
    std::string frame(version == Version::Diagnostics ? diagnosticsHeader : version == Version::BadBlocks ? badBlocksHeader
        : version == Version::Temperature ? temperatureHeader : legacyHeader);
    const auto counter = [](const auto& value) {
        return value ? std::to_string(*value) : std::string("-");
    };
    for (std::size_t index = 0; index < records.size(); ++index) {
        const auto& row = records[index];
        if (!validRecord(row, records.first(index))) {
            return {};
        }
        frame += std::to_string(row.major) + '\t' + std::to_string(row.minor) + '\t'
            + std::to_string(row.diskSequence) + '\t' + std::to_string(row.sampledSeconds) + '\t'
            + std::to_string(row.logicalSectorBytes) + '\t' + row.model + '\t' + row.serial + '\t'
            + row.revision + '\t' + counter(row.readSectors) + '\t' + counter(row.writtenSectors) + '\t'
            + counter(row.rawWrite);
        if (version != Version::Legacy) {
            frame += '\t' + counter(row.temperatureRaw) + '\t' + std::to_string(row.temperatureSampledSeconds);
        }
        if (version == Version::BadBlocks || version == Version::Diagnostics) {
            frame += '\t' + counter(row.badBlocks.early) + '\t' + counter(row.badBlocks.late);
        }
        if (version == Version::Diagnostics) {
            frame += '\t' + std::to_string(static_cast<unsigned>(row.smartPageState))
                + '\t' + std::to_string(static_cast<unsigned>(row.statisticsState))
                + '\t' + (row.smartPageHex.empty() ? "-" : row.smartPageHex);
        }
        frame += '\n';
    }
    return frame.size() <= maxFrameBytes ? frame : std::string{};
}

std::optional<std::vector<Record>> decode(std::string_view frame, Version* version)
{
    if (version) {
        *version = Version::Legacy;
    }
    if (frame.size() > maxFrameBytes) {
        return std::nullopt;
    }
    auto format = Version::Legacy;
    if (frame.starts_with(diagnosticsHeader)) {
        format = Version::Diagnostics;
        frame.remove_prefix(diagnosticsHeader.size());
    } else if (frame.starts_with(badBlocksHeader)) {
        format = Version::BadBlocks;
        frame.remove_prefix(badBlocksHeader.size());
    } else if (frame.starts_with(temperatureHeader)) {
        format = Version::Temperature;
        frame.remove_prefix(temperatureHeader.size());
    } else if (frame.starts_with(legacyHeader)) {
        frame.remove_prefix(legacyHeader.size());
    } else {
        return std::nullopt;
    }
    std::vector<Record> records;
    while (!frame.empty()) {
        const auto newline = frame.find('\n');
        if (newline == std::string_view::npos || records.size() == maxRecords) {
            return std::nullopt;
        }
        auto row = parseRecord(frame.substr(0, newline), format);
        if (!row || !validRecord(*row, records)) {
            return std::nullopt;
        }
        records.push_back(std::move(*row));
        frame.remove_prefix(newline + 1);
    }
    if (version) {
        *version = format;
    }
    return records;
}

}
