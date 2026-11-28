/*** NVML VERSION: 13.2.82 ***/
/*** From https://developer.download.nvidia.com/compute/cuda/redist/cuda_nvml_dev/linux-x86_64/cuda_nvml_dev-linux-x86_64-13.2.82-archive.tar.xz ***/
/*
 * Copyright 1993-2026 NVIDIA Corporation.  All rights reserved.
 *
 * NOTICE TO USER:
 *
 * This source code is subject to NVIDIA ownership rights under U.S. and
 * international Copyright laws.  Users and possessors of this source code
 * are hereby granted a nonexclusive, royalty-free license to use this code
 * in individual and commercial software.
 *
 * NVIDIA MAKES NO REPRESENTATION ABOUT THE SUITABILITY OF THIS SOURCE
 * CODE FOR ANY PURPOSE.  IT IS PROVIDED "AS IS" WITHOUT EXPRESS OR
 * IMPLIED WARRANTY OF ANY KIND.  NVIDIA DISCLAIMS ALL WARRANTIES WITH
 * REGARD TO THIS SOURCE CODE, INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY, NONINFRINGEMENT, AND FITNESS FOR A PARTICULAR PURPOSE.
 * IN NO EVENT SHALL NVIDIA BE LIABLE FOR ANY SPECIAL, INDIRECT, INCIDENTAL,
 * OR CONSEQUENTIAL DAMAGES, OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS
 * OF USE, DATA OR PROFITS,  WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE
 * OR OTHER TORTIOUS ACTION,  ARISING OUT OF OR IN CONNECTION WITH THE USE
 * OR PERFORMANCE OF THIS SOURCE CODE.
 *
 * U.S. Government End Users.   This source code is a "commercial item" as
 * that term is defined at  48 C.F.R. 2.101 (OCT 1995), consisting  of
 * "commercial computer  software"  and "commercial computer software
 * documentation" as such terms are  used in 48 C.F.R. 12.212 (SEPT 1995)
 * and is provided to the U.S. Government only as a commercial end item.
 * Consistent with 48 C.F.R.12.212 and 48 C.F.R. 227.7202-1 through
 * 227.7202-4 (JUNE 1995), all U.S. Government End Users acquire the
 * source code with only those rights set forth herein.
 *
 * Any use of this source code in individual and commercial software must
 * include, in the user documentation and internal comments to the code,
 * the above Disclaimer and U.S. Government End Users Notice.
 */

// The NVIDIA notice applies to the NVML ABI subset. See LICENSE for LHM-owned code.
#include "sensors/NvidiaNvmlSource.h"
#include "sensors/DeclarativeHardwareProfiles.h"

#include <QHash>
#include <QJsonArray>
#include <QJsonValue>
#include <QLoggingCategory>
#include <QRegularExpression>
#include <QSet>
#include <QSysInfo>
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <dlfcn.h>
#include <cstring>
#include <limits>
#include <span>

Q_LOGGING_CATEGORY(nvmlLog, "garant.hwmonitor.nvidia")

namespace {
// Public Linux NVML ABI subset from NVIDIA's nvml.h (go-nvml v0.13.2-0).
// Keep these declarations private so building the monitor needs no NVIDIA SDK.
struct NvmlDevice {
    struct DeviceHandle* handle;
};

enum class NvmlResult : int {
    FieldNotReturned = -1, // Local sentinel, not an NVML status.
    Success = 0,
    InvalidArgument = 2,
    NotSupported = 3,
    NoPermission = 4,
    FunctionNotFound = 13,
    NoData = 21,
    VersionMismatch = 25,
    Deprecated = 26
};

struct NvmlPciInfo {
    char busIdLegacy[16];
    unsigned int domain;
    unsigned int bus;
    unsigned int device;
    unsigned int pciDeviceId;
    unsigned int pciSubSystemId;
    char busId[32];
};

enum class NvmlTemperatureSensor : int { Gpu = 0 };

struct NvmlTemperatureV1 {
    unsigned int version;
    NvmlTemperatureSensor sensorType;
    int temperature;
};

struct NvmlMarginTemperatureV1 {
    unsigned int version;
    int marginTemperature;
};

static_assert(sizeof(NvmlPciInfo) == 68);
static_assert(sizeof(NvmlTemperatureV1) == 12);
constexpr auto temperatureVersion = static_cast<unsigned int>(sizeof(NvmlTemperatureV1)) | (1u << 24);
constexpr auto marginVersion = static_cast<unsigned int>(sizeof(NvmlMarginTemperatureV1)) | (1u << 24);
constexpr unsigned int acousticTargetThreshold = 5; // NVML_TEMPERATURE_THRESHOLD_ACOUSTIC_CURR

struct NvmlUtilization {
    unsigned int gpu;
    unsigned int memory;
};

struct NvmlMemory {
    unsigned long long total;
    unsigned long long free;
    unsigned long long used;
};

struct NvmlMemoryV2 {
    unsigned int version;
    unsigned long long total;
    unsigned long long reserved;
    unsigned long long free;
    unsigned long long used;
};

struct NvmlFanSpeedV1 {
    unsigned int version;
    unsigned int fan;
    unsigned int speed;
};

struct NvmlFieldValue {
    unsigned int fieldId;
    unsigned int scopeId;
    long long timestamp;
    long long latencyUsec;
    int valueType;
    NvmlResult result;
    union {
        unsigned int uintValue;
        unsigned long ulongValue;
        unsigned long long wideValue;
        double doubleValue;
    } value;
};

static_assert(sizeof(NvmlFanSpeedV1) == 12);
static_assert(sizeof(NvmlFieldValue) == 40);
constexpr auto memoryVersion = static_cast<unsigned int>(sizeof(NvmlMemoryV2)) | (2u << 24);
constexpr auto fanSpeedVersion = static_cast<unsigned int>(sizeof(NvmlFanSpeedV1)) | (1u << 24);
constexpr unsigned int powerAverageField = 185;
constexpr std::array pcieCounterFields{94u, 95u, 169u};
constexpr int unsignedIntFieldType = 1;
constexpr int unsignedLongFieldType = 2;
constexpr int unsignedLongLongFieldType = 3;

enum class QueryKind {
    Temperature, Hotspot, TargetTemperature, ThermalMargin, Utilization, Encoder, Decoder, Memory, CoreVoltage, Power,
    PowerMonitor, PascalPowerChannel, PerformanceState, Clock, FanPercent, FanRpm, PcieCurrentLink, PcieMaxLink,
    PcieTraffic, PcieCounters
};

struct PowerRail {
    unsigned int index;
    uint32_t tag;
    uint32_t channelClass;
    const char* voltageLabel;
    const char* powerLabel;
    const char* description;
    const char* currentLabel = nullptr;
    bool twelveVoltInput = false;
};

// Channel indices, tags and classes come from saved Linux readings.
// See docs/legal/nvidia/README.md for the snapshots and tag definitions.
constexpr PowerRail powerRails[] = {
    {4, 255, 8, QT_TRANSLATE_NOOP("NvidiaNvmlSource", "PCIe +12 V voltage"),
                QT_TRANSLATE_NOOP("NvidiaNvmlSource", "PCIe +12 V power"),
                QT_TRANSLATE_NOOP("NvidiaNvmlSource", "+12 V power input from the PCIe slot"),
                QT_TRANSLATE_NOOP("NvidiaNvmlSource", "PCIe +12 V input current"), true},
    {5, 218, 8, QT_TRANSLATE_NOOP("NvidiaNvmlSource", "GPU power channel 5 voltage"),
                QT_TRANSLATE_NOOP("NvidiaNvmlSource", "GPU power channel 5 power"),
                QT_TRANSLATE_NOOP("NvidiaNvmlSource", "channel 5, driver tag 218 — physical connector unverified"),
                QT_TRANSLATE_NOOP("NvidiaNvmlSource", "GPU power channel 5 current"), true},
    {3, 248, 8, QT_TRANSLATE_NOOP("NvidiaNvmlSource", "FBVDDQ input voltage"),
                QT_TRANSLATE_NOOP("NvidiaNvmlSource", "FBVDDQ input power"),
                QT_TRANSLATE_NOOP("NvidiaNvmlSource", "input of the FBVDDQ memory power circuit")},
    {1, 246, 1, QT_TRANSLATE_NOOP("NvidiaNvmlSource", "NVVDD input aggregate voltage"),
                QT_TRANSLATE_NOOP("NvidiaNvmlSource", "NVVDD input aggregate power"),
                QT_TRANSLATE_NOOP("NvidiaNvmlSource", "combined NVVDD core power input channel")},
    {11, 232, 1, QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Misc0 input aggregate voltage"),
                 QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Misc0 input aggregate power"),
                QT_TRANSLATE_NOOP("NvidiaNvmlSource", "combined Misc0 power input channel")},
    {12, 241, 1, QT_TRANSLATE_NOOP("NvidiaNvmlSource", "PP input aggregate voltage"),
                 QT_TRANSLATE_NOOP("NvidiaNvmlSource", "PP input aggregate power"),
                QT_TRANSLATE_NOOP("NvidiaNvmlSource", "combined PP power input channel")},
    {18, 1, 6, QT_TRANSLATE_NOOP("NvidiaNvmlSource", "NVVDD output 18 voltage"),
               QT_TRANSLATE_NOOP("NvidiaNvmlSource", "NVVDD output 18 power"),
                QT_TRANSLATE_NOOP("NvidiaNvmlSource", "NVVDD core power output channel 18")},
    {19, 1, 6, QT_TRANSLATE_NOOP("NvidiaNvmlSource", "NVVDD output 19 voltage"),
               QT_TRANSLATE_NOOP("NvidiaNvmlSource", "NVVDD output 19 power"),
                QT_TRANSLATE_NOOP("NvidiaNvmlSource", "NVVDD core power output channel 19")}
};
constexpr PowerRail asusPowerRails[] = {
    {3, 247, 8, QT_TRANSLATE_NOOP("NvidiaNvmlSource", "FBVDD input voltage"),
                QT_TRANSLATE_NOOP("NvidiaNvmlSource", "FBVDD input power"),
                QT_TRANSLATE_NOOP("NvidiaNvmlSource", "input of the FBVDD memory power circuit")},
    {5, 250, 8, QT_TRANSLATE_NOOP("NvidiaNvmlSource", "GPU power input voltage"),
                QT_TRANSLATE_NOOP("NvidiaNvmlSource", "GPU power input"),
                QT_TRANSLATE_NOOP("NvidiaNvmlSource", "GPU supply input")},
};
constexpr auto powerRailCount = std::size(powerRails);
static_assert(std::size(asusPowerRails) <= powerRailCount);

constexpr uint32_t railMask(std::span<const PowerRail> rails)
{
    uint32_t mask = 0;
    for (const auto& rail : rails) {
        mask |= 1u << rail.index;
    }
    return mask;
}

struct BoardProfile {
    const lhm::telemetry::NvidiaPowerRailProfile& identity;
    std::span<const PowerRail> rails;
    uint32_t voltageSummaryMask;
    uint32_t powerSummaryMask;
    const char* voltageSummaryDescription;
    const char* powerSummaryDescription;
    bool experimental = false;
};

const BoardProfile palit4080{lhm::telemetry::nvidiaPowerRailProfile(), powerRails,
    (1u << 3) | (1u << 4) | (1u << 5), railMask(powerRails),
    QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Mean voltage: (U3 + U4 + U5) / 3 from the same snapshot%1"),
    QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Mean driver power: (P4 + P5 + P3 + P1 + P11 + P12 + P18 + P19) / 8 from the same snapshot. Some branches overlap%1")};
const BoardProfile asus3050{lhm::telemetry::asusG713icNvidiaPowerRailProfile(), asusPowerRails,
    0, 0, nullptr, nullptr, true};

const BoardProfile* powerRailBoardProfile(quint32 device, quint32 subsystem)
{
    for (const auto* profile : {&palit4080, &asus3050}) {
        if (profile->identity.device == device && profile->identity.subsystem == subsystem) {
            return profile;
        }
    }
    return nullptr;
}

constexpr lhm::telemetry::SensorEligibility experimentalPowerMonitor{
    lhm::telemetry::SensorQualification::ExperimentalApproved, true, lhm::telemetry::Qualification::Confirmed};

bool isPascalExperimentalChannel(QStringView channel)
{
    return channel == u"gpu_power" || channel == u"share-enforced-limit" || channel == u"pstate";
}

bool isPascalNvApiKind(QueryKind kind)
{
    return kind == QueryKind::Hotspot || kind == QueryKind::CoreVoltage || kind == QueryKind::PascalPowerChannel;
}

constexpr auto basePowerMonitorRowCount = 2 + 2 * powerRailCount;
constexpr auto currentRowCount = static_cast<std::size_t>(
    std::ranges::count_if(powerRails, [](const PowerRail& rail) { return rail.currentLabel != nullptr; }));
constexpr auto powerMonitorRowCount = basePowerMonitorRowCount + currentRowCount;
constexpr qsizetype instantaneousPowerSample = 5;
constexpr std::size_t configuredLimitSample = 6; // Scale only, without a table row.
constexpr unsigned int gtx1080TiPciId = 0x1b0610de;
constexpr unsigned int referencePascalSubsystem = 0x1b0610de;

bool approvedCurrent(const BoardProfile& profile, const PowerRail& rail)
{
    const auto approved = profile.identity.experimentalCurrentRails;
    return rail.currentLabel && std::ranges::find(approved, static_cast<int>(rail.index)) != approved.end()
        && lhm::telemetry::certifiedCatalogSensor(profile.identity.id, u"nvapi_power_monitor",
                                                QStringLiteral("rail/%1").arg(rail.index));
}

// Preserve the original English order, with PCIe last. Leave room for per-device fan channels.
enum DisplayOrder : int {
    CoreTemperature, Hotspot, TargetTemperature, ThermalMargin, FirstFan,
    CoreVoltage = 1023,
    AveragePower = 1024, DefaultLimit, EnforcedLimit, DefaultPowerShare, EnforcedPowerShare,
    FirstRail = lhm::NvidiaNvmlSource::RailCurrentOrder + 1,
    FirstRailCurrent = FirstRail + 2 * powerRailCount,
    GpuActivity = FirstRailCurrent + currentRowCount, MemoryActivity, Decoder, Encoder,
    GraphicsClock, MemoryClock, SmClock, VideoClock,
    AllocatedMemory, AllocatedShare, FreeMemory, ReservedMemory, TotalMemory,
    CurrentLink, CurrentSpeed, Recovery, MaxLink, MaxSpeed, Replay, ReplayRollover, Rx, Tx,
    FirstPascalRail
};
static_assert(EnforcedPowerShare + 1 == lhm::NvidiaNvmlSource::RailVoltageOrder);

enum class PcieDirection : int { Tx = 0, Rx = 1 };

enum class Capability { Pending, Available, MissingGetter, Unsupported };

struct MetricSpec {
    QString channel;
    QString quantity;
    QString unit;
    const char* label;
    const char* originalName;
    int displayOrder;
    bool trackStatistics = true;
    QString argument = {};
    const char* detail = nullptr;
};

lhm::LocalizedText userDescription(QueryKind kind, const MetricSpec& spec, bool verifiedBoardPower)
{
    constexpr auto context = "NvidiaNvmlSource";
    if (spec.channel == u"gpu-average-1s" && !verifiedBoardPower) {
        return {context, QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Average power draw reported by the driver.")};
    }
    if (kind == QueryKind::FanPercent || kind == QueryKind::FanRpm) {
        if (kind == QueryKind::FanPercent && spec.argument.isEmpty()) {
            return {context, QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Requested fan speed as a percentage on the driver's scale.")};
        }
        return {context, kind == QueryKind::FanPercent ? QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Requested speed of fan %1 as a percentage on the driver's scale.")
            : QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Driver-reported speed of fan %1 in revolutions per minute."), spec.argument};
    }
    struct Description { QStringView channel; const char* text; };
    static constexpr Description descriptions[]{
        {u"core", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "GPU temperature from the main sensor.")},
        {u"hotspot", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Temperature of the hottest part of the GPU reported by the driver.")},
        {u"target", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Target temperature the graphics card aims to maintain under load.")},
        {u"thermal-margin", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Shows how many degrees the GPU is below the driver's thermal threshold. A negative value means the threshold has been exceeded.")},
        {u"core-voltage", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "GPU core supply voltage reported by the driver.")},
        {u"gpu-average-1s", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Average power drawn by the entire graphics card over the last second.")},
        {u"gpu_power", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Instantaneous power draw of the GPU and its associated circuitry.")},
        {u"limit-default", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Default power limit set by the manufacturer.")},
        {u"limit-enforced", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Power limit currently in effect.")},
        {u"share-default-limit", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Current GPU power as a percentage of the factory power limit. 100% means the current power equals that limit.")},
        {u"share-enforced-limit", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Current GPU power as a percentage of the power limit currently applied by the driver. A user setting can change this limit.")},
        {u"gpu", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Share of a short measurement interval during which the GPU was busy.")},
        {u"memory-activity", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Share of time the GPU spent reading or writing video memory. Memory allocation is shown separately.")},
        {u"nvdec", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Activity of the hardware video decoder, for example during playback.")},
        {u"nvenc", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Activity of the hardware video encoder, for example during recording or streaming.")},
        {u"graphics", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Current clock speed of the GPU's graphics domain.")},
        {u"memory", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Current video memory clock speed on NVIDIA's reporting scale.")},
        {u"sm", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Clock speed of the GPU compute units that run shaders and CUDA workloads.")},
        {u"video", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Clock speed of the hardware video encoding and decoding domain.")},
        {u"allocated", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Video memory allocated for GPU work, excluding the driver's separate reserve.")},
        {u"allocated-percent", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Allocated video memory as a percentage of the total.")},
        {u"free", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Video memory currently free for new allocations.")},
        {u"reserved", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Video memory reserved by the driver and firmware.")},
        {u"total", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Total video memory reported by the driver.")},
        {u"current-link", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Current PCIe generation and number of lanes in use by the graphics card.")},
        {u"current-speed", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Current link speed per lane in GT/s. Actual traffic is shown in RX and TX.")},
        {u"l0-recovery", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Number of transitions from normal operation to link recovery. This can happen during a routine speed change.")},
        {u"max-link", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Maximum PCIe generation and lane count available for this link.")},
        {u"max-speed", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Maximum speed of this link per lane in GT/s.")},
        {u"replay", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Number of PCIe retransmissions since the counter was reset.")},
        {u"replay-rollover", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Number of times consecutive PCIe retries triggered link retraining.")},
        {u"rx", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Rate at which the graphics card receives data over PCIe, based on the latest short sample.")},
        {u"tx", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Rate at which the graphics card sends data over PCIe, based on the latest short sample.")},
    };
    const auto entry = std::ranges::find(descriptions, QStringView(spec.channel), &Description::channel);
    return entry == std::end(descriptions) ? lhm::LocalizedText{} : lhm::LocalizedText{context, entry->text};
}

struct VideoUtilization {
    unsigned int percent;
    unsigned int periodUs;
};

struct PcieLink {
    unsigned int generation;
    unsigned int width;
};

struct PcieLaneSpeed { double transfers; };
struct PcieTraffic { unsigned int kilobytesPerSecond; };
struct PerformanceState { unsigned int level; };

using MetricValue = std::variant<double, lhm::MemoryBytes, VideoUtilization,
                                 PcieLink, PcieLaneSpeed, PcieTraffic, quint64, PerformanceState>;
struct Measurement {
    NvmlResult result = NvmlResult::NotSupported;
    std::optional<MetricValue> value;
    std::optional<int> nativeStatus = std::nullopt;
    std::optional<qint64> nativeTimestampUs = std::nullopt;
    QJsonObject detail = {};
};
using Measurements = std::array<Measurement, powerMonitorRowCount>;

Measurements failed(NvmlResult result)
{
    Measurements measurements;
    measurements.fill({result, std::nullopt});
    return measurements;
}

Measurement measured(MetricValue value)
{
    return {NvmlResult::Success, value};
}

// Private Linux NvAPI ABI verified on Palit RTX 4080 with driver 595.99.02 (audit step 8).
struct NvApiThermals {
    uint32_t version;
    int32_t mask;
    int32_t values[40];
};

struct NvApiVoltage {
    uint32_t version;
    uint8_t reserved[32];
    struct Rail {
        uint32_t id;
        uint32_t currentVoltageUv;
        uint8_t reserved[32];
    } rails[1];
};

// PowerMonitor ABI subset adapted from JustAMan/pynvraw, nvapi_api.py
// (9a860c547256cfc6f527bf4be3aeeed27d95fd85). Copyright (c) 2021 Vasily.
// See docs/legal/nvidia/PYNVRAW-REFERENCE-MIT.txt for the MIT notice.
// The layouts and units were checked against saved Linux runtime readings.
struct NvApiPowerInfo {
    uint32_t version;
    uint8_t supported;
    uint8_t reserved1[11];
    uint32_t mask;
    uint8_t reserved2[20];
    struct Channel {
        uint32_t reserved[3];
        uint32_t channelClass;
        uint32_t tag;
        uint8_t rest[40];
    } channels[32];
    uint8_t reservedRelations[0xca8 - 0x28 - 32 * 0x3c];
};

struct NvApiPowerStatus {
    uint32_t version;
    uint32_t mask;
    uint8_t reserved[20];
    struct Channel {
        uint32_t powerMw;
        uint32_t reserved1[2];
        uint32_t currentMa;
        uint32_t voltageUv;
        uint8_t rest[24];
    } channels[32];
};

constexpr uint32_t thermalsVersion = sizeof(NvApiThermals) | (2u << 16);
constexpr uint32_t voltageVersion = sizeof(NvApiVoltage) | (1u << 16);
constexpr uint32_t powerInfoVersion = sizeof(NvApiPowerInfo) | (3u << 16);
constexpr uint32_t powerStatusVersion = sizeof(NvApiPowerStatus) | (1u << 16);
static_assert(thermalsVersion == 0x000200a8 && offsetof(NvApiThermals, mask) == 4
              && offsetof(NvApiThermals, values[9]) == 44);
static_assert(voltageVersion == 0x0001004c && offsetof(NvApiVoltage, rails[0].id) == 36
              && offsetof(NvApiVoltage, rails[0].currentVoltageUv) == 40);
static_assert(powerInfoVersion == 0x00030ca8 && offsetof(NvApiPowerInfo, supported) == 4
              && offsetof(NvApiPowerInfo, mask) == 0x10 && sizeof(NvApiPowerInfo::Channel) == 0x3c
              && offsetof(NvApiPowerInfo, channels[0].channelClass) == 0x34
              && offsetof(NvApiPowerInfo, channels[0].tag) == 0x38);
static_assert(powerStatusVersion == 0x0001059c && offsetof(NvApiPowerStatus, mask) == 4
              && sizeof(NvApiPowerStatus::Channel) == 0x2c
              && offsetof(NvApiPowerStatus, channels[0].powerMw) == 0x1c
              && offsetof(NvApiPowerStatus, channels[0].currentMa) == 0x28
              && offsetof(NvApiPowerStatus, channels[0].voltageUv) == 0x2c);

struct PowerMonitorDecoder {
    static NvmlResult validate(const NvApiPowerInfo& info)
    {
        if (info.version != powerInfoVersion) {
            return NvmlResult::VersionMismatch;
        }
        return info.supported && info.mask ? NvmlResult::Success : NvmlResult::NotSupported;
    }

    static NvmlResult validate(const NvApiPowerStatus& status, uint32_t requestedMask)
    {
        if (status.version != powerStatusVersion) {
            return NvmlResult::VersionMismatch;
        }
        return (status.mask & ~requestedMask) ? NvmlResult::NoData : NvmlResult::Success;
    }

    static std::optional<uint32_t> voltage(const NvApiPowerStatus& snapshot, unsigned int index)
    {
        return value(snapshot, index, &NvApiPowerStatus::Channel::voltageUv, false);
    }

    static std::optional<uint32_t> power(const NvApiPowerStatus& snapshot, unsigned int index)
    {
        return value(snapshot, index, &NvApiPowerStatus::Channel::powerMw, true);
    }

    static std::optional<uint32_t> current(const NvApiPowerStatus& snapshot, unsigned int index)
    {
        return value(snapshot, index, &NvApiPowerStatus::Channel::currentMa, true);
    }

    static double volts(double uv, int count = 1) { return uv / (1'000'000.0 * count); }
    static double watts(double mw, int count = 1) { return mw / (1000.0 * count); }

private:
    static std::optional<uint32_t> value(const NvApiPowerStatus& snapshot, unsigned int index,
                                        uint32_t NvApiPowerStatus::Channel::* field, bool zeroValid)
    {
        const auto raw = snapshot.channels[index].*field;
        if (!(snapshot.mask & (1u << index)) || raw == std::numeric_limits<uint32_t>::max() || (!zeroValid && raw == 0)) {
            return std::nullopt;
        }
        return raw;
    }
};

class NvApi {
public:
    using Handle = void*;
    using Status = int32_t;

    NvApi()
    {
        m_library = dlopen("libnvidia-api.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!m_library) {
            return;
        }
        const auto query = reinterpret_cast<void* (*)(uint32_t)>(dlsym(m_library, "nvapi_QueryInterface"));
        if (!query) {
            return;
        }
        const auto initialize = reinterpret_cast<Status (*)()>(query(0x0150e828));
        const auto unload = reinterpret_cast<Status (*)()>(query(0xd22bdd7e));
        const auto enumerate = reinterpret_cast<Status (*)(Handle*, uint32_t*)>(query(0xe5ac921f));
        m_getBus = reinterpret_cast<decltype(m_getBus)>(query(0x1be0b8e5));
        m_getPciIds = reinterpret_cast<decltype(m_getPciIds)>(query(0x2ddfb66e));
        if (!initialize || !unload || !enumerate || !m_getBus || !m_getPciIds || initialize() != 0) {
            return;
        }
        m_unload = unload;
        uint32_t count = 0;
        if (enumerate(m_handles.data(), &count) != 0 || count > m_handles.size()) {
            return;
        }
        m_count = count;
        thermals = reinterpret_cast<decltype(thermals)>(query(0x65fe3aad));
        voltage = reinterpret_cast<decltype(voltage)>(query(0x465f9bcf));
        powerInfo = reinterpret_cast<decltype(powerInfo)>(query(0xc12eb19e));
        powerStatus = reinterpret_cast<decltype(powerStatus)>(query(0xf40238ef));
    }

    NvApi(const NvApi&) = delete;
    NvApi& operator=(const NvApi&) = delete;

    ~NvApi()
    {
        if (m_unload) {
            m_unload();
        }
        if (m_library) {
            dlclose(m_library);
        }
    }

    [[nodiscard]] bool libraryPresent() const { return m_library != nullptr; }

    [[nodiscard]] Handle match(const NvmlPciInfo& pci, const BoardProfile* profile) const
    {
        Handle match = nullptr;
        for (uint32_t i = 0; i < m_count; ++i) {
            const auto handle = m_handles[i];
            uint32_t bus = 0;
            if (!handle || m_getBus(handle, &bus) != 0) {
                // An unidentified physical handle is only harmless if its PCI IDs rule out this profile.
                uint32_t device = 0, subsystem = 0, revision = 0, externalDevice = 0;
                if (!handle || m_getPciIds(handle, &device, &subsystem, &revision, &externalDevice) != 0
                    || (device == pci.pciDeviceId && subsystem == pci.pciSubSystemId)) {
                    return nullptr;
                }
                continue;
            }
            if (bus == pci.bus) {
                if (match) {
                    return nullptr;
                }
                match = handle;
            }
        }
        uint32_t device = 0, subsystem = 0, revision = 0, externalDevice = 0;
        return match && m_getPciIds(match, &device, &subsystem, &revision, &externalDevice) == 0
            && device == pci.pciDeviceId && subsystem == pci.pciSubSystemId
            && (!profile || (revision == profile->identity.revision
                && (!profile->identity.externalDevice || externalDevice == *profile->identity.externalDevice))) ? match : nullptr;
    }

    Status (*thermals)(Handle, NvApiThermals*) = nullptr;
    Status (*voltage)(Handle, NvApiVoltage*) = nullptr;
    Status (*powerInfo)(Handle, NvApiPowerInfo*) = nullptr;
    Status (*powerStatus)(Handle, NvApiPowerStatus*) = nullptr;

private:
    void* m_library = nullptr;
    Status (*m_unload)() = nullptr;
    Status (*m_getBus)(Handle, uint32_t*) = nullptr;
    Status (*m_getPciIds)(Handle, uint32_t*, uint32_t*, uint32_t*, uint32_t*) = nullptr;
    std::array<Handle, 64> m_handles{};
    uint32_t m_count = 0;
};

Measurements failedNvApi(NvApi::Status status)
{
    auto mapped = NvmlResult::NoData;
    switch (status) {
    case -3: mapped = NvmlResult::FunctionNotFound; break;
    case -9: mapped = NvmlResult::VersionMismatch; break;
    case -104: mapped = NvmlResult::NotSupported; break;
    case -137:
    case -175: mapped = NvmlResult::NoPermission; break;
    default: break;
    }
    auto result = failed(mapped);
    for (auto& item : result)
        item.nativeStatus = status;
    return result;
}

void setValue(lhm::SensorReading& reading, double value)
{
    reading.value = value;
}

void setValue(lhm::SensorReading& reading, lhm::MemoryBytes value)
{
    reading.raw = value;
}

void setValue(lhm::SensorReading& reading, VideoUtilization utilization)
{
    reading.value = utilization.percent;
    reading.detail = {"NvidiaNvmlSource", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Sampling window · %1 µs"),
                      QString::number(utilization.periodUs)};
}

void setValue(lhm::SensorReading& reading, PcieLink link)
{
    reading.raw = lhm::StorageValue{lhm::LocalizedText{"NvidiaNvmlSource",
        QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Gen%1"),
        QStringLiteral("%1 ×%2").arg(link.generation).arg(link.width)}};
}

void setValue(lhm::SensorReading& reading, PcieLaneSpeed speed)
{
    reading.value = speed.transfers;
    reading.detail = {"NvidiaNvmlSource",
        QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Per lane · derived from PCIe generation")};
}

void setValue(lhm::SensorReading& reading, PcieTraffic traffic)
{
    reading.value = traffic.kilobytesPerSecond * 1000.0;
    reading.detail = {"NvidiaNvmlSource", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Sampling window · 20 ms")};
}

void setValue(lhm::SensorReading& reading, quint64 counter)
{
    reading.raw = lhm::StorageValue{counter};
    reading.detail = {"NvidiaNvmlSource", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Absolute NVML counter")};
}

void setValue(lhm::SensorReading& reading, PerformanceState state)
{
    reading.raw = lhm::StorageValue{lhm::LocalizedText{"NvidiaNvmlSource",
        QT_TRANSLATE_NOOP("NvidiaNvmlSource", "P%1"), QString::number(state.level)}};
}

template<std::size_t N>
QString nvmlString(const char (&buffer)[N])
{
    const auto length = strnlen(buffer, N);
    return length == N ? QString{} : QString::fromLatin1(buffer, static_cast<qsizetype>(length));
}

QString normalizedBdf(const NvmlPciInfo& pci)
{
    static const QRegularExpression format(QRegularExpression::anchoredPattern(
        QStringLiteral("([0-9a-fA-F]{4,8}):([0-9a-fA-F]{2}:[0-9a-fA-F]{2}\\.[0-7])")));
    const auto match = format.match(nvmlString(pci.busId));
    if (!match.hasMatch()) {
        return {};
    }
    return QStringLiteral("%1:%2").arg(match.captured(1).toUInt(nullptr, 16), 4, 16, QLatin1Char('0'))
                                   .arg(match.captured(2).toLower());
}

bool needsFallback(NvmlResult result)
{
    return result == NvmlResult::NotSupported || result == NvmlResult::FunctionNotFound
        || result == NvmlResult::VersionMismatch || result == NvmlResult::Deprecated;
}
}

namespace lhm {
namespace {
using namespace Qt::StringLiterals;

QString queryStatus(const Measurement& measurement)
{
    switch (measurement.result) {
    case NvmlResult::Success: return measurement.value ? u"read"_s : u"result_without_valid_value"_s;
    case NvmlResult::FunctionNotFound: return u"interface_absent"_s;
    case NvmlResult::NotSupported:
    case NvmlResult::Deprecated: return u"unsupported_request"_s;
    case NvmlResult::VersionMismatch: return u"api_version_mismatch"_s;
    case NvmlResult::NoPermission: return u"access_denied"_s;
    case NvmlResult::NoData:
    case NvmlResult::FieldNotReturned: return u"temporarily_unavailable"_s;
    default: return u"api_error"_s;
    }
}

QJsonObject queryResult(QString api, QString field, QString unit, const Measurement& measurement)
{
    const auto mono = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    QJsonValue value = QJsonValue::Null;
    if (measurement.value) {
        value = std::visit([](const auto& item) -> QJsonValue {
            using T = std::decay_t<decltype(item)>;
            if constexpr (std::is_same_v<T, double>)
                return item;
            else if constexpr (std::is_same_v<T, MemoryBytes>)
                return QString::number(item.value);
            else if constexpr (std::is_same_v<T, VideoUtilization>)
                return QJsonObject{{u"percent"_s, static_cast<qint64>(item.percent)},
                                   {u"interval_us"_s, static_cast<qint64>(item.periodUs)}};
            else if constexpr (std::is_same_v<T, PcieLink>)
                return QJsonObject{{u"generation"_s, static_cast<qint64>(item.generation)},
                                   {u"width"_s, static_cast<qint64>(item.width)}};
            else if constexpr (std::is_same_v<T, PcieLaneSpeed>)
                return item.transfers;
            else if constexpr (std::is_same_v<T, PcieTraffic>)
                return item.kilobytesPerSecond * 1000.0;
            else if constexpr (std::is_same_v<T, PerformanceState>)
                return static_cast<int>(item.level);
            else
                return QString::number(item);
        }, *measurement.value);
    }
    QJsonObject result{{u"api"_s, api}, {u"field"_s, field}, {u"unit"_s, unit}, {u"value"_s, value},
        {u"request_attempted"_s, measurement.result != NvmlResult::FunctionNotFound || measurement.nativeStatus.has_value()},
        {u"api_result"_s, measurement.nativeStatus.value_or(static_cast<int>(measurement.result))},
        {u"status"_s, queryStatus(measurement)}, {u"monotonic_ns"_s, QString::number(mono)},
        {u"sampled_at"_s, QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs)}};
    if (measurement.nativeTimestampUs)
        result.insert(u"nvml_timestamp_us"_s, QString::number(*measurement.nativeTimestampUs));
    for (auto item = measurement.detail.constBegin(); item != measurement.detail.constEnd(); ++item)
        result.insert(item.key(), item.value());
    return result;
}
}

struct NvidiaNvmlSource::Session {
    struct Channel {
        SensorMetadata metadata;
        Capability capability = Capability::Pending;
        std::optional<SensorReading> lastSuccessful = std::nullopt;
        QJsonObject lastQuery = {};

        [[nodiscard]] bool mayRead() const
        {
            return capability == Capability::Pending || capability == Capability::Available;
        }
    };

    struct Query {
        QueryKind kind;
        unsigned int index;
        QList<Channel> channels;

        [[nodiscard]] bool mayRead() const
        {
            return std::ranges::any_of(channels, &Channel::mayRead);
        }
    };

    struct Device {
        NvmlDevice handle;
        SensorComponent component;
        QString bdf;
        QList<Query> queries = {};
        bool legacyMemory = false;
        bool memoryV2Confirmed = false;
        bool enumerateFans = true;
        bool separatePcieFields = false;
        bool verifiedBoardPower = false;
        bool instantaneousPower = false;
        bool pascalNvApi = false;
        std::optional<NvmlPciInfo> nvApiPci = std::nullopt;
        const BoardProfile* profile = nullptr;
        NvApi::Handle nvApiHandle = nullptr;
        int32_t thermalMask = 0;
        QJsonArray pascalThermalProbeAttempts{};
        uint32_t powerInfoMask = 0;
        uint32_t verifiedRailMask = 0;
        NvApiPowerInfo pascalPowerInfo{};
        NvApiPowerStatus pascalPowerStatus{};
        Measurement pascalPowerResult{};
        QJsonObject pascalPowerInfoQuery{};
        QJsonObject identity = {};
        QString nvApiStatus = u"profile_not_matched"_s;

        Query& addQuery(QueryKind kind, std::initializer_list<MetricSpec> specs, unsigned int index = 0)
        {
            auto& query = queries.emplaceBack(Query{kind, index, {}});
            for (const auto& spec : specs) {
                addChannel(query, spec);
            }
            return query;
        }

        void addChannel(Query& query, const MetricSpec& spec)
        {
            const auto source = Id.toString();
            const SensorId id{source, component.key, spec.channel, spec.quantity};
            const LocalizedText label{"NvidiaNvmlSource", spec.label, spec.argument};
            SensorMetadata metadata{id, label.translated(), component.name, source,
                                    QString::fromLatin1(spec.originalName), spec.unit, spec.unit, component};
            metadata.localizedName = label;
            metadata.pciAddress = bdf;
            // The original name identifies the actual NVML or NvAPI query.
            // Keep the driver/profile distinct from the LHM conversion revision.
            metadata.readMethod = {metadata.originalName,
                u"1/%1/%2"_s.arg(identity.value(u"driver"_s).toString(), identity.value(u"profile"_s).toString())};
            metadata.userDescription = userDescription(query.kind, spec, verifiedBoardPower);
            metadata.trackStatistics = spec.trackStatistics;
            metadata.displayOrder = spec.displayOrder;
            if (id.channel == u"rail-average" || id.channel.startsWith(u"rail/")) {
                metadata.placement = SensorPlacement{component, SensorDisplayGroup::RailPower};
            }
            if ((instantaneousPower && isPascalExperimentalChannel(spec.channel))
                || (pascalNvApi && isPascalNvApiKind(query.kind))) {
                metadata.eligibility = experimentalPowerMonitor;
                metadata.semanticCaveat = {"SensorTreeModel", QT_TRANSLATE_NOOP("SensorTreeModel",
                    "Experimental reading. Its accuracy may depend on the hardware, firmware and data source.")};
            }
            if (spec.detail) {
                const auto address = bdf.isEmpty() ? QStringLiteral("") : QStringLiteral("\n") + bdf;
                metadata.detail = {"NvidiaNvmlSource", spec.detail, address};
            } else if (!bdf.isEmpty()) {
                metadata.detail = {"NvidiaNvmlSource", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "PCI address %1"), bdf};
            }
            query.channels.append({std::move(metadata)});
        }
    };

    using UnsignedGetter = NvmlResult (*)(NvmlDevice, unsigned int*);
    using IndexedGetter = NvmlResult (*)(NvmlDevice, unsigned int, unsigned int*);
    using EngineGetter = NvmlResult (*)(NvmlDevice, unsigned int*, unsigned int*);

    void* library = dlopen("libnvidia-ml.so.1", RTLD_NOW | RTLD_LOCAL);
    NvmlResult (*shutdown)() = nullptr;
    NvmlResult (*getTemperatureV)(NvmlDevice, NvmlTemperatureV1*) = nullptr;
    NvmlResult (*getTemperature)(NvmlDevice, NvmlTemperatureSensor, unsigned int*) = nullptr;
    IndexedGetter getTemperatureThreshold = nullptr;
    NvmlResult (*getMarginTemperature)(NvmlDevice, NvmlMarginTemperatureV1*) = nullptr;
    NvmlResult (*getUtilization)(NvmlDevice, NvmlUtilization*) = nullptr;
    EngineGetter getEncoderUtilization = nullptr;
    EngineGetter getDecoderUtilization = nullptr;
    NvmlResult (*getMemoryV2)(NvmlDevice, NvmlMemoryV2*) = nullptr;
    NvmlResult (*getMemory)(NvmlDevice, NvmlMemory*) = nullptr;
    NvmlResult (*getFields)(NvmlDevice, int, NvmlFieldValue*) = nullptr;
    UnsignedGetter getEnforcedLimit = nullptr;
    UnsignedGetter getConfiguredLimit = nullptr;
    UnsignedGetter getDefaultLimit = nullptr;
    UnsignedGetter getPowerUsage = nullptr;
    UnsignedGetter getPstate = nullptr;
    QList<telemetry::QueryObservation> observations;
    IndexedGetter getClock = nullptr;
    UnsignedGetter getFanCount = nullptr;
    IndexedGetter getFanPercent = nullptr;
    NvmlResult (*getFanRpm)(NvmlDevice, NvmlFanSpeedV1*) = nullptr;
    UnsignedGetter getPcieCurrentGeneration = nullptr;
    UnsignedGetter getPcieCurrentWidth = nullptr;
    UnsignedGetter getPcieMaxGeneration = nullptr;
    UnsignedGetter getPcieMaxWidth = nullptr;
    NvmlResult (*getPcieThroughput)(NvmlDevice, PcieDirection, unsigned int*) = nullptr;
    QList<Device> devices;
    std::optional<NvApi> nvApi;
    bool catalogChanged = false;
    bool initialized = false;

    ~Session()
    {
        nvApi.reset();
        if (initialized) {
            const auto result = shutdown();
            if (result != NvmlResult::Success) {
                qCWarning(nvmlLog) << "NVML shutdown returned" << static_cast<int>(result);
            }
        }
        if (library) {
            dlclose(library);
        }
    }

    void addNvApiQueries(const QHash<unsigned int, unsigned int>& busCounts)
    {
        for (auto& device : devices) {
            if (!device.nvApiPci) {
                continue;
            }
            if (busCounts.value(device.nvApiPci->bus) != 1) {
                device.nvApiStatus = u"ambiguous_pci_bus"_s;
                qCInfo(nvmlLog) << "NvAPI skipped ambiguous NVML PCI bus for" << device.component.key << device.bdf;
                continue;
            }
            if (!nvApi) {
                nvApi.emplace();
            }
            device.nvApiHandle = nvApi->match(*device.nvApiPci, device.profile);
            if (!device.nvApiHandle) {
                device.nvApiStatus = device.pascalNvApi && !nvApi->libraryPresent()
                    ? u"library_absent"_s : u"no_verified_nvapi_handle"_s;
                qCInfo(nvmlLog) << "NvAPI has no verified physical handle for" << device.component.key << device.bdf;
                continue;
            }
            device.nvApiStatus = u"interface_absent"_s;
            qCInfo(nvmlLog) << "NvAPI capabilities for" << device.component.key << device.bdf
                            << "Hotspot getter" << bool(nvApi->thermals) << "voltage getter" << bool(nvApi->voltage)
                            << "PowerMonitor Info/Status" << bool(nvApi->powerInfo) << bool(nvApi->powerStatus);
            if (nvApi->thermals && (device.pascalNvApi || !device.profile->experimental)) {
                auto& query = device.addQuery(QueryKind::Hotspot, {
                    {QStringLiteral("hotspot"), QStringLiteral("temperature"), QStringLiteral("°C"),
                     QT_TRANSLATE_NOOP("NvidiaNvmlSource", "GPU hotspot temperature"), "NvAPI 0x65fe3aad", Hotspot}
                });
                if (device.pascalNvApi)
                    query.channels.front().metadata.userDescription = {"NvidiaNvmlSource", QT_TRANSLATE_NOOP("NvidiaNvmlSource",
                        "GPU hotspot candidate from NvAPI thermal slot 9.")};
            }
            if (nvApi->voltage) {
                auto& query = device.addQuery(QueryKind::CoreVoltage, {
                    {QStringLiteral("core-voltage"), QStringLiteral("voltage"), QStringLiteral("V"),
                     QT_TRANSLATE_NOOP("NvidiaNvmlSource", "GPU core voltage"), "NvAPI 0x465f9bcf", CoreVoltage}
                });
                query.channels.front().metadata.decimalPlaces = 3;
                if (device.pascalNvApi)
                    query.channels.front().metadata.userDescription = {"NvidiaNvmlSource", QT_TRANSLATE_NOOP("NvidiaNvmlSource",
                        "GPU core supply voltage candidate from NvAPI voltage rail 0.")};
                if (device.profile && device.profile->experimental) {
                    query.channels.front().metadata.eligibility = experimentalPowerMonitor;
                }
            }
            if (device.profile && nvApi->powerInfo && nvApi->powerStatus) {
                addPowerMonitorQuery(device);
            }
        }
    }

    static void addPowerMonitorQuery(Device& device)
    {
        auto& query = device.addQuery(QueryKind::PowerMonitor, {});
        const auto voltage = QStringLiteral("voltage");
        const auto power = QStringLiteral("power");
        const auto volts = QStringLiteral("V");
        const auto watts = QStringLiteral("W");
        constexpr auto* getter = "NvAPI 0xf40238ef";
        if (device.profile->voltageSummaryMask) {
            device.addChannel(query, {QStringLiteral("rail-average"), voltage, volts,
                RailVoltageTitle, getter, RailVoltageOrder, true, {}, device.profile->voltageSummaryDescription});
            query.channels.back().metadata.decimalPlaces = 3;
            query.channels.back().metadata.userDescription = {"NvidiaNvmlSource", RailVoltageDescription};
        }
        if (device.profile->powerSummaryMask) {
            device.addChannel(query, {QStringLiteral("rail-average"), power, watts,
                RailPowerTitle, getter, RailPowerOrder, true, {}, device.profile->powerSummaryDescription});
            query.channels.back().metadata.decimalPlaces = 2;
            query.channels.back().metadata.userDescription = {"NvidiaNvmlSource", RailPowerDescription};
        }
        int order = FirstRail;
        for (const auto& rail : device.profile->rails) {
            const auto id = QStringLiteral("rail/%1").arg(rail.index);
            const auto* detail = rail.channelClass == 1
                ? QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Voltage reported by the driver for a logical aggregate%1") : nullptr;
            device.addChannel(query, {id, voltage, volts, rail.voltageLabel, getter, order++, true, {}, detail});
            query.channels.back().metadata.decimalPlaces = 3;
            if (rail.twelveVoltInput) {
                query.channels.back().metadata.fallbackScale = SensorScaleCandidate{11, 13, volts};
            }
            if (device.profile->experimental) {
                query.channels.back().metadata.eligibility = experimentalPowerMonitor;
            }
            query.channels.back().metadata.userDescription = {"NvidiaNvmlSource", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Driver-reported voltage for this power channel (%1)."),
                                                             {}, -1, rail.description};
            device.addChannel(query, {id, power, watts, rail.powerLabel, getter, order++});
            query.channels.back().metadata.decimalPlaces = device.profile->experimental ? 3 : 2;
            if (device.profile->experimental) {
                query.channels.back().metadata.eligibility = experimentalPowerMonitor;
            }
            query.channels.back().metadata.userDescription = {"NvidiaNvmlSource", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Driver-reported power for this power channel (%1)."),
                                                             {}, -1, rail.description};
        }
        order = FirstRailCurrent;
        for (const auto& rail : device.profile->rails) {
            if (!approvedCurrent(*device.profile, rail)) {
                continue;
            }
            const auto id = QStringLiteral("rail/%1").arg(rail.index);
            device.addChannel(query, {id, QStringLiteral("current"), QStringLiteral("A"), rail.currentLabel, getter,
                                      order++});
            auto& metadata = query.channels.back().metadata;
            metadata.decimalPlaces = 3;
            metadata.eligibility = experimentalPowerMonitor;
            metadata.userDescription = {"NvidiaNvmlSource", QT_TRANSLATE_NOOP("NvidiaNvmlSource",
                "Current reported by NVIDIA PowerMonitor for this power channel (%1). Available on the validated Palit RTX 4080 board and driver. Independent sensor accuracy is undetermined."),
                {}, -1, rail.description};
        }
    }

    void pollPascalPower(Device& device, bool enabled)
    {
        const auto infoApi = u"NvAPI 0xc12eb19e"_s;
        const auto statusApi = u"NvAPI 0xf40238ef"_s;
        const auto skipped = [&](QString api, QString field, QString reason) {
            diagnosticResult(device, {{u"api"_s, api}, {u"field"_s, field}, {u"qualification"_s, u"experimental"_s},
                {u"request_attempted"_s, false}, {u"status"_s, reason}, {u"publication_reason"_s, reason}});
        };
        if (!enabled || !device.nvApiHandle || !nvApi->powerInfo) {
            const auto reason = enabled ? device.nvApiStatus : u"experimental_disabled"_s;
            skipped(infoApi, u"power_rails_info"_s, reason);
            skipped(statusApi, u"power_rails"_s, reason);
            return;
        }
        if (!device.powerInfoMask) {
            auto& info = device.pascalPowerInfo;
            info = {};
            info.version = powerInfoVersion;
            const auto native = nvApi->powerInfo(device.nvApiHandle, &info);
            const auto measurement = native == 0
                ? Measurement{PowerMonitorDecoder::validate(info), {}, native} : failedNvApi(native).front();
            auto record = queryResult(infoApi, u"power_rails_info"_s, {}, measurement);
            record.insert(u"qualification"_s, u"experimental"_s);
            if (native == 0) {
                record.insert(u"returned_version"_s, static_cast<qint64>(info.version));
                record.insert(u"supported"_s, info.supported);
                record.insert(u"channel_mask"_s, static_cast<qint64>(info.mask));
            }
            if (measurement.result == NvmlResult::Success) {
                record.insert(u"status"_s, u"completed"_s);
                record.insert(u"publication_reason"_s, u"channel_discovery_only"_s);
                device.powerInfoMask = info.mask;
                QJsonArray channels;
                for (unsigned int index = 0; index < std::size(info.channels); ++index) {
                    if (!(info.mask & (1u << index)))
                        continue;
                    const auto& channel = info.channels[index];
                    channels.append(QJsonObject{{u"rail_index"_s, static_cast<int>(index)},
                        {u"rail_tag"_s, static_cast<qint64>(channel.tag)},
                        {u"rail_class"_s, static_cast<qint64>(channel.channelClass)}});
                    if (!nvApi->powerStatus)
                        continue;
                    const auto id = u"rail/%1"_s.arg(index);
                    const auto number = QString::number(index);
                    const auto order = FirstPascalRail + 3 * static_cast<int>(index);
                    device.addQuery(QueryKind::PascalPowerChannel, {
                        {id, u"voltage"_s, u"V"_s, QT_TRANSLATE_NOOP("NvidiaNvmlSource", "GPU power channel %1 voltage"),
                         "NvAPI 0xf40238ef", order, true, number},
                        {id, u"power"_s, u"W"_s, QT_TRANSLATE_NOOP("NvidiaNvmlSource", "GPU power channel %1 power"),
                         "NvAPI 0xf40238ef", order + 1, true, number},
                        {id, u"current"_s, u"A"_s, QT_TRANSLATE_NOOP("NvidiaNvmlSource", "GPU power channel %1 current"),
                         "NvAPI 0xf40238ef", order + 2, true, number}
                    }, index);
                    for (auto& row : device.queries.back().channels) {
                        row.metadata.decimalPlaces = 3;
                        row.metadata.userDescription = {"NvidiaNvmlSource", QT_TRANSLATE_NOOP("NvidiaNvmlSource",
                            "Numbered PowerMonitor channel. Its physical rail or connector has not been verified.")};
                    }
                }
                record.insert(u"channels"_s, channels);
            }
            device.pascalPowerInfoQuery = std::move(record);
        }
        diagnosticResult(device, device.pascalPowerInfoQuery);
        if (!device.powerInfoMask || !nvApi->powerStatus) {
            skipped(statusApi, u"power_rails"_s, nvApi->powerStatus ? u"power_info_unavailable"_s : u"interface_absent"_s);
            return;
        }
        auto& status = device.pascalPowerStatus;
        status = {};
        status.version = powerStatusVersion;
        status.mask = device.powerInfoMask;
        for (auto& channel : status.channels) {
            channel.powerMw = channel.currentMa = channel.voltageUv = std::numeric_limits<uint32_t>::max();
        }
        const auto native = nvApi->powerStatus(device.nvApiHandle, &status);
        device.pascalPowerResult = native == 0
            ? Measurement{PowerMonitorDecoder::validate(status, device.powerInfoMask), {}, native}
            : failedNvApi(native).front();
        auto record = queryResult(statusApi, u"power_rails"_s, {}, device.pascalPowerResult);
        record.insert(u"qualification"_s, u"experimental"_s);
        record.insert(u"requested_mask"_s, static_cast<qint64>(device.powerInfoMask));
        if (native == 0) {
            record.insert(u"returned_mask"_s, static_cast<qint64>(status.mask));
            record.insert(u"returned_version"_s, static_cast<qint64>(status.version));
        }
        if (device.pascalPowerResult.result == NvmlResult::Success) {
            record.insert(u"status"_s, u"completed"_s);
            record.insert(u"publication_reason"_s, u"see_individual_channel_results"_s);
        }
        diagnosticResult(device, std::move(record));
    }

    static Measurements pascalPowerChannel(const Device& device, unsigned int index)
    {
        const auto& info = device.pascalPowerInfo.channels[index];
        const auto& status = device.pascalPowerStatus;
        const auto& channel = status.channels[index];
        const auto make = [&](QString rawUnit, uint32_t field, std::optional<uint32_t> raw, double divisor, bool power = false) {
            auto item = device.pascalPowerResult;
            item.detail = {{u"rail_index"_s, static_cast<int>(index)}, {u"rail_tag"_s, static_cast<qint64>(info.tag)},
                {u"rail_class"_s, static_cast<qint64>(info.channelClass)},
                {u"rail_meaning"_s, u"unmapped_power_monitor_channel"_s}, {u"raw_unit"_s, rawUnit}};
            if (power)
                item.detail.insert(u"averaging"_s, u"driver_window_unspecified"_s);
            if (item.result == NvmlResult::Success) {
                item.detail.insert(u"returned_mask"_s, static_cast<qint64>(status.mask));
                const bool returned = (status.mask & (1u << index)) != 0;
                item.detail.insert(u"raw_value"_s, returned ? QJsonValue(static_cast<qint64>(field)) : QJsonValue(QJsonValue::Null));
                if (raw)
                    item.value = *raw / divisor;
                else
                    item.detail.insert(u"field_reason"_s, !returned ? u"channel_not_returned"_s
                        : field == std::numeric_limits<uint32_t>::max() ? u"field_unwritten_or_sentinel"_s : u"invalid_zero_voltage"_s);
            }
            return item;
        };
        return {make(u"µV"_s, channel.voltageUv, PowerMonitorDecoder::voltage(status, index), 1'000'000.0),
                make(u"mW"_s, channel.powerMw, PowerMonitorDecoder::power(status, index), 1000.0, true),
                make(u"mA"_s, channel.currentMa, PowerMonitorDecoder::current(status, index), 1000.0)};
    }

    Measurements powerMonitor(Device& device) const
    {
        if (!device.powerInfoMask) {
            NvApiPowerInfo info{};
            info.version = powerInfoVersion;
            const auto result = nvApi->powerInfo(device.nvApiHandle, &info);
            if (result != 0) {
                return failedNvApi(result);
            }
            if (const auto valid = PowerMonitorDecoder::validate(info); valid != NvmlResult::Success) {
                return failed(valid);
            }
            device.powerInfoMask = info.mask;
            for (const auto& rail : device.profile->rails) {
                const auto& channel = info.channels[rail.index];
                const auto bit = 1u << rail.index;
                if ((info.mask & bit) && channel.channelClass == rail.channelClass && channel.tag == rail.tag) {
                    device.verifiedRailMask |= bit;
                } else {
                    qCInfo(nvmlLog) << "PowerMonitor channel metadata mismatch for" << device.component.key << device.bdf
                                    << rail.index << channel.tag << channel.channelClass;
                }
            }
        }
        if (!device.verifiedRailMask) {
            return failed(NvmlResult::NotSupported);
        }

        NvApiPowerStatus status{};
        status.version = powerStatusVersion;
        status.mask = device.powerInfoMask;
        for (auto& channel : status.channels) {
            // A successful call can omit a field. Preserve a written zero as a real reading.
            channel.currentMa = std::numeric_limits<uint32_t>::max();
            channel.powerMw = std::numeric_limits<uint32_t>::max();
        }
        const auto result = nvApi->powerStatus(device.nvApiHandle, &status);
        if (result != 0) {
            return failedNvApi(result);
        }
        if (const auto valid = PowerMonitorDecoder::validate(status, device.powerInfoMask); valid != NvmlResult::Success) {
            return failed(valid);
        }

        Measurements values;
        uint32_t voltageMask = 0, powerMask = 0;
        quint64 sumUv = 0, sumMw = 0;
        const auto& profile = *device.profile;
        const std::size_t summaryRows = std::size_t{profile.voltageSummaryMask != 0}
            + std::size_t{profile.powerSummaryMask != 0};
        auto currentRow = summaryRows + 2 * profile.rails.size();
        for (std::size_t i = 0; i < profile.rails.size(); ++i) {
            const auto& rail = profile.rails[i];
            const auto index = rail.index;
            const auto current = approvedCurrent(profile, rail) ? &values[currentRow++] : nullptr;
            const auto bit = 1u << index;
            if (!(device.verifiedRailMask & bit)) {
                continue;
            }
            auto& volts = values[summaryRows + 2 * i];
            auto& watts = values[summaryRows + 2 * i + 1];
            volts.result = watts.result = NvmlResult::Success;
            if (const auto uv = PowerMonitorDecoder::voltage(status, index)) {
                volts = measured(PowerMonitorDecoder::volts(*uv));
                voltageMask |= bit;
                if (profile.voltageSummaryMask & bit) {
                    sumUv += *uv;
                }
            }
            if (const auto mw = PowerMonitorDecoder::power(status, index)) {
                watts = measured(PowerMonitorDecoder::watts(*mw));
                powerMask |= bit;
                if (profile.powerSummaryMask & bit) {
                    sumMw += *mw;
                }
            }
            if (current) {
                current->result = NvmlResult::Success;
                if (const auto ma = PowerMonitorDecoder::current(status, index)) {
                    *current = measured(*ma / 1000.0);
                }
            }
        }
        if (profile.voltageSummaryMask && (device.verifiedRailMask & profile.voltageSummaryMask) == profile.voltageSummaryMask) {
            values[0].result = NvmlResult::Success;
            if ((voltageMask & profile.voltageSummaryMask) == profile.voltageSummaryMask) {
                values[0] = measured(PowerMonitorDecoder::volts(static_cast<double>(sumUv), std::popcount(profile.voltageSummaryMask)));
            }
        }
        if (profile.powerSummaryMask && (device.verifiedRailMask & profile.powerSummaryMask) == profile.powerSummaryMask) {
            auto& summary = values[profile.voltageSummaryMask != 0 ? 1 : 0];
            summary.result = NvmlResult::Success;
            if ((powerMask & profile.powerSummaryMask) == profile.powerSummaryMask) {
                summary = measured(PowerMonitorDecoder::watts(static_cast<double>(sumMw), std::popcount(profile.powerSummaryMask)));
            }
        }
        return values;
    }

    Measurements hotspot(Device& device) const
    {
        if (device.pascalNvApi) {
            auto& attempts = device.pascalThermalProbeAttempts;
            if (!device.thermalMask) {
                attempts = {};
                int32_t supportedMask = 0;
                for (int bit = 0; bit <= 8; ++bit) {
                    NvApiThermals probe{thermalsVersion, 1 << bit, {}};
                    const auto status = nvApi->thermals(device.nvApiHandle, &probe);
                    attempts.append(QJsonObject{{u"mask"_s, 1 << bit}, {u"api_result"_s, status}});
                    if (status != 0) {
                        if (bit > 0 && (status == -1 || status == -5 || status == -104))
                            break;
                        auto values = failedNvApi(status);
                        values.front().detail.insert(u"mask_probe_attempts"_s, attempts);
                        return values;
                    }
                    supportedMask |= 1 << bit;
                }
                device.thermalMask = supportedMask;
            }
            NvApiThermals data{thermalsVersion, device.thermalMask, {}};
            const auto status = nvApi->thermals(device.nvApiHandle, &data);
            auto values = status == 0 ? failed(data.version == thermalsVersion ? NvmlResult::Success
                : NvmlResult::VersionMismatch) : failedNvApi(status);
            auto& item = values.front();
            item.nativeStatus = status;
            item.detail = {{u"requested_mask"_s, device.thermalMask}, {u"thermal_slot"_s, 9},
                {u"raw_unit"_s, u"1/256 °C"_s}, {u"scope"_s, u"gpu_hotspot_candidate"_s}};
            if (!attempts.isEmpty())
                item.detail.insert(u"mask_probe_attempts"_s, attempts);
            if (status == 0) {
                const auto raw = data.values[9];
                const auto value = raw / 256.0;
                item.detail.insert(u"raw_value"_s, raw);
                item.detail.insert(u"returned_version"_s, static_cast<qint64>(data.version));
                if (item.result == NvmlResult::Success && value >= 1 && value < 255)
                    item.value = value;
            }
            return values;
        }
        if (!device.thermalMask) {
            NvApiThermals probe{thermalsVersion, 1, {}};
            auto status = nvApi->thermals(device.nvApiHandle, &probe);
            if (status != 0) {
                return failedNvApi(status);
            }
            // The audited prefix ends at bit 8. Mask bits do not index the returned table.
            for (int bit = 0; bit <= 8; ++bit) {
                probe.mask = 1 << bit;
                status = nvApi->thermals(device.nvApiHandle, &probe);
                if (status != 0) {
                    if (bit == 8 && status == -1) {
                        device.thermalMask = (1 << bit) - 1;
                        break;
                    }
                    return failedNvApi(status);
                }
            }
            if (!device.thermalMask) {
                return failed(NvmlResult::NotSupported);
            }
        }
        NvApiThermals data{thermalsVersion, device.thermalMask, {}};
        const auto status = nvApi->thermals(device.nvApiHandle, &data);
        if (status != 0) {
            return failedNvApi(status);
        }
        const auto value = data.values[9] / 256.0;
        return value >= 1 && value < 255 ? Measurements{measured(value)} : failed(NvmlResult::Success);
    }

    Measurements coreVoltage(const Device& device) const
    {
        NvApiVoltage data{voltageVersion, {}, {}};
        const auto status = nvApi->voltage(device.nvApiHandle, &data);
        if (status != 0) {
            return failedNvApi(status);
        }
        const auto& rail = data.rails[0];
        auto values = rail.id == 0 && rail.currentVoltageUv > 0 && rail.currentVoltageUv <= 2'000'000
            ? Measurements{measured(rail.currentVoltageUv / 1'000'000.0)} : failed(NvmlResult::Success);
        if (device.pascalNvApi) {
            auto& item = values.front();
            item.nativeStatus = status;
            if (data.version != voltageVersion) {
                item.result = NvmlResult::VersionMismatch;
                item.value.reset();
            }
            item.detail = {{u"rail_id"_s, static_cast<qint64>(rail.id)},
                {u"raw_value"_s, static_cast<qint64>(rail.currentVoltageUv)}, {u"raw_unit"_s, u"µV"_s},
                {u"returned_version"_s, static_cast<qint64>(data.version)}, {u"scope"_s, u"gpu_core_supply_candidate"_s}};
        }
        return values;
    }

    template<typename Function>
    Function resolve(const char* name) const
    {
        return reinterpret_cast<Function>(dlsym(library, name));
    }

    void resolveGetters()
    {
        getTemperatureV = resolve<decltype(getTemperatureV)>("nvmlDeviceGetTemperatureV");
        getTemperature = resolve<decltype(getTemperature)>("nvmlDeviceGetTemperature");
        getTemperatureThreshold = resolve<IndexedGetter>("nvmlDeviceGetTemperatureThreshold");
        getMarginTemperature = resolve<decltype(getMarginTemperature)>("nvmlDeviceGetMarginTemperature");
        getUtilization = resolve<decltype(getUtilization)>("nvmlDeviceGetUtilizationRates");
        getEncoderUtilization = resolve<EngineGetter>("nvmlDeviceGetEncoderUtilization");
        getDecoderUtilization = resolve<EngineGetter>("nvmlDeviceGetDecoderUtilization");
        getMemoryV2 = resolve<decltype(getMemoryV2)>("nvmlDeviceGetMemoryInfo_v2");
        getMemory = resolve<decltype(getMemory)>("nvmlDeviceGetMemoryInfo");
        getFields = resolve<decltype(getFields)>("nvmlDeviceGetFieldValues");
        getEnforcedLimit = resolve<UnsignedGetter>("nvmlDeviceGetEnforcedPowerLimit");
        getConfiguredLimit = resolve<UnsignedGetter>("nvmlDeviceGetPowerManagementLimit");
        getDefaultLimit = resolve<UnsignedGetter>("nvmlDeviceGetPowerManagementDefaultLimit");
        getPowerUsage = resolve<UnsignedGetter>("nvmlDeviceGetPowerUsage");
        getPstate = resolve<UnsignedGetter>("nvmlDeviceGetPerformanceState");
        getClock = resolve<IndexedGetter>("nvmlDeviceGetClockInfo");
        getFanCount = resolve<UnsignedGetter>("nvmlDeviceGetNumFans");
        getFanPercent = resolve<IndexedGetter>("nvmlDeviceGetFanSpeed_v2");
        getFanRpm = resolve<decltype(getFanRpm)>("nvmlDeviceGetFanSpeedRPM");
        getPcieCurrentGeneration = resolve<UnsignedGetter>("nvmlDeviceGetCurrPcieLinkGeneration");
        getPcieCurrentWidth = resolve<UnsignedGetter>("nvmlDeviceGetCurrPcieLinkWidth");
        getPcieMaxGeneration = resolve<UnsignedGetter>("nvmlDeviceGetMaxPcieLinkGeneration");
        getPcieMaxWidth = resolve<UnsignedGetter>("nvmlDeviceGetMaxPcieLinkWidth");
        getPcieThroughput = resolve<decltype(getPcieThroughput)>("nvmlDeviceGetPcieThroughput");
    }

    static void addPcieQueries(Device& device)
    {
        const auto group = QStringLiteral("gpu-pcie");
        const auto laneSpeed = QStringLiteral("GT/s");
        const auto traffic = QStringLiteral("B/s");
        device.addQuery(QueryKind::PcieCurrentLink, {
            {QStringLiteral("current-link"), group, {},
             QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Current PCIe link"),
             "nvmlDeviceGetCurrPcieLinkGeneration / nvmlDeviceGetCurrPcieLinkWidth", CurrentLink, false},
            {QStringLiteral("current-speed"), group, laneSpeed,
             QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Current PCIe speed"),
             "nvmlDeviceGetCurrPcieLinkGeneration", CurrentSpeed}
        });
        device.addQuery(QueryKind::PcieMaxLink, {
            {QStringLiteral("max-link"), group, {},
             QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Maximum PCIe link"),
             "nvmlDeviceGetMaxPcieLinkGeneration / nvmlDeviceGetMaxPcieLinkWidth", MaxLink, false},
            {QStringLiteral("max-speed"), group, laneSpeed,
             QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Maximum PCIe speed"),
             "nvmlDeviceGetMaxPcieLinkGeneration", MaxSpeed, false}
        });
        device.addQuery(QueryKind::PcieTraffic, {
            {QStringLiteral("rx"), group, traffic,
             QT_TRANSLATE_NOOP("NvidiaNvmlSource", "PCIe RX (GPU receive)"),
             "nvmlDeviceGetPcieThroughput · NVML_PCIE_UTIL_RX_BYTES", Rx}
        }, static_cast<unsigned int>(PcieDirection::Rx));
        device.addQuery(QueryKind::PcieTraffic, {
            {QStringLiteral("tx"), group, traffic,
             QT_TRANSLATE_NOOP("NvidiaNvmlSource", "PCIe TX (GPU transmit)"),
             "nvmlDeviceGetPcieThroughput · NVML_PCIE_UTIL_TX_BYTES", Tx}
        }, static_cast<unsigned int>(PcieDirection::Tx));
        device.addQuery(QueryKind::PcieCounters, {
            {QStringLiteral("replay"), group, {},
             QT_TRANSLATE_NOOP("NvidiaNvmlSource", "PCIe Replay"), "NVML_FI_DEV_PCIE_REPLAY_COUNTER", Replay, false},
            {QStringLiteral("replay-rollover"), group, {},
             QT_TRANSLATE_NOOP("NvidiaNvmlSource", "PCIe Replay Rollover"),
             "NVML_FI_DEV_PCIE_REPLAY_ROLLOVER_COUNTER", ReplayRollover, false},
            {QStringLiteral("l0-recovery"), group, {},
             QT_TRANSLATE_NOOP("NvidiaNvmlSource", "PCIe L0 → Recovery"),
             "NVML_FI_DEV_PCIE_L0_TO_RECOVERY_COUNTER", Recovery, false}
        });
    }

    static void addBaseQueries(Device& device, bool verifiedBoardPower)
    {
        device.verifiedBoardPower = verifiedBoardPower;
        const auto percent = QStringLiteral("%");
        const auto bytes = QStringLiteral("B");
        const auto watts = QStringLiteral("W");
        const auto temperatureGroup = QStringLiteral("temperature");
        const auto celsius = QStringLiteral("°C");
        const auto activity = QStringLiteral("gpu-utilization");
        const auto memoryGroup = QStringLiteral("gpu-memory");
        const auto power = QStringLiteral("power");
        constexpr auto* utilizationGetter = "nvmlDeviceGetUtilizationRates";
        constexpr auto* memoryGetter = "nvmlDeviceGetMemoryInfo_v2";
        constexpr auto* memoryCompatible = "nvmlDeviceGetMemoryInfo_v2 / nvmlDeviceGetMemoryInfo";
        device.addQuery(QueryKind::Temperature, {
            {QStringLiteral("core"), temperatureGroup, celsius,
             QT_TRANSLATE_NOOP("NvidiaNvmlSource", "GPU temperature"), "NVML_TEMPERATURE_GPU", CoreTemperature}
        });
        device.addQuery(QueryKind::TargetTemperature, {
            {QStringLiteral("target"), temperatureGroup, celsius,
             QT_TRANSLATE_NOOP("NvidiaNvmlSource", "GPU temperature limit"),
             "NVML_TEMPERATURE_THRESHOLD_ACOUSTIC_CURR", TargetTemperature, true, {},
             QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Driver-reported GPU target temperature%1")}
        });
        device.addQuery(QueryKind::ThermalMargin, {
            {QStringLiteral("thermal-margin"), temperatureGroup, QStringLiteral("Δ°C"),
             QT_TRANSLATE_NOOP("NvidiaNvmlSource", "GPU thermal margin (T.Limit)"), "nvmlDeviceGetMarginTemperature", ThermalMargin}
        });
        device.addQuery(QueryKind::Utilization, {
            {QStringLiteral("gpu"), activity, percent,
             QT_TRANSLATE_NOOP("NvidiaNvmlSource", "GPU utilization"), utilizationGetter, GpuActivity},
            {QStringLiteral("memory-activity"), activity, percent,
             QT_TRANSLATE_NOOP("NvidiaNvmlSource", "GPU memory read/write activity"), utilizationGetter, MemoryActivity}
        });
        device.addQuery(QueryKind::Encoder, {
            {QStringLiteral("nvenc"), activity, percent, QT_TRANSLATE_NOOP("NvidiaNvmlSource", "NVENC utilization"),
             "nvmlDeviceGetEncoderUtilization", Encoder}
        });
        device.addQuery(QueryKind::Decoder, {
            {QStringLiteral("nvdec"), activity, percent, QT_TRANSLATE_NOOP("NvidiaNvmlSource", "NVDEC utilization"),
             "nvmlDeviceGetDecoderUtilization", Decoder}
        });
        device.addQuery(QueryKind::Memory, {
            {QStringLiteral("total"), memoryGroup, bytes,
             QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Total VRAM"), memoryCompatible, TotalMemory},
            {QStringLiteral("free"), memoryGroup, bytes,
             QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Free VRAM"), memoryCompatible, FreeMemory},
            {QStringLiteral("allocated"), memoryGroup, bytes,
             QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Allocated VRAM"), memoryGetter, AllocatedMemory},
            {QStringLiteral("reserved"), memoryGroup, bytes,
             QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Reserved VRAM"), memoryGetter, ReservedMemory},
            {QStringLiteral("allocated-percent"), memoryGroup, percent,
             QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Allocated VRAM share"), memoryGetter, AllocatedShare}
        });
        auto& powerQuery = device.addQuery(QueryKind::Power, {
            {QStringLiteral("gpu-average-1s"), power, watts,
             QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Current GPU power"), "NVML_FI_DEV_POWER_AVERAGE",
             AveragePower, true, {},
             verifiedBoardPower ? QT_TRANSLATE_NOOP("NvidiaNvmlSource", "NVML board power averaged over 1 s%1")
                                : QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Average GPU power reported by NVML%1")},
            {QStringLiteral("limit-default"), power, watts,
             QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Default power limit"), "nvmlDeviceGetPowerManagementDefaultLimit", DefaultLimit, false},
            {QStringLiteral("limit-enforced"), power, watts,
             QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Enforced power limit"), "nvmlDeviceGetEnforcedPowerLimit", EnforcedLimit, false},
            {QStringLiteral("share-default-limit"), power, percent,
             QT_TRANSLATE_NOOP("NvidiaNvmlSource", "GPU power (% of factory limit)"),
             "NVML_FI_DEV_POWER_AVERAGE / nvmlDeviceGetPowerManagementDefaultLimit", DefaultPowerShare},
            {QStringLiteral("share-enforced-limit"), power, percent,
             device.instantaneousPower ? QT_TRANSLATE_NOOP("NvidiaNvmlSource", "GPU power (% of enforced limit)")
                                       : QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Total GPU power (% of active limit)"),
             device.instantaneousPower ? "nvmlDeviceGetPowerUsage / nvmlDeviceGetEnforcedPowerLimit"
                                       : "NVML_FI_DEV_POWER_AVERAGE / nvmlDeviceGetEnforcedPowerLimit", EnforcedPowerShare}
        });
        if (device.instantaneousPower) {
            device.addChannel(powerQuery, {u"gpu_power"_s, power, watts,
                QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Current GPU power"), "nvmlDeviceGetPowerUsage", AveragePower});
        }
        device.addQuery(QueryKind::PerformanceState, {{u"pstate"_s, u"gpu-performance"_s, u"P-state"_s,
            QT_TRANSLATE_NOOP("NvidiaNvmlSource", "GPU performance state"), "nvmlDeviceGetPerformanceState", 0, false}});
        const auto frequency = QStringLiteral("frequency");
        const auto mhz = QStringLiteral("MHz");
        // Indices match the public NVML_CLOCK_GRAPHICS, SM, MEM and VIDEO enum values.
        device.addQuery(QueryKind::Clock, {{QStringLiteral("graphics"), frequency, mhz,
            QT_TRANSLATE_NOOP("NvidiaNvmlSource", "GPU clock"), "NVML_CLOCK_GRAPHICS", GraphicsClock}}, 0);
        device.addQuery(QueryKind::Clock, {{QStringLiteral("sm"), frequency, mhz,
            QT_TRANSLATE_NOOP("NvidiaNvmlSource", "SM clock"), "NVML_CLOCK_SM", SmClock}}, 1);
        device.addQuery(QueryKind::Clock, {{QStringLiteral("memory"), frequency, mhz,
            QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Memory clock (NVML)"), "NVML_CLOCK_MEM", MemoryClock}}, 2);
        device.addQuery(QueryKind::Clock, {{QStringLiteral("video"), frequency, mhz,
            QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Video clock"), "NVML_CLOCK_VIDEO", VideoClock}}, 3);
    }

    NvmlResult temperature(NvmlDevice device, double& value) const
    {
        if (getTemperatureV) {
            NvmlTemperatureV1 sample{temperatureVersion, NvmlTemperatureSensor::Gpu, 0};
            const auto result = getTemperatureV(device, &sample);
            if (result == NvmlResult::Success) {
                value = sample.temperature;
            }
            if (!getTemperature || !needsFallback(result)) {
                return result;
            }
        }
        if (!getTemperature) {
            return NvmlResult::FunctionNotFound;
        }
        unsigned int sample = 0;
        const auto result = getTemperature(device, NvmlTemperatureSensor::Gpu, &sample);
        if (result == NvmlResult::Success) {
            value = sample;
        }
        return result;
    }

    template<typename Getter, typename... Args>
    static Measurements scalar(Getter getter, NvmlDevice device, double divisor, Args... args)
    {
        if (!getter) {
            return failed(NvmlResult::FunctionNotFound);
        }
        unsigned int value = 0;
        const auto result = getter(device, args..., &value);
        return result == NvmlResult::Success ? Measurements{measured(value / divisor)} : failed(result);
    }

    Measurements memory(Device& device) const
    {
        if (getMemoryV2 && !device.legacyMemory) {
            NvmlMemoryV2 info{memoryVersion, 0, 0, 0, 0};
            const auto result = getMemoryV2(device.handle, &info);
            if (result == NvmlResult::Success) {
                device.memoryV2Confirmed = true;
                // Driver versions disagree about whether used includes reserved bytes.
                const bool allocatedConfirmed = info.free <= info.total && info.reserved <= info.total - info.free
                    && info.used == info.total - info.free - info.reserved;
                const Measurement noValue{NvmlResult::Success, std::nullopt};
                const Measurement allocated = allocatedConfirmed ? measured(MemoryBytes{info.used}) : noValue;
                const Measurement percent = allocatedConfirmed && info.total != 0
                    ? measured(100.0 * static_cast<double>(info.used) / static_cast<double>(info.total))
                    : noValue;
                return {measured(MemoryBytes{info.total}), measured(MemoryBytes{info.free}),
                        allocated, measured(MemoryBytes{info.reserved}), percent};
            }
            if (!needsFallback(result)) {
                return failed(result);
            }
            device.legacyMemory = !device.memoryV2Confirmed;
        }
        NvmlMemory info{};
        const auto result = getMemory ? getMemory(device.handle, &info) : NvmlResult::FunctionNotFound;
        if (result == NvmlResult::Success) {
            return {measured(MemoryBytes{info.total}), measured(MemoryBytes{info.free})};
        }
        return {Measurement{result, {}}, Measurement{result, {}}};
    }

    static Measurement powerReading(const NvmlFieldValue& field)
    {
        switch (field.valueType) {
        case unsignedIntFieldType:
            return measured(field.value.uintValue / 1000.0);
        case unsignedLongFieldType:
            return measured(static_cast<double>(field.value.ulongValue) / 1000.0);
        case unsignedLongLongFieldType:
            return measured(static_cast<double>(field.value.wideValue) / 1000.0);
        default:
            return {NvmlResult::Success, {}};
        }
    }

    static Measurement pcieCounterReading(const NvmlFieldValue& field)
    {
        if (field.valueType != unsignedIntFieldType) {
            return {NvmlResult::Success, {}};
        }
        return measured(static_cast<quint64>(field.value.uintValue));
    }

    using FieldDecoder = Measurement (*)(const NvmlFieldValue&);

    static Measurement fieldReading(const NvmlFieldValue& field, unsigned int id, FieldDecoder decode)
    {
        if (field.fieldId != id || field.scopeId != 0 || field.result == NvmlResult::FieldNotReturned) {
            return {NvmlResult::NoData, {}};
        }
        auto result = field.result == NvmlResult::Success ? decode(field) : Measurement{field.result, {}};
        if (field.timestamp > 0)
            result.nativeTimestampUs = field.timestamp;
        return result;
    }

    Measurement readField(NvmlDevice handle, unsigned int id, FieldDecoder decode) const
    {
        if (!getFields) {
            return {NvmlResult::FunctionNotFound, {}};
        }
        NvmlFieldValue field{};
        field.fieldId = id;
        field.result = NvmlResult::FieldNotReturned;
        const auto result = getFields(handle, 1, &field);
        return result == NvmlResult::Success ? fieldReading(field, id, decode) : Measurement{result, {}};
    }

    Measurements pcieCounters(Device& device, const Query& query) const
    {
        if (!getFields) {
            return failed(NvmlResult::FunctionNotFound);
        }
        constexpr auto& ids = pcieCounterFields;
        const auto readSingle = [&](unsigned int id) {
            return readField(device.handle, id, pcieCounterReading);
        };
        std::array<NvmlFieldValue, ids.size()> fields{};
        std::array<std::size_t, ids.size()> channels{};
        int count = 0;
        for (std::size_t i = 0; i < ids.size(); ++i) {
            if (query.channels[static_cast<qsizetype>(i)].mayRead()) {
                auto& field = fields[static_cast<std::size_t>(count)];
                field.fieldId = ids[i];
                field.result = NvmlResult::FieldNotReturned;
                channels[static_cast<std::size_t>(count++)] = i;
            }
        }

        if (count == 1) {
            Measurements values;
            values[channels[0]] = readSingle(ids[channels[0]]);
            return values;
        }
        if (!device.separatePcieFields) {
            const auto result = getFields(device.handle, count, fields.data());
            if (result == NvmlResult::InvalidArgument || needsFallback(result)) {
                // Once a counter worked, an incomplete batch must not lock out a later recovery.
                device.separatePcieFields = std::ranges::none_of(query.channels, [](const Channel& channel) {
                    return channel.capability == Capability::Available;
                });
            } else if (result != NvmlResult::Success) {
                return failed(result);
            } else {
                Measurements values;
                for (int i = 0; i < count; ++i) {
                    const auto index = static_cast<std::size_t>(i);
                    const bool untouched = fields[index].result == NvmlResult::FieldNotReturned;
                    values[channels[index]] = untouched
                        ? readSingle(ids[channels[index]])
                        : fieldReading(fields[index], ids[channels[index]], pcieCounterReading);
                }
                return values;
            }
        }

        // Some implementations reject a mixed batch before populating any fields.
        Measurements values;
        for (int i = 0; i < count; ++i) {
            const auto index = static_cast<std::size_t>(i);
            values[channels[index]] = readSingle(ids[channels[index]]);
        }
        return values;
    }

    static Measurements pcieLink(NvmlDevice handle, UnsignedGetter generationGetter, UnsignedGetter widthGetter,
                                 const Query& query)
    {
        unsigned int generation = 0;
        const auto generationResult = generationGetter ? generationGetter(handle, &generation)
                                                       : NvmlResult::FunctionNotFound;
        if (generationResult != NvmlResult::Success) {
            return failed(generationResult);
        }

        Measurements values = failed(NvmlResult::Success);
        // PCI-SIG transfer rates in GT/s per lane for generations 1–7.
        constexpr std::array speeds{0.0, 2.5, 5.0, 8.0, 16.0, 32.0, 64.0, 128.0};
        if (generation > 0 && generation < speeds.size()) {
            values[1] = measured(PcieLaneSpeed{speeds[generation]});
        }
        if (generation > 0 && query.channels[0].mayRead()) {
            unsigned int width = 0;
            const auto widthResult = widthGetter ? widthGetter(handle, &width) : NvmlResult::FunctionNotFound;
            values[0] = widthResult == NvmlResult::Success && width > 0
                ? measured(PcieLink{generation, width}) : Measurement{widthResult, {}};
        }
        return values;
    }

    static Measurements engineUtilization(EngineGetter getter, NvmlDevice handle)
    {
        unsigned int utilization = 0;
        unsigned int periodUs = 0;
        const auto result = getter ? getter(handle, &utilization, &periodUs) : NvmlResult::FunctionNotFound;
        if (result != NvmlResult::Success) {
            return failed(result);
        }
        return {measured(VideoUtilization{utilization, periodUs})};
    }

    Measurements sample(Device& device, const Query& query, bool experimentalEnabled) const
    {
        const auto handle = device.handle;
        switch (query.kind) {
        case QueryKind::Temperature: {
            double value = 0;
            const auto result = temperature(handle, value);
            return result == NvmlResult::Success ? Measurements{measured(value)} : failed(result);
        }
        case QueryKind::Hotspot:
            return hotspot(device);
        case QueryKind::CoreVoltage:
            return coreVoltage(device);
        case QueryKind::PowerMonitor:
            return powerMonitor(device);
        case QueryKind::PascalPowerChannel:
            return pascalPowerChannel(device, query.index);
        case QueryKind::TargetTemperature:
            return scalar(getTemperatureThreshold, handle, 1.0, acousticTargetThreshold);
        case QueryKind::ThermalMargin: {
            NvmlMarginTemperatureV1 margin{marginVersion, 0};
            const auto result = getMarginTemperature ? getMarginTemperature(handle, &margin) : NvmlResult::FunctionNotFound;
            return result == NvmlResult::Success
                ? Measurements{measured(static_cast<double>(margin.marginTemperature))} : failed(result);
        }
        case QueryKind::Utilization: {
            NvmlUtilization rates{};
            const auto result = getUtilization ? getUtilization(handle, &rates) : NvmlResult::FunctionNotFound;
            return result == NvmlResult::Success
                ? Measurements{measured(static_cast<double>(rates.gpu)), measured(static_cast<double>(rates.memory))}
                : failed(result);
        }
        case QueryKind::Encoder:
            return engineUtilization(getEncoderUtilization, handle);
        case QueryKind::Decoder:
            return engineUtilization(getDecoderUtilization, handle);
        case QueryKind::Memory:
            return memory(device);
        case QueryKind::Power: {
            // Reuse the same readings for the displayed values and the percentages.
            const auto power = query.channels[0].mayRead()
                ? readField(handle, powerAverageField, powerReading) : Measurement{};
            const auto factory = query.channels[1].mayRead()
                ? scalar(getDefaultLimit, handle, 1000.0)[0] : Measurement{};
            const auto applied = query.channels[2].mayRead()
                ? scalar(getEnforcedLimit, handle, 1000.0)[0] : Measurement{};
            const auto instantaneous = experimentalEnabled && device.instantaneousPower
                && query.channels[instantaneousPowerSample].mayRead()
                ? scalar(getPowerUsage, handle, 1000.0)[0] : Measurement{};
            const auto share = [](const Measurement& powerValue, const Measurement& limit) -> Measurement {
                if (!limit.value && needsFallback(limit.result)) {
                    return limit;
                }
                if (!powerValue.value) {
                    return powerValue;
                }
                if (!limit.value) {
                    return limit;
                }
                const auto watts = std::get<double>(*limit.value);
                return watts > 0 ? measured(100.0 * std::get<double>(*powerValue.value) / watts)
                                 : Measurement{NvmlResult::NoData, {}};
            };
            Measurements values{power, factory, applied, share(power, factory),
                share(device.instantaneousPower ? instantaneous : power, applied), instantaneous};
            const auto scaleInput = device.instantaneousPower ? instantaneousPowerSample : 0;
            if ((!device.instantaneousPower || experimentalEnabled) && query.channels[scaleInput].mayRead()
                && !applied.value && needsFallback(applied.result)) {
                values[configuredLimitSample] = scalar(getConfiguredLimit, handle, 1000.0)[0];
            }
            return values;
        }
        case QueryKind::PerformanceState: {
            if (!getPstate)
                return failed(NvmlResult::FunctionNotFound);
            unsigned int state = 0;
            const auto result = getPstate(handle, &state);
            return result == NvmlResult::Success && state <= 15
                ? Measurements{measured(PerformanceState{state})} : failed(result);
        }
        case QueryKind::Clock:
            return scalar(getClock, handle, 1.0, query.index);
        case QueryKind::FanPercent:
            return scalar(getFanPercent, handle, 1.0, query.index);
        case QueryKind::FanRpm: {
            NvmlFanSpeedV1 speed{fanSpeedVersion, query.index, 0};
            const auto result = getFanRpm ? getFanRpm(handle, &speed) : NvmlResult::FunctionNotFound;
            return result == NvmlResult::Success ? Measurements{measured(static_cast<double>(speed.speed))} : failed(result);
        }
        case QueryKind::PcieCurrentLink:
            return pcieLink(handle, getPcieCurrentGeneration, getPcieCurrentWidth, query);
        case QueryKind::PcieMaxLink:
            return pcieLink(handle, getPcieMaxGeneration, getPcieMaxWidth, query);
        case QueryKind::PcieTraffic: {
            unsigned int kilobytesPerSecond = 0;
            const auto result = getPcieThroughput
                ? getPcieThroughput(handle, static_cast<PcieDirection>(query.index), &kilobytesPerSecond)
                : NvmlResult::FunctionNotFound;
            return result == NvmlResult::Success
                ? Measurements{measured(PcieTraffic{kilobytesPerSecond})} : failed(result);
        }
        case QueryKind::PcieCounters:
            return pcieCounters(device, query);
        }
        Q_UNREACHABLE();
    }

    void addFanQueries(Device& device) const
    {
        if (!device.enumerateFans || !getFanCount || (!getFanPercent && !getFanRpm)) {
            return;
        }
        unsigned int count = 0;
        const auto result = getFanCount(device.handle, &count);
        if (result != NvmlResult::Success && !needsFallback(result)) {
            return;
        }
        device.enumerateFans = false;
        for (unsigned int fan = 0; result == NvmlResult::Success && fan < count; ++fan) {
            const auto channel = QStringLiteral("fan/%1/").arg(fan);
            const auto number = QString::number(fan + 1);
            const auto order = FirstFan + 2 * static_cast<int>(fan);
            if (getFanPercent) {
                device.addQuery(QueryKind::FanPercent, {
                    {channel + QStringLiteral("intended-percent"), QStringLiteral("fan"), QStringLiteral("%"),
                     QT_TRANSLATE_NOOP("NvidiaNvmlSource", "GPU fan %1"), "nvmlDeviceGetFanSpeed_v2",
                     order, true, number}
                }, fan);
            }
            if (getFanRpm) {
                device.addQuery(QueryKind::FanRpm, {
                    {channel + QStringLiteral("rpm"), QStringLiteral("fan"), QStringLiteral("RPM"),
                     QT_TRANSLATE_NOOP("NvidiaNvmlSource", "GPU fan %1 speed"), "nvmlDeviceGetFanSpeedRPM",
                     order + 1, true, number}
                }, fan);
            }
        }
    }

    void poll(Device& device, Query& query, QList<SensorSample>& samples, bool experimentalEnabled)
    {
        if (!query.mayRead()) {
            return;
        }
        const auto values = sample(device, query, experimentalEnabled);
        const auto receivedAt = QDateTime::currentDateTimeUtc();
        const auto sampledAt = std::chrono::steady_clock::now();
        for (qsizetype i = 0; i < query.channels.size(); ++i) {
            auto& channel = query.channels[i];
            const auto& measurement = values[static_cast<std::size_t>(i)];
            const auto& field = channel.metadata.id.channel;
            if (!channel.mayRead() || (!experimentalEnabled && device.instantaneousPower
                                       && isPascalExperimentalChannel(field))) {
                continue;
            }
            channel.lastQuery = queryResult(channel.metadata.originalName, field, channel.metadata.unit, measurement);
            const bool instantaneousShare = device.instantaneousPower && field == u"share-enforced-limit";
            if (field == u"gpu_power" || instantaneousShare) {
                channel.lastQuery.insert(u"averaging"_s, u"instantaneous"_s);
                channel.lastQuery.insert(u"scope"_s, u"gpu_and_associated_circuitry"_s);
                if (instantaneousShare) {
                    const auto watts = [](const Measurement& input) {
                        return input.value ? QJsonValue(std::get<double>(*input.value)) : QJsonValue(QJsonValue::Null);
                    };
                    channel.lastQuery.insert(u"power_watts"_s, watts(values[instantaneousPowerSample]));
                    channel.lastQuery.insert(u"enforced_limit_watts"_s, watts(values[2]));
                }
            } else if (query.kind == QueryKind::Power && field == u"gpu-average-1s") {
                channel.lastQuery.insert(u"nvml_field_id"_s, static_cast<int>(powerAverageField));
                channel.lastQuery.insert(u"nvml_scope_id"_s, 0);
                channel.lastQuery.insert(u"averaging"_s, u"one_second"_s);
                channel.lastQuery.insert(u"scope"_s, device.verifiedBoardPower ? u"board_power_verified_by_profile"_s : u"gpu_only"_s);
            } else if (query.kind == QueryKind::Power && field.startsWith(u"limit-")) {
                channel.lastQuery.insert(u"averaging"_s, u"configured_limit"_s);
                channel.lastQuery.insert(u"scope"_s, u"gpu_and_associated_circuitry"_s);
            } else if (query.kind == QueryKind::PowerMonitor && device.profile) {
                if (field == u"rail-average") {
                    const auto mask = channel.metadata.unit == u"W" ? device.profile->powerSummaryMask
                        : device.profile->voltageSummaryMask;
                    channel.lastQuery.insert(u"aggregation"_s, u"arithmetic_mean_of_profile_channels"_s);
                    channel.lastQuery.insert(u"channel_mask"_s, static_cast<qint64>(mask));
                } else {
                    bool valid = false;
                    const auto index = field.sliced(5).toUInt(&valid);
                    const auto rail = std::ranges::find(device.profile->rails, index, &PowerRail::index);
                    if (valid && rail != device.profile->rails.end()) {
                        channel.lastQuery.insert(u"rail_index"_s, static_cast<qint64>(rail->index));
                        channel.lastQuery.insert(u"rail_class"_s, static_cast<qint64>(rail->channelClass));
                        channel.lastQuery.insert(u"rail_tag"_s, static_cast<qint64>(rail->tag));
                        channel.lastQuery.insert(u"rail_meaning"_s, QString::fromUtf8(rail->description));
                    }
                }
                channel.lastQuery.insert(u"scope"_s, field);
                if (channel.metadata.unit == u"W")
                    channel.lastQuery.insert(u"averaging"_s, u"driver_window_unspecified"_s);
            }
            if (field == u"allocated-percent" || field.startsWith(u"share-")
                || field == u"max-speed" || field == u"current-speed" || field == u"rail-average")
                channel.lastQuery.insert(u"origin"_s, u"calculation"_s);
            std::optional<SensorScaleCandidate> scale;
            const auto scaleInput = device.instantaneousPower ? instantaneousPowerSample : 0;
            if (query.kind == QueryKind::Power && i == scaleInput) {
                const bool enforced = values[2].value.has_value();
                const auto& limit = enforced ? values[2].value : values[configuredLimitSample].value;
                if (limit && std::get<double>(*limit) > 0) {
                    scale = SensorScaleCandidate{0, std::get<double>(*limit), channel.metadata.unit,
                        enforced ? SensorScaleOrigin::NvmlEnforcedLimit : SensorScaleOrigin::NvmlConfiguredLimit};
                }
            } else if (query.kind == QueryKind::Memory && channel.metadata.unit == u"B" && values[0].value) {
                const auto total = std::get<MemoryBytes>(*values[0].value).value;
                if (total > 0) {
                    scale = SensorScaleCandidate{0, static_cast<long double>(total), channel.metadata.unit,
                                                 SensorScaleOrigin::VramCapacity};
                }
            }
            const bool experimental = channel.metadata.eligibility.qualification
                == telemetry::SensorQualification::ExperimentalApproved;
            const bool requiresCurrentValue = instantaneousShare || field == u"gpu_power"
                || query.kind == QueryKind::PerformanceState;
            const bool hasShareInput = instantaneousShare
                && (values[instantaneousPowerSample].value || values[2].value);
            if (measurement.value) {
                SensorReading reading;
                reading.unit = channel.metadata.unit;
                catalogChanged |= channel.capability != Capability::Available;
                channel.capability = Capability::Available;
                reading.status = SensorStatus::Fresh;
                reading.receivedAt = receivedAt;
                reading.sampledAt = sampledAt;
                std::visit([&reading](const auto& value) { setValue(reading, value); }, *measurement.value);
                reading.hardwareScale = scale;
                if (!experimental) {
                    channel.lastSuccessful = reading;
                }
                samples.append({channel.metadata.id, std::move(reading)});
            } else if (hasShareInput || (experimental && measurement.result == NvmlResult::Success
                                         && !(device.pascalNvApi && isPascalNvApiKind(query.kind)))
                       || ((experimental || requiresCurrentValue) && channel.capability == Capability::Available)) {
                catalogChanged |= channel.capability != Capability::Available;
                channel.capability = Capability::Available;
                SensorReading unavailable{std::nullopt, channel.metadata.unit, {}, SensorStatus::Unavailable};
                unavailable.availabilityReason = measurement.result == NvmlResult::Success
                    ? AvailabilityReason::FieldMissing : AvailabilityReason::InterfaceUnavailable;
                samples.append({channel.metadata.id, std::move(unavailable)});
            } else if (channel.lastSuccessful) {
                auto stale = *channel.lastSuccessful;
                stale.status = SensorStatus::Stale;
                stale.hardwareScale = scale;
                samples.append({channel.metadata.id, std::move(stale)});
            } else if (needsFallback(measurement.result)) {
                channel.capability = measurement.result == NvmlResult::FunctionNotFound
                    ? Capability::MissingGetter : Capability::Unsupported;
                qCDebug(nvmlLog) << "Skipping initial NVIDIA sensor" << channel.metadata.id.component
                                 << channel.metadata.id.channel << channel.metadata.id.quantity
                                 << static_cast<int>(measurement.result);
            }
            // An unreadable channel without a terminal result stays pending.
        }
    }

    void diagnosticResult(const Device& device, QJsonObject result, std::optional<SensorId> id = {})
    {
        result.insert(u"device"_s, device.identity);
        observations.append({std::move(result), std::move(id)});
    }

    void pollDevice(Device& device, QList<SensorSample>& samples, bool experimentalEnabled)
    {
        addFanQueries(device);
        if (device.pascalNvApi)
            pollPascalPower(device, experimentalEnabled);
        for (auto& query : device.queries) {
            const bool pascalNvApi = device.pascalNvApi && isPascalNvApiKind(query.kind);
            const bool disabled = !experimentalEnabled && ((device.profile && device.profile->experimental
                && (query.kind == QueryKind::PowerMonitor || query.kind == QueryKind::CoreVoltage))
                || (device.instantaneousPower && query.kind == QueryKind::PerformanceState) || pascalNvApi);
            if (!disabled)
                poll(device, query, samples, experimentalEnabled);
            for (const auto& channel : query.channels) {
                const bool pascalExperimental = pascalNvApi
                    || (device.instantaneousPower && isPascalExperimentalChannel(channel.metadata.id.channel));
                auto observation = channel.lastQuery;
                if (disabled || (pascalExperimental && !experimentalEnabled)) {
                    observation = queryResult(channel.metadata.originalName, channel.metadata.id.channel,
                                               channel.metadata.unit, {});
                    observation.insert(u"status"_s, u"experimental_disabled"_s);
                    observation.insert(u"request_attempted"_s, false);
                    observation.remove(u"api_result"_s);
                }
                if (pascalExperimental && !observation.isEmpty())
                    observation.insert(u"qualification"_s, u"experimental"_s);
                if (!observation.isEmpty())
                    diagnosticResult(device, std::move(observation), channel.metadata.id);
            }
        }
        if (!device.instantaneousPower) {
            auto legacy = queryResult(u"nvmlDeviceGetPowerUsage"_s, u"gpu_power"_s, u"W"_s,
                                      scalar(getPowerUsage, device.handle, 1000.0).front());
            legacy.insert(u"scope"_s, u"gpu_and_associated_circuitry"_s);
            const auto product = device.identity.value(u"pci_device"_s).toInt();
            legacy.insert(u"averaging"_s, product == 0x2704 || product == 0x25a2 ? u"one_second"_s : u"architecture_dependent"_s);
            legacy.insert(u"publication_reason"_s, u"no_nvml_power_usage_projection"_s);
            diagnosticResult(device, std::move(legacy));
        }

        for (const auto kind : {QueryKind::Hotspot, QueryKind::CoreVoltage, QueryKind::PowerMonitor}) {
            if (device.pascalNvApi && kind == QueryKind::PowerMonitor)
                continue;
            if (std::ranges::any_of(device.queries, [kind](const Query& q) { return q.kind == kind; }))
                continue;
            const auto field = kind == QueryKind::Hotspot ? u"hotspot"_s
                : kind == QueryKind::CoreVoltage ? u"core-voltage"_s : u"power_rails"_s;
            const auto reason = device.pascalNvApi && !experimentalEnabled ? u"experimental_disabled"_s : device.nvApiStatus;
            QJsonObject result{{u"api"_s, u"NvAPI"_s}, {u"field"_s, field}, {u"request_attempted"_s, false},
                {u"status"_s, reason}, {u"publication_reason"_s, reason}};
            if (device.pascalNvApi) {
                result.insert(u"api"_s, kind == QueryKind::Hotspot ? u"NvAPI 0x65fe3aad"_s : u"NvAPI 0x465f9bcf"_s);
                result.insert(u"qualification"_s, u"experimental"_s);
            }
            diagnosticResult(device, std::move(result));
        }
    }
};

NvidiaNvmlSource::NvidiaNvmlSource() = default;
NvidiaNvmlSource::~NvidiaNvmlSource() = default;

bool NvidiaNvmlSource::hasPowerRailBoardProfile(quint32 device, quint32 subsystem)
{
    return powerRailBoardProfile(device, subsystem) != nullptr;
}

QString NvidiaNvmlSource::sourceId() const { return Id.toString(); }
std::chrono::milliseconds NvidiaNvmlSource::pollInterval() const { return std::chrono::seconds(1); }

QList<SensorMetadata> NvidiaNvmlSource::discover()
{
    suspend();
    auto session = std::make_unique<Session>();
    const auto discovery = [&](const QString& api, NvmlResult status, QJsonValue value = QJsonValue::Null) {
        auto item = queryResult(api, u"device_discovery"_s, {}, {status, value.isDouble()
            ? std::optional<MetricValue>{value.toDouble()} : std::nullopt});
        item.insert(u"value"_s, value);
        if (status == NvmlResult::Success && value.isNull())
            item.insert(u"status"_s, u"completed"_s);
        item.insert(u"publication_reason"_s, u"discovery_only"_s);
        m_discovery.append({std::move(item)});
    };
    if (!session->library) {
        discovery(u"dlopen(libnvidia-ml.so.1)"_s, NvmlResult::FunctionNotFound);
        qCInfo(nvmlLog) << "NVML library unavailable:" << dlerror();
        return {};
    }

    const auto init = session->resolve<NvmlResult (*)()>("nvmlInit_v2");
    session->shutdown = session->resolve<decltype(session->shutdown)>("nvmlShutdown");
    const auto count = session->resolve<NvmlResult (*)(unsigned int*)>("nvmlDeviceGetCount_v2");
    const auto getHandle = session->resolve<NvmlResult (*)(unsigned int, NvmlDevice*)>("nvmlDeviceGetHandleByIndex_v2");
    using DeviceText = NvmlResult (*)(NvmlDevice, char*, unsigned int);
    const auto getUuid = session->resolve<DeviceText>("nvmlDeviceGetUUID");
    const auto getName = session->resolve<DeviceText>("nvmlDeviceGetName");
    const auto getVbios = session->resolve<DeviceText>("nvmlDeviceGetVbiosVersion");
    const auto getPciInfo = session->resolve<NvmlResult (*)(NvmlDevice, NvmlPciInfo*)>("nvmlDeviceGetPciInfo_v3");
    if (!init || !session->shutdown || !count || !getHandle || !getUuid) {
        discovery(u"resolve_nvml_discovery_symbols"_s, NvmlResult::FunctionNotFound);
        qCInfo(nvmlLog) << "NVML device discovery API is incomplete";
        return {};
    }
    const auto initResult = init();
    discovery(u"nvmlInit_v2"_s, initResult);
    if (initResult != NvmlResult::Success) {
        qCInfo(nvmlLog) << "NVML initialization returned" << static_cast<int>(initResult);
        return {};
    }
    session->initialized = true;

    unsigned int deviceCount = 0;
    const auto countResult = count(&deviceCount);
    discovery(u"nvmlDeviceGetCount_v2"_s, countResult, countResult == NvmlResult::Success
        ? QJsonValue(static_cast<qint64>(deviceCount)) : QJsonValue(QJsonValue::Null));
    if (countResult != NvmlResult::Success) {
        qCInfo(nvmlLog) << "NVML device enumeration returned" << static_cast<int>(countResult);
        return {};
    }
    if (deviceCount == 0) {
        qCInfo(nvmlLog) << "NVML found no GPUs";
        return {};
    }
    session->resolveGetters();
    const auto getDriver = session->resolve<NvmlResult (*)(char*, unsigned int)>("nvmlSystemGetDriverVersion");
    char driver[96]{};
    const auto driverVersion = getDriver && getDriver(driver, sizeof(driver)) == NvmlResult::Success
        ? nvmlString(driver) : QString{};
    QHash<unsigned int, unsigned int> busCounts;

    static const QRegularExpression gpuUuid(QRegularExpression::anchoredPattern(
        QStringLiteral("GPU-[0-9a-fA-F]{8}(?:-[0-9a-fA-F]{4}){3}-[0-9a-fA-F]{12}")));
    QSet<QString> seen;
    for (unsigned int i = 0; i < deviceCount; ++i) {
        NvmlDevice device{};
        const auto handleResult = getHandle(i, &device);
        if (handleResult != NvmlResult::Success || !device.handle) {
            qCInfo(nvmlLog) << "NVML skipped GPU index" << i << "after handle query returned" << static_cast<int>(handleResult);
            continue;
        }
        NvmlPciInfo pci{};
        const bool hasPci = getPciInfo && getPciInfo(device, &pci) == NvmlResult::Success;
        const auto bdf = hasPci ? normalizedBdf(pci) : QString{};
        const bool verifiedBdf = hasPci && pci.bus <= 0xff && pci.device <= 0x1f
            && bdf == QStringLiteral("%1:%2:%3.0").arg(pci.domain, 4, 16, QLatin1Char('0'))
                   .arg(pci.bus, 2, 16, QLatin1Char('0')).arg(pci.device, 2, 16, QLatin1Char('0'));
        if (verifiedBdf) {
            ++busCounts[pci.bus];
        }
        char uuidBuffer[96]{};
        const auto uuidResult = getUuid(device, uuidBuffer, sizeof(uuidBuffer));
        const auto uuid = nvmlString(uuidBuffer);
        if (uuidResult != NvmlResult::Success || !gpuUuid.match(uuid).hasMatch()) {
            qCInfo(nvmlLog) << "NVML skipped GPU without a valid UUID, index" << i << "PCI" << bdf
                            << "UUID query result" << static_cast<int>(uuidResult);
            continue;
        }
        const auto key = QStringLiteral("gpu/GPU-") + uuid.sliced(4).toLower();
        if (seen.contains(key)) {
            continue;
        }
        char nameBuffer[96]{};
        auto name = getName && getName(device, nameBuffer, sizeof(nameBuffer)) == NvmlResult::Success
            ? nvmlString(nameBuffer) : QString{};
        if (name.isEmpty()) {
            name = QStringLiteral("NVIDIA");
        }
        SensorComponent component{key, name, SensorComponentKind::Other};
        component.localizedName = {"NvidiaNvmlSource", QT_TRANSLATE_NOOP("NvidiaNvmlSource", "Graphics card — %1"), name};
        Session::Device candidate{device, std::move(component), bdf};
        char vbios[96]{};
        const auto biosResult = getVbios ? getVbios(device, vbios, sizeof(vbios)) : NvmlResult::FunctionNotFound;
        candidate.identity = {{u"index"_s, static_cast<qint64>(i)}, {u"pci_bdf"_s, bdf}, {u"name"_s, name},
            {u"driver"_s, driverVersion}, {u"vbios"_s, nvmlString(vbios)},
            {u"vbios_api_result"_s, static_cast<int>(biosResult)}};
        if (hasPci) {
            candidate.identity.insert(u"pci_device"_s, static_cast<int>(pci.pciDeviceId >> 16));
            candidate.identity.insert(u"pci_vendor"_s, static_cast<int>(pci.pciDeviceId & 0xffff));
            candidate.identity.insert(u"pci_subsystem"_s, static_cast<qint64>(pci.pciSubSystemId));
        }
        // The host audit confirmed board scope and the 1 s averaging window for this Palit RTX 4080.
        const auto* profile = hasPci ? powerRailBoardProfile(pci.pciDeviceId, pci.pciSubSystemId) : nullptr;
        const bool verifiedBoardPower = profile == &palit4080;
        candidate.instantaneousPower = hasPci && pci.pciDeviceId == gtx1080TiPciId;
        candidate.pascalNvApi = verifiedBdf && candidate.instantaneousPower && pci.pciSubSystemId == referencePascalSubsystem
            && biosResult == NvmlResult::Success && candidate.identity.value(u"vbios"_s).toString() == u"86.02.40.00.49"
            && driverVersion == u"580.178.04" && QSysInfo::buildCpuArchitecture() == u"x86_64";
        if (verifiedBdf && profile && driverVersion == profile->identity.driver
            && QSysInfo::buildCpuArchitecture() == profile->identity.architecture) {
            candidate.nvApiPci = pci;
            candidate.profile = profile;
            candidate.identity.insert(u"profile"_s, profile->identity.id.toString());
        } else if (candidate.pascalNvApi) {
            candidate.nvApiPci = pci;
            candidate.identity.insert(u"profile"_s, u"gtx1080ti-580-reference-subsystem-experimental"_s);
        } else {
            qCInfo(nvmlLog) << "NVML only for" << key << bdf << Qt::hex << pci.pciDeviceId << pci.pciSubSystemId
                            << "driver" << driverVersion << "reason"
                            << (!verifiedBdf ? "unverified PCI address" : !profile ? "no board profile" : "unverified ABI");
        }
        Session::addBaseQueries(candidate, verifiedBoardPower);
        Session::addPcieQueries(candidate);
        session->devices.append(std::move(candidate));
        seen.insert(key);
        qCInfo(nvmlLog) << "NVML discovered" << name << "PCI" << bdf;
    }

    session->addNvApiQueries(busCounts);
    if (!session->devices.isEmpty()) {
        m_session = std::move(session);
    }
    // The worker reads immediately after discovery. Publish the confirmed catalog with that batch.
    return {};
}

QList<SensorSample> NvidiaNvmlSource::read()
{
    return readForMode(true);
}

QList<SensorSample> NvidiaNvmlSource::readForMode(bool experimentalEnabled)
{
    QList<SensorSample> samples;
    if (!m_session) {
        return samples;
    }
    m_session->observations.clear();
    for (auto& device : m_session->devices) {
        m_session->pollDevice(device, samples, experimentalEnabled);
    }
    return samples;
}

std::optional<QList<SensorMetadata>> NvidiaNvmlSource::takeUpdatedCatalog()
{
    if (!m_session || !std::exchange(m_session->catalogChanged, false)) {
        return std::nullopt;
    }
    QList<SensorMetadata> catalog;
    for (const auto& device : std::as_const(m_session->devices)) {
        for (const auto& query : device.queries) {
            for (const auto& channel : query.channels) {
                if (channel.capability == Capability::Available) {
                    catalog.append(channel.metadata);
                }
            }
        }
    }
    return catalog;
}

std::optional<telemetry::SourceObservation> NvidiaNvmlSource::telemetryObservation() const
{
    telemetry::SourceObservation observation;
    observation.queries = m_discovery;
    if (m_session)
        observation.queries.append(m_session->observations);
    return observation;
}

void NvidiaNvmlSource::suspend() noexcept
{
    m_session.reset();
    m_discovery.clear();
}
}
