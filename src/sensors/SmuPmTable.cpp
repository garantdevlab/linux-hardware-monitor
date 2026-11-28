#include "sensors/SmuPmTable.h"

#include <algorithm>

namespace lhm::smu {
namespace {
PmLimitReading withLimit(std::optional<double> value, std::optional<double> limit)
{
    PmLimitReading reading{value, limit, std::nullopt};
    if (value && limit && *limit > 0.0)
        reading.percentOfLimit = *value / *limit * 100.0;
    return reading;
}

std::optional<PmTable> decodeVermeerPayload(const pm::Format& format, QByteArrayView frame)
{
    // Alternate catalog fixtures still use the certified layout's exact byte boundary.
    static const auto* qualified = pm::builtinCatalog().resolve(pm::vermeerKey).format;
    if (format.formatRevision != 1 || !qualified || !qualified->exactBytes || format.exactBytes != qualified->exactBytes)
        return std::nullopt;

    pm::FrameReader reader(format, frame);
    PmTable table;

    table.pptWatts = withLimit(reader.value(u"ppt"), reader.value(u"ppt_limit"));
    table.tdcAmps = withLimit(reader.value(u"tdc"), reader.value(u"tdc_limit"));
    table.thermalCelsius = withLimit(reader.value(u"thermal"), reader.value(u"thermal_limit"));
    table.cpuRailPowerWatts = reader.value(u"cpu_rail_power");
    table.cpuRailCurrentAmps = reader.value(u"cpu_rail_current");
    table.socRailPowerWatts = reader.value(u"soc_rail_power");
    table.socRailCurrentAmps = reader.value(u"soc_rail_current");
    if (format.field(u"soc_rail_voltage"))
        table.socRailVoltageVolts = reader.value(u"soc_rail_voltage");

    table.globalLimitMHz = reader.value(u"global_limit");
    table.fabricMHz = reader.value(u"fabric_clock");
    table.memoryControllerMHz = reader.value(u"memory_controller_clock");
    table.memoryMHz = reader.value(u"memory_clock");
    table.dramReadGBps = reader.value(u"dram_read");
    table.dramWriteGBps = reader.value(u"dram_write");

    table.l3ClockCcd1MHz = reader.value(u"l3_clock", 0);
    table.l3ClockCcd2MHz = reader.value(u"l3_clock", 1);
    table.l3TempCcd1Celsius = reader.value(u"l3_temperature", 0);
    table.l3TempCcd2Celsius = reader.value(u"l3_temperature", 1);
    table.averageActiveCores = reader.value(u"average_active_cores");

    double totalResidency = 0;
    std::size_t residencySamples = 0;
    for (qsizetype slot = 0; slot < static_cast<qsizetype>(table.cores.size()); ++slot) {
        auto& core = table.cores[static_cast<std::size_t>(slot)];
        core.c0Percent = reader.value(u"core_c0", slot);
        core.effectiveMHz = reader.value(u"core_effective_clock", slot);
        core.temperatureCelsius = reader.value(u"core_temperature", slot);
        core.powerWatts = reader.value(u"core_power", slot);
        if (core.c0Percent) {
            totalResidency += *core.c0Percent;
            ++residencySamples;
        }
    }
    if (residencySamples == table.cores.size())
        table.meanC0Percent = totalResidency / static_cast<double>(residencySamples);

    // The public reference uses TDC as a floor for activity-scaled EDC.
    const auto tdc = table.tdcAmps.value;
    const auto edcFactor = reader.value(u"edc_factor");
    std::optional<double> estimatedEdc;
    if (tdc && edcFactor && table.meanC0Percent) {
        const double activityScaledAmps = *edcFactor * *table.meanC0Percent / 100.0;
        estimatedEdc = std::max(*tdc, activityScaledAmps);
    }
    table.estimatedEdcAmps = withLimit(estimatedEdc, reader.value(u"edc_limit"));
    if (!reader.valid())
        return std::nullopt;
    return table;
}
}

PmPayloadDecodeResult decodeAmdPmPayload(const pm::Catalog& catalog, pm::Key key, QByteArrayView frame)
{
    const auto resolution = catalog.resolve(key, frame.size());
    const auto* format = resolution.format;
    if (!format || key != pm::vermeerKey)
        return {resolution.status};

    return {resolution.status, format->formatRevision, decodeVermeerPayload(*format, frame)};
}

std::optional<PmTable> decodePmTable(quint32 tableId, QByteArrayView frame)
{
    auto key = pm::vermeerKey;
    key.id = tableId;
    return decodeAmdPmPayload(pm::builtinCatalog(), key, frame).table;
}
}
