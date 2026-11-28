#pragma once

#include "core/SensorTypes.h"
#include "sensors/CpuPlatformSnapshot.h"

#include <QByteArray>
#include <QDateTime>
#include <QList>
#include <QJsonObject>
#include <optional>
#include <span>

namespace lhm::telemetry {
enum class Transport { RaplIpc, Powercap, Perf, Hwmon, RsmuFrame, IntelPmt, IntelTpmi, AmdGpuMetrics };
enum class Abi { RaplIpcV1, LinuxPowercap, LinuxPerfRapl, LinuxHwmon, RsmuFrameV1,
                 IntelPmtTelemetry, IntelTpmiFeature, AmdGpuMetrics, RsmuFrameV2 };
enum class Scope { Package, Die, Core, CorePlane, SoC, Device, Unknown, Uncore, Dram, Platform };
enum class Quantity { AverageEnergyPower, Ppt, PptFast, PptSlow, Pl1, Pl2, Temperature, Current, TdcCurrent, Frequency, Ratio,
                      Other, EnergyCounter };
enum class Unit { Watts, Joules, Celsius, Amperes, Megahertz, Percent, Unitless, Volts, GigabytesPerSecond, Bytes };
enum class Window { Instant, CounterInterval, FirmwareWindow, ConfiguredLimit, CounterValue, Unknown };
enum class Presence { Unknown, Absent, Present };
enum class Access { NotProbed, Available, Denied, Busy, Timeout, Unavailable, Error };
enum class Result { NotRead, Valid, Invalid };
enum class Origin { KernelAbi, HardwareProfile, Derived, Candidate, UnknownProfile, Unavailable };
enum class Requirement { Ordinary, AuthorizedIpc, QualifiedService, KernelPerfPolicy };
enum class RequiredProfile { None, AmdPm, IntelPmt, IntelTpmi };
enum class Formula { None, EnergyDeltaOverTime };

struct Domain {
    Scope scope;
    // Logical keys derive from a verified binding. Coordinates are scoped under that device.
    QString device;
    std::optional<int> package = std::nullopt;
    std::optional<int> die = std::nullopt;
    std::optional<int> core = std::nullopt;

    friend bool operator==(const Domain&, const Domain&) = default;
};

struct Metric {
    Domain domain;
    Quantity quantity;
    Unit unit;
    Window window;

    friend bool operator==(const Metric&, const Metric&) = default;
};

struct Platform {
    CpuVendor vendor = CpuVendor::Unknown;
    std::optional<int> family = std::nullopt;
    std::optional<int> model = std::nullopt;
    std::optional<int> stepping = std::nullopt;
};

[[nodiscard]] Platform observedPlatform(const CpuPlatformSnapshot& snapshot);

struct Candidate {
    Metric metric;
    Transport transport;
    Abi abi;
    Platform platform = {};
    Presence presence = Presence::Unknown;
    Access access = Access::NotProbed;
    Result result = Result::NotRead;
    Qualification qualification = Qualification::Candidate;
    Requirement requirement = Requirement::Ordinary;
    Origin origin = Origin::Candidate;
    bool identityConfirmed = false;
    bool scaleValid = false;
    RequiredProfile profile = RequiredProfile::None;
    bool profileQualified = false;
};

enum class Decision {
    Selected, LowerPriority, AmbiguousPriority, UnsupportedTransport, IncompatibleAbi, DifferentDomain,
    UnconfirmedIdentity, DifferentSemantics, DifferentUnit, DifferentWindow,
    EndpointAbsent, EndpointUnknown, AccessNotProbed, AccessDenied, Busy, Timeout, Unavailable, ReadError,
    InvalidScale, UnknownProfile, NoResult, InvalidResult, UnqualifiedSemantics
};

struct Selection {
    std::optional<qsizetype> selected;
    QList<Decision> decisions;
};

[[nodiscard]] Selection selectSource(const Metric& target, const QList<Candidate>& candidates,
                                     std::span<const Transport> priority);

enum class Lifecycle {
    Detected, WaitingForPair, Fresh, Unavailable, TransportChanged, TopologyChanged, Resumed,
    CounterChanged, InvalidInterval, Error, Timeout, Recovered, Stopped
};

enum class Baseline { Empty, Primed, Paired };
enum class ContinuityReason {
    None, FirstCounter, SequenceGap, ProviderChanged, IpcSessionChanged, Resume, Topology,
    ReadUnavailable, Busy, Timeout, InvalidInterval, DuplicateOrLate, Recovered
};

struct Measurement {
    Origin origin = Origin::Unavailable;
    Formula formula = Formula::None;
    Lifecycle state = Lifecycle::Detected;
    quint64 generation = 0;
    std::optional<qint64> measuredAtNs = std::nullopt;
    std::optional<qint64> windowNs = std::nullopt;
    Baseline baseline = Baseline::Empty;
    ContinuityReason reason = ContinuityReason::None;
};

struct DomainObservation {
    Metric metric;
    QList<Candidate> candidates;
    Selection proposed;
    std::optional<Transport> actual;
    Measurement measurement;
};

struct RsmuFrameObservation {
    Abi abi;
    QString sessionId;
    std::optional<quint32> legacyTableId = std::nullopt;
    std::optional<quint32> observedPmId = std::nullopt;
    std::optional<qsizetype> payloadBytes = std::nullopt;
    std::optional<quint32> formatRevision = std::nullopt;
    std::optional<qint64> sampledMonotonicNs = std::nullopt;
    std::optional<qint64> publicationMonotonicNs = std::nullopt;
    std::optional<quint64> sequence = std::nullopt;
    QByteArray rawPayload = {};
};

enum class RenoirQ0State {
    EndpointAbsent, NoSnapshot, AccessDenied, ReadError, IdentityChanged, UnsupportedAbi, Invalid,
    Stale, ProjectionMismatch, SessionChanged, WaitingForFresh, Duplicate, Fresh
};

struct RenoirQ0Snapshot {
    quint32 abiVersion;
    quint32 smcVersion;
    quint64 generation;
    quint64 sequence;
    quint64 monotonicNs;
    quint64 gpuMetricsBoottimeNs;
    quint16 vddTdc;
    quint16 socTdc;

    friend bool operator==(const RenoirQ0Snapshot&, const RenoirQ0Snapshot&) = default;
};

struct RenoirStapmWords {
    quint32 abiVersion;
    quint16 currentLimit;
    quint16 originalLimit;

    [[nodiscard]] std::optional<double> currentWatts() const;
    friend bool operator==(const RenoirStapmWords&, const RenoirStapmWords&) = default;
};

struct RenoirStapmObservation {
    RenoirQ0State state;
    std::optional<RenoirStapmWords> words = std::nullopt;
};

struct RenoirQ0Observation {
    RenoirQ0State state;
    std::optional<RenoirQ0Snapshot> snapshot = std::nullopt;
    std::optional<RenoirQ0Snapshot> firstInGeneration = std::nullopt;
    std::optional<RenoirStapmObservation> stapm = std::nullopt;
};

struct RenoirMetricsObservation {
    quint64 boottimeNs;
    quint64 monotonicNs;
    QDateTime sampledAt;
    QByteArray bytes;
};

enum class RenoirPmReplayState {
    Fresh, Duplicate, PreviousGeneration, Stale, SourceError, Timeout, InvalidIdentity, UnknownFormat, SizeMismatch
};

struct RenoirPmReplayObservation {
    RenoirPmReplayState state;
    quint32 pmId;
    quint64 generation;
    quint64 sequence;
};

struct QueryObservation {
    QJsonObject result;
    std::optional<SensorId> sensor = std::nullopt;
    QString storageComponent = {};
};

struct SourceObservation {
    QList<DomainObservation> domains;
    std::optional<qint64> publishedAtNs = std::nullopt;
    std::optional<RsmuFrameObservation> rsmu = std::nullopt;
    std::optional<RenoirQ0Observation> renoirQ0 = std::nullopt;
    std::optional<RenoirMetricsObservation> renoirMetrics = std::nullopt;
    std::optional<RenoirPmReplayObservation> renoirPmReplay = std::nullopt;
    QList<QueryObservation> queries = {};
};

struct CounterStamp {
    Transport transport;
    quint64 generation;
    qint64 timeNs;
};

enum class Continuity { Continuous, TransportChanged, GenerationChanged, NotNewer, OutsideWindow };
[[nodiscard]] Continuity counterContinuity(const CounterStamp& previous, const CounterStamp& current,
                                            qint64 maxWindowNs);
}
