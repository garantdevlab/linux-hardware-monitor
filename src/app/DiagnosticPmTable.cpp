#include "app/DiagnosticPmTable.h"

#include "app/DiagnosticPmDecoded.h"

#include <QCryptographicHash>
#include <QJsonArray>

namespace lhm::diagnostics {
namespace {
using namespace Qt::StringLiterals;
const QJsonValue nullValue(QJsonValue::Null);

QJsonObject rsmuProfile(const QJsonObject& report)
{
    const auto entries = report.value(u"telemetry_profiles").toObject().value(u"entries").toArray();
    for (const auto& entry : entries) {
        const auto profile = entry.toObject();
        if (profile.value(u"transport") == u"rsmu_frame"_s)
            return profile;
    }
    return {};
}

QJsonValue textOrNull(const QString& value)
{
    return value.isEmpty() ? nullValue : QJsonValue(value);
}

QJsonValue numberOrNull(std::optional<qsizetype> value)
{
    return value ? QJsonValue(static_cast<qint64>(*value)) : nullValue;
}

QJsonValue idOrNull(std::optional<quint32> id)
{
    return id ? QJsonValue(u"0x%1"_s.arg(*id, 8, 16, u'0')) : nullValue;
}

QString statusCode(smu::pm::Status status)
{
    using enum smu::pm::Status;
    switch (status) {
    case Matched: return u"matched"_s;
    case UnknownFormat: return u"unknown_format"_s;
    case AmbiguousFormat: return u"ambiguous_format"_s;
    case SizeMismatch: return u"size_mismatch"_s;
    case InvalidCatalog: return u"invalid_catalog"_s;
    }
    Q_UNREACHABLE();
}

QJsonObject formatResult(const smu::PmFrame& frame)
{
    const auto status = frame.formatStatus;
    const auto* format = status == smu::pm::Status::Matched || status == smu::pm::Status::SizeMismatch
        ? smu::pm::builtinCatalog().resolve(smu::pm::vermeerKey).format : nullptr;
    return {{u"status"_s, status ? statusCode(*status) : u"not_evaluated"_s},
        {u"decoder_status"_s, frame.table ? u"decoded"_s
            : status == smu::pm::Status::Matched ? u"rejected"_s : u"not_run"_s},
        {u"format_revision"_s, format ? QJsonValue(static_cast<qint64>(format->formatRevision)) : nullValue},
        {u"layout_abi"_s, format ? QJsonValue(u"vermeer_pm_bytes"_s) : nullValue},
        {u"exact_bytes"_s, format ? numberOrNull(format->exactBytes) : nullValue}};
}

QJsonObject publicationData(const smu::PmFrame& frame)
{
    const auto& publication = *frame.publication;
    const auto& identity = *frame.observation;
    return {{u"publication_abi"_s, identity.abi == telemetry::Abi::RsmuFrameV2 ? 2 : 1},
        {u"boot_id"_s, publication.bootId}, {u"session_id"_s, identity.sessionId},
        {u"suspend_count"_s, publication.suspendCount}, {u"sequence"_s, QString::number(publication.sequence)},
        {u"monotonic_ns"_s, QString::number(publication.monotonicNs)},
        {u"request_monotonic_ns"_s, publication.requestNs ? QJsonValue(QString::number(*publication.requestNs)) : nullValue},
        {u"payload_bytes"_s, numberOrNull(identity.payloadBytes)}, {u"read_bound_bytes"_s, numberOrNull(frame.readBoundBytes)},
        {u"read_bound_origin"_s, frame.readBoundBytes ? QJsonValue(u"application_capture_limit"_s) : nullValue}};
}

QJsonObject pmIdentity(const QJsonObject& profile, const std::optional<telemetry::RsmuFrameObservation>& observed)
{
    const auto expected = profile.value(u"qualified_definition").toObject().value(u"pm_id").toString();
    const auto actual = observed ? observed->observedPmId : std::nullopt;
    const auto legacy = observed ? observed->legacyTableId : std::nullopt;
    return {{u"expected_pm_id"_s, textOrNull(expected)},
        {u"expected_origin"_s, expected.isEmpty() ? nullValue : QJsonValue(u"qualified_profile"_s)},
        {u"observed_pm_id"_s, idOrNull(actual)},
        {u"observed_origin"_s, actual ? QJsonValue(u"firmware_rsmu_0x08_arg0"_s) : nullValue},
        {u"legacy_table_id"_s, idOrNull(legacy)},
        {u"legacy_origin"_s, legacy ? QJsonValue(u"legacy_service_table_id"_s) : nullValue}};
}

qint64 monotonicValue(const QJsonValue& value)
{
    if (value.isObject()) {
        bool valid = false;
        const auto parsed = value.toObject().value(u"uint64").toString().toLongLong(&valid);
        return valid ? parsed : -1;
    }
    return value.toInteger(-1);
}

QString phaseFor(qint64 sampled, const QJsonArray& phases)
{
    if (phases.isEmpty() || sampled < monotonicValue(phases.first().toObject().value(u"start_monotonic_ns")))
        return u"current"_s;
    for (const auto& entry : phases) {
        const auto phase = entry.toObject();
        const auto validation = phase.value(u"load_validation").toObject();
        const auto id = phase.value(u"id").toString();
        if (sampled >= monotonicValue(phase.value(u"start_monotonic_ns"))
            && sampled <= monotonicValue(phase.value(u"end_monotonic_ns"))
            && (id != u"igpu_load" || validation.value(u"status") != u"not_applicable"_s))
            return id;
    }
    return u"between_phases"_s;
}

qsizetype radeonSamples(const QJsonObject& telemetry)
{
    qsizetype count = 0;
    for (const auto& sample : telemetry.value(u"samples").toArray()) {
        if (sample.toObject().value(u"gpu_metrics").toObject().value(u"raw_base64").isString())
            ++count;
    }
    return count;
}

QJsonObject radeonCompanion(const QJsonObject& report, const QJsonArray& phases)
{
    const auto amd = report.value(u"amd_telemetry").toObject();
    const auto current = amd.value(u"phases").toObject().value(u"current").toObject();
    const auto gpu = amd.value(u"gpu").toObject();
    QJsonObject counts{{u"current"_s, radeonSamples(current)}};
    for (const auto& item : phases) {
        const auto phase = item.toObject();
        counts.insert(phase.value(u"id").toString(), radeonSamples(phase.value(u"telemetry").toObject()));
    }
    return {{u"source"_s, u"amdgpu_gpu_metrics"_s}, {u"pci_bdf"_s, textOrNull(gpu.value(u"pci_bdf").toString())},
        {u"status"_s, textOrNull(gpu.value(u"status").toString())}, {u"reason"_s, textOrNull(gpu.value(u"reason").toString())},
        {u"raw_samples_by_phase"_s, counts},
        {u"current_location"_s, u"amd_telemetry.phases.current.samples[].gpu_metrics"_s},
        {u"load_location"_s, u"diagnostic_run.stages[load_phases].phases[].telemetry.samples[].gpu_metrics"_s}};
}
}

bool hasQualifiedPmPublication(const QJsonObject& report)
{
    return !report.value(u"telemetry_profiles").toObject().contains(u"renoir_pm_version_query")
        && rsmuProfile(report).value(u"transport_status") == u"qualified"_s;
}

void PmTableCapture::observe(std::optional<smu::PmFrame> frame, PmCapturePhase phase)
{
    if (!frame) {
        ++m_duplicates;
        return;
    }
    if (frame->observation && frame->publication) {
        if (m_identity && m_identity->sessionId != frame->observation->sessionId) {
            ++m_sessionChanges;
            m_previousSessionDrops += m_frames.size();
            m_frames.clear();
            m_totalBytes = 0;
            m_phaseCounts = {};
        }
        m_identity = frame->observation;
        m_lastPublication = publicationData(*frame);
        m_lastFormat = formatResult(*frame);
    }
    if (frame->rawPayload.isEmpty()) {
        m_readStatus = frame->status == SensorStatus::Error ? u"error"_s : u"unavailable"_s;
        if (m_firstFailure.isEmpty())
            m_firstFailure = frame->failure ? QString::fromLatin1(frame->failure) : u"no_payload"_s;
        return;
    }

    m_readStatus = u"read"_s;
    auto& phaseCount = m_phaseCounts[static_cast<std::size_t>(phase)];
    const auto size = frame->rawPayload.size();
    if (m_frames.size() >= MaximumFrames || phaseCount >= MaximumFramesPerPhase || size > MaximumTotalBytes - m_totalBytes) {
        ++m_limitDrops;
        return;
    }
    ++phaseCount;
    m_totalBytes += size;
    m_frames.append(std::move(*frame));
}

QJsonObject PmTableCapture::report(const QJsonObject& baseline, const QJsonObject& loadPhases, bool attempted) const
{
    const auto profile = rsmuProfile(baseline);
    const auto profiles = baseline.value(u"telemetry_profiles").toObject();
    const auto renoir = profiles.value(u"renoir_pm_version_query").toObject();
    const auto research = profiles.value(u"hardware_registry").toObject().value(u"renoir_pm_table").toObject();
    const auto windows = loadPhases.value(u"phases").toArray();
    const bool noSafeRoute = !renoir.isEmpty();
    const bool qualified = hasQualifiedPmPublication(baseline);
    attempted &= qualified;
    QString firstFailure = m_firstFailure;
    if (noSafeRoute)
        firstFailure = u"NO_SAFE_ROUTE"_s;
    else if (!qualified && !profile.isEmpty())
        firstFailure = profile.value(u"transport_status").toString();
    else if (attempted && m_frames.isEmpty() && firstFailure.isEmpty())
        firstFailure = u"no_fresh_frame"_s;

    QJsonArray frames;
    QJsonObject counts;
    qsizetype retainedBytes = 0;
    auto limitDrops = m_limitDrops;
    for (const auto& frame : m_frames) {
        auto entry = publicationData(frame);
        const auto phase = phaseFor(frame.publication->monotonicNs, windows);
        const auto inPhase = counts.value(phase).toInt();
        if (inPhase >= MaximumFramesPerPhase) {
            ++limitDrops;
            continue;
        }
        counts.insert(phase, inPhase + 1);
        retainedBytes += frame.rawPayload.size();
        QJsonArray cores;
        for (const auto core : frame.mapping)
            cores.append(core ? QJsonValue(*core) : nullValue);
        entry.insert(u"phase"_s, phase);
        entry.insert(u"core_mapping"_s, cores);
        entry.insert(u"format"_s, formatResult(frame));
        entry.insert(u"raw_base64"_s, QString::fromLatin1(frame.rawPayload.toBase64()));
        entry.insert(u"sha256"_s, QString::fromLatin1(QCryptographicHash::hash(frame.rawPayload, QCryptographicHash::Sha256).toHex()));
        const auto* format = frame.table ? smu::pm::builtinCatalog().resolve(smu::pm::vermeerKey).format : nullptr;
        entry.insert(u"decoded"_s, format ? QJsonValue(serializePmDecoded(*frame.table, *format)) : nullValue);
        frames.append(entry);
    }
    const auto captureStatus = !attempted
        ? (noSafeRoute || (!profile.isEmpty() && !qualified) ? u"unavailable"_s : u"not_applicable"_s)
        : frames.isEmpty() ? u"unavailable"_s
        : (limitDrops > 0 || m_sessionChanges > 0 || !firstFailure.isEmpty()) ? u"partial"_s : u"complete"_s;
    const auto captureReason = !firstFailure.isEmpty() ? firstFailure : m_sessionChanges > 0
        ? u"session_changed"_s : limitDrops > 0 ? u"capture_limit_reached"_s : QString{};
    const auto registry = profiles.value(u"hardware_registry").toObject();
    const auto platform = profile.value(u"platform").toObject();
    QJsonObject identity = pmIdentity(profile, m_identity);
    if (noSafeRoute)
        identity.insert(u"offline_candidate_pm_id"_s, textOrNull(research.value(u"profile_candidate_pm_id").toString()));
    const auto amd = baseline.value(u"amd_telemetry").toObject();
    const auto current = amd.value(u"phases").toObject().value(u"current").toObject();

    QJsonObject result{{u"schema_version"_s, 1},
        {u"hardware"_s, QJsonObject{{u"cpu"_s, platform}, {u"board"_s, baseline.value(u"platform")},
            {u"smc_firmware"_s, current.value(u"smc_firmware")},
            {u"assembly_profile"_s, textOrNull(registry.value(u"assembly_profile").toString())}}},
        {u"software"_s, QJsonObject{{u"application_version"_s, baseline.value(u"application_version")},
            {u"kernel"_s, baseline.value(u"kernel")}, {u"os"_s, baseline.value(u"os")},
            {u"radeon_driver"_s, amd.value(u"gpu").toObject().value(u"driver")},
            {u"service_publication_abi"_s, m_lastPublication.value(u"publication_abi")}}},
        {u"transport"_s, QJsonObject{{u"source"_s, qualified ? QJsonValue(u"rsmu_frame"_s) : nullValue},
            {u"qualification"_s, noSafeRoute ? QJsonValue(u"no_safe_route"_s) : profile.value(u"transport_status")},
            {u"attempt"_s, attempted ? u"read_publication"_s : u"not_run"_s},
            {u"read_status"_s, attempted ? m_readStatus : u"not_run"_s},
            {u"first_failure"_s, textOrNull(firstFailure)},
            {u"qualification_reason"_s, noSafeRoute ? renoir.value(u"reason") : nullValue}}},
        {u"pm_id"_s, identity},
        {u"last_publication"_s, m_lastPublication.isEmpty() ? nullValue : QJsonValue(m_lastPublication)},
        {u"format"_s, m_lastFormat.isEmpty() ? QJsonObject{{u"status"_s, u"not_evaluated"_s}} : m_lastFormat},
        {u"capture"_s, QJsonObject{{u"status"_s, captureStatus}, {u"reason"_s, textOrNull(captureReason)},
            {u"limits"_s, QJsonObject{{u"max_payload_bytes"_s, smu::PmFrameReader::MaximumPayloadBytes},
                {u"max_total_payload_bytes"_s, MaximumTotalBytes}, {u"max_frames"_s, MaximumFrames},
                {u"max_frames_per_phase"_s, MaximumFramesPerPhase}}},
            {u"retained_payload_bytes"_s, retainedBytes}, {u"retained_frames"_s, frames.size()},
            {u"session_changes"_s, m_sessionChanges}, {u"previous_session_frames_discarded"_s, m_previousSessionDrops},
            {u"limit_drops"_s, limitDrops}, {u"duplicate_polls"_s, m_duplicates}, {u"frames_by_phase"_s, counts}}},
        {u"frames"_s, frames}};
    if (noSafeRoute) {
        auto transport = result.value(u"transport"_s).toObject();
        transport.insert(u"operation"_s, renoir.value(u"operation"_s));
        transport.insert(u"first_blocked_step"_s, renoir.value(u"first_blocked_step"_s));
        result.insert(u"transport"_s, transport);
        result.insert(u"related_gpu_metrics"_s, radeonCompanion(baseline, windows));
    }
    return result;
}
}
