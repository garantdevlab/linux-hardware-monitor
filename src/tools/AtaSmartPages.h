#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace lhm::ata::pages {
using Page = std::array<std::uint8_t, 512>;

struct Identity {
    std::string model;
    std::string serial;
    std::string revision;
};

struct Statistics {
    std::optional<std::uint64_t> read;
    std::optional<std::uint64_t> written;
};

inline std::uint64_t littleEndian(const Page& page, std::size_t offset, std::size_t width)
{
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < width; ++i) {
        value |= static_cast<std::uint64_t>(page[offset + i]) << (8 * i);
    }
    return value;
}

inline bool validChecksum(const Page& page)
{
    unsigned sum = 0;
    for (const auto byte : page) {
        sum += byte;
    }
    return (sum & 0xffU) == 0;
}

inline std::string identifyString(const Page& page, std::size_t offset, std::size_t width)
{
    std::string value;
    value.reserve(width);
    for (std::size_t i = 0; i < width; ++i) {
        const auto byte = page[offset + (i ^ 1U)];
        if (byte < ' ' || byte > '~') {
            return {};
        }
        value.push_back(static_cast<char>(byte));
    }
    if (const auto first = value.find_first_not_of(' '); first != std::string::npos) {
        return value.substr(first, value.find_last_not_of(' ') - first + 1);
    }
    return {};
}

inline std::optional<Identity> identity(const Page& page)
{
    // IDENTIFY DEVICE uses a checksum only when word 255 marks it with 0xa5.
    if ((page[1] & 0x80U) || (page[510] == 0xa5 && !validChecksum(page))) {
        return std::nullopt;
    }
    Identity value{identifyString(page, 54, 40), identifyString(page, 20, 20), identifyString(page, 46, 8)};
    if (value.model.empty() || value.serial.empty() || value.revision.empty()) {
        return std::nullopt;
    }
    return value;
}

inline bool smartEnabled(const Page& identify)
{
    // ATA IDENTIFY words 82 and 85, bit 0, report SMART support and activation.
    return (identify[164] & 1U) && (identify[170] & 1U);
}

inline bool hasStatisticsLog(const Page& directory)
{
    return littleEndian(directory, 0, 2) == 1 && littleEndian(directory, 2 * 0x04, 2) >= 2;
}

inline bool supportsGeneralStatistics(const Page& page)
{
    const auto first = page.begin() + 9;
    const auto last = first + page[8];
    return littleEndian(page, 0, 2) == 1 && page[2] == 0 && std::find(first, last, 1) != last;
}

inline Statistics statistics(const Page& page)
{
    if (littleEndian(page, 0, 2) != 1 || page[2] != 1) {
        return {};
    }
    const auto counter = [&](std::size_t offset) -> std::optional<std::uint64_t> {
        // Bits 63/62 mean supported/valid. Bit 61 marks a non-dimensional normalized value.
        if ((page[offset + 7] & 0xe0U) != 0xc0U) {
            return std::nullopt;
        }
        return littleEndian(page, offset, 6);
    };
    return {counter(0x28), counter(0x18)};
}

inline std::optional<std::uint64_t> rawAttribute(const Page& page, unsigned id)
{
    if ((id != 170 && id != 190 && id != 194 && id != 233 && id != 241)
        || littleEndian(page, 0, 2) == 0 || !validChecksum(page)) {
        return std::nullopt;
    }
    std::optional<std::uint64_t> value;
    for (std::size_t i = 0; i < 30; ++i) {
        const auto offset = 2 + 12 * i;
        if (page[offset] == id) {
            if (value) {
                return std::nullopt;
            }
            value = littleEndian(page, offset + 5, 6);
        }
    }
    return value;
}
}
