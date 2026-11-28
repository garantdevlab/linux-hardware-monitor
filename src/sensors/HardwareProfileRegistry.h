#pragma once

#include "sensors/TelemetryProfiles.h"

namespace lhm::telemetry {
inline constexpr int hardwareRegistrySchemaVersion = 1;

template<class DriverName>
struct PciIdentity {
    quint16 vendor;
    quint16 device;
    std::optional<quint16> subsystemVendor = std::nullopt;
    std::optional<quint16> subsystemDevice = std::nullopt;
    std::optional<quint8> revision = std::nullopt;
    DriverName driver = {};
    std::optional<quint32> classCode = std::nullopt;
    DriverName driverVersion = {};
    std::optional<quint32> smcVersion = std::nullopt;
};
using PciProfileIdentity = PciIdentity<QStringView>;
using ObservedPciIdentity = PciIdentity<QString>;

struct HardwareIdentity {
    Platform cpu;
    BoardFirmware board;
    std::optional<quint32> smcVersion = std::nullopt;
    QList<ObservedPciIdentity> pci = {};
};

// Certified native decoder boundary. Discovery and descriptive metadata come
// from the catalog and cannot substitute for this compiled authorization.
struct HardwareAssemblyProfile {
    QStringView id;
    const ProfileApplicability& applicability;
    std::optional<PciProfileIdentity> gpu = std::nullopt;
    std::optional<PciProfileIdentity> rootBridge = std::nullopt;
    const TransportProfile* transport = nullptr;
    const PayloadProfile* payload = nullptr;
    std::span<const SensorMapping> mappings = {};
    const SensorMapping* transportClock = nullptr;
};

enum class IdentityMatch { Matched, Missing, Mismatched, Ambiguous };

struct NvidiaPowerRailProfile {
    QStringView id;
    quint32 device;
    quint32 subsystem;
    quint8 revision;
    std::optional<quint16> externalDevice;
    QStringView architecture;
    QStringView driver;
    std::span<const int> experimentalCurrentRails;
};

[[nodiscard]] const NvidiaPowerRailProfile& nvidiaPowerRailProfile();
[[nodiscard]] const NvidiaPowerRailProfile& asusG713icNvidiaPowerRailProfile();
[[nodiscard]] const HardwareAssemblyProfile& renoirAssemblyProfile();

struct RenoirQ0Mapping {
    QStringView field;
    QStringView domain;
    SensorMapping sensor;
    SensorQualification qualification;
};

struct RenoirQ0Profile {
    const HardwareAssemblyProfile& assembly;
    QStringView bdf;
    quint32 smcVersion;
    std::span<const RenoirQ0Mapping> tdcMappings;
    SensorMapping stapmMapping;
    std::span<const SensorMapping> stockMappings;
    std::span<const SensorMapping> cpuDerivedMappings;
    static constexpr SensorEligibility coreTemperatureEligibility{
        SensorQualification::Standard, true, Qualification::Confirmed};
    static constexpr double amperesPerWord = 0.001;
};

[[nodiscard]] const RenoirQ0Profile& renoirQ0Profile();
[[nodiscard]] bool matchesRenoirQ0Hardware(const HardwareIdentity& identity, QStringView bdf);
}
