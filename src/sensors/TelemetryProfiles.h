#pragma once

#include "core/SensorTypes.h"
#include "sensors/TelemetryContracts.h"

#include <QStringView>
#include <variant>

namespace lhm::telemetry {
struct BoardFirmware {
    QStringView boardVendor;
    QStringView boardName;
    QStringView biosVersion;

    friend bool operator==(const BoardFirmware&, const BoardFirmware&) = default;
};

struct ProfileApplicability {
    Platform cpu;
    BoardFirmware firmware;
};

enum class ProfileEvidence { AuditedVermeerRsmuTransport, ArchivedVermeerPmFrames };
enum class ProfileStatus {
    Qualified, PlatformUnknown, PlatformMismatch, UnqualifiedFirmware, UnknownSchema, AmbiguousSchema,
    SchemaMismatch, FormatUnknown, FormatMismatch, SizeUnknown, SizeMismatch, UnsupportedAbi, AmbiguousProfile
};

// A qualified profile describes a reader of the existing service publication.
// Availability and access are separate observations.
struct TransportProfile {
    Transport transport;
    Abi abi;
    Requirement requirement;
    const ProfileApplicability& applicability;
    ProfileEvidence evidence;
};

struct AmdPmTableId {
    quint32 id;
    friend bool operator==(const AmdPmTableId&, const AmdPmTableId&) = default;
};

struct IntelPmtSchema {
    quint32 guid;
    quint32 revision;
    friend bool operator==(const IntelPmtSchema&, const IntelPmtSchema&) = default;
};

struct IntelTpmiFeature {
    quint32 featureId;
    quint32 revision;
    friend bool operator==(const IntelTpmiFeature&, const IntelTpmiFeature&) = default;
};

using SchemaIdentity = std::variant<std::monostate, AmdPmTableId, IntelPmtSchema, IntelTpmiFeature>;

struct PayloadObservation {
    SchemaIdentity schema{};
    // Application layout revision, independent of the firmware or schema identifier.
    std::optional<quint32> formatRevision = std::nullopt;
    std::optional<qsizetype> payloadBytes = std::nullopt;
};

enum class PayloadFieldKey {
    PptLimit, Ppt, TdcLimit, Tdc, EdcLimit, EdcFactor, FabricClock, CoreTemperature, CoreEffectiveClock, CoreC0,
    ThermalLimit, Thermal, CpuRailCurrent, CpuRailPower, SocRailCurrent, SocRailPower, SocRailVoltage, MemoryControllerClock,
    MemoryClock, GlobalLimit, DramRead, DramWrite, AverageActiveCores, CorePower, L3Clock, L3Temperature
};
enum class FieldEncoding { FiniteFloat32Le };

struct PayloadField {
    PayloadFieldKey key;
    qsizetype firstWord;
    qsizetype wordCount;
    FieldEncoding encoding;
    Unit unit;
    // Bounds apply before scaling to the declared unit.
    std::optional<double> min = std::nullopt;
    std::optional<double> max = std::nullopt;
    bool minInclusive = true;
    double scale = 1.0;
    QStringView catalogName = {};
    SensorQualification qualification = SensorQualification::ResearchCandidate;
};

struct PayloadProfile {
    Abi abi;
    const ProfileApplicability& applicability;
    SchemaIdentity schema;
    quint32 formatRevision;
    qsizetype payloadBytes;
    std::span<const PayloadField> fields;
    ProfileEvidence evidence;
};

struct HardwareAssemblyProfile;

class TransportProfileState {
public:
    const ProfileStatus status;
    const TransportProfile* const profile;
    const HardwareAssemblyProfile* const assembly;

private:
    TransportProfileState(ProfileStatus status, const TransportProfile* profile = nullptr,
                          const HardwareAssemblyProfile* assembly = nullptr)
        : status(status), profile(profile), assembly(assembly) {}
    friend TransportProfileState resolveTransportProfile(const Platform&, Abi, BoardFirmware);
};

class PayloadProfileState {
public:
    const ProfileStatus status;
    const PayloadProfile* const profile;
    const HardwareAssemblyProfile* const assembly;

private:
    PayloadProfileState(ProfileStatus status, const PayloadProfile* profile = nullptr,
                        const HardwareAssemblyProfile* assembly = nullptr)
        : status(status), profile(profile), assembly(assembly) {}
    friend PayloadProfileState resolvePayloadProfile(const Platform&, Abi, BoardFirmware, const PayloadObservation&);
};

// Static description for diagnostics. A resolved observation carries qualification.
[[nodiscard]] const PayloadProfile& vermeerPmPayloadProfile();
[[nodiscard]] const PayloadField* payloadField(const PayloadProfile& profile, PayloadFieldKey key);
[[nodiscard]] TransportProfileState resolveTransportProfile(const Platform& platform, Abi abi, BoardFirmware firmware);
[[nodiscard]] PayloadProfileState resolvePayloadProfile(const Platform& platform, Abi abi, BoardFirmware firmware,
                                                       const PayloadObservation& observation);

enum class MappingBinding { Scalar, SmuSlot, PhysicalCore };
enum class MappingCalculation { None, PercentOfLimit, EstimatedEdc, EstimatedEdcPercent, FchRefClock };

struct SensorMapping {
    QStringView source;
    QStringView component;
    QStringView channel;
    QStringView quantity;
    Scope scope;
    Unit unit;
    Origin origin;
    std::span<const PayloadFieldKey> inputs;
    MappingCalculation calculation = MappingCalculation::None;
    MappingBinding binding = MappingBinding::Scalar;
    int channelCount = 1;
    qsizetype fieldIndex = 0;
};

[[nodiscard]] std::span<const SensorMapping> payloadSensorMappings(const PayloadProfileState& profile);
[[nodiscard]] const SensorMapping* fchBaseClockMapping(const TransportProfileState& profile);
[[nodiscard]] std::optional<SensorId> mappedSensorId(const SensorMapping& mapping,
                                                    std::optional<int> index = std::nullopt);
}
