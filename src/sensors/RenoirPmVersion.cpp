#include "sensors/RenoirPmVersion.h"
#include "sensors/HardwareProfileRegistry.h"

namespace lhm::telemetry::renoir {
bool matchesTarget(const Platform& cpu, BoardFirmware firmware, bool expectedPciIdentity)
{
    const auto& target = renoirAssemblyProfile().applicability;
    return cpu.vendor == target.cpu.vendor && cpu.family == target.cpu.family && cpu.model == target.cpu.model
        && cpu.stepping == target.cpu.stepping && firmware == target.firmware && expectedPciIdentity;
}

Status assess(const Admission& admission)
{
    if (!admission.platformRecognized) {
        return Status::PlatformMismatch;
    }
    if (admission.abi == EndpointAbi::Absent) {
        return Status::TransportMissing;
    }
    if (!admission.ownerCoordinated) {
        return Status::CoordinationUnverified;
    }
    if (admission.abi != EndpointAbi::OwnerV1) {
        return Status::AbiMismatch;
    }
    return admission.permitted ? Status::Ready : Status::AccessDenied;
}

Session::BeginResult Session::begin(const Admission& admission, Clock::time_point now, std::chrono::milliseconds budget)
{
    const auto status = assess(admission);
    if (status != Status::Ready) {
        return {status};
    }
    using namespace std::chrono_literals;
    if (budget <= 0ms || budget > 100ms || now > Clock::time_point::max() - budget) {
        return {Status::InvalidDeadline};
    }
    const std::lock_guard lock(m_mutex);
    if (m_invalidated) {
        return {Status::Stale};
    }
    if (m_suspended) {
        return {Status::Suspended};
    }
    if (m_active) {
        return {Status::Busy};
    }
    if (m_attempted) {
        return {Status::AlreadyAttempted};
    }
    m_active = true;
    m_attempted = true;
    return {Status::Ready, Request{m_identity, m_generation, now, now + budget}};
}

bool Session::active(const Request& request) const
{
    return m_active && request.m_owner == m_identity && request.m_generation == m_generation;
}

Result Session::finish(const Request& request, const OwnerReply& reply, Clock::time_point now)
{
    const std::lock_guard lock(m_mutex);
    if (!active(request)) {
        return {Status::Stale};
    }
    m_active = false;
    const auto interrupted = [&](Status status, RawReply raw = {}) {
        ++m_generation;
        return Result{status, raw};
    };
    if (now < request.m_started) {
        return interrupted(Status::Stale);
    }
    if (now >= request.m_deadline) {
        return interrupted(Status::Timeout);
    }
    switch (reply.outcome) {
    case OwnerOutcome::Refused: return {Status::OwnerRefused};
    case OwnerOutcome::Busy: return {Status::Busy};
    case OwnerOutcome::Timeout: return interrupted(Status::Timeout, reply.raw);
    case OwnerOutcome::Uncertain: return interrupted(Status::Uncertain, reply.raw);
    case OwnerOutcome::Complete: break;
    default: return interrupted(Status::Uncertain, reply.raw);
    }
    if (!reply.raw.rsp || !reply.raw.arg0) {
        return interrupted(Status::Incomplete, reply.raw);
    }
    if (*reply.raw.rsp != 1) {
        return interrupted(Status::InvalidRsp, reply.raw);
    }
    if (*reply.raw.arg0 == 0 || *reply.raw.arg0 == 0xffffffffu) {
        return {Status::InvalidVersion, reply.raw};
    }
    return {Status::Valid, reply.raw, reply.raw.arg0};
}

Status Session::cancel(const Request& request)
{
    const std::lock_guard lock(m_mutex);
    if (!active(request)) {
        return Status::Stale;
    }
    m_active = false;
    ++m_generation;
    return Status::Cancelled;
}

quint64 Session::generation() const
{
    const std::lock_guard lock(m_mutex);
    return m_generation;
}

void Session::setSuspended(bool suspended)
{
    const std::lock_guard lock(m_mutex);
    if (m_suspended != suspended) {
        m_suspended = suspended;
        m_active = false;
        ++m_generation;
    }
}

void Session::invalidate()
{
    const std::lock_guard lock(m_mutex);
    if (!m_invalidated) {
        m_invalidated = true;
        m_active = false;
        ++m_generation;
    }
}
}
