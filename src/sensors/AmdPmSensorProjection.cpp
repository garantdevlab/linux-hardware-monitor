#include "sensors/AmdPmSensorProjection.h"

#include "sensors/PmFormatCatalog.h"
#include "sensors/RenoirPmTable.h"
#include "sensors/SmuPmTable.h"

#include <algorithm>
#include <utility>

namespace lhm::telemetry {
namespace {
using namespace Qt::StringLiterals;
using smu::PmTable;
using smu::PmLimitReading;
using smu::RenoirPmSvi2Rail;
using smu::RenoirPmTable;
namespace pm = smu::pm;

constexpr SensorEligibility standard{SensorQualification::Standard, true, Qualification::Confirmed};
constexpr SensorEligibility replayEligibility{SensorQualification::Standard, true, Qualification::Candidate};

bool confirmedField(const pm::Format& format, QStringView name, qsizetype count)
{
    const auto* observed = format.field(name);
    return observed && observed->qualification == pm::Qualification::Confirmed && observed->count == count;
}

bool hasConfirmedInputs(const SensorMapping& mapping, const PayloadProfile& payload, const pm::Format* format)
{
    return !mapping.inputs.empty() && std::ranges::all_of(mapping.inputs, [&](PayloadFieldKey key) {
        const auto* field = payloadField(payload, key);
        if (!field || field->qualification != SensorQualification::Standard)
            return false;
        if (mapping.calculation == MappingCalculation::None && field->unit != mapping.unit)
            return false;
        if (!format)
            return true;
        return confirmedField(*format, field->catalogName, field->wordCount);
    });
}

std::optional<double> positiveLimit(std::optional<double> value)
{
    return value && *value > 0.0 ? value : std::nullopt;
}

std::optional<double> directValue(PayloadFieldKey key, const PmSensorChannel& channel, const PmTable& table)
{
    using enum PayloadFieldKey;
    switch (key) {
    case PptLimit: return positiveLimit(table.pptWatts.limit);
    case Ppt: return table.pptWatts.value;
    case TdcLimit: return positiveLimit(table.tdcAmps.limit);
    case Tdc: return table.tdcAmps.value;
    case ThermalLimit: return positiveLimit(table.thermalCelsius.limit);
    case EdcLimit: return positiveLimit(table.estimatedEdcAmps.limit);
    case CpuRailCurrent: return table.cpuRailCurrentAmps;
    case CpuRailPower: return table.cpuRailPowerWatts;
    case SocRailCurrent: return table.socRailCurrentAmps;
    case SocRailPower: return table.socRailPowerWatts;
    case SocRailVoltage: return table.socRailVoltageVolts;
    case FabricClock: return table.fabricMHz;
    case MemoryControllerClock: return table.memoryControllerMHz;
    case GlobalLimit: return table.globalLimitMHz;
    case DramRead: return table.dramReadGBps;
    case DramWrite: return table.dramWriteGBps;
    case AverageActiveCores: return table.averageActiveCores;
    case CoreTemperature: return table.cores[static_cast<std::size_t>(*channel.index)].temperatureCelsius;
    case CoreEffectiveClock: return table.cores[static_cast<std::size_t>(*channel.index)].effectiveMHz;
    case L3Clock: return channel.mapping->fieldIndex == 0 ? table.l3ClockCcd1MHz : table.l3ClockCcd2MHz;
    case L3Temperature: return channel.mapping->fieldIndex == 0 ? table.l3TempCcd1Celsius : table.l3TempCcd2Celsius;
    case CoreC0:
    case CorePower:
    case EdcFactor:
    case MemoryClock:
    case Thermal:
        return std::nullopt;
    }
    return std::nullopt;
}

using RenoirValue = std::optional<double> (*)(const RenoirPmTable&, int);

struct RenoirReplayMapping {
    SensorMapping sensor;
    QStringView field;
    QStringView denominator;
    const char* label;
    RenoirValue value;
};

template<auto Field>
std::optional<double> renoirScalar(const RenoirPmTable& table, int)
{
    return table.*Field;
}

template<auto Field, auto Part>
std::optional<double> renoirPart(const RenoirPmTable& table, int)
{
    return (table.*Field).*Part;
}

std::optional<double> renoirSocketPercentOfApuLimit(const RenoirPmTable& table, int)
{
    const auto limit = positiveLimit(table.cpuPptPercentDenominatorWatts);
    if (!limit || !table.cpuPptWatts)
        return std::nullopt;
    return 100.0 * *table.cpuPptWatts / *limit;
}

std::optional<double> renoirCoreTemperature(const RenoirPmTable& table, int index)
{
    return table.coreTemperatureSlotsCelsius[static_cast<std::size_t>(index)];
}

constexpr RenoirReplayMapping renoirMapping(QStringView channel, QStringView quantity, Scope scope, Unit unit,
                                           QStringView field, const char* label, RenoirValue value,
                                           QStringView denominator = {}, int channelCount = 1)
{
    return {{renoirPmReplaySourceId, u"cpu-package/0", channel, quantity, scope, unit,
             denominator.isEmpty() ? Origin::HardwareProfile : Origin::Derived, {},
             denominator.isEmpty() ? MappingCalculation::None : MappingCalculation::PercentOfLimit,
             channelCount == 1 ? MappingBinding::Scalar : MappingBinding::SmuSlot, channelCount},
            field, denominator, label, value};
}

constexpr RenoirReplayMapping renoirMappings[]{
    renoirMapping(u"limit/ppt", u"power", Scope::Package, Unit::Watts, u"cpu_ppt",
        QT_TRANSLATE_NOOP("RenoirPmReplay", "Socket power (PM table)"), renoirScalar<&RenoirPmTable::cpuPptWatts>),
    renoirMapping(u"limit/ppt-ceiling", u"power", Scope::Package, Unit::Watts, u"cpu_ppt_percent_denominator",
        QT_TRANSLATE_NOOP("RenoirPmReplay", "APU power limit (PM table)"),
        renoirScalar<&RenoirPmTable::cpuPptPercentDenominatorWatts>),
    renoirMapping(u"limit/ppt-percent", u"utilization", Scope::Package, Unit::Percent, u"cpu_ppt",
        QT_TRANSLATE_NOOP("RenoirPmReplay", "Socket power, % of APU power limit"),
        renoirSocketPercentOfApuLimit, u"cpu_ppt_percent_denominator"),
    renoirMapping(u"limit/ppt-fast", u"power", Scope::Package, Unit::Watts, u"ppt_fast",
        QT_TRANSLATE_NOOP("RenoirPmReplay", "PPT Fast"), renoirPart<&RenoirPmTable::pptFastWatts, &PmLimitReading::value>),
    renoirMapping(u"limit/ppt-fast-ceiling", u"power", Scope::Package, Unit::Watts, u"ppt_fast_limit",
        QT_TRANSLATE_NOOP("RenoirPmReplay", "PPT Fast limit"), renoirPart<&RenoirPmTable::pptFastWatts, &PmLimitReading::limit>),
    renoirMapping(u"limit/ppt-fast-percent", u"utilization", Scope::Package, Unit::Percent, u"ppt_fast",
        QT_TRANSLATE_NOOP("RenoirPmReplay", "PPT Fast, % of limit"),
        renoirPart<&RenoirPmTable::pptFastWatts, &PmLimitReading::percentOfLimit>, u"ppt_fast_limit"),
    renoirMapping(u"limit/ppt-slow", u"power", Scope::Package, Unit::Watts, u"ppt_slow",
        QT_TRANSLATE_NOOP("RenoirPmReplay", "PPT Slow"), renoirPart<&RenoirPmTable::pptSlowWatts, &PmLimitReading::value>),
    renoirMapping(u"limit/ppt-slow-ceiling", u"power", Scope::Package, Unit::Watts, u"ppt_slow_limit",
        QT_TRANSLATE_NOOP("RenoirPmReplay", "PPT Slow limit"), renoirPart<&RenoirPmTable::pptSlowWatts, &PmLimitReading::limit>),
    renoirMapping(u"limit/ppt-slow-percent", u"utilization", Scope::Package, Unit::Percent, u"ppt_slow",
        QT_TRANSLATE_NOOP("RenoirPmReplay", "PPT Slow, % of limit"),
        renoirPart<&RenoirPmTable::pptSlowWatts, &PmLimitReading::percentOfLimit>, u"ppt_slow_limit"),
    renoirMapping(u"limit/stapm", u"power", Scope::Package, Unit::Watts, u"stapm",
        QT_TRANSLATE_NOOP("RenoirPmReplay", "STAPM"), renoirPart<&RenoirPmTable::stapmWatts, &PmLimitReading::value>),
    renoirMapping(u"limit/stapm-ceiling", u"power", Scope::Package, Unit::Watts, u"stapm_limit",
        QT_TRANSLATE_NOOP("RenoirPmReplay", "STAPM limit"), renoirPart<&RenoirPmTable::stapmWatts, &PmLimitReading::limit>),
    renoirMapping(u"limit/stapm-percent", u"utilization", Scope::Package, Unit::Percent, u"stapm",
        QT_TRANSLATE_NOOP("RenoirPmReplay", "STAPM, % of limit"),
        renoirPart<&RenoirPmTable::stapmWatts, &PmLimitReading::percentOfLimit>, u"stapm_limit"),
    renoirMapping(u"limit/tdc", u"current", Scope::CorePlane, Unit::Amperes, u"tdc",
        QT_TRANSLATE_NOOP("RenoirPmReplay", "CPU TDC"), renoirPart<&RenoirPmTable::tdcAmps, &PmLimitReading::value>),
    renoirMapping(u"limit/tdc-ceiling", u"current", Scope::CorePlane, Unit::Amperes, u"tdc_limit",
        QT_TRANSLATE_NOOP("RenoirPmReplay", "CPU TDC limit"), renoirPart<&RenoirPmTable::tdcAmps, &PmLimitReading::limit>),
    renoirMapping(u"limit/tdc-percent", u"utilization", Scope::CorePlane, Unit::Percent, u"tdc",
        QT_TRANSLATE_NOOP("RenoirPmReplay", "TDC limit usage"),
        renoirPart<&RenoirPmTable::tdcAmps, &PmLimitReading::percentOfLimit>, u"tdc_limit"),
    renoirMapping(u"limit/edc", u"current", Scope::CorePlane, Unit::Amperes, u"edc",
        QT_TRANSLATE_NOOP("RenoirPmReplay", "CPU EDC"), renoirPart<&RenoirPmTable::edcAmps, &PmLimitReading::value>),
    renoirMapping(u"limit/edc-ceiling", u"current", Scope::CorePlane, Unit::Amperes, u"edc_limit",
        QT_TRANSLATE_NOOP("RenoirPmReplay", "CPU EDC limit"), renoirPart<&RenoirPmTable::edcAmps, &PmLimitReading::limit>),
    renoirMapping(u"limit/edc-percent", u"utilization", Scope::CorePlane, Unit::Percent, u"edc",
        QT_TRANSLATE_NOOP("RenoirPmReplay", "EDC limit usage"),
        renoirPart<&RenoirPmTable::edcAmps, &PmLimitReading::percentOfLimit>, u"edc_limit"),
    renoirMapping(u"limit/thermal-ceiling", u"temperature", Scope::Package, Unit::Celsius, u"thermal_limit",
        QT_TRANSLATE_NOOP("RenoirPmReplay", "CPU thermal limit"), renoirScalar<&RenoirPmTable::thermalLimitCelsius>),
    renoirMapping(u"temperature/core-domain-max", u"temperature", Scope::CorePlane, Unit::Celsius, u"temperature_cpu_core_max",
        QT_TRANSLATE_NOOP("RenoirPmReplay", "CPU domain temperature (PM table)"), renoirScalar<&RenoirPmTable::coreDomainMaxCelsius>),
    renoirMapping(u"temperature/gfx-domain-max", u"temperature", Scope::Device, Unit::Celsius, u"temperature_gfx_max",
        QT_TRANSLATE_NOOP("RenoirPmReplay", "Graphics domain temperature (PM table)"), renoirScalar<&RenoirPmTable::gfxDomainMaxCelsius>),
    renoirMapping(u"temperature/soc-domain-max", u"temperature", Scope::SoC, Unit::Celsius, u"temperature_soc_max",
        QT_TRANSLATE_NOOP("RenoirPmReplay", "SoC domain temperature (PM table)"), renoirScalar<&RenoirPmTable::socDomainMaxCelsius>),
    renoirMapping(u"rail/cpu-power", u"power", Scope::CorePlane, Unit::Watts, u"svi2_core_power",
        QT_TRANSLATE_NOOP("RenoirPmReplay", "VDDCR CPU power (PM table)"),
        renoirPart<&RenoirPmTable::svi2Core, &RenoirPmSvi2Rail::powerWatts>),
    renoirMapping(u"rail/cpu-current", u"current", Scope::CorePlane, Unit::Amperes, u"svi2_core_current",
        QT_TRANSLATE_NOOP("RenoirPmReplay", "CPU telemetry current (PM table)"),
        renoirPart<&RenoirPmTable::svi2Core, &RenoirPmSvi2Rail::currentAmps>),
    renoirMapping(u"rail/soc-power", u"power", Scope::SoC, Unit::Watts, u"svi2_soc_power",
        QT_TRANSLATE_NOOP("RenoirPmReplay", "VDDCR SoC power (PM table)"),
        renoirPart<&RenoirPmTable::svi2Soc, &RenoirPmSvi2Rail::powerWatts>),
    renoirMapping(u"rail/soc-current", u"current", Scope::SoC, Unit::Amperes, u"svi2_soc_current",
        QT_TRANSLATE_NOOP("RenoirPmReplay", "SoC telemetry current (PM table)"),
        renoirPart<&RenoirPmTable::svi2Soc, &RenoirPmSvi2Rail::currentAmps>),
    renoirMapping(u"clock/fclk", u"frequency", Scope::Package, Unit::Megahertz, u"fclk",
        QT_TRANSLATE_NOOP("RenoirPmReplay", "Infinity Fabric clock (FCLK, PM table)"), renoirScalar<&RenoirPmTable::fabricTargetMHz>),
    renoirMapping(u"clock/uclk", u"frequency", Scope::Package, Unit::Megahertz, u"uclk",
        QT_TRANSLATE_NOOP("RenoirPmReplay", "Memory controller clock (UCLK, PM table)"),
        renoirScalar<&RenoirPmTable::memoryControllerTargetMHz>),
    renoirMapping(u"slot-", u"temperature", Scope::Core, Unit::Celsius, u"core_temperature_single_ccd",
        QT_TRANSLATE_NOOP("RenoirPmReplay", "Core temperature (SMU slot %1)"), renoirCoreTemperature, {}, 8),
};

const RenoirReplayMapping* renoirReplayMapping(const PmSensorChannel& channel)
{
    const auto match = std::ranges::find_if(renoirMappings, [&](const auto& mapping) {
        return &mapping.sensor == channel.mapping;
    });
    return match == std::end(renoirMappings) ? nullptr : match;
}
}

QList<PmSensorChannel> pmSensorChannels(const PayloadProfileState& payload, const TransportProfileState& transport,
                                      const pm::Format* format)
{
    QList<PmSensorChannel> channels;
    if (transport.status != ProfileStatus::Qualified)
        return channels;

    const auto append = [&](const SensorMapping& mapping, std::optional<int> index = std::nullopt) {
        if (auto id = mappedSensorId(mapping, index))
            channels.append({&mapping, index, std::move(*id), mapping.unit, standard});
    };
    if (payload.status == ProfileStatus::Qualified && payload.assembly == transport.assembly &&
        (!format || (format->key == pm::vermeerKey && format->formatRevision == payload.profile->formatRevision &&
                     format->exactBytes == payload.profile->payloadBytes))) {
        for (const auto& mapping : payloadSensorMappings(payload)) {
            if (!hasConfirmedInputs(mapping, *payload.profile, format))
                continue;
            if (mapping.binding == MappingBinding::Scalar)
                append(mapping);
            else
                for (int index = 0; index < mapping.channelCount; ++index)
                    append(mapping, index);
        }
    }
    if (const auto* fch = fchBaseClockMapping(transport))
        append(*fch);
    return channels;
}

QString pmSensorUnitSymbol(Unit unit)
{
    switch (unit) {
    case Unit::Watts: return u"W"_s;
    case Unit::Joules: return u"J"_s;
    case Unit::Celsius: return u"°C"_s;
    case Unit::Amperes: return u"A"_s;
    case Unit::Megahertz: return u"MHz"_s;
    case Unit::Percent: return u"%"_s;
    case Unit::Unitless: return {};
    case Unit::Volts: return u"V"_s;
    case Unit::GigabytesPerSecond: return u"GB/s"_s;
    case Unit::Bytes: return u"B"_s;
    }
    return {};
}

std::optional<double> pmSensorValue(const PmSensorChannel& channel, const PmTable* table,
                                  std::optional<double> baseClockMHz)
{
    const auto& mapping = *channel.mapping;
    if (mapping.calculation == MappingCalculation::FchRefClock)
        return baseClockMHz;
    if (!table)
        return std::nullopt;

    switch (mapping.calculation) {
    case MappingCalculation::None:
        return directValue(mapping.inputs.front(), channel, *table);
    case MappingCalculation::PercentOfLimit:
        if (mapping.inputs.front() == PayloadFieldKey::Ppt)
            return table->pptWatts.percentOfLimit;
        if (mapping.inputs.front() == PayloadFieldKey::Tdc)
            return table->tdcAmps.percentOfLimit;
        break;
    case MappingCalculation::EstimatedEdc:
        return table->estimatedEdcAmps.value;
    case MappingCalculation::EstimatedEdcPercent:
        return table->estimatedEdcAmps.percentOfLimit;
    case MappingCalculation::FchRefClock:
        break;
    }
    return std::nullopt;
}

QList<PmSensorChannel> renoirReplayChannels()
{
    QList<PmSensorChannel> channels;
    const auto* format = pm::builtinCatalog().resolve({0x17, 0x60, pm::Abi::HwinfoSnapshot, smu::renoirPmTableId}).format;
    if (!format)
        return channels;

    for (const auto& mapping : renoirMappings) {
        const auto& sensor = mapping.sensor;
        if (!confirmedField(*format, mapping.field, sensor.channelCount)
            || (!mapping.denominator.isEmpty() && !confirmedField(*format, mapping.denominator, 1)))
            continue;
        for (int slot = 0; slot < sensor.channelCount; ++slot) {
            const auto index = sensor.binding == MappingBinding::SmuSlot ? std::optional{slot} : std::nullopt;
            if (auto id = mappedSensorId(sensor, index))
                channels.append({&sensor, index, std::move(*id), sensor.unit, replayEligibility});
        }
    }
    return channels;
}

LocalizedText renoirReplayLabel(const PmSensorChannel& channel)
{
    const auto* mapping = renoirReplayMapping(channel);
    if (!mapping)
        return {};
    return {"RenoirPmReplay", mapping->label, channel.index ? QString::number(*channel.index) : QString{}};
}

std::optional<double> pmSensorValue(const PmSensorChannel& channel, const RenoirPmTable& table)
{
    const auto* mapping = renoirReplayMapping(channel);
    if (!mapping)
        return std::nullopt;
    return mapping->value(table, channel.index.value_or(0));
}
}
