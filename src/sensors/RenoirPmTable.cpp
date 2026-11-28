#include "sensors/RenoirPmTable.h"

#include "sensors/PmFormatCatalog.h"

namespace lhm::smu {

std::optional<RenoirPmTable> decodeRenoirPmTable(quint32 tableId, QByteArrayView snapshot)
{
    const auto format = pm::builtinCatalog().resolve({23, 96, pm::Abi::HwinfoSnapshot, tableId}, snapshot.size()).format;
    if (!format)
        return std::nullopt;

    pm::FrameReader reader(*format, snapshot);
    const auto withLimit = [&](QStringView valueName, QStringView limitName) -> PmLimitReading {
        const auto limit = reader.value(limitName);
        const auto value = reader.value(valueName);
        return {value, limit, value && limit && *limit > 0.0
            ? std::optional{100.0 * *value / *limit} : std::nullopt};
    };

    RenoirPmTable result{
        .stapmWatts = withLimit(u"stapm", u"stapm_limit"),
        .pptFastWatts = withLimit(u"ppt_fast", u"ppt_fast_limit"),
        .pptSlowWatts = withLimit(u"ppt_slow", u"ppt_slow_limit"),
        .cpuPptWatts = reader.value(u"cpu_ppt"),
        .cpuPptPercentDenominatorWatts = reader.value(u"cpu_ppt_percent_denominator"),
        .tdcAmps = withLimit(u"tdc", u"tdc_limit"),
        .edcAmps = withLimit(u"edc", u"edc_limit"),
        .thermalLimitCelsius = reader.value(u"thermal_limit"),
        .coreDomainMaxCelsius = reader.value(u"temperature_cpu_core_max"),
        .gfxDomainMaxCelsius = reader.value(u"temperature_gfx_max"),
        .socDomainMaxCelsius = reader.value(u"temperature_soc_max"),
        .skinCelsius = reader.value(u"temperature_skin"),
        .svi2Core = {reader.value(u"svi2_core_power"), reader.value(u"svi2_core_voltage"), reader.value(u"svi2_core_current")},
        .svi2Soc = {reader.value(u"svi2_soc_power"), reader.value(u"svi2_soc_voltage"), reader.value(u"svi2_soc_current")},
        .coreTemperatureSlotsCelsius = {},
        .fabricTargetMHz = reader.value(u"fclk"),
        .memoryControllerTargetMHz = reader.value(u"uclk"),
        .cldoVddpVolts = reader.value(u"cldo_vddp"),
    };
    for (std::size_t slot = 0; slot < result.coreTemperatureSlotsCelsius.size(); ++slot) {
        result.coreTemperatureSlotsCelsius[slot] = reader.value(u"core_temperature_single_ccd", static_cast<qsizetype>(slot));
    }
    if (!reader.valid())
        return std::nullopt;
    return result;
}

}
