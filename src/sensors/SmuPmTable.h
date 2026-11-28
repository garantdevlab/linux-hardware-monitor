#pragma once

#include "sensors/PmFormatCatalog.h"

#include <QByteArrayView>

#include <array>
#include <optional>

namespace lhm::smu {

struct PmLimitReading {
    std::optional<double> value;
    std::optional<double> limit;
    std::optional<double> percentOfLimit;
};

struct PmCoreSlot {
    std::optional<double> powerWatts;
    std::optional<double> temperatureCelsius;
    std::optional<double> c0Percent;
    std::optional<double> effectiveMHz;
};

struct PmTable {
    PmLimitReading pptWatts;
    PmLimitReading tdcAmps;
    PmLimitReading thermalCelsius;
    PmLimitReading estimatedEdcAmps; // Only the limit is read directly from the frame.
    std::optional<double> meanC0Percent;
    std::array<PmCoreSlot, 16> cores; // Indexed by physical SMU slot.
    std::optional<double> cpuRailCurrentAmps;
    std::optional<double> cpuRailPowerWatts;
    std::optional<double> socRailCurrentAmps;
    std::optional<double> socRailPowerWatts;
    std::optional<double> socRailVoltageVolts;
    std::optional<double> fabricMHz;
    std::optional<double> memoryControllerMHz;
    std::optional<double> memoryMHz;
    std::optional<double> globalLimitMHz;
    std::optional<double> dramReadGBps;
    std::optional<double> dramWriteGBps;
    std::optional<double> averageActiveCores;
    std::optional<double> l3ClockCcd1MHz;
    std::optional<double> l3ClockCcd2MHz;
    std::optional<double> l3TempCcd1Celsius;
    std::optional<double> l3TempCcd2Celsius;
};

struct PmPayloadDecodeResult {
    pm::Status formatStatus;
    std::optional<quint32> formatRevision = std::nullopt;
    std::optional<PmTable> table = std::nullopt;
};

// Resolves the supplied layout once. A revision is returned for a matched Vermeer key.
[[nodiscard]] PmPayloadDecodeResult decodeAmdPmPayload(const pm::Catalog& catalog, pm::Key key, QByteArrayView frame);

// Vermeer 5950X / F18 profile. Unsupported IDs and sizes reject the whole frame.
// Invalid individual readings remain empty in an otherwise valid frame.
[[nodiscard]] std::optional<PmTable> decodePmTable(quint32 tableId, QByteArrayView frame);

}
