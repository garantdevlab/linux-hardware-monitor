#include "app/DiagnosticCpuEnergy.h"
#include "app/DiagnosticInventory.h"
#include "sensors/RaplIpcClient.h"
#include "sensors/RaplPerf.h"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

namespace lhm {
namespace {
using namespace Qt::StringLiterals;
using namespace rapl;
using rapl::ipc::Batch;
using rapl::ipc::Record;
using rapl::ipc::Status;
using S = CpuEnergyStatus;

const auto source = u"rapl_helper_ipc"_s;

QString code(S status)
{
    switch (status) {
    case S::Read: return u"read"_s;
    case S::Partial: return u"partial"_s;
    case S::HelperUnavailable: return u"helper_unavailable"_s;
    case S::Unavailable: return u"unavailable"_s;
    case S::AccessDenied: return u"access_denied"_s;
    case S::UnsupportedDomain: return u"unsupported_domain"_s;
    case S::IncompletePair: return u"incomplete_pair"_s;
    case S::TimedOut: return u"timed_out"_s;
    case S::Busy: return u"busy"_s;
    case S::ProtocolError: return u"protocol_error"_s;
    case S::ReadError: return u"read_error"_s;
    }
    return u"read_error"_s;
}

S frameStatus(const Batch& frame)
{
    switch (frame.status) {
    case Status::Ok: return S::Read;
    case Status::Unavailable: return frame.session.isNull() ? S::HelperUnavailable : S::Unavailable;
    case Status::Denied: return S::AccessDenied;
    case Status::Busy: return S::Busy;
    case Status::ProtocolError: return S::ProtocolError;
    case Status::TimedOut: return S::TimedOut;
    case Status::IoError: return S::ReadError;
    }
    return S::ReadError;
}

QJsonObject frameJson(const Batch& frame)
{
    QJsonObject json{{u"status"_s, frame.status == Status::Ok ? u"ok"_s : code(frameStatus(frame))}};
    if (frame.sequence > 0) {
        json.insert(u"sequence"_s, diagnostics::unsignedValue(frame.sequence));
    }
    return json;
}

QJsonObject sampleJson(const Record& record, int frame)
{
    const auto& counter = record.counter;
    QJsonObject sample{{u"frame"_s, frame}, {u"monotonic_ns"_s, diagnostics::unsignedValue(record.monotonicNs)},
                       {u"joules_per_count"_s, record.joulesPerCount}};
    switch (counter.access) {
    case Access::Available:
        sample.insert(u"status"_s, u"read"_s);
        sample.insert(u"count"_s, diagnostics::unsignedValue(counter.value));
        sample.insert(u"enabled_ns"_s, diagnostics::unsignedValue(counter.enabledNs));
        sample.insert(u"running_ns"_s, diagnostics::unsignedValue(counter.runningNs));
        break;
    case Access::Missing: sample.insert(u"status"_s, u"missing"_s); break;
    case Access::Denied: sample.insert(u"status"_s, u"access_denied"_s); break;
    case Access::Error: sample.insert(u"status"_s, u"read_error"_s); break;
    }
    return sample;
}

struct DomainSamples {
    const Record* first = nullptr;
    const Record* second = nullptr;
};

struct EnergyPair {
    S status;
    QString reason = {};
    quint64 interval = 0;
    double watts = 0;
};

EnergyPair evaluate(const ipc::SnapshotPair& pair, const DomainSamples& samples, bool sameSession, bool consecutive)
{
    if (pair.first.status != Status::Ok) {
        return {frameStatus(pair.first)};
    }
    const auto* first = samples.first;
    const auto* second = samples.second;
    const bool haveFirst = first && first->counter.access == Access::Available;
    const bool haveSecond = second && second->counter.access == Access::Available;
    if ((first && first->counter.access == Access::Denied) || (second && second->counter.access == Access::Denied)) {
        return {S::AccessDenied};
    }
    if (!haveFirst && !haveSecond) {
        if ((first && first->counter.access == Access::Error) || (second && second->counter.access == Access::Error)) {
            return {S::ReadError};
        }
        if (pair.second && pair.second->status == Status::Ok && consecutive
            && (first || pair.first.records.size() < ipc::maxRecords)
            && (second || pair.second->records.size() < ipc::maxRecords)) {
            return {S::UnsupportedDomain};
        }
    }
    if (!pair.second || pair.second->status != Status::Ok) {
        return {S::IncompletePair, pair.second ? code(frameStatus(*pair.second)) : u"missing_frame"_s};
    }
    if (!sameSession) {
        return {S::IncompletePair, u"session_changed"_s};
    }
    if (!consecutive) {
        return {S::IncompletePair, u"sequence_gap"_s};
    }
    if (!haveFirst || !haveSecond) {
        return {S::IncompletePair, u"missing_sample"_s};
    }
    if (first->joulesPerCount != second->joulesPerCount) {
        return {S::IncompletePair, u"scale_changed"_s};
    }
    if (second->monotonicNs > first->monotonicNs) {
        const auto delta = second->monotonicNs - first->monotonicNs;
        const auto elapsed = std::chrono::nanoseconds{static_cast<qint64>(delta)};
        if (const auto watts = perfWatts(first->counter, second->counter, first->joulesPerCount, elapsed)) {
            return {S::Read, {}, delta, *watts};
        }
    }
    return {S::IncompletePair, u"invalid_interval_or_counters"_s};
}
}

DiagnosticCpuEnergy addDiagnosticCpuEnergy(const QByteArray& baseline, const rapl::ipc::SnapshotPair& pair,
                                             const QDateTime& capturedAt)
{
    auto report = QJsonDocument::fromJson(baseline).object();
    QMap<int, QString> packages;
    QMap<Domain, DomainSamples> domains;
    for (const auto& entry : report.value(u"devices"_s).toArray()) {
        const auto device = entry.toObject();
        const auto package = device.value(u"package"_s).toInt(-1);
        if (device.value(u"kind"_s) == u"cpu_package"_s && package >= 0) {
            packages.insert(package, device.value(u"id"_s).toString());
            domains.insert({Scope::Package, package}, {});
        }
    }
    for (const auto& entry : report.value(u"channels"_s).toArray()) {
        const auto channel = entry.toObject();
        if (channel.value(u"family"_s) != u"rapl_perf"_s || channel.value(u"scope"_s) != u"core"_s) {
            continue;
        }
        const auto id = channel.value(u"device_id"_s).toString();
        const auto package = packages.key(id, -1);
        const auto die = channel.value(u"die"_s).toInt(-1);
        const auto core = channel.value(u"core"_s).toInt(-1);
        if (package >= 0 && die >= 0 && core >= 0) {
            domains.insert({Scope::Core, package, die, core}, {});
        }
    }
    for (const auto& record : pair.first.records) {
        domains[record.domain].first = &record;
    }
    QJsonArray frames{frameJson(pair.first)};
    if (pair.second) {
        frames.append(frameJson(*pair.second));
        for (const auto& record : pair.second->records) {
            domains[record.domain].second = &record;
        }
    }
    const bool sameSession = pair.second && !pair.first.session.isNull() && pair.first.session == pair.second->session;
    const bool consecutive = sameSession && pair.second->sequence > pair.first.sequence
        && pair.second->sequence - pair.first.sequence == 1;
    qsizetype read = 0;
    std::optional<S> overall;
    QJsonArray results;
    for (auto it = domains.cbegin(); it != domains.cend(); ++it) {
        const auto& domain = it.key();
        auto result = evaluate(pair, it.value(), sameSession, consecutive);
        overall = !overall || overall == result.status ? result.status : S::Partial;
        QJsonObject id{{u"scope"_s, domain.scope == Scope::Core ? u"core"_s : u"package"_s},
                       {u"package"_s, domain.package}};
        if (domain.scope == Scope::Core) {
            id.insert(u"die"_s, domain.die);
            id.insert(u"core"_s, domain.core);
        }
        QJsonArray samples;
        if (it->first) {
            samples.append(sampleJson(*it->first, 1));
        }
        if (it->second) {
            samples.append(sampleJson(*it->second, 2));
        }
        QJsonObject item{{u"domain"_s, id}, {u"source"_s, source},
                         {u"status"_s, code(result.status)}, {u"samples"_s, samples}};
        if (packages.contains(domain.package)) {
            item.insert(u"device_id"_s, packages.value(domain.package));
        }
        if (result.status == S::Read) {
            ++read;
            item.insert(u"interval_ns"_s, diagnostics::unsignedValue(result.interval));
            item.insert(u"average_watts"_s, result.watts);
        }
        if (!result.reason.isEmpty()) {
            item.insert(u"reason"_s, result.reason);
        }
        results.append(item);
    }
    const auto status = pair.second && pair.second->status != Status::Ok ? frameStatus(*pair.second)
        : overall.value_or(pair.first.status != Status::Ok ? frameStatus(pair.first)
            : pair.second ? S::UnsupportedDomain : S::IncompletePair);
    report.insert(u"cpu_energy_ipc"_s, QJsonObject{
        {u"source"_s, source}, {u"protocol_version"_s, 1},
        {u"captured_at"_s, capturedAt.toUTC().toString(Qt::ISODateWithMs)},
        {u"status"_s, code(status)}, {u"read_domains"_s, read}, {u"frames"_s, frames},
        {u"same_session"_s, sameSession}, {u"consecutive_frames"_s, consecutive}, {u"domains"_s, results}});
    return {QJsonDocument(report).toJson(), status, read, results.size(), !pair.first.session.isNull()};
}

std::optional<DiagnosticCpuEnergy> collectDiagnosticCpuEnergy(const QByteArray& baseline,
                                                              const std::function<bool()>& cancelled)
{
    const auto pair = rapl::ipc::pollConfiguredPair(cancelled);
    if (!pair || cancelled()) {
        return std::nullopt;
    }
    return addDiagnosticCpuEnergy(baseline, *pair, QDateTime::currentDateTimeUtc());
}
}
