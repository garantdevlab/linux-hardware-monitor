#include "sensors/TelemetryContracts.h"

#include <algorithm>
#include <array>

namespace lhm::telemetry {
Platform observedPlatform(const CpuPlatformSnapshot& snapshot)
{
    if (!snapshot.coherent || snapshot.cpus.isEmpty()) {
        return {};
    }
    const auto& first = snapshot.cpus.cbegin()->identity;
    Platform platform{first.vendor, first.family.value, first.model.value, first.stepping.value};
    for (const auto& cpu : snapshot.cpus) {
        const auto& identity = cpu.identity;
        if (identity.vendor != platform.vendor) {
            platform.vendor = CpuVendor::Unknown;
        }
        if (identity.family.value != platform.family) {
            platform.family.reset();
        }
        if (identity.model.value != platform.model) {
            platform.model.reset();
        }
        if (identity.stepping.value != platform.stepping) {
            platform.stepping.reset();
        }
    }
    return platform;
}

namespace {
struct TransportContract {
    Transport transport;
    Abi abi;
    RequiredProfile profile;
};

constexpr std::array contracts{
    TransportContract{Transport::RaplIpc, Abi::RaplIpcV1, RequiredProfile::None},
    TransportContract{Transport::Powercap, Abi::LinuxPowercap, RequiredProfile::None},
    TransportContract{Transport::Perf, Abi::LinuxPerfRapl, RequiredProfile::None},
    TransportContract{Transport::Hwmon, Abi::LinuxHwmon, RequiredProfile::None},
    TransportContract{Transport::RsmuFrame, Abi::RsmuFrameV1, RequiredProfile::AmdPm},
    TransportContract{Transport::RsmuFrame, Abi::RsmuFrameV2, RequiredProfile::AmdPm},
    TransportContract{Transport::IntelPmt, Abi::IntelPmtTelemetry, RequiredProfile::IntelPmt},
    TransportContract{Transport::IntelTpmi, Abi::IntelTpmiFeature, RequiredProfile::IntelTpmi},
    TransportContract{Transport::AmdGpuMetrics, Abi::AmdGpuMetrics, RequiredProfile::None},
};

bool boundDomain(const Domain& domain)
{
    if (domain.device.isEmpty() || domain.package.value_or(0) < 0
        || domain.die.value_or(0) < 0 || domain.core.value_or(0) < 0) {
        return false;
    }
    switch (domain.scope) {
    case Scope::Package:
        return domain.package && !domain.die && !domain.core;
    case Scope::Die:
        return domain.package && domain.die && !domain.core;
    case Scope::Core:
        return domain.package && domain.core;
    case Scope::CorePlane:
    case Scope::SoC:
    case Scope::Uncore:
    case Scope::Dram:
        return domain.package && !domain.core;
    case Scope::Device:
    case Scope::Platform:
        return !domain.package && !domain.die && !domain.core;
    case Scope::Unknown:
        return false;
    }
    return false;
}

std::optional<Decision> accessRejection(Access access)
{
    switch (access) {
    case Access::Available: return std::nullopt;
    case Access::NotProbed: return Decision::AccessNotProbed;
    case Access::Denied: return Decision::AccessDenied;
    case Access::Busy: return Decision::Busy;
    case Access::Timeout: return Decision::Timeout;
    case Access::Unavailable: return Decision::Unavailable;
    case Access::Error: return Decision::ReadError;
    }
    return Decision::ReadError;
}

std::optional<Decision> reject(const Metric& target, const Candidate& candidate)
{
    const auto& metric = candidate.metric;
    if (target.domain != metric.domain) {
        return Decision::DifferentDomain;
    }
    if (target.quantity != metric.quantity) {
        return Decision::DifferentSemantics;
    }
    if (target.unit != metric.unit) {
        return Decision::DifferentUnit;
    }
    if (target.window != metric.window) {
        return Decision::DifferentWindow;
    }

    const auto contract = std::ranges::find_if(contracts, [&](const TransportContract& accepted) {
        return accepted.transport == candidate.transport && accepted.abi == candidate.abi;
    });
    if (contract == contracts.end()) {
        return Decision::IncompatibleAbi;
    }
    if (candidate.presence != Presence::Present) {
        return candidate.presence == Presence::Absent ? Decision::EndpointAbsent : Decision::EndpointUnknown;
    }
    if (const auto denied = accessRejection(candidate.access)) {
        return denied;
    }
    if (!candidate.identityConfirmed || !boundDomain(target.domain)) {
        return Decision::UnconfirmedIdentity;
    }
    if (!candidate.scaleValid) {
        return Decision::InvalidScale;
    }
    if (candidate.profile != contract->profile
        || (candidate.profile != RequiredProfile::None && !candidate.profileQualified)) {
        return Decision::UnknownProfile;
    }
    if (candidate.result != Result::Valid) {
        return candidate.result == Result::Invalid ? Decision::InvalidResult : Decision::NoResult;
    }
    if (candidate.qualification != Qualification::Confirmed
        || (candidate.origin != Origin::KernelAbi && candidate.origin != Origin::HardwareProfile
            && candidate.origin != Origin::Derived)) {
        return Decision::UnqualifiedSemantics;
    }
    return std::nullopt;
}
}

Selection selectSource(const Metric& target, const QList<Candidate>& candidates, std::span<const Transport> priority)
{
    Selection selection;
    QList<qsizetype> best;
    auto bestRank = priority.size();
    selection.decisions.reserve(candidates.size());
    for (qsizetype index = 0; index < candidates.size(); ++index) {
        const auto& candidate = candidates.at(index);
        const auto route = std::ranges::find(priority, candidate.transport);
        if (route == priority.end()) {
            selection.decisions.append(Decision::UnsupportedTransport);
            continue;
        }
        if (const auto reason = reject(target, candidate)) {
            selection.decisions.append(*reason);
            continue;
        }

        const auto rank = static_cast<std::size_t>(route - priority.begin());
        if (rank < bestRank) {
            bestRank = rank;
            best.clear();
        }
        if (rank == bestRank) {
            best.append(index);
        }
        selection.decisions.append(Decision::LowerPriority);
    }

    if (best.size() == 1) {
        selection.selected = best.first();
        selection.decisions[*selection.selected] = Decision::Selected;
    } else {
        for (const auto index : best) {
            selection.decisions[index] = Decision::AmbiguousPriority;
        }
    }
    return selection;
}

Continuity counterContinuity(const CounterStamp& previous, const CounterStamp& current, qint64 maxWindowNs)
{
    if (previous.transport != current.transport) {
        return Continuity::TransportChanged;
    }
    if (previous.generation == 0 || previous.generation != current.generation) {
        return Continuity::GenerationChanged;
    }
    if (previous.timeNs < 0 || current.timeNs < 0 || maxWindowNs <= 0) {
        return Continuity::OutsideWindow;
    }
    if (current.timeNs <= previous.timeNs) {
        return Continuity::NotNewer;
    }
    return current.timeNs - previous.timeNs <= maxWindowNs ? Continuity::Continuous : Continuity::OutsideWindow;
}
}
