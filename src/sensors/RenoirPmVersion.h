#pragma once

#include "sensors/TelemetryProfiles.h"

#include <chrono>
#include <memory>
#include <mutex>

namespace lhm::telemetry::renoir {
[[nodiscard]] bool matchesTarget(const Platform& cpu, BoardFirmware firmware, bool expectedPciIdentity);

// OwnerV1 is a contract revision for offline qualification, with no registered endpoint.
enum class EndpointAbi { Absent, Unverified, OwnerV1 };
struct Admission {
    bool platformRecognized = false;
    EndpointAbi abi = EndpointAbi::Absent;
    bool ownerCoordinated = false;
    bool permitted = false;
};

enum class Status {
    PlatformMismatch, TransportMissing, CoordinationUnverified, AbiMismatch, AccessDenied,
    Ready, InvalidDeadline, Busy, Suspended, AlreadyAttempted, OwnerRefused, Timeout,
    Incomplete, InvalidRsp, InvalidVersion, Stale, Cancelled, Uncertain, Valid
};
[[nodiscard]] Status assess(const Admission& admission);

struct RawReply {
    std::optional<quint32> rsp = std::nullopt;
    std::optional<quint32> arg0 = std::nullopt;
};

// The owner validates and serializes the full firmware exchange. Busy and
// Refused attest that no command was issued. Doubt about completion is Uncertain.
enum class OwnerOutcome { Complete, Refused, Busy, Timeout, Uncertain };
struct OwnerReply {
    OwnerOutcome outcome = OwnerOutcome::Uncertain;
    RawReply raw = {};
};

struct Result {
    Status status;
    RawReply raw = {};
    std::optional<quint32> pmId = std::nullopt;
};

// Models a single GetPmTableVersion admission. The owner must enforce the
// deadline at the device and drain or quarantine any in-flight work on interruption.
class Session {
    struct Identity {};

public:
    using Clock = std::chrono::steady_clock;

    class Request {
    public:
        [[nodiscard]] Clock::time_point deadline() const { return m_deadline; }
        [[nodiscard]] quint64 generation() const { return m_generation; }

    private:
        Request(const std::shared_ptr<const Identity>& owner, quint64 generation, Clock::time_point started,
                Clock::time_point deadline)
            : m_owner(owner), m_generation(generation), m_started(started), m_deadline(deadline) {}

        std::shared_ptr<const Identity> m_owner;
        quint64 m_generation;
        Clock::time_point m_started;
        Clock::time_point m_deadline;
        friend class Session;
    };

    struct BeginResult {
        Status status = Status::PlatformMismatch;
        std::optional<Request> request = std::nullopt;
    };

    [[nodiscard]] BeginResult begin(const Admission& admission, Clock::time_point now, std::chrono::milliseconds budget);
    [[nodiscard]] Result finish(const Request& request, const OwnerReply& reply, Clock::time_point now);
    [[nodiscard]] Status cancel(const Request& request);
    [[nodiscard]] quint64 generation() const;
    void setSuspended(bool suspended);
    // Reset, device loss or withdrawal of the owner's qualification closes the session.
    void invalidate();

private:
    [[nodiscard]] bool active(const Request& request) const;

    // A late ticket retains its identity even if a new session reuses this address.
    const std::shared_ptr<const Identity> m_identity = std::make_shared<const Identity>();
    mutable std::mutex m_mutex;
    quint64 m_generation = 1;
    bool m_active = false;
    bool m_attempted = false;
    bool m_suspended = false;
    bool m_invalidated = false;
};
}
