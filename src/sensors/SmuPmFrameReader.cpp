#include "sensors/SmuPmFrameReader.h"

#include "core/ApplicationSettings.h"
#include "core/JsonValidation.h"
#include "sensors/SysfsInput.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <algorithm>
#include <ctime>
#include <limits>
#include <utility>

namespace lhm::smu {
namespace {
using namespace std::chrono;
using namespace std::chrono_literals;

constexpr auto legacyMaximumAge = 2500ms;
constexpr auto maximumDocumentBytes = 8192;
constexpr auto invalidFrame = QT_TRANSLATE_NOOP("SmuCoreTemperatureSource", "The SMU PM Table frame is invalid.");
constexpr auto unavailableFrame = QT_TRANSLATE_NOOP("SmuCoreTemperatureSource", "The SMU PM Table frame is unavailable.");
constexpr auto expiredFrame = QT_TRANSLATE_NOOP("SmuCoreTemperatureSource", "The SMU PM Table frame has expired.");

PmFrame failed(SensorStatus status, const char* reason)
{
    return {.status = status, .detail = status == SensorStatus::Error ? invalidFrame : unavailableFrame,
            .failure = reason};
}

std::optional<telemetry::Abi> publicationAbi(const QJsonObject& object)
{
    using enum telemetry::Abi;
    const auto version = object.value(u"abiVersion");
    if (version.isUndefined() && !object.contains(u"pmIdentity") && !object.contains(u"payloadBytes"))
        return RsmuFrameV1;
    if (version.toInt(-1) == 2 && !object.contains(u"tableId"))
        return RsmuFrameV2;
    return std::nullopt;
}

const char* readVersion2(const QJsonObject& object, QStringView status,
                         telemetry::RsmuFrameObservation& observation, QByteArray& payload)
{
    const auto identity = object.value(u"pmIdentity");
    if (!identity.isNull()) {
        const auto record = identity.toObject();
        const auto id = record.value(u"id").toInteger(-1);
        if (record.size() != 3 || record.value(u"sessionId").toString() != observation.sessionId
            || record.value(u"origin").toString() != u"firmware_rsmu_0x08_arg0"
            || id < 0 || id > std::numeric_limits<quint32>::max())
            return "invalid_pm_identity";
        observation.observedPmId = static_cast<quint32>(id);
    }

    const auto encoded = object.value(u"frame");
    const auto size = object.value(u"payloadBytes");
    if (status != u"ok") {
        if (!encoded.isUndefined() || !size.isNull())
            return "invalid_payload";
        return status == u"error" || !observation.observedPmId || observation.observedPmId == pm::vermeerKey.id
            ? nullptr : "invalid_pm_identity";
    }
    if (!observation.observedPmId)
        return "invalid_pm_identity";
    if (!encoded.isString())
        return "invalid_payload";
    const auto base64 = encoded.toString().toLatin1();
    auto decoded = QByteArray::fromBase64Encoding(base64, QByteArray::AbortOnBase64DecodingErrors);
    if (!decoded || decoded.decoded.isEmpty() || decoded.decoded.size() != size.toInteger(-1)
        || decoded.decoded.toBase64() != base64)
        return "invalid_payload";
    observation.payloadBytes = decoded.decoded.size();
    payload = std::move(decoded.decoded);
    return nullptr;
}

const char* formatFailure(pm::Status status)
{
    switch (status) {
    case pm::Status::Matched: return nullptr;
    case pm::Status::UnknownFormat: return "unknown_format";
    case pm::Status::AmbiguousFormat: return "ambiguous_format";
    case pm::Status::SizeMismatch: return "size_mismatch";
    case pm::Status::InvalidCatalog: return "invalid_catalog";
    }
    Q_UNREACHABLE();
}

} // namespace

std::optional<double> decodeFchBaseClock(const QJsonValue& value)
{
    const auto words = value.toArray();
    if (words.size() != 4) {
        return std::nullopt;
    }
    std::array<quint32, 4> registers{};
    for (std::size_t i = 0; i < registers.size(); ++i) {
        const auto word = words.at(static_cast<qsizetype>(i)).toInteger(-1);
        if (word < 0 || word > std::numeric_limits<quint32>::max()) {
            return std::nullopt;
        }
        registers[i] = static_cast<quint32>(word);
    }
    const auto [e80, eac, e10, e08] = registers;
    // The audited FCH decoder applies only in RefClk Mode 0.
    if ((eac & 0x00c00000U) != 0 || (e80 & 0x00020000U) == 0 || (e08 & 0x100U) != 0) {
        return std::nullopt;
    }
    const auto index = static_cast<int>((e10 >> 4) & 0x1ffU);
    // Equivalent to the 56-entry FCH divider table in HWiNFO.
    const int wholeMHz = index < 56 ? 100 + 8 * (index >> 3) + (index & 3) - (index & 4) : 151;
    return wholeMHz + ((e10 >> 25) & 0xfU) / 16.0 - 0.18 * (e08 & 1U);
}

namespace {
struct FrameTime {
    steady_clock::time_point monotonic;
    QDateTime utc;
};

std::optional<quint64> frameSequence(const QJsonValue& value)
{
    if (value.isString()) {
        const auto digits = value.toString().toLatin1();
        if (digits != digits.trimmed()) {
            return std::nullopt;
        }
        return sysfsInput::unsignedNumber<quint64>(digits);
    }
    const auto number = value.toInteger(-1);
    return number > 0 ? std::optional{static_cast<quint64>(number)} : std::nullopt;
}

std::optional<milliseconds> maximumFrameAge(const QJsonValue& value)
{
    if (value.isUndefined()) {
        return legacyMaximumAge;
    }
    const auto interval = milliseconds{value.toInt(-1)};
    const auto& supported = MonitoringSettings::mainIntervals;
    // Existing Vermeer services or archives may still publish at 500 ms.
    if (interval != 500ms && std::ranges::find(supported, interval) == supported.end()) {
        return std::nullopt;
    }
    return std::max(legacyMaximumAge, 2 * interval + 500ms);
}

std::optional<FrameTime> frameTime(qint64 timestamp, milliseconds maximumAge)
{
    timespec now{};
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        return std::nullopt;
    }
    const auto elapsed = seconds(now.tv_sec) + nanoseconds(now.tv_nsec) - nanoseconds(timestamp);
    if (elapsed < 0ns || elapsed > maximumAge) {
        return std::nullopt;
    }
    return FrameTime{steady_clock::now() - elapsed,
                     QDateTime::currentDateTimeUtc().addMSecs(-duration_cast<milliseconds>(elapsed).count())};
}

}

PmFrameReader::PmFrameReader(QString framePath, QString sysRoot, QString procRoot, const pm::Catalog& catalog)
    : m_framePath(std::move(framePath)), m_sysRoot(std::move(sysRoot)), m_procRoot(std::move(procRoot)), m_catalog(catalog)
{
}

std::optional<PmFrame> PmFrameReader::read(PayloadRetention retention)
{
    if (m_framePath.isEmpty()) {
        return failed(SensorStatus::Unavailable, "frame_path_unavailable");
    }
    const auto input = sysfsInput::readFile(m_framePath, maximumDocumentBytes);
    const auto suspend = sysfsInput::readFile(m_sysRoot + QStringLiteral("/power/suspend_stats/success"), 32);
    const auto suspendCount = sysfsInput::unsignedNumber<int>(suspend.data);
    if (!suspendCount) {
        return failed(SensorStatus::Unavailable, "suspend_count_unavailable");
    }
    // Keep the last confirmed topology until a fresh frame supplies its replacement.
    // The checks below still reject samples from before suspend.
    if (input.status != SensorStatus::Fresh) {
        if (input.errorNumber == EACCES || input.errorNumber == EPERM)
            return failed(input.status, "frame_access_denied");
        return failed(input.status, input.status == SensorStatus::Error ? "frame_read_error" : "frame_missing");
    }

    const auto document = QJsonDocument::fromJson(input.data);
    if (!document.isObject() || jsonValidation::hasDuplicateMembers(input.data))
        return failed(SensorStatus::Error, "invalid_publication");
    const auto object = document.object();
    const auto abi = publicationAbi(object);
    if (!abi)
        return failed(SensorStatus::Error, "unsupported_publication_abi");
    const bool version2 = *abi == telemetry::Abi::RsmuFrameV2;
    const auto session = object.value(u"sessionId").toString();
    const auto sequence = frameSequence(object.value(u"sequence"));
    const int capturedSuspendCount = object.value(u"suspendCount").toInt(-1);
    const auto timestamp = sysfsInput::unsignedNumber<qint64>(object.value(u"monotonicNs").toString().toLatin1());
    const auto maximumAge = maximumFrameAge(object.value(u"intervalMs"));
    const auto status = object.value(u"status").toString();
    const auto boot = object.value(u"bootId").toString();
    const bool terminal = status != u"ok";
    const bool earlyTerminal = sequence == 1 && (status == u"error" || (version2 && status == u"unavailable"));
    if (session.isEmpty() || !sequence || *sequence == 0 || capturedSuspendCount < 0
        || !timestamp || !maximumAge || (*timestamp == 0 && !earlyTerminal) || boot.isEmpty()
        || (status != u"ok" && status != u"error" && status != u"unavailable")) {
        return failed(SensorStatus::Error, "invalid_publication");
    }

    telemetry::RsmuFrameObservation observation{.abi = *abi, .sessionId = session};
    std::optional<qint64> requestNs;
    QByteArray payload;
    if (version2) {
        requestNs = sysfsInput::unsignedNumber<qint64>(object.value(u"requestNs").toString().toLatin1());
        if (!requestNs || *requestNs > *timestamp || (!terminal && *requestNs == 0) || !object.contains(u"intervalMs"))
            return failed(SensorStatus::Error, "invalid_publication");
        if (const auto* reason = readVersion2(object, status, observation, payload))
            return failed(SensorStatus::Error, reason);
    } else {
        if (object.value(u"tableId").toInteger(-1) != pm::vermeerKey.id)
            return failed(SensorStatus::Error, "invalid_pm_identity");
        observation.legacyTableId = pm::vermeerKey.id;
    }

    const auto localBoot = sysfsInput::readFile(m_procRoot + QStringLiteral("/sys/kernel/random/boot_id"), 64);
    if (capturedSuspendCount != *suspendCount)
        return failed(SensorStatus::Unavailable, "suspend_mismatch");
    if (localBoot.status != SensorStatus::Fresh)
        return failed(SensorStatus::Unavailable, "boot_id_unavailable");
    if (boot != QString::fromLatin1(localBoot.data.trimmed()))
        return failed(SensorStatus::Unavailable, "boot_mismatch");
    const auto time = terminal ? std::nullopt : frameTime(*timestamp, *maximumAge);
    if (!terminal && !time) {
        return PmFrame{.status = SensorStatus::Unavailable, .detail = expiredFrame, .failure = "frame_expired"};
    }

    if (m_cursor && session == m_cursor->session) {
        if (*suspendCount != m_cursor->suspendCount) {
            return failed(SensorStatus::Unavailable, "suspend_mismatch");
        }
        if (*abi != m_cursor->abi || observation.observedPmId != m_cursor->observedPmId)
            return failed(SensorStatus::Error, "session_mismatch");
        const bool sameSequence = *sequence == m_cursor->sequence;
        if (sameSequence && input.data == m_cursor->document) {
            return std::nullopt; // The manager must not record another observation for this frame.
        }
        // The publisher closes a session with the final ordinal and capture timestamp.
        const bool closesLatest = terminal && sameSequence && *timestamp == m_cursor->monotonicNs;
        if (m_cursor->terminal || *sequence < m_cursor->sequence
            || (!closesLatest && (sameSequence || *timestamp <= m_latestTimestamp))) {
            return failed(SensorStatus::Unavailable, "replayed_frame");
        }
    } else if (m_seenSessions.contains(session) || (*timestamp != 0 && *timestamp <= m_latestTimestamp)) {
        return failed(SensorStatus::Unavailable, "replayed_frame");
    }
    // Keep the cursor even if the payload fails validation. Only a later frame can recover.
    m_seenSessions.insert(session);
    m_cursor = Cursor{session, *suspendCount, *sequence, *timestamp, terminal, *abi, observation.observedPmId, input.data};
    m_latestTimestamp = std::max(m_latestTimestamp, *timestamp);

    const auto cores = object.value(u"cores").toArray();
    PmFrame::CoreMapping mapping{};
    if (cores.size() != static_cast<qsizetype>(mapping.size())) {
        return failed(SensorStatus::Error, "invalid_cores");
    }
    QSet<int> coreIds;
    for (std::size_t slot = 0; slot < mapping.size(); ++slot) {
        const auto core = cores.at(static_cast<qsizetype>(slot));
        if (core.isNull()) {
            continue;
        }
        const int id = core.toInt(-1);
        if (id < 0 || coreIds.contains(id)) {
            return failed(SensorStatus::Error, "invalid_cores");
        }
        mapping[slot] = id;
        coreIds.insert(id);
    }

    const auto encoded = object.value(u"frame");
    const PmPublication publication{boot, *sequence, *timestamp, *suspendCount, requestNs};
    if (terminal) {
        const bool error = status == u"error" || (!encoded.isUndefined() && !encoded.isNull());
        const bool unsupported = observation.observedPmId && observation.observedPmId != pm::vermeerKey.id;
        auto frame = error ? failed(SensorStatus::Error, unsupported ? "unsupported_pm_id" : "publication_error")
                           : failed(SensorStatus::Unavailable, "publication_unavailable");
        frame.publication = publication;
        frame.observation = std::move(observation);
        return frame;
    }
    if (!version2) {
        const auto base64 = encoded.toString().toLatin1();
        auto bytes = QByteArray::fromBase64Encoding(base64, QByteArray::AbortOnBase64DecodingErrors);
        if (!bytes || (retention == PayloadRetention::Capture
                       && (!encoded.isString() || bytes.decoded.isEmpty() || bytes.decoded.toBase64() != base64)))
            return failed(SensorStatus::Error, "invalid_payload");
        payload = std::move(bytes.decoded);
        observation.payloadBytes = payload.size();
    }

    PmFrame frame{.status = SensorStatus::Error, .detail = invalidFrame, .mapping = mapping,
                  .observation = std::move(observation), .publication = publication};
    if (retention != PayloadRetention::None) {
        // Bound the bytes retained by the application independently of the format or hardware read size.
        frame.readBoundBytes = MaximumPayloadBytes;
        if (payload.size() <= MaximumPayloadBytes) {
            frame.rawPayload = payload;
        } else if (retention == PayloadRetention::Capture) {
            frame.failure = "payload_too_large";
            return frame;
        }
    }

    // The publication ABI describes the envelope. The observed identity selects the byte layout.
    const auto& evidence = *frame.observation;
    auto key = pm::vermeerKey;
    key.id = version2 ? *evidence.observedPmId : *evidence.legacyTableId;
    auto decoded = decodeAmdPmPayload(m_catalog, key, payload);
    frame.formatStatus = decoded.formatStatus;
    if (const auto* reason = formatFailure(decoded.formatStatus)) {
        frame.failure = reason;
        return frame;
    }
    if (!decoded.formatRevision) {
        frame.failure = "unsupported_pm_id";
        return frame;
    }
    if (!decoded.table || std::ranges::any_of(decoded.table->cores, [](const auto& core) { return !core.temperatureCelsius; })) {
        frame.failure = "decode_failed";
        return frame;
    }
    frame.observation->formatRevision = decoded.formatRevision;
    frame.status = SensorStatus::Fresh;
    frame.detail = nullptr;
    frame.table = std::move(decoded.table);
    frame.baseClockMHz = decodeFchBaseClock(object.value(u"fchClockRegisters"));
    frame.receivedAt = time->utc;
    frame.sampledAt = time->monotonic;
    return frame;
}
}
