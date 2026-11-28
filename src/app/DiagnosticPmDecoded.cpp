#include "app/DiagnosticPmDecoded.h"

#include "sensors/PmFormatCatalog.h"
#include "sensors/SmuPmTable.h"

#include <QJsonArray>

#include <cmath>
#include <utility>

namespace lhm::diagnostics {
namespace {
using namespace Qt::StringLiterals;

QString qualificationName(smu::pm::Qualification qualification)
{
    switch (qualification) {
    case smu::pm::Qualification::Confirmed: return u"confirmed"_s;
    case smu::pm::Qualification::Plausible: return u"plausible"_s;
    case smu::pm::Qualification::Hypothesis: return u"hypothesis"_s;
    case smu::pm::Qualification::Unpopulated: return u"unpopulated"_s;
    }
    return u"unknown"_s;
}

QString unitSymbol(QStringView unit)
{
    static constexpr std::pair<QStringView, QStringView> symbols[]{
        {u"amperes", u"A"},
        {u"celsius", u"°C"},
        {u"gigabytes_per_second", u"GB/s"},
        {u"megahertz", u"MHz"},
        {u"percent", u"%"},
        {u"volts", u"V"},
        {u"watts", u"W"},
    };
    for (const auto& [name, symbol] : symbols) {
        if (unit == name)
            return symbol.toString();
    }
    return u""_s; // Count is unitless.
}

QJsonObject metric(std::optional<double> value, const QString& unit, const QString& qualification)
{
    const bool valid = value && std::isfinite(*value);
    return {{u"value"_s, valid ? QJsonValue(*value) : QJsonValue(QJsonValue::Null)},
        {u"status"_s, valid ? u"valid"_s : u"unavailable"_s}, {u"unit"_s, unit}, {u"qualification"_s, qualification}};
}
}

QJsonObject serializePmDecoded(const smu::PmTable& table, const smu::pm::Format& format)
{
    const auto direct = [&format](std::optional<double> value, QStringView fieldName) {
        const auto* field = format.field(fieldName);
        return field ? metric(value, unitSymbol(field->unit), qualificationName(field->qualification))
                     : metric(value, u""_s, u"unknown"_s);
    };
    const auto percent = u"%"_s;
    const auto derived = u"derived"_s;
    const auto estimate = u"estimate"_s;

    QJsonArray cores;
    for (std::size_t slot = 0; slot < table.cores.size(); ++slot) {
        const auto& core = table.cores[slot];
        cores.append(QJsonObject{
            {u"slot"_s, static_cast<qint64>(slot)},
            {u"powerWatts"_s, direct(core.powerWatts, u"core_power")},
            {u"temperatureCelsius"_s, direct(core.temperatureCelsius, u"core_temperature")},
            {u"c0Percent"_s, direct(core.c0Percent, u"core_c0")},
            {u"effectiveMHz"_s, direct(core.effectiveMHz, u"core_effective_clock")},
        });
    }

    return {
        {u"pptWatts.value"_s, direct(table.pptWatts.value, u"ppt")},
        {u"pptWatts.limit"_s, direct(table.pptWatts.limit, u"ppt_limit")},
        {u"pptWatts.percentOfLimit"_s, metric(table.pptWatts.percentOfLimit, percent, derived)},
        {u"tdcAmps.value"_s, direct(table.tdcAmps.value, u"tdc")},
        {u"tdcAmps.limit"_s, direct(table.tdcAmps.limit, u"tdc_limit")},
        {u"tdcAmps.percentOfLimit"_s, metric(table.tdcAmps.percentOfLimit, percent, derived)},
        {u"thermalCelsius.value"_s, direct(table.thermalCelsius.value, u"thermal")},
        {u"thermalCelsius.limit"_s, direct(table.thermalCelsius.limit, u"thermal_limit")},
        {u"thermalCelsius.percentOfLimit"_s, metric(table.thermalCelsius.percentOfLimit, percent, derived)},
        {u"estimatedEdcAmps.value"_s, metric(table.estimatedEdcAmps.value, u"A"_s, estimate)},
        {u"estimatedEdcAmps.limit"_s, direct(table.estimatedEdcAmps.limit, u"edc_limit")},
        {u"estimatedEdcAmps.percentOfLimit"_s, metric(table.estimatedEdcAmps.percentOfLimit, percent, estimate)},
        {u"meanC0Percent"_s, metric(table.meanC0Percent, percent, derived)},
        {u"cpuRailCurrentAmps"_s, direct(table.cpuRailCurrentAmps, u"cpu_rail_current")},
        {u"cpuRailPowerWatts"_s, direct(table.cpuRailPowerWatts, u"cpu_rail_power")},
        {u"socRailCurrentAmps"_s, direct(table.socRailCurrentAmps, u"soc_rail_current")},
        {u"socRailPowerWatts"_s, direct(table.socRailPowerWatts, u"soc_rail_power")},
        {u"socRailVoltageVolts"_s, direct(table.socRailVoltageVolts, u"soc_rail_voltage")},
        {u"fabricMHz"_s, direct(table.fabricMHz, u"fabric_clock")},
        {u"memoryControllerMHz"_s, direct(table.memoryControllerMHz, u"memory_controller_clock")},
        {u"memoryMHz"_s, direct(table.memoryMHz, u"memory_clock")},
        {u"globalLimitMHz"_s, direct(table.globalLimitMHz, u"global_limit")},
        {u"dramReadGBps"_s, direct(table.dramReadGBps, u"dram_read")},
        {u"dramWriteGBps"_s, direct(table.dramWriteGBps, u"dram_write")},
        {u"averageActiveCores"_s, direct(table.averageActiveCores, u"average_active_cores")},
        {u"l3ClockCcd1MHz"_s, direct(table.l3ClockCcd1MHz, u"l3_clock")},
        {u"l3ClockCcd2MHz"_s, direct(table.l3ClockCcd2MHz, u"l3_clock")},
        {u"l3TempCcd1Celsius"_s, direct(table.l3TempCcd1Celsius, u"l3_temperature")},
        {u"l3TempCcd2Celsius"_s, direct(table.l3TempCcd2Celsius, u"l3_temperature")},
        {u"cores"_s, cores},
    };
}
}
