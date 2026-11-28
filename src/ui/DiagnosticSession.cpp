#include "ui/DiagnosticSession.h"
#include "ui/ElidedLabel.h"
#include "app/DiagnosticOutput.h"

#include "app/DiagnosticCpuLoad.h"
#include "app/DiagnosticRenoirQ0.h"
#include "app/DiagnosticSessionWriter.h"
#include "models/SensorModelCoordinator.h"
#include "sensors/SensorSourceManager.h"
#include "ui/MonitoringStatus.h"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusReply>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QLabel>
#include <QHBoxLayout>
#include <QPushButton>
#include <QSysInfo>
#include <QUrl>
#include <algorithm>
#include <cmath>
#include <ctime>
#include <system_error>
#include <utility>

namespace lhm {
namespace {
using namespace Qt::StringLiterals;
using namespace std::chrono_literals;

constexpr auto ordinarySeconds = 600;
constexpr auto idleSeconds = 20;
constexpr auto loadSeconds = 40;
constexpr auto recoverySeconds = 20;
constexpr auto readinessTimeoutSeconds = 15;
constexpr auto phaseSampleTimeoutSeconds = 10;
constexpr qint64 sleepGapNs = 100'000'000;
constexpr qint64 maxClockReadSpanNs = 1'000'000;

QDBusUnixFileDescriptor suspendDelay()
{
    auto call = QDBusMessage::createMethodCall(u"org.freedesktop.login1"_s, u"/org/freedesktop/login1"_s,
                                               u"org.freedesktop.login1.Manager"_s, u"Inhibit"_s);
    call << u"sleep"_s << u"Linux Hardware Monitor"_s << u"Stop the diagnostic CPU workload"_s << u"delay"_s;
    const QDBusReply<QDBusUnixFileDescriptor> reply = QDBusConnection::systemBus().call(call, QDBus::Block, 1000);
    return reply.isValid() ? reply.value() : QDBusUnixFileDescriptor{};
}

QByteArray readMetadata(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return file.read(128);
}

std::optional<qint64> clockNs(clockid_t clock)
{
    timespec time{};
    if (::clock_gettime(clock, &time) != 0)
        return std::nullopt;
    return static_cast<qint64>(time.tv_sec) * 1'000'000'000LL + time.tv_nsec;
}

std::optional<qint64> bootClockOffset()
{
    // Bracket the boot clock so scheduling delays cannot masquerade as suspend.
    for (int attempt = 0; attempt < 3; ++attempt) {
        const auto before = clockNs(CLOCK_MONOTONIC);
        const auto boottime = clockNs(CLOCK_BOOTTIME);
        const auto after = clockNs(CLOCK_MONOTONIC);
        if (!before || !boottime || !after)
            break;
        if (*after - *before <= maxClockReadSpanNs)
            return *boottime - (*before + (*after - *before) / 2);
    }
    return std::nullopt;
}

QJsonValue ns(std::optional<qint64> value)
{
    return value ? QJsonValue(QString::number(*value)) : QJsonValue(QJsonValue::Null);
}

QString decimal(quint64 value)
{
    return QString::number(value);
}

QJsonArray sensorId(const SensorId& id)
{
    return {id.source, id.component, id.channel, id.quantity};
}

QString status(SensorStatus value)
{
    switch (value) {
    case SensorStatus::Fresh: return u"fresh"_s;
    case SensorStatus::Stale: return u"stale"_s;
    case SensorStatus::Unavailable: return u"unavailable"_s;
    case SensorStatus::Error: return u"error"_s;
    }
    Q_UNREACHABLE_RETURN({});
}

QString kind(AcceptedReadingKind value)
{
    switch (value) {
    case AcceptedReadingKind::Live: return u"live"_s;
    case AcceptedReadingKind::Snapshot: return u"snapshot"_s;
    case AcceptedReadingKind::Availability: return u"availability"_s;
    case AcceptedReadingKind::Discontinuity: return u"discontinuity"_s;
    case AcceptedReadingKind::Removed: return u"removed"_s;
    }
    Q_UNREACHABLE_RETURN({});
}

QString state(SensorSourceState value)
{
    switch (value) {
    case SensorSourceState::Discovering: return u"discovering"_s;
    case SensorSourceState::Polling: return u"polling"_s;
    case SensorSourceState::Error: return u"error"_s;
    case SensorSourceState::Stopped: return u"stopped"_s;
    case SensorSourceState::Removed: return u"removed"_s;
    case SensorSourceState::Disabled: return u"disabled"_s;
    }
    Q_UNREACHABLE_RETURN({});
}

QString q0State(telemetry::RenoirQ0State value)
{
    using enum telemetry::RenoirQ0State;
    switch (value) {
    case EndpointAbsent: return u"endpoint_absent"_s;
    case NoSnapshot: return u"no_snapshot"_s;
    case AccessDenied: return u"access_denied"_s;
    case ReadError: return u"read_error"_s;
    case IdentityChanged: return u"identity_changed"_s;
    case UnsupportedAbi: return u"unsupported_abi"_s;
    case Invalid: return u"invalid"_s;
    case Stale: return u"stale"_s;
    case ProjectionMismatch: return u"projection_mismatch"_s;
    case SessionChanged: return u"session_changed"_s;
    case WaitingForFresh: return u"waiting_for_fresh"_s;
    case Duplicate: return u"duplicate"_s;
    case Fresh: return u"fresh"_s;
    }
    Q_UNREACHABLE_RETURN({});
}

QJsonValue readingValue(const SensorReading& reading)
{
    if (reading.value)
        return std::isfinite(*reading.value) ? QJsonValue(*reading.value) : QJsonValue(QJsonValue::Null);
    if (const auto bytes = reading.memoryBytes())
        return decimal(*bytes);
    if (const auto* storage = reading.storageValue()) {
        if (const auto* integer = std::get_if<quint64>(&storage->value))
            return decimal(*integer);
        if (const auto* text = std::get_if<LocalizedText>(&storage->value))
            return text->translated();
        return QJsonArray::fromStringList(std::get<NvmeWarningTokens>(storage->value).tokens);
    }
    if (reading.raw) {
        if (const auto* state = std::get_if<ChassisIntrusion>(&*reading.raw))
            return state->active;
        if (const auto* frequency = std::get_if<CpuFrequencyKHz>(&*reading.raw))
            return decimal(frequency->value);
        if (const auto* banks = std::get_if<Ddr4RefreshBanks>(&*reading.raw))
            return QJsonObject{{u"bank260"_s, banks->bank260}, {u"bank264"_s, banks->bank264}};
    }
    return QJsonValue::Null;
}

QJsonObject sourceEvent(const QString& type, const SensorSourceRun& run)
{
    return {{u"type"_s, type}, {u"source"_s, run.id}, {u"generation"_s, decimal(run.generation)}};
}

QJsonObject frames(const SensorReadingBatch& batch)
{
    const auto& observation = *batch.telemetry;
    auto event = sourceEvent(u"source_frame"_s, batch.source);
    event.insert(u"sequence"_s, decimal(batch.sequence));
    event.insert(u"experimental_generation"_s, decimal(batch.experimentalGeneration));
    if (const auto& metrics = observation.renoirMetrics) {
        event.insert(u"renoir_gpu_metrics"_s, QJsonObject{
            {u"system_clock_counter"_s, decimal(metrics->boottimeNs)},
            {u"monotonic_ns"_s, decimal(metrics->monotonicNs)},
            {u"raw_hex"_s, QString::fromLatin1(metrics->bytes.toHex())}});
    }
    if (const auto& q0 = observation.renoirQ0) {
        QJsonObject record{{u"state"_s, q0State(q0->state)}};
        if (const auto& frame = q0->snapshot) {
            record.insert(u"frame"_s, QJsonObject{
                {u"abi"_s, static_cast<qint64>(frame->abiVersion)}, {u"smc_version"_s, decimal(frame->smcVersion)},
                {u"generation"_s, decimal(frame->generation)}, {u"sequence"_s, decimal(frame->sequence)},
                {u"monotonic_ns"_s, decimal(frame->monotonicNs)},
                {u"system_clock_counter"_s, decimal(frame->gpuMetricsBoottimeNs)},
                {u"raw"_s, QJsonObject{{u"vdd_tdc"_s, frame->vddTdc}, {u"soc_tdc"_s, frame->socTdc}}}});
        }
        event.insert(u"renoir_tdc_snapshot"_s, record);
        event.insert(u"renoir_stapm_snapshot"_s, diagnostics::renoirStapmDiagnostic(*q0, q0->state));
    }
    if (const auto& pm = observation.rsmu) {
        QJsonObject record{{u"session"_s, pm->sessionId}, {u"monotonic_ns"_s, ns(pm->sampledMonotonicNs)},
            {u"publication_monotonic_ns"_s, ns(pm->publicationMonotonicNs)}};
        if (pm->observedPmId || pm->legacyTableId)
            record.insert(u"pm_id"_s, decimal(pm->observedPmId.value_or(pm->legacyTableId.value_or(0))));
        if (pm->sequence)
            record.insert(u"sequence"_s, decimal(*pm->sequence));
        if (!pm->rawPayload.isEmpty())
            record.insert(u"raw_base64"_s, QString::fromLatin1(pm->rawPayload.toBase64()));
        event.insert(u"rsmu_pm"_s, record);
    }
    if (!observation.domains.isEmpty()) {
        QJsonArray domains;
        for (const auto& domain : observation.domains) {
            const auto& m = domain.measurement;
            domains.append(QJsonObject{{u"domain"_s, domain.metric.domain.device},
                {u"generation"_s, decimal(m.generation)}, {u"measured_at_ns"_s, ns(m.measuredAtNs)},
                {u"window_ns"_s, ns(m.windowNs)}, {u"state"_s, static_cast<int>(m.state)},
                {u"reason"_s, static_cast<int>(m.reason)}});
        }
        event.insert(u"domains"_s, domains);
    }
    if (!observation.queries.isEmpty()) {
        QJsonArray queries;
        for (const auto& query : observation.queries) {
            auto record = query.result;
            if (query.sensor)
                record.insert(u"sensor_id"_s, sensorId(*query.sensor));
            queries.append(record);
        }
        event.insert(u"query_observations"_s, queries);
    }
    return event;
}
}

DiagnosticStatus::DiagnosticStatus(QWidget* parent)
    : QWidget(parent), m_finish(new QPushButton(this)), m_label(new ElidedLabel(this)),
      m_open(new QPushButton(this)), m_dismiss(new QPushButton(this))
{
    auto* layout = new QHBoxLayout(this);
    layout->setContentsMargins(4, 0, 4, 0);
    layout->setSpacing(4);
    m_finish->setObjectName(u"diagnosticFinishAndSave"_s);
    m_open->setObjectName(u"diagnosticOpenFolder"_s);
    m_dismiss->setObjectName(u"diagnosticHideStatus"_s);
    m_label->setObjectName(u"diagnosticStatusText"_s);
    m_label->setTextFormat(Qt::PlainText);
    m_label->setForegroundRole(QPalette::WindowText);
    m_label->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    for (auto* button : {m_finish, m_open, m_dismiss}) {
        button->setAutoDefault(false);
        layout->addWidget(button);
    }
    layout->addWidget(m_label, 1);
    m_open->hide();
    m_dismiss->hide();
    connect(m_dismiss, &QPushButton::clicked, this, [this] {
        hide();
        emit dismissed();
    });
    connect(m_open, &QPushButton::clicked, this, [this] {
        if (!m_folder.isEmpty())
            QDesktopServices::openUrl(QUrl::fromLocalFile(m_folder));
    });
    retranslate();
    hide();
}

void DiagnosticStatus::setStatusText(const QString& message)
{
    m_label->setText(message.simplified());
    m_label->setToolTip(u"<qt>%1</qt>"_s.arg(message.toHtmlEscaped().replace(u'\n', u"<br>"_s)));
}

void DiagnosticStatus::setSavedResult(const QString& folder, const QString& message)
{
    m_folder = folder;
    m_finish->hide();
    m_open->setVisible(!folder.isEmpty());
    m_dismiss->show();
    setStatusText(message);
}

void DiagnosticStatus::retranslate()
{
    m_finish->setText(DiagnosticSession::tr("Finish and save"));
    m_open->setText(DiagnosticSession::tr("Open folder"));
    m_dismiss->setText(DiagnosticSession::tr("Hide"));
}

void DiagnosticStatus::changeEvent(QEvent* event)
{
    QWidget::changeEvent(event);
    if (event->type() == QEvent::LanguageChange)
        retranslate();
}

DiagnosticSession::DiagnosticSession(DiagnosticSessionMode mode, SensorSourceManager& sources, SensorModelCoordinator& coordinator,
                                     Snapshot snapshot, QWidget* parent, BootClockOffsetReader readBootClockOffset,
                                     const QString& outputDirectory)
    : DiagnosticStatus(parent),
      m_writer(new DiagnosticSessionWriter(outputDirectory.isEmpty() ? diagnosticOutputDirectory({}) : outputDirectory,
                                          64 * 1024 * 1024, this, diagnosticPurpose(mode))),
      m_snapshot(std::move(snapshot)),
      m_readBootClockOffset(readBootClockOffset ? std::move(readBootClockOffset) : bootClockOffset),
      m_mode(mode)
{
    setObjectName(u"diagnosticSessionBar"_s);
    connect(m_finish, &QPushButton::clicked, this, [this] {
        if (m_mode == DiagnosticSessionMode::TelemetryValidation)
            emit validationStopRequested();
        else
            finish(u"user_finished"_s);
    });
    connect(m_writer, &DiagnosticSessionWriter::finished, this, &DiagnosticSession::saved);
    connect(&m_timer, &QTimer::timeout, this, &DiagnosticSession::tick);
    m_phaseTimer.setSingleShot(true);
    m_phaseTimer.setTimerType(Qt::PreciseTimer);
    connect(&m_phaseTimer, &QTimer::timeout, this, &DiagnosticSession::advanceAutotest);
    connect(&sources, &SensorSourceManager::sourceStateChanged, this, [this](const SensorSourceStateChange& change) {
        if (change.state == SensorSourceState::Discovering)
            m_discoveringSources.insert(change.source.id);
        else if (change.state != SensorSourceState::Polling)
            m_discoveringSources.remove(change.source.id);
        auto event = sourceEvent(u"source_state"_s, change.source);
        event.insert(u"state"_s, state(change.state));
        append(event);
    });
    connect(&sources, &SensorSourceManager::sensorsDiscovered, this, [this, &sources](const SensorDiscovery& discovery) {
        if (!m_recording || !sources.isCurrent(discovery))
            return;
        auto event = sourceEvent(u"source_discovered"_s, discovery.source);
        event.insert(u"experimental_generation"_s, decimal(discovery.experimentalGeneration));
        event.insert(u"diagnostic"_s, discovery.diagnostic.translated());
        QJsonArray sensors;
        for (const auto& sensor : discovery.sensors)
            sensors.append(QJsonObject{{u"sensor_id"_s, sensorId(sensor.id)}, {u"unit"_s, sensor.unit}});
        event.insert(u"sensors"_s, sensors);
        append(event);
    });
    connect(&sources, &SensorSourceManager::sourceError, this, [this, &sources](const SensorSourceError& error) {
        if (!m_recording || !sources.isCurrent(error.source))
            return;
        m_discoveringSources.remove(error.source.id);
        auto event = sourceEvent(u"source_error"_s, error.source);
        event.insert(u"operation"_s, error.operation == SensorOperation::Read ? u"read"_s : u"discover"_s);
        event.insert(u"message"_s, error.message);
        append(event);
    });
    connect(&sources, &SensorSourceManager::readingsReady, this, [this, &sources](const SensorReadingBatch& batch) {
        if (!m_recording || !sources.isCurrent(batch.source))
            return;
        const bool waiting = std::ranges::any_of(batch.samples, [](const SensorSample& sample) {
            return sample.reading.availabilityReason == AvailabilityReason::WaitingForPair
                || sample.reading.availabilityReason == AvailabilityReason::RaplIpcBusy;
        });
        if (!waiting || std::ranges::any_of(batch.samples, [](const SensorSample& sample) {
                return sample.reading.isFresh();
            })) {
            m_discoveringSources.remove(batch.source.id);
        }
        if (batch.telemetry)
            append(frames(batch));
    });
    connect(&coordinator, &SensorModelCoordinator::readingsAccepted, this, [this](const QList<AcceptedSensorReading>& batch) {
        if (!m_recording || batch.isEmpty())
            return;
        QJsonArray readings;
        for (const auto& entry : batch) {
            const auto& reading = entry.reading;
            const auto sample = reading.sampledAt
                ? std::optional<qint64>{std::chrono::duration_cast<std::chrono::nanoseconds>(
                      reading.sampledAt->time_since_epoch()).count()} : std::nullopt;
            readings.append(QJsonObject{{u"sensor_id"_s, sensorId(entry.id)}, {u"unit"_s, reading.unit},
                {u"value"_s, readingValue(reading)}, {u"kind"_s, kind(entry.kind)},
                {u"status"_s, status(reading.status)}, {u"reason"_s, MonitoringStatus::reasonCode(reading.availabilityReason)},
                {u"generation"_s, decimal(entry.generation)}, {u"sampled_monotonic_ns"_s, ns(sample)},
                {u"sampled_at"_s, reading.receivedAt.toString(Qt::ISODateWithMs)}});
            if (entry.id == SensorId{u"system-telemetry"_s, u"cpu"_s, u"cpu"_s, u"utilization"_s}
                && entry.kind == AcceptedReadingKind::Live && reading.isFresh() && reading.value) {
                append({{u"type"_s, u"cpu_load_observed"_s}, {u"sensor_id"_s, sensorId(entry.id)},
                    {u"busy_percent"_s, *reading.value}, {u"sampled_monotonic_ns"_s, ns(sample)},
                    {u"generation"_s, decimal(entry.generation)}});
                if (m_mode == DiagnosticSessionMode::CpuAutotest)
                    QMetaObject::invokeMethod(this, &DiagnosticSession::freshCpuReading, Qt::QueuedConnection);
            }
        }
        append({{u"type"_s, u"accepted_readings"_s}, {u"readings"_s, readings}});
    });
    hide();
}

DiagnosticSession::~DiagnosticSession() = default;

bool DiagnosticSession::start(QString& error)
{
    if (!m_writer->start(error))
        return false;
    const bool autoTest = m_mode == DiagnosticSessionMode::CpuAutotest;
    const bool validation = m_mode == DiagnosticSessionMode::TelemetryValidation;
    if (autoTest)
        m_sleepDelay = suspendDelay();
    m_recording = true;
    m_elapsed.start();
    const bool sleepSignals = QDBusConnection::systemBus().connect(u"org.freedesktop.login1"_s,
        u"/org/freedesktop/login1"_s, u"org.freedesktop.login1.Manager"_s,
        u"PrepareForSleep"_s, this, SLOT(prepareForSleep(bool)));
    QJsonObject start{{u"type"_s, u"session_started"_s}, {u"schema_version"_s, 1},
        {u"mode"_s, validation ? u"telemetry_validation"_s : autoTest ? u"cpu_autotest"_s : u"ordinary"_s},
        {u"duration_seconds"_s, validation ? QJsonValue(QJsonValue::Null)
            : QJsonValue(autoTest ? idleSeconds + loadSeconds + recoverySeconds : ordinarySeconds)},
        {u"kernel"_s, QSysInfo::kernelVersion()}, {u"application_version"_s, QCoreApplication::applicationVersion()},
        {u"sleep_signals_connected"_s, sleepSignals}, {u"sleep_delay_inhibitor"_s, m_sleepDelay.isValid()},
        {u"duration_clock"_s, u"monotonic"_s}};
    const auto build = readMetadata(u"/sys/module/amdgpu/parameters/lhm_renoir_build"_s).trimmed();
    const auto note = readMetadata(u"/sys/module/amdgpu/notes/.note.gnu.build-id"_s);
    if (!build.isEmpty())
        start.insert(u"amdgpu_module_build"_s, QString::fromLatin1(build));
    if (note.size() == 36 && note.startsWith(QByteArray::fromHex("040000001400000003000000474e5500")))
        start.insert(u"amdgpu_module_build_id"_s, QString::fromLatin1(note.sliced(16).toHex()));
    append(start);
    show();
    if (autoTest) {
        m_phaseElapsed.start();
        m_phaseTimer.start(readinessTimeoutSeconds * 1000);
    }
    tick();
    if (m_recording)
        m_timer.start(1000);
    return true;
}

void DiagnosticSession::recordValidationEvent(QJsonObject event)
{
    if (m_mode == DiagnosticSessionMode::TelemetryValidation)
        append(std::move(event));
}

void DiagnosticSession::recordValidationPhase(const QString& phase)
{
    if (m_mode == DiagnosticSessionMode::TelemetryValidation)
        markPhase(phase);
}

QString DiagnosticSession::recordingDirectory() const
{
    return m_writer->directory();
}

void DiagnosticSession::append(QJsonObject event)
{
    if (!m_recording)
        return;
    event.insert(u"monotonic_ns"_s, ns(clockNs(CLOCK_MONOTONIC)));
    event.insert(u"boottime_ns"_s, ns(clockNs(CLOCK_BOOTTIME)));
    event.insert(u"utc"_s, QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs));
    m_writer->record(event);
}

void DiagnosticSession::saveBoundary(const QString& name, QJsonObject context)
{
    m_writer->snapshot(name, m_snapshot(), std::move(context));
}

void DiagnosticSession::markPhase(const QString& phase, const QString& partialReason)
{
    if (!m_recording)
        return;
    const auto name = u"phase-%1-%2"_s.arg(++m_boundary, 2, 10, QLatin1Char('0')).arg(phase);
    QJsonObject event{{u"type"_s, u"phase"_s}, {u"phase"_s, phase}, {u"table_snapshot"_s, name},
        {u"snapshot_status"_s, partialReason.isEmpty() ? u"ready"_s : u"partial"_s}};
    if (!partialReason.isEmpty()) {
        m_partial = true;
        event.insert(u"reason"_s, partialReason);
        if (!m_discoveringSources.isEmpty()) {
            QStringList pending(m_discoveringSources.values());
            pending.sort();
            event.insert(u"pending_sources"_s, QJsonArray::fromStringList(pending));
        }
    }
    append(event);
    saveBoundary(name, event);
    m_phaseSnapshotSaved = true;
}

void DiagnosticSession::prepareForSleep(bool sleeping)
{
    if (!m_recording || sleeping == m_sleeping)
        return;
    m_sleeping = sleeping;
    const bool interrupt = sleeping && m_mode == DiagnosticSessionMode::CpuAutotest;
    if (interrupt) {
        m_phaseTimer.stop();
        stopWorkload(u"sleep_interrupted"_s);
        m_sleepDelay = {};
    }
    const auto event = sleeping ? u"sleep_start"_s : u"resume"_s;
    const auto name = u"phase-%1-%2"_s.arg(++m_boundary, 2, 10, QLatin1Char('0')).arg(event);
    QJsonObject boundary{{u"type"_s, event}, {u"origin"_s, u"login1"_s}, {u"table_snapshot"_s, name}};
    bool actualGap = false;
    if (!sleeping) {
        if (const auto offset = m_readBootClockOffset()) {
            const auto before = std::exchange(m_clockOffset, offset);
            if (before) {
                const auto duration = *offset - *before;
                actualGap = duration > sleepGapNs;
                boundary.insert(u"suspended_ns"_s, ns(std::max(qint64{0}, duration)));
            }
        }
    }
    append(boundary);
    saveBoundary(name);
    if (m_mode == DiagnosticSessionMode::TelemetryValidation)
        emit validationSleepChanged(sleeping, actualGap);
    if (interrupt)
        finish(u"sleep_interrupted"_s);
}

bool DiagnosticSession::observeSleepGap()
{
    if (!m_recording || (m_sleeping && m_mode != DiagnosticSessionMode::TelemetryValidation))
        return false;
    const auto offset = m_readBootClockOffset();
    if (!offset)
        return false;
    const auto before = std::exchange(m_clockOffset, offset);
    if (!before || *offset - *before <= sleepGapNs)
        return false;

    // A later PrepareForSleep(false) belongs to the same wake-up.
    m_sleeping = false;
    append({{u"type"_s, u"suspend_gap"_s}, {u"origin"_s, u"boot_clock"_s},
        {u"duration_ns"_s, ns(*offset - *before)}});
    if (m_mode == DiagnosticSessionMode::TelemetryValidation)
        emit validationSleepChanged(false, true);
    if (m_mode == DiagnosticSessionMode::CpuAutotest)
        finish(u"sleep_interrupted"_s);
    return true;
}

void DiagnosticSession::tick()
{
    if (observeSleepGap() && !m_recording)
        return;
    if (m_mode == DiagnosticSessionMode::Ordinary && m_elapsed.elapsed() >= qint64{ordinarySeconds} * 1000)
        finish(u"duration_elapsed"_s);
    else {
        if (m_mode == DiagnosticSessionMode::CpuAutotest && !m_phaseSnapshotSaved) {
            if (m_phase == CpuPhase::Load) {
                m_loadConfirmed = m_workload && m_workload->activeConfirmed();
                if (m_phaseElapsed.elapsed() >= phaseSampleTimeoutSeconds * 1000)
                    markPhase(u"cpu_load"_s, m_loadConfirmed ? u"active_load_update_timeout"_s : u"worker_activity_timeout"_s);
            } else if (m_phase == CpuPhase::Recovery && m_phaseElapsed.elapsed() >= phaseSampleTimeoutSeconds * 1000) {
                markPhase(u"recovery"_s, u"post_load_update_timeout"_s);
            }
        }
        updateText();
    }
}

void DiagnosticSession::freshCpuReading()
{
    if (!m_recording || m_phaseSnapshotSaved || observeSleepGap())
        return;
    switch (m_phase) {
    case CpuPhase::WaitingForSources:
        if (m_discoveringSources.isEmpty()) {
            m_phase = CpuPhase::Idle;
            m_phaseElapsed.restart();
            m_phaseTimer.start(idleSeconds * 1000);
            markPhase(u"idle"_s);
        }
        break;
    case CpuPhase::Idle: break;
    case CpuPhase::Load:
        if (m_loadConfirmed)
            markPhase(u"cpu_load"_s);
        break;
    case CpuPhase::Recovery:
        // A second update ensures the CPU utilization interval began after stop.
        if (++m_recoveryUpdates == 2)
            markPhase(u"recovery"_s);
        break;
    }
}

void DiagnosticSession::advanceAutotest()
{
    if (!m_recording || observeSleepGap())
        return;
    switch (m_phase) {
    case CpuPhase::WaitingForSources:
        m_phase = CpuPhase::Idle;
        m_phaseElapsed.restart();
        m_phaseTimer.start(idleSeconds * 1000);
        markPhase(u"idle"_s, u"source_readiness_or_first_valid_update_timeout"_s);
        break;
    case CpuPhase::Idle: {
        const auto offset = m_clockOffset;
        if (!offset) {
            finish(u"cpu_clock_unavailable"_s);
            return;
        }
        m_phase = CpuPhase::Load;
        m_phaseSnapshotSaved = false;
        try {
            m_workload = std::make_unique<DiagnosticCpuLoad>(std::chrono::seconds{loadSeconds}, [offset] {
                // Use the lower bound of the offset so preemption between reads
                // cannot falsely look like time spent suspended.
                const auto boot = clockNs(CLOCK_BOOTTIME);
                const auto mono = clockNs(CLOCK_MONOTONIC);
                return !boot || !mono || *boot - *mono - *offset > sleepGapNs;
            });
        } catch (const std::system_error&) {
            finish(u"cpu_worker_start_failed"_s);
            return;
        }
        append({{u"type"_s, u"cpu_workload_started"_s}, {u"threads"_s, m_workload->threadCount()},
            {u"duration_seconds"_s, loadSeconds}});
        m_phaseElapsed.restart();
        m_phaseTimer.start(loadSeconds * 1000);
        break;
    }
    case CpuPhase::Load:
        if (!m_phaseSnapshotSaved)
            markPhase(u"cpu_load"_s, u"confirmed_load_update_timeout"_s);
        stopWorkload(u"completed"_s);
        m_phase = CpuPhase::Recovery;
        m_phaseSnapshotSaved = false;
        m_phaseElapsed.restart();
        m_phaseTimer.start(recoverySeconds * 1000);
        break;
    case CpuPhase::Recovery:
        if (!m_phaseSnapshotSaved)
            markPhase(u"recovery"_s, u"post_load_update_timeout"_s);
        finish(u"cpu_autotest_completed"_s);
        return;
    }
    updateText();
}

void DiagnosticSession::stopWorkload(const QString& reason)
{
    if (!m_workload)
        return;
    m_workload->stop();
    append({{u"type"_s, u"cpu_workload_stopped"_s}, {u"reason"_s, reason}, {u"result"_s, m_workload->result()}});
    m_workload.reset();
}

void DiagnosticSession::finish(const QString& reason, bool partial)
{
    if (!m_recording)
        return;
    m_phaseTimer.stop();
    stopWorkload(reason);
    m_sleepDelay = {};
    append({{u"type"_s, u"session_finishing"_s}, {u"reason"_s, reason}, {u"table_snapshot"_s, u"final"_s}});
    saveBoundary(u"final"_s);
    m_recording = false;
    m_saving = true;
    m_timer.stop();
    m_finish->hide();
    updateText();
    const bool interrupted = m_mode == DiagnosticSessionMode::Ordinary
        ? reason != u"user_finished" && reason != u"duration_elapsed"
        : m_mode == DiagnosticSessionMode::CpuAutotest && reason != u"cpu_autotest_completed";
    m_writer->finish(reason, partial || m_partial || interrupted);
}

void DiagnosticSession::saved(const QString& archivePath, const QString& error)
{
    m_recording = false;
    m_phaseTimer.stop();
    stopWorkload(u"archive_finished"_s);
    m_sleepDelay = {};
    m_saving = false;
    m_timer.stop();
    m_archivePath = archivePath;
    m_writeError = error;
    updateText();
    emit sessionFinished();
}

qint64 DiagnosticSession::secondsRemaining() const
{
    if (m_mode == DiagnosticSessionMode::Ordinary)
        return std::max(qint64{0}, ordinarySeconds - m_elapsed.elapsed() / 1000);
    const auto elapsed = m_phaseElapsed.elapsed() / 1000;
    switch (m_phase) {
    case CpuPhase::WaitingForSources: return std::max(qint64{0}, readinessTimeoutSeconds - elapsed) + idleSeconds + loadSeconds + recoverySeconds;
    case CpuPhase::Idle: return std::max(qint64{0}, idleSeconds - elapsed) + loadSeconds + recoverySeconds;
    case CpuPhase::Load: return std::max(qint64{0}, loadSeconds - elapsed) + recoverySeconds;
    case CpuPhase::Recovery: return std::max(qint64{0}, recoverySeconds - elapsed);
    }
    Q_UNREACHABLE_RETURN(0);
}

void DiagnosticSession::updateText()
{
    if (m_recording) {
        QString description;
        if (m_mode == DiagnosticSessionMode::TelemetryValidation) {
            setStatusText(tr("Telemetry validation in progress"));
            return;
        }
        if (m_mode == DiagnosticSessionMode::Ordinary) {
            description = tr("Ordinary recording");
        } else {
            switch (m_phase) {
            case CpuPhase::WaitingForSources: description = tr("CPU autotest · Waiting for sources"); break;
            case CpuPhase::Idle: description = tr("CPU autotest · Idle"); break;
            case CpuPhase::Load: description = tr("CPU autotest · CPU load"); break;
            case CpuPhase::Recovery: description = tr("CPU autotest · Recovery"); break;
            }
        }
        setStatusText(tr("%1 · %2 s left").arg(description).arg(secondsRemaining()));
    } else if (m_saving) {
        setStatusText(tr("Saving diagnostic session…"));
    } else {
        setSavedResult(m_archivePath.isEmpty() ? m_writer->directory() : QFileInfo(m_archivePath).absolutePath(),
            m_writeError.isEmpty()
            ? tr("Diagnostic session saved · %1").arg(QFileInfo(m_archivePath).fileName())
            : tr("Diagnostic session · %1").arg(m_writeError));
    }
}

void DiagnosticSession::changeEvent(QEvent* event)
{
    DiagnosticStatus::changeEvent(event);
    if (event->type() == QEvent::LanguageChange)
        updateText();
}
}
