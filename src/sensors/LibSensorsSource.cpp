#include "sensors/LibSensorsSource.h"
#include "sensors/CpuPlatformSnapshot.h"
#include "sensors/HardwareComponentDiscovery.h"
#include "sensors/RenoirGpuMetricsSource.h"
#include "sensors/SysfsInput.h"

#include <QDir>
#include <QCryptographicHash>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QLoggingCategory>
#include <QRegularExpression>
#include <QSet>
#include <sensors/error.h>
#include <sensors/sensors.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <tuple>

namespace lhm {
namespace {
Q_LOGGING_CATEGORY(sensorLog, "garant.hwmonitor.sensors.libsensors", QtInfoMsg)

// Chip and subfeature pointers are owned by libsensors and expire at cleanup.
// One live session owns the process-wide C API, including across rediscovery.
constinit std::atomic_flag sessionInUse = ATOMIC_FLAG_INIT;

// libsensors can recover from a syntax error and return success. The session
// owns the process-wide parse callback for the duration of sensors_init().
decltype(sensors_parse_error_wfn) previousParseError = nullptr;
bool configurationParseError = false;

void trackParseError(const char* error, const char* filename, int line)
{
    configurationParseError = true;
    if (previousParseError) {
        previousParseError(error, filename, line);
    }
}

class Session {
public:
    Session()
    {
        if (sessionInUse.test_and_set(std::memory_order_acquire)) {
            throw std::runtime_error(QT_TRANSLATE_NOOP("SensorDiagnostics", "libsensors already has an active session"));
        }
    }

    ~Session()
    {
        if (m_initialized) {
            sensors_cleanup();
        }
        sessionInUse.clear(std::memory_order_release);
    }

    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    bool reload(std::FILE* configuration)
    {
        if (m_initialized) {
            sensors_cleanup();
            m_initialized = false;
        }
        configurationParseError = false;
        previousParseError = std::exchange(sensors_parse_error_wfn, &trackParseError);
        const int result = sensors_init(configuration);
        sensors_parse_error_wfn = std::exchange(previousParseError, nullptr);
        if (result != 0) {
            throw std::runtime_error(sensors_strerror(result));
        }
        m_initialized = true;
        return !configurationParseError;
    }

private:
    bool m_initialized = false;
};

std::optional<QByteArray> readConfiguration(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return std::nullopt;
    }
    auto contents = file.readAll();
    return file.error() == QFileDevice::NoError ? std::optional{std::move(contents)} : std::nullopt;
}

std::optional<QList<QByteArray>> defaultConfiguration()
{
    const QDir etc(QStringLiteral("/etc"));
    const QDir snippets(etc.filePath(QStringLiteral("sensors.d")));
    if (!etc.isReadable() || (snippets.exists() && !snippets.isReadable())) {
        return std::nullopt;
    }
    auto primary = etc.filePath(QStringLiteral("sensors3.conf"));
    if (!QFileInfo::exists(primary)) {
        primary = etc.filePath(QStringLiteral("sensors.conf"));
    }
    QStringList files;
    if (QFileInfo::exists(primary)) {
        files.append(primary);
    }
    for (const auto& entry : snippets.entryInfoList(QDir::Files, QDir::Name)) {
        files.append(entry.absoluteFilePath());
    }
    QList<QByteArray> contents;
    for (const auto& path : files) {
        auto file = readConfiguration(path);
        if (!file) {
            return std::nullopt;
        }
        contents.append(std::move(*file));
    }
    return contents;
}

using ComputeFeatures = QHash<QString, QSet<QString>>;

QString takeConfigurationName(QString& rest)
{
    static const QRegularExpression name(R"conf(^\s*(?:"((?:[^"\\]|\\.)*)"|([A-Za-z0-9_]+)))conf");
    const auto match = name.match(rest);
    if (!match.hasMatch()) {
        return {};
    }
    rest.remove(0, match.capturedLength());
    if (match.capturedStart(2) >= 0) {
        return match.captured(2);
    }
    static const QRegularExpression escape(R"(\\(.))");
    // Control escapes can only produce an unrecognizable chip/feature name.
    return match.captured(1).replace(escape, QStringLiteral("\\1"));
}

std::optional<ComputeFeatures> configuredComputes(const std::optional<QList<QByteArray>>& files)
{
    if (!files) {
        return std::nullopt;
    }
    static const QRegularExpression lineSyntax(R"conf(^((?:[^"#]|"(?:[^"\\]|\\.)*")*)(?:#.*)?$)conf");
    ComputeFeatures computes;
    for (const auto& file : *files) {
        // A compute before a chip statement might inherit a section from another file.
        QStringList prefixes{QString{}};
        QString continued;
        for (const auto& line : QString::fromUtf8(file).split(u'\n')) {
            const auto syntax = lineSyntax.match(line);
            if (!syntax.hasMatch()) {
                return std::nullopt;
            }
            const auto part = syntax.capturedView(1).trimmed();
            if (part.endsWith(u'\\') && syntax.capturedEnd(1) == line.size()) {
                continued += part.chopped(1).toString() + u' ';
                continue;
            }
            QString statement = (std::exchange(continued, QString{}) + part).trimmed();
            if (statement.startsWith(u"chip")) {
                prefixes.clear();
                statement.remove(0, 4);
                while (!statement.trimmed().isEmpty()) {
                    const auto name = takeConfigurationName(statement);
                    sensors_chip_name parsed{};
                    if (name.isEmpty() || sensors_parse_chip_name(name.toUtf8().constData(), &parsed) != 0) {
                        return std::nullopt;
                    }
                    // An I2C bus alias in the config may differ from its detected number.
                    // Use the chip prefix as a conservative match across buses and addresses.
                    prefixes.append(QString::fromUtf8(parsed.prefix));
                    sensors_free_chip_name(&parsed);
                }
                if (prefixes.isEmpty()) {
                    return std::nullopt;
                }
            } else if (statement.startsWith(u"compute")) {
                statement.remove(0, 7);
                const auto feature = takeConfigurationName(statement);
                if (feature.isEmpty()) {
                    return std::nullopt;
                }
                for (const auto& prefix : prefixes) {
                    computes[prefix].insert(feature);
                }
            }
        }
    }
    return computes;
}

struct Measurement {
    const char* quantity;
    const char* unit;
    const char* sysfsUnit;
    bool average = false;
};

std::optional<Measurement> measurementFor(sensors_subfeature_type type)
{
    switch (type) {
    case SENSORS_SUBFEATURE_IN_INPUT: return Measurement{"voltage", "V", "mV"};
    case SENSORS_SUBFEATURE_IN_AVERAGE: return Measurement{"voltage", "V", "mV", true};
    case SENSORS_SUBFEATURE_FAN_INPUT: return Measurement{"fan", "RPM", "RPM"};
    case SENSORS_SUBFEATURE_TEMP_INPUT: return Measurement{"temperature", "°C", "m°C"};
    case SENSORS_SUBFEATURE_CURR_INPUT: return Measurement{"current", "A", "mA"};
    case SENSORS_SUBFEATURE_CURR_AVERAGE: return Measurement{"current", "A", "mA", true};
    case SENSORS_SUBFEATURE_POWER_INPUT: return Measurement{"power", "W", "µW"};
    case SENSORS_SUBFEATURE_POWER_AVERAGE: return Measurement{"power", "W", "µW", true};
    case SENSORS_SUBFEATURE_ENERGY_INPUT: return Measurement{"energy", "J", "µJ"};
    case SENSORS_SUBFEATURE_HUMIDITY_INPUT: return Measurement{"humidity", "%RH", "m%RH"};
#if SENSORS_API_VERSION >= 0x510
    case SENSORS_SUBFEATURE_FREQ_INPUT: return Measurement{"frequency", "Hz", "Hz"};
#endif
    default: return std::nullopt;
    }
}

bool isAuditedBoard()
{
    const auto root = QDir::cleanPath(qEnvironmentVariable("SENSORS_SYSFS_ROOT", QStringLiteral("/sys")));
    const auto dmi = root + QStringLiteral("/class/dmi/id/");
    using sysfsInput::readFile;
    return readFile(dmi + QStringLiteral("board_vendor"), 128).data.trimmed() == "Gigabyte Technology Co., Ltd."
        && readFile(dmi + QStringLiteral("board_name"), 128).data.trimmed() == "B550 AORUS PRO V2"
        && readFile(dmi + QStringLiteral("bios_version"), 128).data.trimmed() == "F18";
}

void applyBoardPresentation(SensorMetadata& metadata, const QString& hwmonPath)
{
    struct Channel {
        QStringView attribute;
        const char* label;
        const char* detail;
        QStringView driverLabel = {};
    };
    // Board channel maps agree on the thermistor input and tachometer headers.
    // For internal voltage inputs, require the label exported by it87 itself.
    static constexpr Channel channels[] = {
        {u"temp2_input", "EC_TEMP2", QT_TRANSLATE_NOOP("BoardPresentation",
            "Temperature at the external thermistor input (%1). A reading of −55 °C leaves the probe connection unknown.")},
        {u"temp3_input", QT_TRANSLATE_NOOP("BoardPresentation", "System 2"), QT_TRANSLATE_NOOP("BoardPresentation",
            "Motherboard temperature from %1. The exact sensor location is unknown.")},
        {u"in3_input", "AVCC (+3.3V)", QT_TRANSLATE_NOOP("BoardPresentation",
            "Internal analog supply voltage of the monitoring controller (%1)."), u"+3.3V"},
        {u"in7_input", "3VSB", QT_TRANSLATE_NOOP("BoardPresentation",
            "3.3 V standby supply voltage (%1)."), u"3VSB"},
        {u"in8_input", QT_TRANSLATE_NOOP("BoardPresentation", "RTC battery (VBAT)"), QT_TRANSLATE_NOOP("BoardPresentation",
            "RTC battery voltage (%1). The driver may report the power-on reading."), u"Vbat"},
        {u"fan1_input", "SYS_FAN5_PUMP", QT_TRANSLATE_NOOP("BoardPresentation",
            "Rotational speed from the header tachometer (%1).")},
        {u"fan2_input", "SYS_FAN6_PUMP", QT_TRANSLATE_NOOP("BoardPresentation",
            "Rotational speed from the header tachometer (%1). The cause of a 0 RPM reading is unknown.")},
        {u"fan3_input", "SYS_FAN4", QT_TRANSLATE_NOOP("BoardPresentation",
            "Rotational speed from the header tachometer (%1).")},
    };
    const auto* channel = std::ranges::find(channels, metadata.originalName, &Channel::attribute);
    if (channel == std::end(channels)) {
        const bool temperature = metadata.originalName == u"temp1_input";
        if (!temperature && (metadata.id.quantity != u"voltage" || metadata.id.channel.size() != 3
                            || metadata.id.channel.back() > u'6')) {
            return;
        }
        const auto* detail = temperature ? QT_TRANSLATE_NOOP("BoardPresentation",
            "Temperature reported by the driver (%1). The measurement location is unknown.")
            : metadata.originalName == u"in6_input" ? QT_TRANSLATE_NOOP("BoardPresentation",
                "Voltage reported by the driver (%1). The supply rail and the cause of a hardware alarm are unknown.")
            : QT_TRANSLATE_NOOP("BoardPresentation", "Voltage reported by the driver (%1). The supply rail is unknown.");
        metadata.userDescription = {"BoardPresentation", detail, metadata.originalName};
        // Keep the raw name used by the model to identify inputs of unknown purpose.
        if (metadata.name == metadata.id.channel) {
            metadata.localizedName = {"BoardPresentation", temperature
                ? QT_TRANSLATE_NOOP("BoardPresentation", "Temperature, input %1")
                : QT_TRANSLATE_NOOP("BoardPresentation", "Voltage, input %1"), metadata.id.channel.last(1)};
        }
        return;
    }
    const auto driverLabel = channel->driverLabel;
    if (!driverLabel.isEmpty()
        && sysfsInput::readFile(hwmonPath + u'/' + metadata.id.channel + QStringLiteral("_label"), 128).data.trimmed()
            != driverLabel.toUtf8()) {
        metadata.userDescription = {"BoardPresentation", QT_TRANSLATE_NOOP("BoardPresentation",
            "Voltage reported by the driver (%1). The supply rail is unknown."), metadata.originalName};
        return;
    }
    metadata.userDescription = {"BoardPresentation", channel->detail, metadata.originalName};
    if (metadata.name == (driverLabel.isEmpty() ? QStringView{metadata.id.channel} : driverLabel)) {
        metadata.name = QString::fromUtf8(channel->label);
        metadata.localizedName = {"BoardPresentation", channel->label};
    }
}

bool applyB350fPresentation(SensorMetadata& metadata, const QString& hwmonPath, bool asushw)
{
    using namespace Qt::StringLiterals;
    constexpr char context[] = "B350fPresentation";
    const auto quantity = QStringView(metadata.id.quantity);
    const bool adc = asushw && quantity == u"voltage";
    const auto* generic = quantity == u"fan" ? QT_TRANSLATE_NOOP("B350fPresentation", "Fan input %1")
        : quantity == u"temperature" ? QT_TRANSLATE_NOOP("B350fPresentation", "Temperature input %1")
        : adc ? QT_TRANSLATE_NOOP("B350fPresentation", "Voltage input %1") : nullptr;
    if (!generic)
        return false;

    const auto rawLabel = QString::fromUtf8(sysfsInput::readFile(
        hwmonPath + u'/' + metadata.id.channel + u"_label"_s, 128).data.trimmed());
    static const QRegularExpression separators(u"[\\s_]+"_s);
    auto label = rawLabel.toLower();
    label.remove(separators);
    struct Label {
        QStringView quantity;
        QStringView driverLabel;
        const char* text;
    };
    static constexpr Label names[]{
        {u"fan", u"cpufan", QT_TRANSLATE_NOOP("B350fPresentation", "CPU fan (CPU_FAN)")},
        {u"fan", u"cpuopt", QT_TRANSLATE_NOOP("B350fPresentation", "Optional CPU fan (CPU_OPT)")},
        {u"fan", u"aiopump", QT_TRANSLATE_NOOP("B350fPresentation", "AIO pump (AIO_PUMP)")},
        {u"temperature", u"motherboard", QT_TRANSLATE_NOOP("B350fPresentation", "Motherboard temperature")},
        {u"temperature", u"vrm", QT_TRANSLATE_NOOP("B350fPresentation", "VRM temperature")},
        {u"temperature", u"tsensor", QT_TRANSLATE_NOOP("B350fPresentation", "External temperature input (T_SENSOR)")},
    };
    const auto match = std::ranges::find_if(names, [&](const Label& entry) {
        return quantity == entry.quantity && label == entry.driverLabel;
    });
    static const QRegularExpression chassis(u"^(?:chassis|cha)fan([1-3])$"_s);
    const auto chassisLabel = quantity == u"fan" ? chassis.match(label) : QRegularExpressionMatch{};
    static const QRegularExpression inputNumber(u"[0-9]+$"_s);
    const auto number = inputNumber.match(metadata.id.channel).captured();
    const bool identified = match != std::end(names) || chassisLabel.hasMatch();
    const auto candidate = asushw && !identified ? asusB350fCandidateAssignment(metadata.originalName) : QStringView{};
    if (match != std::end(names)) {
        metadata.localizedName = {context, match->text};
    } else if (chassisLabel.hasMatch()) {
        metadata.localizedName = {context, QT_TRANSLATE_NOOP("B350fPresentation", "Chassis fan %1 (CHA_FAN%1)"),
                                  chassisLabel.captured(1)};
    } else {
        metadata.localizedName = {context, generic, number};
    }
    metadata.name = identified ? metadata.localizedName.translated() : metadata.id.channel;
    if (!candidate.isEmpty()) {
        metadata.localizedName = {context, QT_TRANSLATE_NOOP("B350fPresentation", "%1"), candidate.toString()};
    }
    if (adc) {
        metadata.userDescription = {context, candidate.isEmpty()
            ? QT_TRANSLATE_NOOP("B350fPresentation", "Voltage at the ADC input. The supply rail and divider are unknown.")
            : QT_TRANSLATE_NOOP("B350fPresentation", "Voltage at the ADC input. The probable rail is %1. Its assignment and divider are unverified."),
            candidate.toString()};
    } else if (!candidate.isEmpty()) {
        metadata.userDescription = {context, QT_TRANSLATE_NOOP("B350fPresentation", "Probable assignment: %1. The physical assignment is unverified."),
                                    candidate.toString()};
    } else {
        metadata.userDescription = identified
            ? LocalizedText{context, QT_TRANSLATE_NOOP("B350fPresentation", "Driver-labeled motherboard input (%1)."), rawLabel}
            : LocalizedText{context, QT_TRANSLATE_NOOP("B350fPresentation", "Motherboard input %1. Its physical assignment is unknown."),
                            metadata.id.channel};
    }
    metadata.semanticCaveat = {"SensorTreeModel", QT_TRANSLATE_NOOP("SensorTreeModel",
        "Experimental reading. Its accuracy may depend on the hardware, firmware and data source.")};
    metadata.eligibility = {telemetry::SensorQualification::ExperimentalApproved, true, telemetry::Qualification::Confirmed};
    return true;
}

void applyRenoirPresentation(SensorMetadata& metadata, const std::optional<ProcessorComponentBinding>& processor)
{
    using Domain = SensorPhysicalDomain;
    using Group = SensorDisplayGroup;
    struct Channel {
        QStringView attribute;
        const char* name;
        const char* description;
        Domain domain;
        Group group = Group::Automatic;
        const char* nameContext = "RadeonPresentation";
    };
    // Use the Renoir SMU mappings behind these fixed AMDGPU hwmon channels.
    static constexpr Channel channels[]{
        {u"temp1_input", QT_TRANSLATE_NOOP("RadeonPresentation", "GPU temperature"),
            QT_TRANSLATE_NOOP("RadeonPresentation", "Temperature in degrees Celsius from the main sensor on the graphics die."),
            Domain::IntegratedGpu},
        {u"temp2_input", QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "SoC temperature"),
            QT_TRANSLATE_NOOP("RadeonPresentation", "Temperature of the processor’s SoC in degrees Celsius."),
            Domain::CpuSoc, Group::CpuTemperature, "RenoirGpuMetricsSource"},
        {u"in0_input", QT_TRANSLATE_NOOP("RadeonPresentation", "GPU core voltage (VDDGFX)"),
            QT_TRANSLATE_NOOP("RadeonPresentation", "Voltage in volts on the integrated graphics supply rail."), Domain::IntegratedGpu},
        {u"in1_input", QT_TRANSLATE_NOOP("RadeonPresentation", "SoC voltage (VDDNB)"),
            QT_TRANSLATE_NOOP("RadeonPresentation", "Voltage in volts on the processor’s SoC supply rail."),
            Domain::CpuSoc, Group::RailPower},
        {u"power1_input", QT_TRANSLATE_NOOP("RadeonPresentation", "APU package power"),
            QT_TRANSLATE_NOOP("RadeonPresentation",
                "Current power in watts for the processor package, including the CPU and integrated graphics."),
            Domain::CpuPackage, Group::Power},
        {u"freq1_input", QT_TRANSLATE_NOOP("RadeonPresentation", "GPU core clock"),
            QT_TRANSLATE_NOOP("RadeonPresentation", "Current clock frequency of the integrated graphics and compute engine, in megahertz."),
            Domain::IntegratedGpu},
        {u"freq2_input", QT_TRANSLATE_NOOP("RenoirGpuMetricsSource", "Fabric clock (FCLK)"),
            QT_TRANSLATE_NOOP("RadeonPresentation", "Current clock frequency of the Infinity Fabric interconnect, in megahertz."),
            Domain::CpuFabric, Group::Frequency, "RenoirGpuMetricsSource"},
    };
    const auto* channel = std::ranges::find(channels, metadata.originalName, &Channel::attribute);
    if (channel != std::end(channels)) {
        metadata.localizedName = {channel->nameContext, channel->name};
        metadata.userDescription = {"RadeonPresentation", channel->description};
        metadata.displayFrequencyInMHz = channel->attribute == u"freq1_input";
        metadata.physicalLocation = SensorPhysicalLocation{channel->domain,
            processor ? std::optional{processor->package} : std::nullopt};
        if (processor && channel->group != Group::Automatic) {
            metadata.placement = SensorPlacement{processor->component, channel->group};
        }
    }
}

void applyAsusFanPresentation(SensorMetadata& metadata, const SensorComponent& board, QByteArrayView driverLabel)
{
    if (metadata.originalName == u"fan1_input" && driverLabel == "cpu_fan") {
        metadata.localizedName = {"AsusPresentation", QT_TRANSLATE_NOOP("AsusPresentation", "CPU fan")};
        metadata.userDescription = {"AsusPresentation",
            QT_TRANSLATE_NOOP("AsusPresentation", "CPU fan speed in revolutions per minute.")};
    } else if (metadata.originalName == u"fan2_input" && driverLabel == "gpu_fan") {
        metadata.localizedName = {"AsusPresentation", QT_TRANSLATE_NOOP("AsusPresentation", "Graphics card fan")};
        metadata.userDescription = {"AsusPresentation",
            QT_TRANSLATE_NOOP("AsusPresentation", "Graphics card fan speed in revolutions per minute.")};
    } else {
        return;
    }
    metadata.physicalComponent = board;
}

std::optional<CpuSensorLocation> coretempCoreLocation(const CoretempTemperature& binding,
                                                     const CpuPlatformSnapshot& snapshot)
{
    if (!binding.package || !binding.core) {
        return std::nullopt;
    }
    const CpuPhysicalCore* match = nullptr;
    for (const auto& cpu : snapshot.cpus) {
        if (cpu.online.value != true || cpu.package.value != binding.package) {
            continue;
        }
        if (cpu.core.origin != CpuFieldOrigin::Sysfs) {
            return std::nullopt;
        }
        if (cpu.core.value == binding.core) {
            // The existing heat map uses (package, core). Avoid conflating cores on different dies.
            if (!cpu.physicalCore || (match && *match != *cpu.physicalCore)) {
                return std::nullopt;
            }
            match = &*cpu.physicalCore;
        }
    }
    return match ? std::optional{CpuSensorLocation{CpuSensorLocation::Core, match->core, match->package}} : std::nullopt;
}

using Bound = std::optional<SensorThreshold> SensorThresholds::*;

Bound boundFor(sensors_subfeature_type type)
{
    switch (type) {
    case SENSORS_SUBFEATURE_TEMP_MIN:
    case SENSORS_SUBFEATURE_IN_MIN:
    case SENSORS_SUBFEATURE_FAN_MIN:
        return &SensorThresholds::lower;
    case SENSORS_SUBFEATURE_TEMP_MAX:
    case SENSORS_SUBFEATURE_IN_MAX:
    case SENSORS_SUBFEATURE_FAN_MAX:
        return &SensorThresholds::upper;
    case SENSORS_SUBFEATURE_TEMP_LCRIT:
    case SENSORS_SUBFEATURE_IN_LCRIT:
        return &SensorThresholds::criticalLower;
    case SENSORS_SUBFEATURE_TEMP_CRIT:
    case SENSORS_SUBFEATURE_IN_CRIT:
        return &SensorThresholds::criticalUpper;
    default:
        return nullptr;
    }
}

enum class DriverFlag { Alarm, Fault };

std::optional<DriverFlag> driverFlagFor(sensors_subfeature_type type)
{
    switch (type) {
    case SENSORS_SUBFEATURE_TEMP_ALARM:
    case SENSORS_SUBFEATURE_TEMP_MIN_ALARM:
    case SENSORS_SUBFEATURE_TEMP_MAX_ALARM:
    case SENSORS_SUBFEATURE_TEMP_LCRIT_ALARM:
    case SENSORS_SUBFEATURE_TEMP_CRIT_ALARM:
    case SENSORS_SUBFEATURE_TEMP_EMERGENCY_ALARM:
    case SENSORS_SUBFEATURE_IN_ALARM:
    case SENSORS_SUBFEATURE_IN_MIN_ALARM:
    case SENSORS_SUBFEATURE_IN_MAX_ALARM:
    case SENSORS_SUBFEATURE_IN_LCRIT_ALARM:
    case SENSORS_SUBFEATURE_IN_CRIT_ALARM:
    case SENSORS_SUBFEATURE_FAN_ALARM:
    case SENSORS_SUBFEATURE_FAN_MIN_ALARM:
    case SENSORS_SUBFEATURE_FAN_MAX_ALARM:
        return DriverFlag::Alarm;
    case SENSORS_SUBFEATURE_TEMP_FAULT:
    case SENSORS_SUBFEATURE_FAN_FAULT:
        return DriverFlag::Fault;
    default:
        return std::nullopt;
    }
}

bool documentedBound(QStringView prefix, QStringView feature, sensors_subfeature_type input, Bound bound)
{
    // A sysfs suffix or user-facing board label alone does not identify the measured quantity.
    if (input == SENSORS_SUBFEATURE_TEMP_INPUT) {
        const bool high = bound == &SensorThresholds::upper || bound == &SensorThresholds::criticalUpper;
        if (prefix == u"coretemp" || (prefix == u"k10temp" && feature == u"temp1")) {
            return high;
        }
        if (prefix == u"nvme") {
            return bound == &SensorThresholds::lower || bound == &SensorThresholds::upper
                || (feature == u"temp1" && bound == &SensorThresholds::criticalUpper);
        }
        return prefix == u"drivetemp" && feature == u"temp1";
    }
    if (input == SENSORS_SUBFEATURE_IN_INPUT) {
        return prefix == u"lm25066" && feature == u"in1"
            && (bound == &SensorThresholds::lower || bound == &SensorThresholds::upper);
    }
    return input == SENSORS_SUBFEATURE_FAN_INPUT && prefix == u"it8792" && bound == &SensorThresholds::lower;
}

bool hasStandardScaling(const QString& path, const sensors_subfeature& input,
                        const sensors_subfeature& bound, double value)
{
    if (input.mapping != bound.mapping || ((input.flags ^ bound.flags) & SENSORS_COMPUTE_MAPPING)) {
        return false;
    }
    // Read the original fixed-point value once on discovery. The caller has
    // already excluded configured computations on this feature.
    QFile file(path + QLatin1Char('/') + QString::fromUtf8(bound.name));
    if (!file.open(QIODevice::ReadOnly)) {
        return false;
    }
    bool valid = false;
    const auto raw = file.readLine(64).trimmed().toLongLong(&valid);
    const double scale = input.type == SENSORS_SUBFEATURE_FAN_INPUT ? 1.0 : 1000.0;
    return valid && static_cast<double>(raw) / scale == value;
}

bool nvmeTemperatureIsComparable(double value)
{
    // NVMe Temperature Threshold feature: default endpoints are 0 K and 65535 K.
    return value > -273.15 && value < 65261.85;
}

bool activeBound(QStringView prefix, sensors_subfeature_type input, double value)
{
    if (input == SENSORS_SUBFEATURE_FAN_INPUT || input == SENSORS_SUBFEATURE_IN_INPUT) {
        return value > 0.0;
    }
    if (prefix == u"nvme") {
        return nvmeTemperatureIsComparable(value);
    }
    return prefix == u"drivetemp" ? value > -273.15 : value > 0.0;
}

bool ordered(const std::optional<SensorThreshold>& first, const std::optional<SensorThreshold>& second, bool strict)
{
    if (!first || !second || !first->applicable || !second->applicable) {
        return true;
    }
    return strict ? first->value < second->value : first->value <= second->value;
}

void disableContradictoryBounds(SensorThresholds& limits)
{
    const auto& [source, lower, upper, criticalLower, criticalUpper] = limits;
    if (ordered(lower, upper, true) && ordered(criticalLower, criticalUpper, true)
        && ordered(lower, criticalUpper, true) && ordered(criticalLower, upper, true)
        && ordered(criticalLower, lower, false) && ordered(upper, criticalUpper, false)) {
        return;
    }
    for (auto* bound : {&limits.lower, &limits.upper, &limits.criticalLower, &limits.criticalUpper}) {
        if (*bound) {
            (*bound)->applicable = false;
        }
    }
}

std::optional<SensorThresholds> discoverBounds(const sensors_chip_name& chip, const QString& path,
                                              QStringView prefix, QStringView feature,
                                              const sensors_subfeature& input, const Measurement& measurement,
                                              const QList<const sensors_subfeature*>& bounds, bool standardConfig)
{
    SensorThresholds limits;
    bool found = false;
    for (const auto* sub : bounds) {
        double value = std::numeric_limits<double>::quiet_NaN();
        if (sensors_get_value(&chip, sub->number, &value) != 0 || !std::isfinite(value)) {
            continue;
        }
        const auto bound = boundFor(sub->type);
        const bool confirmed = standardConfig && documentedBound(prefix, feature, input.type, bound)
            && hasStandardScaling(path, input, *sub, value);
        const bool inclusive = input.type == SENSORS_SUBFEATURE_TEMP_INPUT;
        limits.*bound = SensorThreshold{QString::fromUtf8(sub->name), QString::fromUtf8(measurement.sysfsUnit),
                                        QString::fromUtf8(measurement.unit), value, confirmed,
                                        confirmed && activeBound(prefix, input.type, value), inclusive};
        found = true;
    }
    if (!found) {
        return std::nullopt;
    }
    limits.source = QStringLiteral("libsensors");
    disableContradictoryBounds(limits);
    return limits;
}

struct FlagSubfeature {
    QString attribute;
    int number;
};

QList<SensorHardwareFlag> readFlags(const sensors_chip_name* chip, const QList<FlagSubfeature>& flags)
{
    QList<SensorHardwareFlag> result;
    result.reserve(flags.size());
    for (const auto& flag : flags) {
        std::optional<bool> active;
        double value = std::numeric_limits<double>::quiet_NaN();
        if (chip && sensors_get_value(chip, flag.number, &value) == 0 && (value == 0.0 || value == 1.0)) {
            active = value == 1.0;
        }
        result.append({flag.attribute, active});
    }
    return result;
}

QString displayName(const sensors_chip_name& chip, const QString& prefix)
{
    char name[256];
    const int length = sensors_snprintf_chip_name(name, sizeof(name), &chip);
    if (length > 0 && static_cast<size_t>(length) < sizeof(name)) {
        return QString::fromUtf8(name, length);
    }
    return prefix;
}

QString boardControllerName(const QString& prefix)
{
    if (prefix == u"it8665")
        return QStringLiteral("ITE IT8665E");
    if (prefix == u"it8688")
        return QStringLiteral("ITE IT8688E");
    if (prefix == u"it8792")
        return QStringLiteral("ITE IT8792E/IT8795E");
    if (prefix == u"asus")
        return QStringLiteral("ASUS WMI");
    return prefix;
}

void readBoardChannel(SensorReading& reading, const QString& hwmon, const QString& attribute, bool pwm)
{
    const auto path = hwmon + u'/' + attribute;
    const auto input = sysfsInput::readFile(path, 128);
    const auto code = input.status == SensorStatus::Fresh ? sysfsInput::unsignedNumber<unsigned>(input.data)
                                                         : std::nullopt;
    if (!code || *code > (pwm ? 255U : 1U)) {
        if (!pwm && input.status != SensorStatus::Unavailable) {
            reading.status = SensorStatus::Error;
        }
        return;
    }
    reading.status = SensorStatus::Fresh;
    reading.sampledAt = std::chrono::steady_clock::now();
    reading.receivedAt = QDateTime::currentDateTimeUtc();
    if (pwm) {
        reading.value = *code * 100.0 / 255;
        const auto optionalAttribute = [&](const QString& suffix) -> std::optional<unsigned> {
            const auto extra = sysfsInput::readFile(path + suffix, 128);
            return extra.status == SensorStatus::Fresh ? sysfsInput::unsignedNumber<unsigned>(extra.data)
                                                      : std::nullopt;
        };
        reading.pwmDetails = PwmDetails{optionalAttribute(QStringLiteral("_enable")),
                                       optionalAttribute(QStringLiteral("_freq"))};
    } else {
        const bool active = *code == 1;
        reading.raw = ChassisIntrusion{active};
        reading.hardwareAlarms.append({attribute, active});
    }
}
}

QMap<QString, CoretempTemperature> coretempTemperatureBindings(const QString& hwmonPath,
    const CpuPlatformSnapshot& snapshot, const std::function<bool()>& cancelled)
{
    using Scope = CoretempTemperature::Scope;
    static const QRegularExpression labelAttribute(QStringLiteral(R"(\A(temp[1-9][0-9]*)_label\z)"));
    const auto location = stableHwmonTopology(hwmonDevicePath(hwmonPath), QStringLiteral("coretemp"));
    const auto platformZone = sysfsInput::numbered(location.toLatin1(), "platform/coretemp.");
    std::optional<int> zone = platformZone;
    std::optional<int> legacyPackage;
    QSet<int> coreIds;
    QMap<QString, CoretempTemperature> bindings;
    bool packageLabelSeen = false;
    bool conflictingLabels = false;
    const QDir hwmon(hwmonPath);
    const auto attributes = hwmon.entryList({QStringLiteral("temp*_label")}, QDir::Files | QDir::System, QDir::Unsorted);
    for (const auto& attribute : attributes) {
        if (cancelled && cancelled()) {
            return {};
        }
        const auto match = labelAttribute.match(attribute);
        if (!match.hasMatch()) {
            continue;
        }
        const auto input = match.captured(1) + QStringLiteral("_input");
        if (!hwmon.exists(input)) {
            continue;
        }
        const auto label = sysfsInput::readFile(hwmon.filePath(attribute), 128);
        if (label.status != SensorStatus::Fresh) {
            continue;
        }
        const auto bytes = label.data.trimmed();
        if (const auto core = sysfsInput::numbered(bytes, "Core ")) {
            conflictingLabels |= coreIds.contains(*core);
            coreIds.insert(*core);
            bindings.insert(input, {Scope::PhysicalCore, QString::fromLatin1(bytes), {}, {}, {}, core});
            continue;
        }
        const auto physical = sysfsInput::numbered(bytes, "Physical id ");
        const auto package = physical ? physical : sysfsInput::numbered(bytes, "Package id ");
        if (!package) {
            continue;
        }
        conflictingLabels |= packageLabelSeen || (zone && zone != package);
        packageLabelSeen = true;
        zone = package;
        legacyPackage = physical;
        bindings.insert(input, {Scope::Package, QString::fromLatin1(bytes)});
    }
    for (auto& binding : bindings) {
        binding.zone = conflictingLabels ? platformZone : zone;
    }
    if (bindings.isEmpty() || conflictingLabels || !snapshot.coherent || !snapshot.online.value
        || snapshot.online.origin != CpuFieldOrigin::Sysfs) {
        return bindings;
    }

    struct Package {
        QSet<int> cores;
        QMap<int, QSet<int>> dies;
        bool missingCore = false;
        bool missingDie = false;
    };
    QMap<int, Package> topology;
    for (const int number : *snapshot.online.value) {
        if (cancelled && cancelled()) {
            return {};
        }
        const auto cpu = snapshot.cpus.constFind(number);
        if (cpu == snapshot.cpus.cend() || cpu->online.value != true || cpu->package.origin != CpuFieldOrigin::Sysfs
            || cpu->packageSiblings.origin == CpuFieldOrigin::Conflict) {
            return bindings;
        }
        auto& package = topology[*cpu->package.value];
        const bool knownCore = cpu->core.origin == CpuFieldOrigin::Sysfs;
        const bool knownDie = cpu->die.origin == CpuFieldOrigin::Sysfs;
        package.missingCore |= !knownCore;
        package.missingDie |= !knownDie;
        if (knownCore) {
            package.cores.insert(*cpu->core.value);
        }
        if (knownDie) {
            auto& cores = package.dies[*cpu->die.value];
            if (knownCore) {
                cores.insert(*cpu->core.value);
            }
        }
    }
    const auto fits = [&](const QSet<int>& cores) {
        return std::ranges::all_of(coreIds, [&](int core) { return cores.contains(core); });
    };
    // "Package id N" and coretemp.N identify an internal logical zone. Only the
    // legacy "Physical id N" label identifies a physical package directly.
    auto selectedPackage = topology.cend();
    for (auto package = topology.cbegin(); package != topology.cend(); ++package) {
        if ((legacyPackage && package.key() != *legacyPackage) || (!package->missingCore && !fits(package->cores))) {
            continue;
        }
        if (selectedPackage != topology.cend()) {
            return bindings;
        }
        selectedPackage = package;
    }
    if (selectedPackage == topology.cend() || (!legacyPackage && !fits(selectedPackage->cores))) {
        return bindings;
    }

    std::optional<int> die;
    if (!selectedPackage->missingDie && (coreIds.isEmpty() || !selectedPackage->missingCore)) {
        for (auto candidate = selectedPackage->dies.cbegin(); candidate != selectedPackage->dies.cend(); ++candidate) {
            if (!fits(candidate.value())) {
                continue;
            }
            if (die) {
                die.reset();
                break;
            }
            die = candidate.key();
        }
    }
    for (auto& binding : bindings) {
        if (!binding.core || selectedPackage->cores.contains(*binding.core)) {
            binding.package = selectedPackage.key();
            binding.die = die;
        }
    }
    return bindings;
}

struct LibSensorsSource::State {
    struct Channel {
        SensorId id;
        QString rawName;
        QString unit;
        int subfeature;
        sensors_subfeature_type type;
        bool standardConfig;
        std::optional<SensorThresholds> thresholds;
        QList<FlagSubfeature> alarms;
        QList<FlagSubfeature> faults;
        telemetry::SensorEligibility eligibility = {};
        bool rawAdc = false;
    };

    struct Chip {
        const sensors_chip_name* handle;
        QString path;
        QString canonicalPath;
        QString prefix;
        QList<Channel> channels;
    };

    Session session;
    QList<Chip> chips;
};

LibSensorsSource::LibSensorsSource() = default;
LibSensorsSource::LibSensorsSource(QString configurationFile) : m_configurationFile(std::move(configurationFile)) {}
LibSensorsSource::~LibSensorsSource() = default;

QString LibSensorsSource::sourceId() const
{
    return QStringLiteral("libsensors");
}

std::chrono::milliseconds LibSensorsSource::pollInterval() const
{
    return std::chrono::milliseconds{1000};
}

QList<SensorMetadata> LibSensorsSource::discover()
{
    if (!m_state) {
        m_state = std::make_unique<State>();
    }
    m_state->chips.clear();
    std::optional<ComputeFeatures> computes;
    QCryptographicHash configurationHash(QCryptographicHash::Sha256);
    try {
        if (m_configurationFile.isEmpty()) {
            const auto configuration = defaultConfiguration();
            if (m_state->session.reload(nullptr) && configuration && configuration == defaultConfiguration()) {
                computes = configuredComputes(configuration);
                for (const auto& file : *configuration) {
                    configurationHash.addData(file);
                    configurationHash.addData(QByteArrayView("\0", 1));
                }
            }
        } else {
            auto contents = readConfiguration(m_configurationFile);
            if (!contents) {
                throw std::runtime_error(sensors_strerror(-SENSORS_ERR_ACCESS_R));
            }
            const auto close = [](std::FILE* file) { std::fclose(file); };
            const std::unique_ptr<std::FILE, decltype(close)> configuration(
                ::fmemopen(contents->data(), static_cast<size_t>(contents->size()), "r"), close);
            if (!configuration) {
                throw std::runtime_error(sensors_strerror(-SENSORS_ERR_ACCESS_R));
            }
            if (m_state->session.reload(configuration.get())) {
                computes = configuredComputes(QList<QByteArray>{*contents});
                configurationHash.addData(*contents);
            }
        }
    } catch (...) {
        m_state.reset();
        throw;
    }

    QList<SensorMetadata> metadata;
    QSet<QString> seen;
    const auto root = QDir::cleanPath(qEnvironmentVariable("SENSORS_SYSFS_ROOT", QStringLiteral("/sys")));
    const auto proc = root == u"/sys" ? QStringLiteral("/proc") : root + QStringLiteral("/proc");
    std::optional<bool> renoirCpu;
    std::optional<CpuPlatformSnapshot> cpuTopology;
    QMap<int, SensorComponent> cpuPackages;
    int chipIndex = 0;
    while (const auto* chip = sensors_get_detected_chips(nullptr, &chipIndex)) {
        const auto prefix = QString::fromUtf8(chip->prefix);
        const auto path = QFile::decodeName(chip->path);
        const auto canonical = QFileInfo(path).canonicalFilePath();
        const auto device = canonical.isEmpty() ? QString{} : hwmonDevicePath(canonical);
        const auto location = stableHwmonTopology(device, prefix);
        if (location.isEmpty()) {
            qCDebug(sensorLog) << "Skipping a chip without stable topology:" << prefix;
            continue;
        }
        const auto component = prefix + QLatin1Char('@') + location;
        const auto chipName = displayName(*chip, prefix);
        const auto b350f = asusB350fBoard(root, device, location, prefix);
        const auto physical = b350f ? *b350f : identifyHardwareComponent(device, location, prefix, chipName);
        const bool renoirGpu = prefix == u"amdgpu" && physical.kind == SensorComponentKind::Graphics;
        if (renoirGpu && !renoirCpu) {
            renoirCpu = RenoirGpuMetricsSource::recognizesCpu(proc);
        }
        const auto renoirProcessor = renoirGpu && renoirCpu.value_or(false)
            ? integratedGpuProcessor(root, proc, device) : std::nullopt;
        const bool auditedBoard = prefix == u"it8792" && location == u"platform/it87.2656" && isAuditedBoard();
        const auto asus = prefix == u"asus" ? asusG713icBoard(location) : std::nullopt;
        const auto controllerName = physical.kind == SensorComponentKind::Motherboard || asus
            ? boardControllerName(prefix) : QString{};
        const auto controllerDriver = controllerName.isEmpty() ? QString{}
            : QFileInfo(QFileInfo(device + QStringLiteral("/driver")).canonicalFilePath()).fileName();
        const bool b350fAsushw = b350f && controllerDriver == u"lhm_it8665_wmi";
        const auto describeBoardController = [&](SensorMetadata& row) {
            if (row.physicalComponent && row.physicalComponent->kind == SensorComponentKind::Motherboard) {
                row.boardControllerName = controllerName;
                row.boardControllerDriver = controllerDriver;
            }
        };
        State::Chip detected{chip, path, canonical, prefix, {}};
        const QSet<QString> chipComputes = computes ? computes->value(prefix) : QSet<QString>{};
        const QSet<QString> wildcardComputes = computes ? computes->value(QString{}) : QSet<QString>{};
        const auto boardReader = (controllerDriver.isEmpty() ? prefix : controllerDriver)
            + (b350f ? QStringLiteral("/b350-f") : auditedBoard ? QStringLiteral("/b550-aorus-pro-v2") : QString{});
        QMap<QString, CoretempTemperature> coretemp;
        if (prefix == u"coretemp") {
            if (!cpuTopology) {
                cpuTopology = readCpuPlatformSnapshot(root, QString{});
                QMap<int, LogicalCpuTopology> logical;
                for (auto cpu = cpuTopology->cpus.cbegin(); cpu != cpuTopology->cpus.cend(); ++cpu) {
                    logical.insert(cpu.key(), {cpu.key(), cpu->package.value, cpu->core.value, cpu->online.value});
                }
                cpuPackages = processorPackages(root, readProcessorInfo(proc), logical, QStringLiteral("system-telemetry"));
            }
            coretemp = coretempTemperatureBindings(canonical, *cpuTopology);
        }

        int featureIndex = 0;
        while (const auto* feature = sensors_get_features(chip, &featureIndex)) {
            const auto featureName = QString::fromUtf8(feature->name);
            const sensors_subfeature* selected = nullptr;
            std::optional<Measurement> measurement;
            QList<const sensors_subfeature*> bounds;
            QList<FlagSubfeature> alarms;
            QList<FlagSubfeature> faults;
            int subfeatureIndex = 0;
            while (const auto* sub = sensors_get_all_subfeatures(chip, feature, &subfeatureIndex)) {
                if (!(sub->flags & SENSORS_MODE_R)) {
                    continue;
                }
                const auto candidate = measurementFor(sub->type);
                if (candidate && (!measurement || measurement->average)) {
                    selected = sub;
                    measurement = candidate;
                } else if (boundFor(sub->type)) {
                    bounds.append(sub);
                } else if (const auto flag = driverFlagFor(sub->type)) {
                    auto& destination = *flag == DriverFlag::Alarm ? alarms : faults;
                    destination.append({QString::fromUtf8(sub->name), sub->number});
                } else if (sub->type == SENSORS_SUBFEATURE_UNKNOWN) {
                    qCDebug(sensorLog) << "Unclassified channel:" << featureName << sub->name;
                }
            }
            if (!selected) {
                continue;
            }
            const bool rawAdc = b350fAsushw && selected->type == SENSORS_SUBFEATURE_IN_INPUT;
            if (b350f && !rawAdc && (selected->type == SENSORS_SUBFEATURE_IN_INPUT
                                   || selected->type == SENSORS_SUBFEATURE_IN_AVERAGE)) {
                continue;
            }
            const auto key = component + QLatin1Char('\0') + featureName;
            if (seen.contains(key)) {
                continue;
            }
            seen.insert(key);

            const std::unique_ptr<char, decltype(&std::free)> label(sensors_get_label(chip, feature), &std::free);
            const auto text = QString::fromUtf8(label.get());
            const SensorId id{sourceId(), component, featureName, QString::fromLatin1(measurement->quantity)};
            const auto rawName = QString::fromUtf8(selected->name);
            const auto unit = QString::fromUtf8(rawAdc ? measurement->sysfsUnit : measurement->unit);
            metadata.append({id, text.isEmpty() ? featureName : text, chipName, sourceId(),
                             rawName, unit, QString::fromUtf8(measurement->sysfsUnit), physical});
            const bool experimental = b350f && applyB350fPresentation(metadata.last(), path, b350fAsushw);
            if (experimental && b350fAsushw) {
                metadata.last().eligibility.enabledByDefault = true;
            }
            if (const auto binding = coretemp.constFind(rawName); binding != coretemp.cend()) {
                auto& row = metadata.last();
                row.coretempTemperature = binding.value();
                row.cpuLocation = coretempCoreLocation(binding.value(), *cpuTopology);
                if (binding->package && cpuPackages.contains(*binding->package)) {
                    row.physicalComponent = cpuPackages.value(*binding->package);
                    row.displayOrder = binding->core;
                }
                row.userDescription = {"LibSensorsSource", binding->scope == CoretempTemperature::Scope::Package
                    ? QT_TRANSLATE_NOOP("LibSensorsSource", "Package temperature reported by the Intel coretemp driver.")
                    : QT_TRANSLATE_NOOP("LibSensorsSource", "Physical core temperature reported by the Intel coretemp driver.")};
            }
            if (renoirGpu) {
                applyRenoirPresentation(metadata.last(), renoirProcessor);
            }
            if (physical.kind == SensorComponentKind::Network && rawName == u"temp1_input") {
                if (prefix == u"mt7921_phy0") {
                    metadata.last().localizedName = {"NetworkPresentation",
                        QT_TRANSLATE_NOOP("NetworkPresentation", "Wi-Fi adapter temperature")};
                    metadata.last().userDescription = {"NetworkPresentation", QT_TRANSLATE_NOOP("NetworkPresentation",
                        "Temperature reported by the sensor on the MediaTek MT7921 Wi-Fi adapter.")};
                } else if (isRtl8125(device)) {
                    metadata.last().localizedName = {"NetworkPresentation",
                        QT_TRANSLATE_NOOP("NetworkPresentation", "Network adapter temperature")};
                    metadata.last().userDescription = {"NetworkPresentation", QT_TRANSLATE_NOOP("NetworkPresentation",
                        "Temperature reported by the sensor on the network adapter.")};
                }
            }
            if (selected->type == SENSORS_SUBFEATURE_TEMP_INPUT && (prefix == u"nvme" || prefix == u"drivetemp")) {
                // Linux exposes NVMe temperature sensor 1 as temp2_input.
                const int channel = prefix == u"nvme" ? QStringView(featureName).mid(4).toInt() : 0;
                auto& detail = metadata.last().detail;
                if (channel == 1) {
                    metadata.last().localizedName = {"LibSensorsSource",
                        QT_TRANSLATE_NOOP("LibSensorsSource", "Composite Temperature")};
                    detail = {"LibSensorsSource", QT_TRANSLATE_NOOP("LibSensorsSource",
                        "Overall temperature calculated by the drive itself.")};
                } else if (channel >= 2 && channel <= 9) {
                    const auto number = QString::number(channel - 1);
                    metadata.last().localizedName = {"LibSensorsSource",
                        QT_TRANSLATE_NOOP("LibSensorsSource", "Temperature Sensor %1"), number};
                    detail = {"LibSensorsSource", QT_TRANSLATE_NOOP("LibSensorsSource",
                        "Reading from individual NVMe temperature sensor %1."),
                        QString::number(channel - 1)};
                } else {
                    detail = {"LibSensorsSource", QT_TRANSLATE_NOOP("LibSensorsSource",
                        "Current drive temperature in degrees Celsius.")};
                }
            }
            if (prefix == u"k10temp" && id.quantity == u"temperature") {
                const auto labelPath = path + u'/' + featureName + QStringLiteral("_label");
                const auto driverLabel = sysfsInput::readFile(labelPath, 128).data.trimmed();
                if (driverLabel.startsWith("Tccd")) {
                    bool valid = false;
                    const int number = driverLabel.sliced(4).toInt(&valid);
                    if (valid && number > 0) {
                        metadata.last().cpuLocation = CpuSensorLocation{CpuSensorLocation::Ccd, number};
                    }
                }
            }
            if (auditedBoard) {
                applyBoardPresentation(metadata.last(), path);
                metadata.last().signedTemperature = rawName == u"temp2_input";
            }
            if (selected->type == SENSORS_SUBFEATURE_FAN_INPUT) {
                // The audited board map takes precedence over labels. Other controllers must
                // explicitly name the chassis fan in sysfs, independently of user labels.
                static const QRegularExpression chassisFan(
                    QStringLiteral("^(?:chassis|case)[ _-]*fan(?:[ _-]*[0-9]+)?$"),
                    QRegularExpression::CaseInsensitiveOption);
                const auto driverLabel = auditedBoard ? QByteArray{} :
                    sysfsInput::readFile(path + u'/' + featureName + QStringLiteral("_label"), 128).data.trimmed();
                if (asus) {
                    applyAsusFanPresentation(metadata.last(), *asus, driverLabel);
                }
                if (auditedBoard ? rawName == u"fan3_input" : chassisFan.match(QString::fromUtf8(driverLabel)).hasMatch()) {
                    metadata.last().fallbackScale = SensorScaleCandidate{0, 2500, unit, SensorScaleOrigin::CaseFan};
                }
            }
            const bool standardConfig = computes && !chipComputes.contains(featureName)
                && !wildcardComputes.contains(featureName);
            if (metadata.last().physicalComponent->kind == SensorComponentKind::Motherboard) {
                auto version = rawAdc ? QStringLiteral("1") : QStringLiteral("1/") + QString::fromLatin1(libsensors_version);
                if (!rawAdc && !standardConfig) {
                    version += computes ? u'/' + QString::fromLatin1(configurationHash.result().toHex())
                                        : QStringLiteral("/unknown-config");
                }
                metadata.last().readMethod = {(rawAdc ? QStringLiteral("hwmon/raw-adc/") : QStringLiteral("libsensors/"))
                    + boardReader, std::move(version)};
            }
            if (!rawAdc && standardConfig && selected->type == SENSORS_SUBFEATURE_IN_INPUT) {
                // Only use an explicit driver label for this specific input.
                const auto label = sysfsInput::readFile(path + u'/' + featureName + QStringLiteral("_label"), 128).data.trimmed();
                if (label == "+12V" || label == "+12 V") {
                    metadata.last().fallbackScale = SensorScaleCandidate{11, 13, unit};
                } else if (label == "+5V" || label == "+5 V") {
                    metadata.last().fallbackScale = SensorScaleCandidate{4.5, 5.5, unit};
                }
            }
            auto thresholds = rawAdc ? std::nullopt : discoverBounds(*chip, path, prefix, featureName, *selected,
                                                                     *measurement, bounds, standardConfig);
            describeBoardController(metadata.last());
            detected.channels.append({id, rawName, unit, selected->number, selected->type, standardConfig,
                                      std::move(thresholds), std::move(alarms), std::move(faults),
                                      metadata.last().eligibility, rawAdc});
        }
        if (auditedBoard) {
            const auto addBoardChannel = [&](const QString& attribute, LocalizedText title, LocalizedText description,
                                             bool pwm) {
                if (!QFileInfo::exists(canonical + u'/' + attribute)) {
                    return;
                }
                const SensorId id{sourceId(), component, attribute,
                                  pwm ? QStringLiteral("pwm") : QStringLiteral("chassis-intrusion")};
                const auto unit = pwm ? QStringLiteral("%") : QString{};
                metadata.append({id, title.translated(), chipName, sourceId(), attribute, unit,
                                 pwm ? QStringLiteral("0–255") : QStringLiteral("0/1"), physical});
                metadata.last().localizedName = std::move(title);
                metadata.last().userDescription = std::move(description);
                metadata.last().trackStatistics = pwm;
                metadata.last().readMethod = {QStringLiteral("hwmon/") + boardReader, QStringLiteral("1")};
                describeBoardController(metadata.last());
                detected.channels.append({id, attribute, unit, -1,
                    pwm ? SENSORS_SUBFEATURE_PWM_IO : SENSORS_SUBFEATURE_INTRUSION_ALARM, false, {}, {}, {}});
            };
            static constexpr const char* headers[] = {"SYS_FAN5_PUMP", "SYS_FAN6_PUMP", "SYS_FAN4"};
            for (int n = 0; n < 3; ++n) {
                const auto number = QString::number(n + 1);
                addBoardChannel(QStringLiteral("pwm") + number,
                    {"BoardPresentation", QT_TRANSLATE_NOOP("BoardPresentation", "PWM %1"), number},
                    {"BoardPresentation", QT_TRANSLATE_NOOP("BoardPresentation", "PWM duty cycle for %1, in percent."),
                     QString::fromLatin1(headers[n])}, true);
            }
            addBoardChannel(QStringLiteral("intrusion0_alarm"),
                {"BoardPresentation", QT_TRANSLATE_NOOP("BoardPresentation", "Chassis intrusion flag")},
                {"BoardPresentation", QT_TRANSLATE_NOOP("BoardPresentation",
                    "The driver reports whether the chassis intrusion flag is set (intrusion0_alarm).")}, false);
        }
        if (!detected.channels.isEmpty()) {
            m_state->chips.append(std::move(detected));
        }
    }
    std::ranges::sort(metadata, [](const SensorMetadata& first, const SensorMetadata& second) {
        return std::tie(first.id.component, first.id.channel) < std::tie(second.id.component, second.id.channel);
    });
    return metadata;
}

QList<SensorSample> LibSensorsSource::read()
{
    return readForMode(true);
}

QList<SensorSample> LibSensorsSource::readForMode(bool experimentalEnabled)
{
    QList<SensorSample> samples;
    if (!m_state) {
        return samples;
    }

    for (const auto& chip : std::as_const(m_state->chips)) {
        // A removed hwmon index may have been assigned to an unrelated device.
        const bool present = QFileInfo(chip.path).canonicalFilePath() == chip.canonicalPath;
        for (const auto& channel : chip.channels) {
            if (!channel.eligibility.permitsPolling(experimentalEnabled))
                continue;
            SensorReading reading{std::nullopt, channel.unit, {}, SensorStatus::Unavailable};
            if (channel.rawAdc) {
                // Preserve the ADC input in mV regardless of libsensors compute rules.
                reading.thresholdComparable = false;
                if (present) {
                    const auto input = sysfsInput::readFile(chip.canonicalPath + u'/' + channel.rawName, 128);
                    reading.status = input.status;
                    if (input.status == SensorStatus::Fresh) {
                        if (const auto value = sysfsInput::unsignedNumber<unsigned>(input.data)) {
                            reading.value = *value;
                            reading.sampledAt = std::chrono::steady_clock::now();
                            reading.receivedAt = QDateTime::currentDateTimeUtc();
                        } else {
                            reading.status = SensorStatus::Error;
                        }
                    }
                }
                samples.append({channel.id, std::move(reading)});
                continue;
            }
            if (channel.type == SENSORS_SUBFEATURE_PWM_IO || channel.type == SENSORS_SUBFEATURE_INTRUSION_ALARM) {
                if (present) {
                    readBoardChannel(reading, chip.canonicalPath, channel.rawName, channel.type == SENSORS_SUBFEATURE_PWM_IO);
                }
                samples.append({channel.id, std::move(reading)});
                continue;
            }
            reading.thresholds = channel.thresholds;
            if (present && channel.type == SENSORS_SUBFEATURE_TEMP_INPUT && channel.thresholds) {
                // These two drivers define the upper bound for the same measured channel.
                const auto& limits = *channel.thresholds;
                const auto* bound = chip.prefix == u"k10temp" && channel.id.channel == u"temp1" ? &limits.upper
                    : chip.prefix == u"coretemp" ? &limits.criticalUpper : nullptr;
                if (bound && *bound && (*bound)->confirmed && (*bound)->applicable && (*bound)->value > 0) {
                    reading.hardwareScale = SensorScaleCandidate{0, (*bound)->value, (*bound)->unit,
                                                                 SensorScaleOrigin::ConfirmedChannel};
                }
            }
            if (present) {
                double value = std::numeric_limits<double>::quiet_NaN();
                const int result = sensors_get_value(chip.handle, channel.subfeature, &value);
                if (result == 0 && std::isfinite(value)) {
                    reading.value = value;
                    reading.sampledAt = std::chrono::steady_clock::now();
                    reading.receivedAt = QDateTime::currentDateTimeUtc();
                    reading.status = SensorStatus::Fresh;
                    if (!channel.standardConfig || channel.eligibility.qualification == telemetry::SensorQualification::ExperimentalApproved) {
                        reading.thresholdComparable = false;
                    } else if (chip.prefix == u"nvme" && channel.type == SENSORS_SUBFEATURE_TEMP_INPUT) {
                        reading.thresholdComparable = nvmeTemperatureIsComparable(value);
                    } else if (chip.prefix == u"it8792" && channel.type == SENSORS_SUBFEATURE_FAN_INPUT) {
                        reading.thresholdComparable = value >= 0.0;
                    }
                } else if (result != -SENSORS_ERR_NO_ENTRY && (result != -SENSORS_ERR_KERNEL
                           || QFileInfo::exists(chip.path + QLatin1Char('/') + channel.rawName))) {
                    reading.status = SensorStatus::Error;
                }
            }
            reading.hardwareAlarms = readFlags(present ? chip.handle : nullptr, channel.alarms);
            reading.hardwareFaults = readFlags(present ? chip.handle : nullptr, channel.faults);
            reading.inputFault = reading.status == SensorStatus::Fresh
                && std::ranges::any_of(reading.hardwareFaults, [](const auto& flag) { return flag.active == true; });
            samples.append({channel.id, std::move(reading)});
        }
    }
    return samples;
}
}
