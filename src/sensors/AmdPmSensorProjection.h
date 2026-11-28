#pragma once

#include "sensors/TelemetryProfiles.h"

namespace lhm::smu {
struct PmTable;
struct RenoirPmTable;
namespace pm {
struct Format;
}
}

namespace lhm::telemetry {
struct PmSensorChannel {
    // Mapping storage belongs to the certified assembly profile.
    const SensorMapping* mapping;
    std::optional<int> index;
    SensorId id;
    Unit unit;
    SensorEligibility eligibility;
};

// The optional descriptor is for replaying an alternative field view of the
// same qualified layout. FCH is qualified independently by the transport.
[[nodiscard]] QList<PmSensorChannel> pmSensorChannels(const PayloadProfileState& payload,
                                                      const TransportProfileState& transport,
                                                      const smu::pm::Format* format = nullptr);
[[nodiscard]] QString pmSensorUnitSymbol(Unit unit);
[[nodiscard]] std::optional<double> pmSensorValue(const PmSensorChannel& channel, const smu::PmTable* table,
                                                 std::optional<double> baseClockMHz = std::nullopt);

// The HwinfoSnapshot format qualifies archived fields independently of a live transport.
inline constexpr QStringView renoirPmReplaySourceId{u"amd-renoir-pm-replay"};
[[nodiscard]] QList<PmSensorChannel> renoirReplayChannels();
[[nodiscard]] LocalizedText renoirReplayLabel(const PmSensorChannel& channel);
[[nodiscard]] std::optional<double> pmSensorValue(const PmSensorChannel& channel, const smu::RenoirPmTable& table);

[[nodiscard]] inline std::optional<double> pmSensorValue(const PmSensorChannel& channel, const smu::PmTable& table,
                                                        std::optional<double> baseClockMHz = std::nullopt)
{
    return pmSensorValue(channel, &table, baseClockMHz);
}
}
