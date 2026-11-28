#include "sensors/RaplPowerSource.h"

#include <QJsonArray>
#include "sensors/RaplIpcClient.h"

#include <QDir>
#include <QSet>
#include <algorithm>
#include <array>
#include <cmath>

namespace lhm {
namespace {
using namespace std::chrono_literals;
using rapl::Access;
using rapl::Domain;
using rapl::LimitKind;
using rapl::Scope;
using rapl::ipc::Status;
using telemetry::Baseline;
using telemetry::ContinuityReason;
using telemetry::Lifecycle;
using telemetry::Transport;
using Ns = std::chrono::nanoseconds;

const auto source = QStringLiteral("rapl-power");
const auto unit = QStringLiteral("W");
constexpr std::array priority{Transport::RaplIpc, Transport::Powercap, Transport::Perf};

QString componentKey(const Domain& domain)
{
    if (domain.scope == Scope::Platform) {
        return domain.package < 0 ? QStringLiteral("rapl-platform")
            : QStringLiteral("rapl-platform/%1").arg(domain.package);
    }
    auto key = QStringLiteral("cpu-package/%1").arg(domain.package);
    if (domain.die >= 0) {
        key += QStringLiteral("/die/%1").arg(domain.die);
    }
    if (domain.scope == Scope::CorePlane) {
        key += QStringLiteral("/core-plane");
    } else if (domain.scope == Scope::Core) {
        key += QStringLiteral("/core/%1").arg(domain.core);
    } else if (domain.scope == Scope::Uncore) {
        key += QStringLiteral("/uncore");
    } else if (domain.scope == Scope::Dram) {
        key += QStringLiteral("/dram");
    }
    return key;
}

telemetry::Metric metricFor(const Domain& domain)
{
    const auto scope = [&] {
        switch (domain.scope) {
        case Scope::Package: return telemetry::Scope::Package;
        case Scope::Die: return telemetry::Scope::Die;
        case Scope::CorePlane: return telemetry::Scope::CorePlane;
        case Scope::Core: return telemetry::Scope::Core;
        case Scope::Uncore: return telemetry::Scope::Uncore;
        case Scope::Dram: return telemetry::Scope::Dram;
        case Scope::Platform: return telemetry::Scope::Platform;
        }
        Q_UNREACHABLE();
    }();
    const auto coordinate = [](int value) -> std::optional<int> {
        return value >= 0 ? std::optional{value} : std::nullopt;
    };
    return {{scope, componentKey(domain), coordinate(domain.scope == Scope::Platform ? -1 : domain.package),
                coordinate(domain.die), coordinate(domain.core)},
        telemetry::Quantity::AverageEnergyPower, telemetry::Unit::Watts, telemetry::Window::CounterInterval};
}

telemetry::Candidate candidateFor(const Domain& domain, Transport transport, const QString& vendor)
{
    const auto abi = transport == Transport::RaplIpc ? telemetry::Abi::RaplIpcV1
        : transport == Transport::Powercap ? telemetry::Abi::LinuxPowercap : telemetry::Abi::LinuxPerfRapl;
    const auto requirement = transport == Transport::RaplIpc ? telemetry::Requirement::AuthorizedIpc
        : transport == Transport::Perf ? telemetry::Requirement::KernelPerfPolicy : telemetry::Requirement::Ordinary;
    return {
        .metric = metricFor(domain),
        .transport = transport,
        .abi = abi,
        .platform = {vendor == u"AuthenticAMD" ? CpuVendor::Amd : vendor == u"GenuineIntel" ? CpuVendor::Intel : CpuVendor::Unknown},
        .requirement = requirement
    };
}

telemetry::Access observedAccess(Access access)
{
    switch (access) {
    case Access::Available: return telemetry::Access::Available;
    case Access::Denied: return telemetry::Access::Denied;
    case Access::Missing: return telemetry::Access::Unavailable;
    case Access::Error: return telemetry::Access::Error;
    }
    Q_UNREACHABLE();
}

telemetry::Access observedAccess(Status status)
{
    switch (status) {
    case Status::Ok: return telemetry::Access::Available;
    case Status::Denied: return telemetry::Access::Denied;
    case Status::Unavailable: return telemetry::Access::Unavailable;
    case Status::Busy: return telemetry::Access::Busy;
    case Status::TimedOut: return telemetry::Access::Timeout;
    case Status::ProtocolError:
    case Status::IoError: return telemetry::Access::Error;
    }
    Q_UNREACHABLE();
}

void noteCounter(telemetry::Candidate& candidate, std::optional<Access> read)
{
    candidate.presence = telemetry::Presence::Present;
    candidate.qualification = telemetry::Qualification::Confirmed;
    candidate.identityConfirmed = true;
    candidate.scaleValid = true;
    candidate.origin = telemetry::Origin::KernelAbi;
    if (read) {
        candidate.access = observedAccess(*read);
        // This validates the energy observation. The derived power interval
        // has its own baseline, availability, and continuity evidence.
        candidate.result = *read == Access::Available ? telemetry::Result::Valid : telemetry::Result::NotRead;
    }
}

Lifecycle resetLifecycle(ContinuityReason reset)
{
    return reset == ContinuityReason::Resume ? Lifecycle::Resumed : Lifecycle::TopologyChanged;
}

LocalizedText domainLabel(const Domain& domain, const rapl::Topology& topology)
{
    const char* label = QT_TRANSLATE_NOOP("RaplPowerSource", "CPU Package Power");
    QString argument;
    switch (domain.scope) {
    case Scope::Package:
        break;
    case Scope::Die:
        label = QT_TRANSLATE_NOOP("RaplPowerSource", "CPU Die %1 Power");
        argument = QString::number(domain.die);
        break;
    case Scope::CorePlane:
        if (domain.die >= 0) {
            label = QT_TRANSLATE_NOOP("RaplPowerSource", "CPU Die %1 Core Plane Power");
            argument = QString::number(domain.die);
        } else {
            label = QT_TRANSLATE_NOOP("RaplPowerSource", "CPU Core Plane Power");
        }
        break;
    case Scope::Core:
        label = QT_TRANSLATE_NOOP("RaplPowerSource", "CPU Core Power · Core %1");
        argument = QString::number(domain.core);
        if (domain.die >= 0 && std::ranges::any_of(topology.cpus, [&](const rapl::Cpu& cpu) {
                return cpu.logical.physicalPackage == domain.package && cpu.die >= 0 && cpu.die != domain.die;
            })) {
            argument = QStringLiteral("%1/%2").arg(domain.die).arg(domain.core);
        }
        break;
    case Scope::Uncore:
        if (domain.die >= 0) {
            label = QT_TRANSLATE_NOOP("RaplPowerSource", "CPU Die %1 Uncore (PP1) Power");
            argument = QString::number(domain.die);
        } else {
            label = QT_TRANSLATE_NOOP("RaplPowerSource", "CPU Uncore (PP1) Power");
        }
        break;
    case Scope::Dram:
        if (domain.die >= 0) {
            label = QT_TRANSLATE_NOOP("RaplPowerSource", "CPU Die %1 DRAM Domain Power");
            argument = QString::number(domain.die);
        } else {
            label = QT_TRANSLATE_NOOP("RaplPowerSource", "CPU DRAM Domain Power");
        }
        break;
    case Scope::Platform:
        if (domain.package >= 0) {
            label = QT_TRANSLATE_NOOP("RaplPowerSource", "Platform (PSys %1) Power");
            argument = QString::number(domain.package);
        } else {
            label = QT_TRANSLATE_NOOP("RaplPowerSource", "Platform (PSys) Power");
        }
        break;
    }
    return {"RaplPowerSource", label, argument};
}

SensorMetadata metadata(const Domain& domain, const rapl::Topology& topology)
{
    const auto package = domain.scope == Scope::Platform
        ? SensorComponent{QStringLiteral("rapl-platform"), {}, SensorComponentKind::Processor, false, source,
              {"RaplPowerSource", QT_TRANSLATE_NOOP("RaplPowerSource", "RAPL Platform")}}
        : topology.packages.value(domain.package);
    SensorMetadata result{RaplPowerSource::sensorIdFor(domain),
        {}, package.name, QStringLiteral("RAPL"), QStringLiteral("RAPL"), unit, unit, package, false,
        domainLabel(domain, topology), std::nullopt, std::nullopt, std::nullopt,
        {"RaplPowerSource", QT_TRANSLATE_NOOP("RaplPowerSource",
            "Average power from the RAPL energy change over the observation interval.")}};
    if (domain.scope == Scope::Core) {
        result.displayOrder = domain.core;
        result.cpuLocation = CpuSensorLocation{CpuSensorLocation::Core, domain.core, domain.package};
    }
    return result;
}

QString limitDomainLabel(const Domain& domain)
{
    auto label = [&] {
        switch (domain.scope) {
        case Scope::Package:
        case Scope::Die: return QStringLiteral("PKG");
        case Scope::CorePlane: return QStringLiteral("PP0");
        case Scope::Uncore: return QStringLiteral("PP1");
        case Scope::Dram: return QStringLiteral("DRAM");
        case Scope::Platform: return QStringLiteral("PSys");
        case Scope::Core: Q_UNREACHABLE();
        }
        Q_UNREACHABLE();
    }();
    if (domain.package >= 0) {
        label += QStringLiteral(" %1").arg(domain.package);
    }
    if (domain.die >= 0) {
        label += QStringLiteral("/%1").arg(domain.die);
    }
    return label;
}

SensorMetadata limitMetadata(const rapl::PowercapLimit& limit, const rapl::Topology& topology)
{
    auto result = metadata(limit.domain, topology);
    result.id = RaplPowerSource::limitSensorIdFor(limit.domain, limit.kind);
    result.localizedName = {"RaplPowerSource", limit.kind == LimitKind::Pl1
        ? QT_TRANSLATE_NOOP("RaplPowerSource", "RAPL PL1 · %1")
        : QT_TRANSLATE_NOOP("RaplPowerSource", "RAPL PL2 · %1"), limitDomainLabel(limit.domain)};
    result.detail = limit.access == Access::Available
        ? LocalizedText{"RaplPowerSource", QT_TRANSLATE_NOOP("RaplPowerSource", "Configured power limit · %1 µs window."),
                        QString::number(limit.windowUs)}
        : LocalizedText{"RaplPowerSource", QT_TRANSLATE_NOOP("RaplPowerSource", "Configured power limit · window unavailable.")};
    result.trackStatistics = false;
    return result;
}

LocalizedText unavailableReason(const QMap<Domain, Access>& failures, bool empty, bool metadataDenied)
{
    const auto has = [&](Access access) { return std::ranges::find(failures, access) != failures.cend(); };
    if (has(Access::Denied) || (empty && metadataDenied)) {
        return {"RaplPowerSource", QT_TRANSLATE_NOOP("RaplPowerSource",
            "RAPL energy counters are restricted by the current permissions.")};
    }
    if (has(Access::Error)) {
        return {"RaplPowerSource", QT_TRANSLATE_NOOP("RaplPowerSource", "RAPL energy counters could not be read.")};
    }
    if (empty) {
        return {"RaplPowerSource", QT_TRANSLATE_NOOP("RaplPowerSource", "No supported RAPL energy counters were found.")};
    }
    return {};
}

LocalizedText ipcReason(Status status)
{
    switch (status) {
    case Status::Ok: return {};
    case Status::Unavailable:
        return {"RaplPowerSource", QT_TRANSLATE_NOOP("RaplPowerSource", "The RAPL IPC helper is unavailable.")};
    case Status::Denied:
        return {"RaplPowerSource", QT_TRANSLATE_NOOP("RaplPowerSource", "Access to the RAPL IPC helper was denied.")};
    case Status::Busy:
        return {"RaplPowerSource", QT_TRANSLATE_NOOP("RaplPowerSource", "The RAPL IPC helper is busy.")};
    case Status::ProtocolError:
        return {"RaplPowerSource", QT_TRANSLATE_NOOP("RaplPowerSource", "The RAPL IPC helper returned an invalid response.")};
    case Status::TimedOut:
        return {"RaplPowerSource", QT_TRANSLATE_NOOP("RaplPowerSource", "The RAPL IPC helper timed out.")};
    case Status::IoError:
        return {"RaplPowerSource", QT_TRANSLATE_NOOP("RaplPowerSource", "Communication with the RAPL IPC helper failed.")};
    }
    return {};
}
}

RaplPowerSource::RaplPowerSource(QString sysRoot, QString procRoot)
    : RaplPowerSource(std::move(sysRoot), std::move(procRoot), {})
{
}

RaplPowerSource::RaplPowerSource(QString sysRoot, QString procRoot, Readers readers)
    : m_sysRoot(QDir::cleanPath(sysRoot)), m_procRoot(QDir::cleanPath(procRoot)),
      m_readPowercap(readers.powercap ? std::move(readers.powercap)
                                    : [](const rapl::PowercapEvent& event) { return rapl::readPowercap(event); }),
      m_now(readers.now ? std::move(readers.now) : decltype(m_now)(Clock::now)),
      m_readIpc(readers.ipc || m_sysRoot != u"/sys" || m_procRoot != u"/proc"
          ? std::move(readers.ipc) : decltype(m_readIpc)(rapl::ipc::pollConfigured)),
      m_perf(readers.perf || (m_sysRoot == u"/sys" && m_procRoot == u"/proc")
          ? std::move(readers.perf)
          : rapl::Perf::Reader([](const rapl::PerfEvent&) { return rapl::Counter{Access::Missing}; })),
      m_resume(std::move(readers.bootOffset))
{
}

SensorId RaplPowerSource::sensorIdFor(const rapl::Domain& domain)
{
    return {source, componentKey(domain), QStringLiteral("rapl-energy-window"), QStringLiteral("power")};
}

SensorId RaplPowerSource::limitSensorIdFor(const rapl::Domain& domain, rapl::LimitKind kind)
{
    return {source, componentKey(domain), kind == LimitKind::Pl1 ? QStringLiteral("rapl-configured-limit/pl1")
        : QStringLiteral("rapl-configured-limit/pl2"), QStringLiteral("power")};
}

QString RaplPowerSource::sourceId() const { return source; }

std::chrono::milliseconds RaplPowerSource::pollInterval() const { return 2s; }

QList<SensorMetadata> RaplPowerSource::discover()
{
    suspend();
    m_catalog.clear();
    m_diagnostic = {};
    scan(false);
    m_catalogUpdated = false;
    return m_catalog;
}

QList<SensorSample> RaplPowerSource::read() { return scan(true); }

LocalizedText RaplPowerSource::diagnostic() const { return m_diagnostic; }

std::optional<telemetry::SourceObservation> RaplPowerSource::telemetryObservation() const
{
    if (!m_hasObservation) {
        return std::nullopt;
    }
    telemetry::SourceObservation result{m_observedDomains.values() + m_observedLimits.values()};
    result.queries = m_counterDiagnostics;
    return result;
}

std::optional<QList<SensorMetadata>> RaplPowerSource::takeUpdatedCatalog()
{
    return std::exchange(m_catalogUpdated, false) ? std::optional{m_catalog} : std::nullopt;
}

void RaplPowerSource::suspend() noexcept
{
    m_perf.reset();
    m_topology.reset();
    m_baselines.clear();
    m_counterDiagnostics.clear();
    m_ipcCatalog.clear();
    m_observedDomains.clear();
    m_observedLimits.clear();
    m_hasObservation = false;
}

Transport RaplPowerSource::transport(const Provider& provider)
{
    if (std::holds_alternative<IpcProvider>(provider)) {
        return Transport::RaplIpc;
    }
    return std::holds_alternative<rapl::PowercapEvent>(provider) ? Transport::Powercap : Transport::Perf;
}

void RaplPowerSource::discardTelemetry(Lifecycle state, ContinuityReason reason)
{
    const auto discard = [&](auto& domains) {
        for (auto& domain : domains) {
            domain.candidates.clear();
            domain.proposed = {};
            domain.actual.reset();
            domain.measurement = {.state = state, .generation = ++m_measurementGeneration, .reason = reason};
        }
    };
    discard(m_observedDomains);
    discard(m_observedLimits);
}

std::optional<double> RaplPowerSource::power(const Observation& before, const Observation& after)
{
    if (before.provider != after.provider || after.time <= before.time) {
        return std::nullopt;
    }
    const auto elapsed = after.time - before.time;
    if (const auto* perf = std::get_if<rapl::PerfEvent>(&after.provider)) {
        return rapl::perfWatts(before.counter, after.counter, perf->joulesPerCount, elapsed);
    }
    if (const auto* ipc = std::get_if<IpcProvider>(&after.provider)) {
        return rapl::perfWatts(before.counter, after.counter, ipc->event.joulesPerCount, elapsed);
    }
    if (elapsed > 30s) {
        return std::nullopt;
    }
    const auto oldValue = before.counter.value;
    const auto newValue = after.counter.value;
    const auto range = std::get<rapl::PowercapEvent>(after.provider).maxEnergyUj;
    if (oldValue > range || newValue > range) {
        return std::nullopt;
    }
    quint64 delta;
    if (newValue >= oldValue) {
        delta = newValue - oldValue;
    } else {
        // The exported range is rounded to microjoules. Accept only a small
        // boundary-crossing delta, and treat a drop to zero as a possible reset.
        delta = range - oldValue + newValue;
        if (newValue == 0 || delta > range / 8) {
            return std::nullopt;
        }
    }
    const auto seconds = std::chrono::duration<long double>(elapsed).count();
    const auto watts = static_cast<double>(delta * 1e-6L / seconds);
    return std::isfinite(watts) && watts >= 0.0 ? std::optional{watts} : std::nullopt;
}

RaplPowerSource::IpcEvidence RaplPowerSource::readIpc(const rapl::Topology& topology,
                                                      QMap<Domain, Observation>& selected,
                                                      QMap<Domain, Access>& failures)
{
    IpcEvidence evidence;
    if (!m_readIpc) {
        return evidence;
    }
    const auto batch = m_readIpc();
    const bool framed = !batch.session.isNull();
    const bool validSequence = framed
        ? batch.sequence > 0 && (batch.session != m_ipcSession || batch.sequence > m_ipcSequence)
        : batch.sequence == 0 && batch.status != Status::Ok;
    const bool validEnvelope = validSequence && batch.records.size() <= rapl::ipc::maxRecords
        && (batch.status == Status::Ok || batch.records.isEmpty());
    const auto status = validEnvelope ? batch.status : Status::ProtocolError;
    evidence.status = status;
    evidence.framed = framed;
    evidence.duplicateOrLate = framed && batch.session == m_ipcSession && batch.sequence <= m_ipcSequence;
    if (status != Status::Ok && validEnvelope && framed) {
        m_ipcSession = batch.session;
        m_ipcSequence = batch.sequence;
    }
    if (m_ipcCatalog.isEmpty() && status != Status::Ok) {
        return evidence;
    }

    QMap<Domain, rapl::PerfEvent> events;
    for (const auto& event : rapl::Perf::discover(m_sysRoot, topology, nullptr, rapl::Perf::DiscoveryScope::PackageAndCores)) {
        events.insert(event.domain, event);
    }
    m_ipcCatalog.removeIf([&](auto it) {
        const auto current = events.constFind(it.key());
        return current == events.cend() || *current != it.value();
    });
    if (status != Status::Ok) {
        return evidence;
    }

    constexpr auto maxAge = std::chrono::duration_cast<Ns>(5s).count();
    const auto now = std::chrono::duration_cast<Ns>(m_now().time_since_epoch()).count();
    auto latest = m_latestIpcTime;
    std::optional<Domain> previousDomain;
    for (const auto& record : batch.records) {
        const auto event = events.constFind(record.domain);
        if (event == events.cend() || static_cast<double>(event->joulesPerCount) != record.joulesPerCount
            || (previousDomain && record.domain <= *previousDomain) || record.monotonicNs <= m_latestIpcTime || now <= 0
            || record.monotonicNs > static_cast<quint64>(now)
            || static_cast<quint64>(now) - record.monotonicNs > static_cast<quint64>(maxAge)) {
            evidence.status = Status::ProtocolError;
            evidence.duplicateOrLate = record.monotonicNs <= m_latestIpcTime;
            return evidence;
        }
        previousDomain = record.domain;
        latest = std::max(latest, record.monotonicNs);
    }
    if (batch.session == m_ipcSession && batch.sequence - m_ipcSequence > 1) {
        // A skipped batch may have reported a Core FD loss in this session.
        m_baselines.removeIf([&](auto it) {
            const bool skipped = it.key().scope == Scope::Core && std::holds_alternative<IpcProvider>(it.value().provider);
            if (skipped) {
                evidence.skippedBaselines.insert(it.key());
            }
            return skipped;
        });
    }
    evidence.sessionChanged = !m_ipcSession.isNull() && batch.session != m_ipcSession;
    m_ipcSession = batch.session;
    m_ipcSequence = batch.sequence;
    m_latestIpcTime = latest;
    QMap<Domain, rapl::PerfEvent> confirmed;
    for (const auto& record : batch.records) {
        evidence.reads.insert(record.domain, record.counter.access);
        const auto& event = *events.constFind(record.domain);
        if (record.domain.scope == Scope::Core || record.counter.access == Access::Available
            || m_ipcCatalog.contains(record.domain)) {
            confirmed.insert(record.domain, event);
        }
        if (record.counter.access == Access::Available) {
            const Clock::time_point time{Ns{static_cast<Ns::rep>(record.monotonicNs)}};
            selected.insert(record.domain, {IpcProvider{event, batch.session}, record.counter, time});
        } else {
            failures.insert(record.domain, record.counter.access);
        }
    }
    m_ipcCatalog = std::move(confirmed);
    return evidence;
}

telemetry::Measurement RaplPowerSource::describeInterval(const Domain& domain, const Observation* before,
    const Observation& after, bool continuous, bool paired, const PollEvidence& evidence)
{
    const auto past = m_observedDomains.constFind(domain);
    const bool known = past != m_observedDomains.cend();
    telemetry::Measurement measurement;
    measurement.generation = known && continuous && paired ? past->measurement.generation : ++m_measurementGeneration;
    if (paired) {
        const bool recovered = known && past->measurement.baseline == Baseline::Primed
            && past->measurement.reason != ContinuityReason::FirstCounter;
        measurement.origin = telemetry::Origin::Derived;
        measurement.formula = telemetry::Formula::EnergyDeltaOverTime;
        measurement.state = recovered ? Lifecycle::Recovered : Lifecycle::Fresh;
        measurement.reason = recovered ? ContinuityReason::Recovered : ContinuityReason::None;
        measurement.baseline = Baseline::Paired;
        measurement.measuredAtNs = std::chrono::duration_cast<Ns>(after.time.time_since_epoch()).count();
        measurement.windowNs = std::chrono::duration_cast<Ns>(after.time - before->time).count();
        return measurement;
    }
    if (continuous) {
        measurement.state = Lifecycle::InvalidInterval;
        measurement.reason = after.time <= before->time
            ? ContinuityReason::DuplicateOrLate : ContinuityReason::InvalidInterval;
        return measurement;
    }

    measurement.state = Lifecycle::WaitingForPair;
    measurement.baseline = Baseline::Primed;
    measurement.reason = ContinuityReason::FirstCounter;
    if (evidence.reset != ContinuityReason::None) {
        measurement.state = resetLifecycle(evidence.reset);
        measurement.reason = evidence.reset;
    } else if (evidence.ipc.skippedBaselines.contains(domain)) {
        measurement.reason = ContinuityReason::SequenceGap;
    } else if (before && transport(before->provider) != transport(after.provider)) {
        measurement.state = Lifecycle::TransportChanged;
        measurement.reason = ContinuityReason::ProviderChanged;
    } else if (transport(after.provider) == Transport::RaplIpc && evidence.ipc.sessionChanged && known) {
        measurement.state = Lifecycle::CounterChanged;
        measurement.reason = ContinuityReason::IpcSessionChanged;
    } else if (before) {
        measurement.state = Lifecycle::CounterChanged;
        measurement.reason = ContinuityReason::ProviderChanged;
    } else if (known && past->measurement.reason != ContinuityReason::None) {
        measurement.reason = past->measurement.reason;
    }
    return measurement;
}

void RaplPowerSource::publishTelemetry(PollEvidence evidence)
{
    // Keep a previous measured domain for one publication when all its
    // endpoints disappear, including when that removes it from the GUI catalog.
    for (auto it = m_observedDomains.cbegin(); it != m_observedDomains.cend(); ++it) {
        if (it->measurement.baseline != Baseline::Empty && !evidence.candidates.contains(it.key())) {
            evidence.candidates.insert(it.key(), {});
        }
    }
    auto priorDomains = std::exchange(m_observedDomains, {});
    const auto& ipc = evidence.ipc;
    for (auto it = evidence.candidates.begin(); it != evidence.candidates.end(); ++it) {
        const auto& domain = it.key();
        auto metric = metricFor(domain);
        const auto past = priorDomains.constFind(domain);
        const bool knownIpc = m_ipcCatalog.contains(domain)
            || (past != priorDomains.cend() && past->actual == Transport::RaplIpc);
        for (const auto route : priority) {
            if (std::ranges::find(it.value(), route, &telemetry::Candidate::transport) != it.value().end()) {
                continue;
            }
            auto candidate = candidateFor(domain, route, m_topology->vendor);
            if (route == Transport::RaplIpc) {
                if (domain.scope == Scope::Package || domain.scope == Scope::Core) {
                    candidate.presence = ipc.framed || knownIpc ? telemetry::Presence::Present : telemetry::Presence::Unknown;
                    if (m_readIpc) {
                        candidate.access = observedAccess(ipc.status);
                    }
                    if (ipc.status == Status::ProtocolError) {
                        candidate.result = telemetry::Result::Invalid;
                    }
                    candidate.identityConfirmed = knownIpc;
                } else {
                    candidate.presence = telemetry::Presence::Absent;
                }
            } else {
                const bool denied = route == Transport::Powercap ? evidence.powercapMetadataDenied : evidence.perfMetadataDenied;
                candidate.presence = denied ? telemetry::Presence::Unknown : telemetry::Presence::Absent;
                if (denied) {
                    candidate.access = telemetry::Access::Denied;
                }
            }
            it->append(std::move(candidate));
        }
        std::ranges::stable_sort(it.value(), {}, &telemetry::Candidate::transport);
        auto proposed = telemetry::selectSource(metric, it.value(), priority);
        const auto interval = evidence.intervals.constFind(domain);
        std::optional<Transport> actual;
        telemetry::Measurement measurement;
        if (interval != evidence.intervals.cend()) {
            actual = interval->transport;
            measurement = interval->measurement;
        } else {
            const bool busy = knownIpc && ipc.status == Status::Busy;
            const bool timeout = knownIpc && ipc.status == Status::TimedOut;
            const bool error = std::ranges::any_of(it.value(), [](const auto& candidate) {
                return candidate.access == telemetry::Access::Error;
            });
            measurement.state = timeout ? Lifecycle::Timeout : error ? Lifecycle::Error : Lifecycle::Unavailable;
            measurement.reason = timeout ? ContinuityReason::Timeout : busy ? ContinuityReason::Busy
                : knownIpc && ipc.duplicateOrLate ? ContinuityReason::DuplicateOrLate : ContinuityReason::ReadUnavailable;
            if (evidence.reset != ContinuityReason::None) {
                measurement.state = resetLifecycle(evidence.reset);
                measurement.reason = evidence.reset;
            }
            if (past != priorDomains.cend()) {
                measurement.generation = past->measurement.baseline == Baseline::Empty
                    ? past->measurement.generation : ++m_measurementGeneration;
            }
        }
        m_observedDomains.insert(domain, {std::move(metric), std::move(it.value()), std::move(proposed), actual, measurement});
    }
    m_hasObservation = true;
}

void RaplPowerSource::publishLimits(const QList<rapl::PowercapLimit>& configuredLimits,
                                   QList<SensorMetadata>& catalog, QList<SensorSample>& samples, bool sample)
{
    using LimitKey = std::pair<Domain, LimitKind>;
    QMap<LimitKey, rapl::PowercapLimit> limits;
    std::set<LimitKey> conflicts;
    for (const auto& limit : configuredLimits) {
        const LimitKey key{limit.domain, limit.kind};
        if (conflicts.contains(key)) {
            continue;
        }
        const auto current = limits.find(key);
        if (current == limits.end()) {
            limits.insert(key, limit);
        } else if (current->access == Access::Available && limit.access == Access::Available) {
            // Two controllers can expose a constraint for the same scope.
            // A shared reading requires agreement on both limit and window.
            if (current->powerUw != limit.powerUw || current->windowUs != limit.windowUs) {
                *current = {limit.domain, limit.kind, Access::Error};
                conflicts.insert(key);
            }
        } else if (current->access != Access::Available && (limit.access == Access::Available
                   || current->access == Access::Missing || limit.access == Access::Denied)) {
            *current = limit;
        }
    }
    auto previousLimits = std::exchange(m_observedLimits, {});
    for (const auto& limit : std::as_const(limits)) {
        catalog.append(limitMetadata(limit, *m_topology));
        if (!sample) {
            continue;
        }
        auto metric = metricFor(limit.domain);
        metric.quantity = limit.kind == LimitKind::Pl1 ? telemetry::Quantity::Pl1 : telemetry::Quantity::Pl2;
        metric.window = telemetry::Window::ConfiguredLimit;
        auto candidate = candidateFor(limit.domain, Transport::Powercap, m_topology->vendor);
        candidate.metric = metric;
        noteCounter(candidate, limit.access);
        if (limit.access == Access::Error) {
            candidate.result = telemetry::Result::Invalid;
        }
        const QList candidates{candidate};
        constexpr std::array limitPriority{Transport::Powercap};
        auto proposed = telemetry::selectSource(metric, candidates, limitPriority);
        telemetry::Measurement measurement;
        std::optional<Transport> actual;
        SensorReading reading{std::nullopt, unit, {}};
        if (proposed.selected) {
            const auto time = m_now();
            reading = {static_cast<double>(limit.powerUw) / 1'000'000.0, unit, QDateTime::currentDateTimeUtc(),
                SensorStatus::Fresh, false, time};
            reading.thresholdComparable = false;
            actual = Transport::Powercap;
            measurement.origin = telemetry::Origin::KernelAbi;
            measurement.state = Lifecycle::Fresh;
            measurement.measuredAtNs = std::chrono::duration_cast<Ns>(time.time_since_epoch()).count();
            measurement.windowNs = limit.windowUs * 1000;
        } else {
            measurement.state = limit.access == Access::Error ? Lifecycle::Error : Lifecycle::Unavailable;
            measurement.reason = ContinuityReason::ReadUnavailable;
        }
        const LimitKey key{limit.domain, limit.kind};
        const auto last = previousLimits.constFind(key);
        measurement.generation = last != previousLimits.cend() && last->measurement.state == measurement.state
            && last->measurement.windowNs == measurement.windowNs ? last->measurement.generation : ++m_measurementGeneration;
        m_observedLimits.insert(key, {std::move(metric), candidates, std::move(proposed), actual, measurement});
        samples.append({catalog.last().id, std::move(reading)});
    }
}

QList<SensorSample> RaplPowerSource::scan(bool sample)
{
    using namespace Qt::StringLiterals;
    m_counterDiagnostics.clear();
    const bool resumed = m_resume.resumed(m_sysRoot);
    if (resumed) {
        // Monotonic timestamps do not include time spent asleep. Never use a
        // pre-sleep baseline, even when an older helper keeps its session ID.
        m_baselines.clear();
        m_perf.reset();
    }
    auto topology = rapl::discoverTopology(m_sysRoot, m_procRoot);
    const bool topologyChanged = m_topology && *m_topology != topology;
    if (!m_topology || *m_topology != topology) {
        m_baselines.clear();
        m_perf.reset();
        m_ipcCatalog.clear();
    }
    QMap<Domain, Observation> selected;
    QMap<Domain, Access> failures;
    // The worker reads immediately after discovery. Consume the first IPC frame
    // during that read so startup does not hit the helper's rate limit.
    PollEvidence evidence;
    if (sample) {
        evidence.ipc = readIpc(topology, selected, failures);
    }
    const auto ipcStatus = evidence.ipc.status;
    const auto& ipcReads = evidence.ipc.reads;
    for (auto it = ipcReads.cbegin(); it != ipcReads.cend(); ++it) {
        auto candidate = candidateFor(it.key(), Transport::RaplIpc, topology.vendor);
        noteCounter(candidate, it.value());
        evidence.candidates[it.key()].append(std::move(candidate));
    }
    if (resumed || topologyChanged) {
        evidence.reset = resumed ? ContinuityReason::Resume : ContinuityReason::Topology;
    }
    QMap<int, QSet<int>> dies;
    QSet<int> packagesWithUnknownDie;
    bool packagesResolved = true;
    for (const auto& cpu : topology.cpus) {
        if (!cpu.logical.physicalPackage) {
            packagesResolved = false;
        } else if (cpu.die < 0) {
            packagesWithUnknownDie.insert(*cpu.logical.physicalPackage);
        } else {
            dies[*cpu.logical.physicalPackage].insert(cpu.die);
        }
    }
    const auto scopeKey = [&](const Domain& domain) {
        if (domain.die < 0 || domain.scope == Scope::Core) {
            return domain;
        }
        const auto known = dies.constFind(domain.package);
        if (known == dies.cend() || known->size() != 1 || !known->contains(domain.die)) {
            return domain;
        }
        const Domain whole{domain.scope == Scope::Die ? Scope::Package : domain.scope, domain.package};
        // The kernel may name a single-die package with a die suffix on a mixed machine.
        // With incomplete topology, keep the die scope unless a whole-package reading
        // already covers this possibly equivalent counter.
        return (packagesResolved && !packagesWithUnknownDie.contains(domain.package)) || selected.contains(whole)
            ? whole : domain;
    };
    const auto record = [&](const Domain& domain, const Provider& provider, const rapl::Counter& counter) {
        if (counter.access == Access::Available) {
            selected.insert(domain, {provider, counter, m_now()});
            failures.remove(domain);
        } else {
            const auto previous = failures.value(domain, Access::Missing);
            if (counter.access == Access::Denied || previous == Access::Missing) {
                failures.insert(domain, counter.access);
            }
        }
    };
    const auto note = [&](const Domain& key, const Domain& physical, Transport route, std::optional<Access> access) {
        if (sample) {
            // The legacy deduplication can also suppress a possibly equivalent die
            // when topology is incomplete. Preserve its physical scope in that case.
            const bool equivalent = key == physical
                || (packagesResolved && !packagesWithUnknownDie.contains(physical.package));
            auto candidate = candidateFor(equivalent ? key : physical, route, topology.vendor);
            noteCounter(candidate, access);
            evidence.candidates[key].append(std::move(candidate));
        }
    };

    QList<rapl::PowercapLimit> configuredLimits;
    for (const auto& zone : rapl::discoverPowercap(m_sysRoot, topology, &evidence.powercapMetadataDenied, &configuredLimits)) {
        const auto domain = scopeKey(zone.domain);
        if (!selected.contains(domain)) {
            auto counter = m_readPowercap(zone);
            if (counter.access == Access::Available && counter.value > zone.maxEnergyUj) {
                counter.access = Access::Error;
            }
            record(domain, zone, counter);
            note(domain, zone.domain, Transport::Powercap, counter.access);
        } else {
            note(domain, zone.domain, Transport::Powercap, std::nullopt);
        }
    }
    QList<rapl::PerfEvent> activePerf;
    for (const auto& event : rapl::Perf::discover(m_sysRoot, topology, &evidence.perfMetadataDenied)) {
        const auto domain = scopeKey(event.domain);
        if (!selected.contains(domain)) {
            const auto counter = m_perf.read(event);
            record(domain, event, counter);
            note(domain, event.domain, Transport::Perf, counter.access);
            if (counter.access == Access::Available) {
                activePerf.append(event);
            }
        } else {
            note(domain, event.domain, Transport::Perf, std::nullopt);
        }
    }
    m_perf.retain(activePerf);
    const bool resumedDuringPoll = m_resume.resumed(m_sysRoot);
    if (resumedDuringPoll || ((!selected.isEmpty() || !m_ipcCatalog.isEmpty() || !configuredLimits.isEmpty())
                              && topology != rapl::discoverTopology(m_sysRoot, m_procRoot))) {
        if (resumedDuringPoll) {
            m_baselines.clear();
            m_perf.reset();
        } else {
            auto observed = std::move(m_observedDomains);
            auto observedLimits = std::move(m_observedLimits);
            suspend();
            m_observedDomains = std::move(observed);
            m_observedLimits = std::move(observedLimits);
        }
        discardTelemetry(resumedDuringPoll ? Lifecycle::Resumed : Lifecycle::TopologyChanged,
            resumedDuringPoll ? ContinuityReason::Resume : ContinuityReason::Topology);
        m_hasObservation = sample;
        QList<SensorSample> samples;
        if (sample) {
            for (const auto& row : std::as_const(m_catalog)) {
                samples.append({row.id, {std::nullopt, unit, {}}});
            }
        }
        return samples;
    }
    m_topology = std::move(topology);

    auto previous = std::exchange(m_baselines, {});
    QList<SensorMetadata> catalog;
    QList<SensorSample> samples;
    QMap<Domain, const Observation*> visible;
    for (auto it = m_ipcCatalog.cbegin(); it != m_ipcCatalog.cend(); ++it) {
        visible.insert(it.key(), nullptr);
        if (sample) {
            (void)evidence.candidates[it.key()];
        }
    }
    for (auto it = selected.cbegin(); it != selected.cend(); ++it) {
        visible.insert(it.key(), &it.value());
    }
    catalog.reserve(visible.size());
    for (auto it = visible.cbegin(); it != visible.cend(); ++it) {
        const auto& domain = it.key();
        if (domain.scope != Scope::Platform && !m_topology->packages.contains(domain.package)) {
            continue;
        }
        catalog.append(metadata(domain, *m_topology));
        if (!sample) {
            continue;
        }
        SensorReading reading{std::nullopt, unit, {}};
        const auto* observation = it.value();
        if (!observation) {
            if (ipcStatus == Status::Busy && m_ipcCatalog.contains(domain)) {
                reading.availabilityReason = AvailabilityReason::RaplIpcBusy;
            }
            samples.append({catalog.last().id, std::move(reading)});
            continue;
        }
        const auto prior = previous.constFind(domain);
        const bool continuous = prior != previous.cend() && prior->provider == observation->provider;
        const auto value = continuous ? power(*prior, *observation) : std::nullopt;
        if (!continuous || value) {
            m_baselines.insert(domain, *observation);
        }
        if (!continuous) {
            reading.availabilityReason = AvailabilityReason::WaitingForPair;
        }
        if (value) {
            auto received = QDateTime::currentDateTimeUtc();
            if (std::holds_alternative<IpcProvider>(observation->provider)) {
                received = received.addMSecs(-std::chrono::duration_cast<std::chrono::milliseconds>(m_now() - observation->time).count());
            }
            reading = {value, unit, received, SensorStatus::Fresh, false, observation->time};
        }
        const auto counter = [](const Observation& point) {
            const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(point.time.time_since_epoch()).count();
            return QJsonObject{{u"monotonic_ns"_s, QString::number(ns)},
                {u"count"_s, QString::number(point.counter.value)},
                {u"enabled_ns"_s, QString::number(point.counter.enabledNs)},
                {u"running_ns"_s, QString::number(point.counter.runningNs)}};
        };
        QJsonArray pair;
        if (continuous)
            pair.append(counter(*prior));
        pair.append(counter(*observation));
        const auto* perf = std::get_if<rapl::PerfEvent>(&observation->provider);
        const auto* ipc = std::get_if<IpcProvider>(&observation->provider);
        const auto scope = [](Scope value) -> QString {
            switch (value) {
            case Scope::Package: return u"package"_s;
            case Scope::Die: return u"die"_s;
            case Scope::CorePlane: return u"core_plane"_s;
            case Scope::Core: return u"core"_s;
            case Scope::Uncore: return u"uncore"_s;
            case Scope::Dram: return u"dram"_s;
            case Scope::Platform: return u"platform"_s;
            }
            Q_UNREACHABLE_RETURN({});
        };
        QJsonObject record{{u"api"_s, ipc ? u"rapl_ipc"_s : perf ? u"perf_event_read"_s : u"powercap_energy_uj"_s},
            {u"field"_s, u"rapl_energy_counter"_s}, {u"request_attempted"_s, true}, {u"status"_s, u"read"_s},
            {u"scope"_s, scope(domain.scope)}, {u"sensor_channel"_s, catalog.last().id.channel}, {u"package"_s, domain.package},
            {u"die"_s, domain.die}, {u"core"_s, domain.core}, {u"pair"_s, pair},
            {u"pair_status"_s, value ? u"accepted"_s : continuous ? u"invalid_interval"_s : u"waiting_for_pair"_s},
            {u"amount_per_count_joules"_s, ipc ? static_cast<double>(ipc->event.joulesPerCount)
                : perf ? static_cast<double>(perf->joulesPerCount) : 0.000001},
            {u"unit"_s, ipc || perf ? u"counter_ticks"_s : u"µJ"_s},
            {u"power_w"_s, value ? QJsonValue(*value) : QJsonValue(QJsonValue::Null)},
            {u"sampled_at"_s, reading.receivedAt.toString(Qt::ISODateWithMs)}};
        m_counterDiagnostics.append({std::move(record), catalog.last().id});
        const auto* baseline = prior == previous.cend() ? nullptr : &*prior;
        evidence.intervals.insert(domain, {transport(observation->provider),
            describeInterval(domain, baseline, *observation, continuous, value.has_value(), evidence)});
        samples.append({catalog.last().id, std::move(reading)});
    }
    for (auto& limit : configuredLimits) {
        limit.domain = scopeKey(limit.domain);
    }
    publishLimits(configuredLimits, catalog, samples, sample);
    const bool metadataDenied = evidence.powercapMetadataDenied || evidence.perfMetadataDenied;
    if (sample) {
        publishTelemetry(std::move(evidence));
    }
    const auto reason = ipcStatus != Status::Ok && (catalog.isEmpty() || !m_ipcCatalog.isEmpty())
        ? ipcReason(ipcStatus) : unavailableReason(failures, catalog.isEmpty(), metadataDenied);
    m_catalogUpdated |= reason != m_diagnostic
        || !std::ranges::equal(catalog, m_catalog, [](const auto& a, const auto& b) {
            return a.id == b.id && a.physicalComponent == b.physicalComponent && a.localizedName == b.localizedName
                && a.detail == b.detail;
        });
    m_diagnostic = reason;
    m_catalog = std::move(catalog);
    return samples;
}
}
