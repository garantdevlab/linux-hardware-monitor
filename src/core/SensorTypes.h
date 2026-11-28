#pragma once

#include "core/LocalizedText.h"
#include "core/SensorQualification.h"
#include "core/SensorThresholds.h"

#include <QDateTime>
#include <QHashFunctions>
#include <QList>
#include <QString>
#include <QStringList>
#include <chrono>
#include <cmath>
#include <optional>
#include <utility>
#include <variant>

namespace lhm {
// Local identity: stable source + physical topology + raw channel + quantity.
// Never build component from an enumeration index such as hwmonN or nvmeN.
// Moving/replacing hardware may require remapping; no global identity is implied.
struct SensorId {
    QString source;
    QString component;
    QString channel;
    QString quantity;

    friend bool operator==(const SensorId&, const SensorId&) = default;
};

inline size_t qHash(const SensorId& id, size_t seed = 0) noexcept
{
    return qHashMulti(seed, id.source, id.component, id.channel, id.quantity);
}

enum class SensorStatus {
    Fresh,
    Stale,
    Unavailable,
    Error
};

// Bump the method revision when the reader, conversion or channel mapping changes.
// The application release is recorded separately from this channel contract.
struct SensorReadMethod {
    QString id;
    QString version;

    friend bool operator==(const SensorReadMethod&, const SensorReadMethod&) = default;
};

enum class AvailabilityReason {
    Unknown, Waiting, WaitingForPair, NotApplicable, IdleIntervalSkipped, CounterReset, Stale,
    AccessDenied, ReadError, FieldMissing, SmartSectorCountersMissing, SmartDisabled,
    CacheEmpty, InterfaceUnavailable, SmartServiceUnavailable, SnapshotChanged, IdentityUnverified,
    FirmwareUnverified, InvalidSample,
    AtaHelperUnavailable, AtaHelperDenied, AtaHelperReadError, AtaHelperUpgradeRequired, AtaSnapshotMissing,
    RaplIpcBusy, SourceReadError, SourceDiscoveryError, SourceStopped, GpuRuntimeInactive, UnsupportedAbi,
    UnknownPmFormat, AmbiguousPmFormat
};

enum class SensorInterpretation { Confirmed, Unidentified, Suspicious };

// /proc/stat counters in USER_HZ, in kernel field order. Older kernels can
// omit trailing fields. Guest time is already included in user/nice.
struct CpuTimeCounters {
    quint64 user;
    quint64 nice;
    quint64 system;
    quint64 idle;
    std::optional<quint64> ioWait;
    std::optional<quint64> irq;
    std::optional<quint64> softIrq;
    std::optional<quint64> steal;
    std::optional<quint64> guest;
    std::optional<quint64> guestNice;
};

struct CpuFrequencyKHz { quint64 value; };

struct CpuActivityDelta {
    long double busy;
    long double total;
};

struct CpuFrequencyDetails {
    std::optional<QList<int>> affectedCpus;
    std::optional<quint64> scalingMinKHz;
    std::optional<quint64> scalingMaxKHz;
    std::optional<quint64> driverMinKHz;
    std::optional<quint64> driverMaxKHz;
    QString driver = {};
    std::optional<quint64> hardwareCurrentKHz = std::nullopt;
    std::optional<quint64> hardwareAverageKHz = std::nullopt;
    std::optional<quint64> requestedKHz = std::nullopt;
    std::optional<bool> intelHwpEnabled = std::nullopt;

    friend bool operator==(const CpuFrequencyDetails&, const CpuFrequencyDetails&) = default;
};

struct CpuFrequencyRange {
    quint64 minimumKHz;
    quint64 maximumKHz;

    friend bool operator==(const CpuFrequencyRange&, const CpuFrequencyRange&) = default;
};

struct ScalarRange {
    double minimum;
    double maximum;
};

enum class SensorScaleOrigin {
    Unspecified, ConfirmedChannel, NvmlEnforcedLimit, NvmlConfiguredLimit, RamCapacity, VramCapacity, SwapCapacity,
    Percent, Temperature, CaseFan, CpuPptReference
};

struct SensorScaleCandidate {
    long double minimum = 0;
    long double maximum = 0;
    QString unit;
    SensorScaleOrigin origin = SensorScaleOrigin::Unspecified;

    friend bool operator==(const SensorScaleCandidate&, const SensorScaleCandidate&) = default;
};

[[nodiscard]] inline bool isTemperatureUnit(QStringView unit)
{
    return unit == u"°C" || unit == u"Δ°C" || unit == u"°F" || unit == u"K";
}

struct CpuSensorLocation {
    enum Scope { Core, Ccd, Thread };
    Scope scope;
    int number;
    std::optional<int> package = std::nullopt;
    std::optional<int> core = std::nullopt; // Physical core for a logical thread.

    friend bool operator==(const CpuSensorLocation&, const CpuSensorLocation&) = default;
};

struct CoretempTemperature {
    enum class Scope { Package, PhysicalCore };
    Scope scope;
    QString driverLabel;
    // The driver instance and Linux physical topology occupy different namespaces.
    std::optional<int> zone = std::nullopt;
    std::optional<int> package = std::nullopt;
    std::optional<int> die = std::nullopt;
    std::optional<int> core = std::nullopt; // core_id from the driver label

    friend bool operator==(const CoretempTemperature&, const CoretempTemperature&) = default;
};

struct MemoryBytes {
    quint64 value;
};

struct CpuCppcCounters {
    quint64 reference;
    quint64 delivered;
    quint64 referencePerf;
    std::optional<quint64> nominalMHz;
};

struct CpuIdleCounters {
    quint64 timeUs;
    quint64 usage;
};

struct Ddr4RefreshBanks {
    int bank260;
    int bank264;

    friend bool operator==(const Ddr4RefreshBanks&, const Ddr4RefreshBanks&) = default;
};

struct NvmeWarningTokens { QStringList tokens; };

struct StorageValue { std::variant<quint64, LocalizedText, NvmeWarningTokens> value; };

struct ChassisIntrusion { bool active; };

struct PwmDetails {
    std::optional<unsigned> mode;
    std::optional<unsigned> frequencyHz;

    friend bool operator==(const PwmDetails&, const PwmDetails&) = default;
};

using RawSensorReading = std::variant<CpuTimeCounters, CpuFrequencyKHz, MemoryBytes, CpuCppcCounters, CpuIdleCounters,
                                      Ddr4RefreshBanks, StorageValue, ChassisIntrusion>;

struct SensorReading {
    std::optional<double> value; // Scalar reading, when present. 0.0 is a measured zero.
    QString unit;
    QDateTime receivedAt; // UTC timestamp of the measurement, not the last UI refresh.
    SensorStatus status = SensorStatus::Unavailable;
    bool inputFault = false;
    // Set for a successful read in this batch, even if it expired before delivery.
    std::optional<std::chrono::steady_clock::time_point> sampledAt = std::nullopt;
    std::optional<RawSensorReading> raw = std::nullopt;
    std::optional<CpuFrequencyDetails> frequencyDetails = std::nullopt;
    std::optional<CpuActivityDelta> activity = std::nullopt;
    std::optional<SensorThresholds> thresholds = std::nullopt;
    QList<SensorHardwareFlag> hardwareAlarms = {};
    QList<SensorHardwareFlag> hardwareFaults = {};
    // A driver may expose a numeric sentinel. Keep the value, but skip limit evaluation.
    bool thresholdComparable = true;
    LocalizedText detail = {};
    std::optional<PwmDetails> pwmDetails = std::nullopt;
    // Envelope of the scaling limits of all policies contributing to this core.
    std::optional<CpuFrequencyRange> coreFrequencyRange = std::nullopt;
    std::optional<SensorScaleCandidate> hardwareScale = std::nullopt;
    // Present for direct ATA readings. The contained timestamp belongs to the independent UDisks2 snapshot.
    std::optional<QDateTime> udisksSmartCacheTime = std::nullopt;
    AvailabilityReason availabilityReason = AvailabilityReason::Unknown;
    bool discardValueWhenStale = false;
    // Used when one catalog channel can select different readers at runtime.
    std::optional<SensorReadMethod> readMethod = std::nullopt;

    [[nodiscard]] std::optional<quint64> memoryBytes() const
    {
        const auto* bytes = raw ? std::get_if<MemoryBytes>(&*raw) : nullptr;
        return bytes ? std::optional{bytes->value} : std::nullopt;
    }

    [[nodiscard]] const StorageValue* storageValue() const
    {
        return raw ? std::get_if<StorageValue>(&*raw) : nullptr;
    }

    [[nodiscard]] bool isFresh() const
    {
        if (status != SensorStatus::Fresh) {
            return false;
        }
        if (value) {
            return std::isfinite(*value);
        }
        if (const auto* storage = storageValue()) {
            if (const auto* text = std::get_if<LocalizedText>(&storage->value)) {
                return !text->isEmpty();
            }
            return true;
        }
        return raw && (std::holds_alternative<MemoryBytes>(*raw)
            || std::holds_alternative<Ddr4RefreshBanks>(*raw) || std::holds_alternative<ChassisIntrusion>(*raw));
    }
};

enum class SensorComponentKind { Processor, Motherboard, Storage, Network, Acpi, Other, Memory, Swap, Graphics };

struct SensorComponent {
    QString key; // Local physical topology key, independent of the display name.
    QString name;
    SensorComponentKind kind = SensorComponentKind::Other;
    bool usesChipName = false; // The name is a technical chip label when no model name is available.
    // The owning source's namespace when a backend has verified a common component.
    QString groupSource = {};
    LocalizedText localizedName = {};

    friend bool operator==(const SensorComponent&, const SensorComponent&) = default;
};

enum class SensorPhysicalDomain {
    Unknown, CpuPackage, CpuCore, CpuCoreSlot, CpuCache, CpuSoc, CpuFabric, MemoryController,
    DiscreteGpu, IntegratedGpu, GpuVideoEngine, Motherboard, Storage, Network
};

struct SensorPhysicalLocation {
    SensorPhysicalDomain domain = SensorPhysicalDomain::Unknown;
    std::optional<int> package = std::nullopt;
    std::optional<int> die = std::nullopt;
    std::optional<int> slot = std::nullopt;

    friend bool operator==(const SensorPhysicalLocation&, const SensorPhysicalLocation&) = default;
};

enum class SensorDisplayGroup {
    Automatic, Temperature, Power, Voltage, SocVoltage, Frequency, MemoryController, UnknownSensors, CoreTemperature,
    CpuTemperature, L3Temperature, CoreSlotPower, RailPower, CoreSlotClock, L3CurrentClock, CoreVid,
    CoreRatio, CoreEffectiveClock, ThreadEffectiveClock, ThreadBusyClock
};

struct SensorPlacement {
    SensorComponent component;
    SensorDisplayGroup group = SensorDisplayGroup::Automatic;
    bool standalone = false;

    friend bool operator==(const SensorPlacement&, const SensorPlacement&) = default;
};

struct LogicalCpuTopology {
    int number;
    std::optional<int> physicalPackage;
    std::optional<int> core;
    std::optional<bool> online;
    std::optional<std::pair<quint64, quint64>> directoryIdentity = std::nullopt;

    friend bool operator==(const LogicalCpuTopology&, const LogicalCpuTopology&) = default;
};

struct CpuFrequencyPolicyTopology {
    int number;
    std::optional<QList<int>> relatedCpus;
    std::optional<QList<int>> affectedCpus;
    std::optional<std::pair<quint64, quint64>> directoryIdentity = std::nullopt;
    // CPU topology without online flags. Availability changes leave identity intact.
    QList<LogicalCpuTopology> members = {};
    QString driver = {};

    [[nodiscard]] bool sameIdentity(const CpuFrequencyPolicyTopology& other) const
    {
        return relatedCpus == other.relatedCpus && directoryIdentity == other.directoryIdentity
            && members == other.members && driver == other.driver;
    }
};

struct PhysicalCpuCore {
    int package;
    int core;
    QList<int> cpus = {};
    QList<LogicalCpuTopology> members = {};
    QList<CpuFrequencyPolicyTopology> policies = {};
    bool consistent = true;

    [[nodiscard]] bool sameIdentity(const PhysicalCpuCore& other) const
    {
        if (package != other.package || core != other.core || cpus != other.cpus || members != other.members
            || consistent != other.consistent || policies.size() != other.policies.size()) {
            return false;
        }
        for (qsizetype i = 0; i < policies.size(); ++i) {
            if (!policies[i].sameIdentity(other.policies[i])) {
                return false;
            }
        }
        return true;
    }
};

struct SensorMetadata {
    SensorId id;
    QString name;
    QString componentName;
    QString sourceName;
    QString originalName;
    QString unit;
    QString originalUnit;
    std::optional<SensorComponent> physicalComponent = std::nullopt;
    // Catalog entries and raw samples can precede display-ready scalar metrics.
    bool catalogOnly = false;
    LocalizedText localizedName = {};
    std::optional<LogicalCpuTopology> logicalCpu = std::nullopt;
    std::optional<CpuFrequencyPolicyTopology> frequencyPolicy = std::nullopt;
    std::optional<PhysicalCpuCore> physicalCore = std::nullopt;
    LocalizedText detail = {};
    std::optional<int> displayOrder = std::nullopt;
    // Configuration snapshot delivered with the catalog, outside the polling stream.
    std::optional<SensorReading> staticReading = std::nullopt;
    // Controls session statistics and editable thresholds.
    bool trackStatistics = true;
    std::optional<int> decimalPlaces = std::nullopt;
    LocalizedText userDescription = {};
    // Polling can publish the same cache again instead of acquiring a new measurement.
    bool cachedSnapshot = false;
    // A source-confirmed core or CCD index, even when thread topology is unavailable.
    std::optional<CpuSensorLocation> cpuLocation = std::nullopt;
    // Bounds confirmed by the source for this scalar channel in its catalog unit.
    std::optional<ScalarRange> confirmedRange = std::nullopt;
    std::optional<SensorScaleCandidate> fallbackScale = std::nullopt;
    bool signedTemperature = false;
    QString pciAddress = {}; // Verified backend binding, independent of its local device ID.
    bool displayFrequencyInMHz = false; // Keep the underlying reading and statistics in Hz.
    telemetry::SensorEligibility eligibility = {};
    std::optional<CoretempTemperature> coretempTemperature = std::nullopt;
    std::optional<SensorPhysicalLocation> physicalLocation = std::nullopt;
    std::optional<SensorPlacement> placement = std::nullopt;
    // A presentation caveat for an otherwise readable experimental channel.
    LocalizedText semanticCaveat = {};
    QString boardControllerName = {};
    QString boardControllerDriver = {};
    SensorReadMethod readMethod = {};
};

struct SensorSample {
    SensorId id;
    SensorReading reading;
};
}
