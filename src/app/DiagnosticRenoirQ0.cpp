#include "app/DiagnosticRenoirQ0.h"
#include "app/DiagnosticInventory.h"
#include "app/DiagnosticTelemetry.h"
#include "sensors/AmdGpuMetrics.h"
#include "sensors/HardwareProfileRegistry.h"
#include "sensors/RenoirQ0Snapshot.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QUuid>
#include <algorithm>
#include <array>

namespace lhm::diagnostics {
namespace {
using namespace Qt::StringLiterals;
using namespace telemetry;

constexpr QStringView simplePhases[]{u"idle", u"cpu_load", u"recovery"};
constexpr QStringView steppedPhases[]{u"idle", u"cpu_1", u"cpu_2", u"cpu_4", u"cpu_8", u"cpu_16",
                                     u"cpu_recovery", u"igpu", u"igpu_recovery"};
constexpr QStringView fields[]{u"vdd_tdc", u"soc_tdc", u"vdd_edc", u"soc_edc"};
constexpr QStringView counts[]{u"fresh", u"cache", u"transfer_error", u"sysfs_error", u"unmatched"};
constexpr QStringView traceMarker = u": amdgpu_renoir_q0_metrics: ";
constexpr QStringView kernelReleases[]{u"7.0.14-lhm-q0", u"7.0.14-lhm-q0-live", u"7.0.14-lhm-q0-tdc"};

struct Control {
    QStringView name;
    amdGpuMetrics::Field field;
};
using enum amdGpuMetrics::Field;
constexpr Control controls[]{
    {u"gfx_temp", TemperatureGfx}, {u"soc_temp", TemperatureSoc}, {u"socket_power", AverageSocketPower},
    {u"cpu_power", AverageCpuPower}, {u"soc_power", AverageSocPower}, {u"uclk", CurrentUclk}, {u"fclk", CurrentFclk},
};

QByteArray readFile(const QDir& directory, const QString& name, qint64 limit)
{
    const auto path = directory.filePath(name);
    const QFileInfo info(path);
    if (!info.isFile() || info.isSymLink() || info.size() > limit)
        return {};
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    const auto bytes = file.read(limit + 1);
    return bytes.size() <= limit && file.error() == QFileDevice::NoError ? bytes : QByteArray{};
}

QJsonDocument jsonFile(const QDir& directory, const QString& name)
{
    return QJsonDocument::fromJson(readFile(directory, name, 1024 * 1024));
}

QString hex(quint32 value, int width)
{
    return u"0x%1"_s.arg(value, width, 16, u'0');
}

bool matchesCapture(const QJsonObject& identity)
{
    const auto& target = renoirQ0Profile();
    const auto& gpu = *target.assembly.gpu;
    const auto& board = target.assembly.applicability.firmware;
    const auto profile = identity.value(u"profile").toObject();
    const auto pci = u"/sys/bus/pci/devices/%1/"_s.arg(target.bdf);
    const auto release = identity.value(u"kernel").toString();
    const bool supportedRelease = std::ranges::find(kernelReleases, release) != std::end(kernelReleases)
        || (release == u"7.0.0-43-generic"
            && identity.value(u"module_build").toString() == u"ubuntu-7.0.0-43.43-amdgpu-renoir-tdc.1"
            && identity.value(u"module_build_id").toString() == u"2828312ff939e70b6570359ad84b5a19ad69ff36");
    return supportedRelease && identity.value(u"bdf").toString() == target.bdf
        && identity.value(u"cpu").toString().contains(u"AMD Ryzen 7 4800H")
        && !QUuid::fromString(identity.value(u"boot_id").toString()).isNull()
        && identity.value(u"reader_pid").toInt() > 0
        && profile.value(u"/sys/class/dmi/id/board_name").toString() == board.boardName
        && profile.value(u"/sys/class/dmi/id/bios_version").toString() == board.biosVersion
        && profile.value(pci + u"vendor"_s).toString() == hex(gpu.vendor, 4)
        && profile.value(pci + u"device"_s).toString() == hex(gpu.device, 4)
        && profile.value(pci + u"subsystem_vendor"_s).toString() == hex(*gpu.subsystemVendor, 4)
        && profile.value(pci + u"subsystem_device"_s).toString() == hex(*gpu.subsystemDevice, 4)
        && profile.value(pci + u"fw_version/smc_fw_version"_s).toString() == hex(target.smcVersion, 8);
}

struct Span {
    qint64 start;
    qint64 end;
};

Span span(const QJsonObject& row)
{
    return {row.value(u"start_ns").toInteger(-1), row.value(u"end_ns").toInteger(-1)};
}

struct Event {
    qint64 time;
    QHash<QString, QString> values;

    QString get(QStringView key) const { return values.value(key.toString()); }

    qint64 number(QStringView key) const
    {
        bool valid = false;
        const auto value = get(key).toLongLong(&valid);
        return valid ? value : -1;
    }
};

std::optional<QList<Event>> events(const QByteArray& trace, int pid, QStringView kernelRelease)
{
    static const QRegularExpression tracePid(u"-(\\d+)\\s+\\["_s);
    const auto& target = renoirQ0Profile();
    const auto lines = QString::fromUtf8(trace).split(u'\n');
    QList<Event> result;
    for (const auto& line : lines) {
        const auto marker = line.indexOf(traceMarker);
        if (marker < 0)
            continue;
        if (tracePid.matchView(QStringView(line).first(marker)).captured(1).toInt() != pid)
            return std::nullopt;
        Event event{};
        const auto tokens = QStringView(line).sliced(marker + traceMarker.size()).split(u' ', Qt::SkipEmptyParts);
        for (const auto token : tokens) {
            const auto split = token.indexOf(u'=');
            if (split <= 0 || event.values.contains(token.first(split).toString()))
                return std::nullopt;
            event.values.insert(token.first(split).toString(), token.sliced(split + 1).toString());
        }
        event.time = event.number(u"mono_ns");
        if (event.time <= 0 || event.get(u"bdf") != target.bdf || event.get(u"build") != kernelRelease
            || event.get(u"smc") != hex(target.smcVersion, 8) || result.size() >= 256)
            return std::nullopt;
        result.append(std::move(event));
    }
    std::ranges::sort(result, {}, &Event::time);
    return result;
}

std::optional<qint64> lostEvents(const QJsonDocument& stats)
{
    static const QRegularExpression loss(u"^(?:overrun|commit overrun|dropped events):[ \\t]*(\\d+)$"_s,
                                         QRegularExpression::MultilineOption);
    const auto cpus = stats.object();
    if (cpus.isEmpty())
        return std::nullopt;
    qint64 total = 0;
    for (const auto& value : cpus) {
        qsizetype seen = 0;
        auto matches = loss.globalMatch(value.toString());
        while (matches.hasNext()) {
            bool ok = false;
            const auto count = matches.next().captured(1).toUInt(&ok);
            if (!ok)
                return std::nullopt;
            total += count;
            ++seen;
        }
        if (seen != 3)
            return std::nullopt;
    }
    return total;
}

QJsonObject rawWords(const Event& event)
{
    QJsonObject raw;
    for (const auto field : fields) {
        const auto pair = event.get(field).split(u'/');
        if (pair.size() != 2)
            return {};
        bool valid = false;
        const auto dec = pair.first().toUShort(&valid, 10);
        if (!valid || pair.last() != hex(dec, 4))
            return {};
        raw.insert(field.toString(), dec);
    }
    return raw;
}

bool matchesClock(const amdGpuMetrics::Frame& frame, const Event& event)
{
    const auto stamp = event.number(u"gpu_ns");
    return stamp > 0 && frame.raw(SystemClockCounter) == static_cast<quint64>(stamp);
}

bool matchesControls(const amdGpuMetrics::Frame& frame, const Event& event)
{
    return std::ranges::all_of(controls, [&](const auto& control) {
        const auto word = event.number(control.name);
        return word >= 0 && frame.raw(control.field) == static_cast<quint64>(word);
    });
}

QJsonObject statistics(QList<int> values)
{
    if (values.isEmpty())
        return {};
    std::ranges::sort(values);
    const auto middle = values.size() / 2;
    const double median = (values[middle] + values[(values.size() - 1) / 2]) / 2.0;
    return {{u"min"_s, values.first()}, {u"median"_s, median}, {u"max"_s, values.last()}};
}


}

bool matchesRenoirQ0Report(const QJsonObject& report)
{
    return report.value(u"schema_version").toInt() == 1
        && report.value(u"telemetry_profiles").toObject().value(u"hardware_registry").toObject()
            .value(u"assembly_profile").toString() == renoirQ0Profile().assembly.id;
}

QJsonObject renoirQ0FrameIdentity(const RenoirQ0Snapshot& frame)
{
    return {{u"generation"_s, unsignedValue(frame.generation)}, {u"sequence"_s, unsignedValue(frame.sequence)},
            {u"monotonic_ns"_s, unsignedValue(frame.monotonicNs)},
            {u"system_clock_counter"_s, unsignedValue(frame.gpuMetricsBoottimeNs)}};
}

static QString snapshotReason(RenoirQ0State state)
{
    using enum RenoirQ0State;
    switch (state) {
    case EndpointAbsent: return u"live_endpoint_absent"_s;
    case NoSnapshot: return u"no_snapshot"_s;
    case AccessDenied: return u"access_denied"_s;
    case ReadError: return u"read_error"_s;
    case IdentityChanged: return u"identity_changed"_s;
    case UnsupportedAbi: return u"unsupported_abi"_s;
    case Invalid: return u"invalid_frame"_s;
    case Stale: return u"stale"_s;
    case ProjectionMismatch: return u"gpu_metrics_mismatch"_s;
    case SessionChanged: return u"session_changed"_s;
    case WaitingForFresh: return u"waiting_for_fresh"_s;
    case Duplicate: return u"duplicate"_s;
    case Fresh: return u"fresh"_s;
    }
    Q_UNREACHABLE();
}

QJsonObject renoirStapmDiagnostic(const RenoirQ0Observation& observation, RenoirQ0State q0State)
{
    using enum RenoirQ0State;
    const bool q0Usable = q0State == Fresh || q0State == Duplicate;
    const auto& stapm = observation.stapm;
    const auto state = q0Usable && stapm ? stapm->state : q0State;
    const bool matched = state == Fresh || state == Duplicate;
    const auto watts = matched && stapm && stapm->words ? stapm->words->currentWatts() : std::nullopt;
    auto reason = snapshotReason(state);
    if (q0Usable && !stapm)
        reason = u"not_observed"_s;
    if (stapm && state == ProjectionMismatch && q0Usable)
        reason = u"tdc_frame_mismatch"_s;
    if (matched && stapm && stapm->words && !watts)
        reason = stapm->words->currentLimit == 0 ? u"zero_unqualified"_s : u"ffff_unqualified"_s;
    QJsonObject record{{u"endpoint"_s, renoirStapmSnapshotAttribute.toString()},
        {u"status"_s, watts ? u"available"_s : u"unavailable"_s}, {u"reason"_s, reason},
        {u"unit"_s, u"W"_s}, {u"value_w"_s, watts ? QJsonValue(*watts) : QJsonValue(QJsonValue::Null)}};
    if (stapm && stapm->words && observation.snapshot) {
        auto frame = renoirQ0FrameIdentity(*observation.snapshot);
        frame.insert(u"abi_version"_s, static_cast<qint64>(stapm->words->abiVersion));
        frame.insert(u"raw"_s, QJsonObject{{u"StapmCurrentLimit"_s, stapm->words->currentLimit},
            {u"StapmOriginalLimit"_s, stapm->words->originalLimit}});
        record.insert(u"frame"_s, frame);
    }
    return record;
}

QJsonObject renoirQ0Diagnostic(const QJsonObject& report, const RenoirQ0Observation* observation,
                              bool experimentalEnabled, quint64 capturedMonotonicNs)
{
    if (!observation && !matchesRenoirQ0Report(report))
        return {};
    using enum RenoirQ0State;
    auto state = observation ? observation->state : EndpointAbsent;
    const auto* frame = observation && observation->snapshot ? &*observation->snapshot : nullptr;
    constexpr auto maxAge = std::chrono::duration_cast<std::chrono::nanoseconds>(renoirQ0MaxAge).count();
    if ((state == Fresh || state == Duplicate) && frame && capturedMonotonicNs >= frame->monotonicNs
        && capturedMonotonicNs - frame->monotonicNs >= static_cast<quint64>(maxAge)) {
        state = Stale;
    }
    const bool confirmed = state == Fresh || state == Duplicate;
    const auto statusReason = observation ? snapshotReason(state)
        : experimentalEnabled ? u"not_observed"_s : u"experimental_disabled"_s;
    QJsonObject result{{u"schema_version"_s, 1}, {u"status"_s, confirmed ? u"available"_s : u"unavailable"_s},
        {u"reason"_s, statusReason}, {u"mappings"_s, renoirQ0MappingJson(confirmed)},
        {u"edc"_s, QJsonObject{{u"status"_s, u"unavailable"_s}, {u"reason"_s, u"requires_q0_trace_capture"_s},
            {u"fields"_s, QJsonArray{u"vdd_edc"_s, u"soc_edc"_s}}}}};
    if (observation) {
        const auto& profile = renoirQ0Profile();
        result.insert(u"provenance"_s, u"live_amdgpu_renoir_q0"_s);
        result.insert(u"hardware_profile"_s, profile.assembly.id.toString());
        result.insert(u"pci_bdf"_s, profile.bdf.toString());
        result.insert(u"endpoint"_s, renoirTdcSnapshotAttribute.toString());
        result.insert(u"stapm"_s, renoirStapmDiagnostic(*observation, state));
        result.insert(u"table_id"_s, 7);
        result.insert(u"captured_monotonic_ns"_s, unsignedValue(capturedMonotonicNs));
    }
    if (frame) {
        result.insert(u"abi_version"_s, static_cast<qint64>(frame->abiVersion));
        result.insert(u"smc_version"_s, hex(frame->smcVersion, 8));
        auto snapshot = renoirQ0FrameIdentity(*frame);
        snapshot.insert(u"raw"_s, QJsonObject{
            {u"vdd_tdc"_s, frame->vddTdc}, {u"soc_tdc"_s, frame->socTdc}});
        result.insert(u"frame"_s, snapshot);
    }
    if (confirmed && observation->firstInGeneration)
        result.insert(u"first_frame_in_generation"_s, renoirQ0FrameIdentity(*observation->firstInGeneration));
    return result;
}

QJsonObject replayRenoirQ0(const QString& directory, QString& failure)
{
    const QDir dir(directory);
    const auto identity = jsonFile(dir, u"identity.json"_s).object();
    if (!matchesCapture(identity)) {
        failure = u"capture_identity_mismatch"_s;
        return {};
    }
    const auto phaseRows = jsonFile(dir, u"phases.json"_s).array();
    const auto reads = jsonFile(dir, u"reads.json"_s).array();
    const auto trace = readFile(dir, u"trace.txt"_s, 1024 * 1024);
    const auto replies = events(trace, identity.value(u"reader_pid").toInt(), identity.value(u"kernel").toString());
    const auto lost = lostEvents(jsonFile(dir, u"trace-stats.json"_s));
    const QFileInfo binaries(dir.filePath(u"gpu_metrics"_s));
    const std::span<const QStringView> phases = phaseRows.size() == std::ssize(simplePhases)
        ? std::span<const QStringView>(simplePhases) : std::span<const QStringView>(steppedPhases);
    failure = u"invalid_capture"_s;
    if (phaseRows.size() != std::ssize(phases) || reads.isEmpty() || reads.size() > 256
        || trace.isEmpty() || !lost || !replies || !binaries.isDir() || binaries.isSymLink())
        return {};

    QJsonArray frames;
    QJsonArray summaries;
    qsizetype readIndex = 0;
    qsizetype replyIndex = 0;
    qint64 sequence = 0;
    qint64 timestamp = 0;
    qint64 afterPhase = 0;
    bool complete = *lost == 0;
    for (qsizetype i = 0; i < phaseRows.size(); ++i) {
        const auto phase = phaseRows.at(i).toObject();
        const auto bounds = span(phase);
        const auto name = phases[static_cast<std::size_t>(i)].toString();
        if (phase.value(u"phase").toString() != name || bounds.start < afterPhase || bounds.end <= bounds.start)
            return {};
        afterPhase = bounds.end;
        qint64 afterRead = bounds.start;
        std::array<int, std::size(counts)> tallies{};
        std::array<QList<int>, 2> tdc;
        while (readIndex < reads.size()) {
            const auto row = reads.at(readIndex).toObject();
            if (row.value(u"phase").toString() != name)
                break;
            const auto time = span(row);
            if (row.value(u"index").toInteger(-1) != readIndex || time.start < afterRead
                || time.end < time.start || time.end > bounds.end)
                return {};
            afterRead = time.end;
            const Event* event = nullptr;
            if (replyIndex < replies->size() && replies->at(replyIndex).time <= time.end) {
                event = &replies->at(replyIndex++);
                if (event->time < time.start || (replyIndex < replies->size() && replies->at(replyIndex).time <= time.end))
                    return {};
            }
            if (row.contains(u"error")) {
                const auto error = row.value(u"error").toInt();
                if (error <= 0 || (event && (event->get(u"status") != u"error" || event->number(u"error") != -error
                                           || event->number(u"bytes") != 0 || event->number(u"gpu_ns") != 0)))
                    return {};
                ++tallies[event ? 2 : 3];
            } else {
                const auto path = u"gpu_metrics/%1.bin"_s.arg(readIndex, 3, 10, u'0');
                const auto bytes = readFile(dir, path, 4096);
                const auto digest = QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
                if (bytes.isEmpty() || row.value(u"path").toString() != path || row.value(u"bytes").toInteger(-1) != bytes.size()
                    || row.value(u"sha256").toString() != digest)
                    return {};
                const auto frame = amdGpuMetrics::decode(bytes);
                if (!event || bytes.size() != 128 || frame.status != amdGpuMetrics::Status::Valid
                    || !matchesClock(frame, *event) || event->number(u"error") != 0) {
                    ++tallies[4];
                } else if (event->get(u"status") == u"cache" && event->number(u"bytes") == 0) {
                    ++tallies[1];
                } else if (event->get(u"status") == u"fresh" && event->number(u"bytes") == 148
                           && matchesControls(frame, *event) && event->number(u"seq") > sequence
                           && event->number(u"gpu_ns") > timestamp) {
                    const auto raw = rawWords(*event);
                    if (raw.isEmpty())
                        return {};
                    sequence = event->number(u"seq");
                    timestamp = event->number(u"gpu_ns");
                    ++tallies[0];
                    tdc[0].append(raw.value(u"vdd_tdc").toInt());
                    tdc[1].append(raw.value(u"soc_tdc").toInt());
                    frames.append(QJsonObject{
                        {u"index"_s, readIndex}, {u"phase"_s, name}, {u"sequence"_s, QString::number(sequence)},
                        {u"monotonic_ns"_s, QString::number(event->time)}, {u"system_clock_counter"_s, QString::number(timestamp)},
                        {u"raw_ma"_s, raw}, {u"gpu_metrics_sha256"_s, digest}});
                } else {
                    ++tallies[4];
                }
            }
            ++readIndex;
        }
        QJsonObject counters;
        for (std::size_t j = 0; j < std::size(counts); ++j)
            counters.insert(counts[j].toString(), tallies[j]);
        complete &= tallies[0] > 0 && tallies[4] == 0;
        summaries.append(QJsonObject{{u"phase"_s, name}, {u"counts"_s, counters},
             {u"tdc_ma"_s, QJsonObject{{u"vdd_tdc"_s, statistics(tdc[0])}, {u"soc_tdc"_s, statistics(tdc[1])}}}});
    }
    if (readIndex != reads.size() || replyIndex != replies->size())
        return {};

    failure.clear();
    return {{u"schema_version"_s, 1}, {u"origin"_s, u"archived_amdgpu_renoir_q0"_s},
            {u"source"_s, u"amdgpu_renoir_q0_metrics"_s}, {u"table_id"_s, 7}, {u"payload_bytes"_s, 148},
            {u"status"_s, complete ? u"replayed"_s : u"partial"_s},
            {u"hardware_profile"_s, renoirQ0Profile().assembly.id.toString()},
            {u"kernel"_s, identity.value(u"kernel")}, {u"build"_s, identity.value(u"build")},
            {u"module_build_id"_s, identity.value(u"module_build_id")},
            {u"pci_bdf"_s, identity.value(u"bdf")}, {u"smc_version"_s, hex(renoirQ0Profile().smcVersion, 8)},
            {u"boot_id"_s, identity.value(u"boot_id")}, {u"lost_events"_s, *lost},
            {u"trace_sha256"_s, QString::fromLatin1(QCryptographicHash::hash(trace, QCryptographicHash::Sha256).toHex())},
            {u"mappings"_s, renoirQ0MappingJson()}, {u"phases"_s, summaries}, {u"frames"_s, frames}};
}
}
