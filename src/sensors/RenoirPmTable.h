#pragma once

#include "sensors/SmuPmTable.h"

namespace lhm::smu {

inline constexpr quint32 renoirPmTableId = 0x00370005;
// Minimum span established for the static layout. The hardware payload size is unknown.
inline constexpr qsizetype renoirPmMinimumSnapshotBytes = 0x8a4;

struct RenoirPmSvi2Rail {
    std::optional<double> powerWatts;
    std::optional<double> voltageVolts;
    std::optional<double> currentAmps;
};

struct RenoirPmTable {
    PmLimitReading stapmWatts;
    PmLimitReading pptFastWatts;
    PmLimitReading pptSlowWatts;
    std::optional<double> cpuPptWatts;
    std::optional<double> cpuPptPercentDenominatorWatts;
    PmLimitReading tdcAmps;
    PmLimitReading edcAmps;
    std::optional<double> thermalLimitCelsius;
    std::optional<double> coreDomainMaxCelsius;
    std::optional<double> gfxDomainMaxCelsius;
    std::optional<double> socDomainMaxCelsius;
    std::optional<double> skinCelsius;
    RenoirPmSvi2Rail svi2Core;
    RenoirPmSvi2Rail svi2Soc;
    // One CCD, indexed by PM slot. The CPU topology binding is not qualified.
    std::array<std::optional<double>, 8> coreTemperatureSlotsCelsius;
    std::optional<double> fabricTargetMHz;
    std::optional<double> memoryControllerTargetMHz;
    std::optional<double> cldoVddpVolts;
};

// Offline decoder. The caller supplies the table ID separately from the bytes.
// An incompatible ID or short snapshot rejects the entire input; malformed fields
// in an otherwise supported snapshot remain unavailable.
[[nodiscard]] std::optional<RenoirPmTable> decodeRenoirPmTable(quint32 tableId, QByteArrayView snapshot);

}
