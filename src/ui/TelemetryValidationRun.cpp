#include "ui/TelemetryValidationRun.h"

#include "app/DiagnosticCpuLoad.h"
#include "app/DiagnosticOutput.h"
#include "app/DiagnosticReport.h"
#include "app/NvmeSmartSession.h"
#include "app/TurbostatSession.h"
#include "models/SensorModelCoordinator.h"
#include "sensors/HardwareComponentDiscovery.h"
#include "sensors/SensorSourceManager.h"
#include "sensors/SysfsInput.h"
#include "sensors/StorageInventory.h"
#include "ui/DiagnosticSession.h"
#include "ui/MonitoringStatus.h"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDateTime>
#include <QDir>
#include <QFutureWatcher>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSaveFile>
#include <QtConcurrentRun>
#include <algorithm>
#include <cmath>
#include <ctime>
#include <limits>
#include <utility>

namespace lhm {
namespace {
using namespace Qt::StringLiterals;
using namespace std::chrono_literals;

qint64 ns(std::chrono::steady_clock::time_point point)
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(point.time_since_epoch()).count();
}

QJsonArray sensorKey(const SensorId& id)
{
    return {id.source, id.component, id.channel, id.quantity};
}

bool isFrequency(const SensorId& id)
{
    return id.quantity == u"effective-frequency" || id.quantity == u"busy-frequency";
}

bool isInterval(const SensorId& id)
{
    return (id.source == u"rapl-power" && id.quantity == u"power" && !id.channel.contains(u"limit"))
        || isFrequency(id)
        || (id.source == u"storage-activity" && (id.channel == u"busy" || id.channel.endsWith(u"_rate")))
        || (id.source == u"system-telemetry" && id.quantity == u"utilization")
        || id.source == u"network-io";
}

QJsonArray smartReferences(const ValidationOptions& options, const ValidationPreflight& preflight,
                           const std::function<bool()>& cancelled)
{
    return readValidationSmartReferences(preflight.executable(u"nvme"_s, true), options.inventory.nvmeControllers,
                                         cancelled);
}

QJsonObject readReferences(const ValidationOptions& options, const ValidationPreflight& preflight, bool smart,
                          bool skipCpu, bool skipGpu, const std::function<bool()>& cancelled)
{
    QJsonObject result;
    const auto smi = preflight.executable(u"nvidia-smi"_s);
    if (!smi.isEmpty() && !skipGpu) {
        const auto fields = u"uuid,pci.bus_id,pstate,utilization.gpu,power.draw.instant,power.draw.average,enforced.power.limit"_s;
        const auto instant = u"uuid,pci.bus_id,pstate,utilization.gpu,power.draw.instant,enforced.power.limit"_s;
        const auto fallback = u"uuid,pci.bus_id,pstate,utilization.gpu,power.draw,enforced.power.limit"_s;
        const auto basic = u"uuid,pci.bus_id,pstate,utilization.gpu"_s;
        QJsonArray attempts;
        for (const auto& query : {fields, instant, fallback, basic}) {
            auto sample = runValidationCommand(smi, {u"-i"_s, options.gpu, u"--query-gpu="_s + query,
                u"--format=csv,noheader,nounits"_s}, 1200, cancelled);
            sample.evidence.insert(u"fields"_s, query);
            attempts.append(sample.evidence);
            if (sample.success || cancelled())
                break;
        }
        result.insert(u"nvidia_smi"_s, attempts);
    }
    if (smart)
        result.insert(u"smart_at_resume"_s, smartReferences(options, preflight, cancelled));
    if (skipCpu || cancelled())
        return result;
    const auto turbostat = preflight.executable(u"turbostat"_s);
    if (!turbostat.isEmpty()) {
        QJsonArray attempts;
        const auto transports = preflight.turbostatTransport.isEmpty()
            ? QStringList{u"--no-perf"_s, u"--no-msr"_s} : preflight.turbostatTransport;
        for (const auto& transport : transports) {
            auto sample = readValidationCpuReference(turbostat, transport, cancelled);
            attempts.append(sample.evidence);
            if (sample.success || cancelled())
                break;
        }
        result.insert(u"turbostat"_s, attempts);
    }
    return result;
}

bool save(const QString& path, const QByteArray& data, QString& error)
{
    QSaveFile file(path);
    if (data.isEmpty())
        return false;
    if (file.open(QIODevice::WriteOnly) && file.write(data) == data.size() && file.commit())
        return true;
    error = file.errorString();
    return false;
}
}

TelemetryValidationRun::TelemetryValidationRun(ValidationOptions options, ValidationPreflight preflight,
    DiagnosticSession& session, SensorSourceManager& sources, SensorModelCoordinator& coordinator,
    const MonitoringStatus& monitoring, std::function<std::shared_ptr<const DiagnosticSnapshot>()> snapshot,
    TurbostatSession* turbostat, NvmeSmartSession* nvmeSmart, QObject* parent)
    : QObject(parent), m_options(std::move(options)), m_preflight(std::move(preflight)), m_session(session),
      m_sources(sources), m_monitoring(monitoring), m_snapshot(std::move(snapshot)), m_turbostat(turbostat), m_nvmeSmart(nvmeSmart)
{
    if (m_nvmeSmart)
        m_nvmeSmart->setParent(this);
    for (const auto& item : m_preflight.nvmeReads) {
        m_nvmeSmartError = item.toObject().value(u"polkit_detail"_s).toString();
        if (!m_nvmeSmartError.isEmpty())
            break;
    }
    if (m_turbostat) {
        m_turbostat->setParent(this);
        connect(m_turbostat, &TurbostatSession::sampled, this, [this](const QJsonArray& attempts) {
            if (!m_stopReason.isEmpty())
                return;
            const auto phase = std::exchange(m_turbostatPhase, QString{});
            QJsonObject event{{u"turbostat"_s, attempts}, {u"requested_in_phase"_s, phase}};
            const auto status = attempts.last().toObject().value(u"status"_s).toString();
            if (m_turbostatFrequencyEpoch == m_frequencyEpoch && (status == u"read" || phase == phaseName()))
                queueFrequencyReferences(event);
            record(u"external_references"_s, event);
        });
        connect(m_turbostat, &TurbostatSession::failed, this, [this](const QString& reason) {
            record(u"turbostat_session_ended"_s, {{u"reason"_s, reason}});
            m_partialReasons.append(u"turbostat_session_ended"_s);
            m_turbostat->deleteLater();
            m_turbostat = nullptr;
            m_turbostatPhase.clear();
            m_referenceCpuUnavailable = false;
        });
    }
    m_timer.setInterval(250);
    connect(&m_timer, &QTimer::timeout, this, &TelemetryValidationRun::tick);
    connect(&coordinator, &SensorModelCoordinator::readingsAccepted, this, &TelemetryValidationRun::observeReadings, Qt::QueuedConnection);
    connect(&sources, &SensorSourceManager::readingsReady, this, &TelemetryValidationRun::observeBatch);
    connect(&session, &DiagnosticSession::validationSleepChanged, this, &TelemetryValidationRun::observeSleep);
    connect(&session, &DiagnosticSession::validationStopRequested, this, [this] { stop(u"user_stopped"_s); });
    connect(&session, &DiagnosticSession::sessionFinished, this, [this] {
        m_timer.stop();
        m_cancelled->store(true);
        m_cpu.reset();
        if (m_gpu.state() != QProcess::NotRunning)
            m_gpu.kill();
        const auto path = m_session.archivePath();
        const auto archiveError = m_session.archiveError();
        const auto error = archiveError.isEmpty() ? m_outputError : archiveError;
        emit saved(path.isEmpty() ? tr("Archive could not be saved. %1\n%2").arg(error, m_session.recordingDirectory())
            : !error.isEmpty() ? tr("Partial archive saved with an error · %1\n%2").arg(path, error)
            : m_partialReasons.isEmpty() && m_stopReason == u"completed" ? tr("Archive saved · %1").arg(path)
            : tr("Partial archive saved · %1").arg(path));
        deleteLater();
    });
    connect(&m_gpu, &QProcess::started, this, [this] {
        m_gpuWorkStartNs = ns(Clock::now());
        record(u"gpu_workload_started"_s);
    });
    connect(&m_gpu, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart && m_phase == Phase::Gpu) {
            record(u"gpu_workload_error"_s, {{u"error"_s, m_gpu.errorString()}});
            enter(Phase::GpuRecovery);
        }
    });
    connect(&m_gpu, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
        record(u"gpu_workload_exit"_s, {{u"code"_s, code}, {u"normal_exit"_s, status == QProcess::NormalExit},
            {u"stdout"_s, QString::fromUtf8(m_gpu.readAllStandardOutput().left(65536))},
            {u"stderr"_s, QString::fromUtf8(m_gpu.readAllStandardError().left(65536))}});
        if (m_phase == Phase::Gpu && m_stopReason.isEmpty())
            enter(Phase::GpuRecovery);
    });
}

TelemetryValidationRun::~TelemetryValidationRun()
{
    m_cancelled->store(true);
    m_gpu.disconnect(this);
    if (m_gpu.state() != QProcess::NotRunning) {
        m_gpu.kill();
        m_gpu.waitForFinished(500);
    }
}

QList<ValidationSmartChannel> validationSmartChannels(const MonitoringStatus& monitoring, const QList<storage::Disk>& disks)
{
    if (disks.isEmpty())
        return {};
    QHash<QString, QString> counterBindings;
    QHash<QString, QString> temperatureBindings;
    for (const auto& disk : disks) {
        if (!disk.nvme || disk.blocks.isEmpty())
            continue;
        const auto controller = QFileInfo(disk.blocks.front().path + u"/device"_s).canonicalFilePath();
        if (controller.isEmpty())
            continue;
        const auto pci = QFileInfo(QFileInfo(controller + u"/device"_s).canonicalFilePath()).fileName();
        if (pci.isEmpty())
            continue;
        counterBindings.insert(disk.component.key, pci);
        counterBindings.insert(disk.sensorKey, pci);
        const auto topology = stableHwmonTopology(controller, u"nvme"_s);
        if (!topology.isEmpty())
            temperatureBindings.insert(u"nvme@"_s + topology, pci);
    }

    QList<ValidationSmartChannel> channels;
    for (const auto& source : monitoring.snapshot()) {
        const bool hwmon = source.id == u"libsensors";
        if (!hwmon && source.id != u"storage-smart")
            continue;
        const auto& bindings = hwmon ? temperatureBindings : counterBindings;
        for (const auto& item : source.channels) {
            const auto pci = bindings.value(item.id.component);
            if (pci.isEmpty() || !item.fresh || !item.lastReading || (hwmon && item.id.quantity != u"temperature"))
                continue;
            const auto& reading = *item.lastReading;
            if (reading.value) {
                channels.append({pci, item.id, reading.receivedAt, *reading.value});
            } else if (const auto* storage = reading.storageValue()) {
                if (const auto* counter = std::get_if<quint64>(&storage->value))
                    channels.append({pci, item.id, reading.receivedAt, *counter});
            }
        }
    }
    return channels;
}

namespace {
QList<ValidationSmartChannel> smartChannels(const MonitoringStatus& monitoring)
{
    return validationSmartChannels(monitoring, storage::inventory(u"/sys"_s, u"/run/udev/data"_s));
}

qint64 rawNs()
{
    timespec stamp{};
    if (clock_gettime(CLOCK_MONOTONIC_RAW, &stamp) != 0)
        return 0;
    return stamp.tv_sec * 1000000000LL + stamp.tv_nsec;
}
}

void TelemetryValidationRun::start()
{
    QJsonArray tools;
    for (const auto& tool : m_preflight.utilities)
        tools.append(QJsonObject{{u"name"_s, tool.name}, {u"state"_s, static_cast<int>(tool.state)}, {u"reason"_s, tool.reason}, {u"detail"_s, tool.detail}});
    record(u"validation_configuration"_s, {{u"sleep_requested"_s, m_options.sleep}, {u"selected_gpu"_s, m_options.gpu},
        {u"nvme_controllers"_s, QJsonArray::fromStringList(m_options.inventory.nvmeControllers)},
        {u"nvme_preflight"_s, m_preflight.nvmeReads}, {u"utilities"_s, tools}});
    enter(Phase::Waiting);
    m_timer.start();
}

QString TelemetryValidationRun::phaseName() const
{
    switch (m_phase) {
    case Phase::Waiting: return u"waiting_for_sources"_s;
    case Phase::Idle: return u"idle"_s;
    case Phase::Cpu: return u"cpu_load"_s;
    case Phase::CpuRecovery: return u"cpu_recovery"_s;
    case Phase::Gpu: return u"gpu_load"_s;
    case Phase::GpuRecovery: return u"gpu_recovery"_s;
    case Phase::SleepCountdown: return u"before_sleep"_s;
    case Phase::Sleep: return u"sleep"_s;
    case Phase::Resume: return u"resume"_s;
    case Phase::Saving: return u"saving"_s;
    }
    Q_UNREACHABLE_RETURN({});
}

QString TelemetryValidationRun::phaseLabel() const
{
    switch (m_phase) {
    case Phase::Waiting: return tr("Waiting for telemetry sources");
    case Phase::Idle: return tr("Idle and SMART export");
    case Phase::Cpu: return tr("CPU workload");
    case Phase::CpuRecovery: return tr("Recovery after CPU load");
    case Phase::Gpu: return tr("GPU workload");
    case Phase::GpuRecovery: return tr("Recovery after GPU load");
    case Phase::SleepCountdown: return tr("The computer will suspend shortly. Wake it to continue.");
    case Phase::Sleep: return tr("Waiting for sleep and wake-up");
    case Phase::Resume: return tr("Waiting for fresh telemetry after wake-up");
    case Phase::Saving: return tr("Saving validation archive…");
    }
    Q_UNREACHABLE_RETURN({});
}

qint64 TelemetryValidationRun::phaseDurationMs() const
{
    switch (m_phase) {
    case Phase::Waiting: return 20000;
    case Phase::Idle: return 10000;
    case Phase::Cpu: return 25000;
    case Phase::CpuRecovery: return 10000;
    case Phase::Gpu: return 32000;
    case Phase::GpuRecovery: return 10000;
    case Phase::SleepCountdown: return 5000;
    case Phase::Sleep: return 35000;
    case Phase::Resume: return m_resumeWindowMs;
    case Phase::Saving: return 0;
    }
    Q_UNREACHABLE_RETURN(0);
}

void TelemetryValidationRun::record(QString type, QJsonObject fields)
{
    fields.insert(u"type"_s, std::move(type));
    fields.insert(u"phase"_s, phaseName());
    m_session.recordValidationEvent(std::move(fields));
}

void TelemetryValidationRun::enter(Phase phase)
{
    if (phase == Phase::Sleep) {
        m_frequencyReferences.clear();
        m_frequencyEndpoints.clear();
        ++m_frequencyEpoch;
    }
    if (m_phase == Phase::Gpu && phase != Phase::Gpu) {
        const bool observed = m_gpuWorkStartNs > 0 && ns(Clock::now()) - m_gpuWorkStartNs >= 8000000000LL
            && m_gpuIdlePeak >= 0
            && m_gpuLoadPeak >= m_gpuIdlePeak + 10;
        record(u"gpu_workload_result"_s, {{u"confirmed"_s, observed}, {u"gpu"_s, m_options.gpu},
            {u"idle_peak_percent"_s, m_gpuIdlePeak}, {u"load_peak_percent"_s, m_gpuLoadPeak}});
        if (!observed)
            m_partialReasons.append(u"selected_gpu_activity_not_confirmed"_s);
        m_gpuConfirmed = observed;
    }
    if (m_cpu) {
        m_cpu->stop();
        record(u"cpu_workload_result"_s, m_cpu->result());
        if (!m_cpuConfirmed)
            m_partialReasons.append(u"cpu_activity_not_confirmed"_s);
        m_cpu.reset();
    }
    m_phase = phase;
    m_elapsed.start();
    m_lastReferenceMs = -10000;
    m_session.recordValidationPhase(phaseName());
    emit progressChanged(phaseLabel(), static_cast<int>(m_phase) * 10);

    if (phase == Phase::Idle) {
        exportBaseline();
    } else if (phase == Phase::Cpu) {
        m_cpu = std::make_unique<DiagnosticCpuLoad>(std::chrono::milliseconds(phaseDurationMs()),
            [cancelled = m_cancelled] { return cancelled->load(); }, 64);
    } else if (phase == Phase::Gpu) {
        const auto program = m_preflight.executable(validationGraphicsTool(m_options.inventory));
        if (program.isEmpty()) {
            record(u"gpu_workload_skipped"_s, {{u"reason"_s, u"targeted_graphics_workload_unavailable"_s}});
            m_partialReasons.append(u"gpu_workload_unavailable"_s);
            // No work was launched and the next phase still records recovery.
            m_phase = Phase::CpuRecovery;
            enter(Phase::GpuRecovery);
            return;
        }
        auto environment = QProcessEnvironment::systemEnvironment();
        const auto gpu = std::ranges::find_if(m_options.inventory.gpus, [this](const auto& item) {
            return item.pciAddress == m_options.gpu;
        });
        if (gpu != m_options.inventory.gpus.end() && gpu->vendor == u"0x10de"
            && m_options.inventory.gpus.size() > 1) {
            environment.insert(u"__NV_PRIME_RENDER_OFFLOAD"_s, u"1"_s);
            environment.insert(u"__GLX_VENDOR_LIBRARY_NAME"_s, u"nvidia"_s);
        } else if (gpu != m_options.inventory.gpus.end() && gpu->vendor == u"0x1002") {
            auto pci = m_options.gpu;
            pci.replace(u':', u'_').replace(u'.', u'_');
            environment.insert(u"DRI_PRIME"_s, u"pci-"_s + pci);
        }
        m_gpu.setProcessEnvironment(environment);
        m_gpu.start(program, {u"--off-screen"_s, u"--size"_s, u"1920x1080"_s, u"--run-forever"_s});
    } else if (phase == Phase::SleepCountdown) {
        captureBaselineChannels();
    } else if (phase == Phase::Sleep) {
        auto call = QDBusMessage::createMethodCall(u"org.freedesktop.login1"_s, u"/org/freedesktop/login1"_s,
            u"org.freedesktop.login1.Manager"_s, u"Suspend"_s);
        call << true;
        auto* watcher = new QDBusPendingCallWatcher(QDBusConnection::systemBus().asyncCall(call, 30000), this);
        connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, watcher] {
            const auto reply = watcher->reply();
            watcher->deleteLater();
            if (m_phase == Phase::Sleep && reply.type() == QDBusMessage::ErrorMessage
                && !m_session.observeSleepGap()) {
                record(u"suspend_failed"_s, {{u"error"_s, reply.errorMessage()}});
                stop(u"suspend_request_failed"_s);
            }
        });
    }
}

void TelemetryValidationRun::tick()
{
    if (m_phase == Phase::Sleep && m_session.observeSleepGap())
        return;
    const auto elapsed = m_elapsed.elapsed();
    const auto phaseMs = phaseDurationMs();
    const auto percent = static_cast<int>(m_phase) * 10
        + static_cast<int>(std::clamp(elapsed * 10 / std::max(qint64{1}, phaseMs), qint64{0}, qint64{9}));
    emit progressChanged(phaseLabel(), percent);
    if (m_phase == Phase::Waiting) {
        const auto sources = m_monitoring.snapshot();
        const bool ready = !sources.isEmpty() && std::ranges::none_of(sources, [](const auto& source) {
            return source.state == MonitoringStatus::State::Discovering || source.state == MonitoringStatus::State::Waiting;
        });
        if ((ready && elapsed >= 1000) || elapsed >= phaseMs) {
            if (!ready)
                m_partialReasons.append(u"source_readiness_timeout"_s);
            captureBaselineChannels();
            enter(Phase::Idle);
        }
        return;
    }
    if (m_phase != Phase::Sleep && m_phase != Phase::SleepCountdown && m_phase != Phase::Saving
        && !m_baselinePending && !m_referencePending && (elapsed - m_lastReferenceMs >= 1500 || m_pendingResumeSmart))
        pollReferences(std::exchange(m_pendingResumeSmart, false));
    if ((m_phase == Phase::Idle || m_phase == Phase::CpuRecovery || m_phase == Phase::Gpu)
        && !m_options.gpu.isEmpty()) {
        const auto selected = std::ranges::find_if(m_options.inventory.gpus, [this](const auto& item) {
            return item.pciAddress == m_options.gpu;
        });
        if (selected != m_options.inventory.gpus.cend()) {
            const auto busy = sysfsInput::readFile(selected->busyPath, 100).data.trimmed();
            bool valid = false;
            const auto number = busy.toDouble(&valid);
            if (valid && number >= 0 && number <= 100) {
                if (m_phase != Phase::Gpu)
                    m_gpuIdlePeak = std::max(m_gpuIdlePeak, number);
                else if (m_gpuWorkStartNs > 0)
                    m_gpuLoadPeak = std::max(m_gpuLoadPeak, number);
                record(u"gpu_activity"_s, {{u"pci_address"_s, m_options.gpu}, {u"percent"_s, number}});
            }
        }
    }
    if (m_phase == Phase::Cpu && !m_cpuConfirmed && m_cpu->activeConfirmed()) {
        m_cpuConfirmed = true;
        record(u"cpu_workload_started"_s, {{u"threads"_s, m_cpu->threadCount()}});
    }
    if (elapsed < phaseMs)
        return;
    switch (m_phase) {
    case Phase::Idle:
        if (!m_baselinePending)
            enter(Phase::Cpu);
        break;
    case Phase::Cpu: enter(Phase::CpuRecovery); break;
    case Phase::CpuRecovery:
        enter(m_options.gpu.isEmpty() ? Phase::GpuRecovery : Phase::Gpu);
        break;
    case Phase::Gpu:
        if (m_gpu.state() != QProcess::NotRunning)
            m_gpu.kill();
        enter(Phase::GpuRecovery);
        break;
    case Phase::GpuRecovery:
        if (m_options.sleep)
            enter(Phase::SleepCountdown);
        else
            stop(u"completed"_s);
        break;
    case Phase::SleepCountdown: enter(Phase::Sleep); break;
    case Phase::Sleep: stop(u"sleep_or_wake_signal_timeout"_s); break;
    case Phase::Resume: stop(u"completed"_s); break;
    case Phase::Waiting:
    case Phase::Saving: break;
    }
}

void TelemetryValidationRun::exportBaseline()
{
    struct Baseline {
        QByteArray report;
        QJsonArray before;
        QJsonArray after;
        QList<ValidationSmartChannel> channels;
    };
    m_baselinePending = true;
    auto* watcher = new QFutureWatcher<Baseline>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher] {
        auto result = watcher->result();
        watcher->deleteLater();
        if (m_phase == Phase::Saving)
            return;
        auto ordinary = std::move(result.after);
        authorizeSmartReferences(std::move(ordinary), [this, result = std::move(result)](QJsonArray after) {
            m_baselinePending = false;
            const QDir directory(m_session.recordingDirectory());
            QString error;
            const bool savedReport = save(directory.filePath(u"diagnostic-report.json"_s), result.report, error);
            if (!error.isEmpty())
                m_outputError = diagnosticOutputError(QFileInfo(directory.path()).absolutePath(), error);
            record(u"diagnostic_export"_s, {{u"saved"_s, savedReport}, {u"smart_before"_s, result.before},
                {u"smart_after"_s, after}});
            compareSmart(result.before, result.channels, u"before_export"_s);
            compareSmart(after, result.channels, u"after_export"_s);
            if (!savedReport)
                m_partialReasons.append(u"diagnostic_export_failed"_s);
        });
    });
    // SMART is sampled before the model snapshot and again just after export.
    auto* before = new QFutureWatcher<QJsonArray>(watcher);
    connect(before, &QFutureWatcherBase::finished, watcher, [this, before, watcher] {
        auto first = before->result();
        before->deleteLater();
        if (m_phase == Phase::Saving)
            return;
        authorizeSmartReferences(std::move(first), [this, watcher](QJsonArray first) {
            std::shared_ptr<const DiagnosticSnapshot> snapshot;
            QList<ValidationSmartChannel> channels;
            try {
                snapshot = m_snapshot();
                if (!m_options.inventory.nvmeControllers.isEmpty())
                    channels = smartChannels(m_monitoring);
            } catch (const std::exception& error) {
                record(u"snapshot_error"_s, {{u"message"_s, QString::fromLocal8Bit(error.what())}});
            }
            watcher->setFuture(QtConcurrent::run([snapshot, cancelled = m_cancelled, options = m_options,
                                                 preflight = m_preflight, first = std::move(first), channels = std::move(channels)] {
                const auto isCancelled = [&] { return cancelled->load(); };
                QByteArray report;
                if (snapshot) {
                    try {
                        report = buildDiagnosticReport(*snapshot, {}, isCancelled).json;
                    } catch (const std::exception&) {
                        return Baseline{{}, first, {}, channels};
                    }
                }
                auto after = isCancelled() ? QJsonArray{} : smartReferences(options, preflight, isCancelled);
                return Baseline{report, first, std::move(after), channels};
            }));
        });
    });
    before->setFuture(QtConcurrent::run([cancelled = m_cancelled, options = m_options, preflight = m_preflight] {
        return smartReferences(options, preflight, [&] { return cancelled->load(); });
    }));
}

void TelemetryValidationRun::authorizeSmartReferences(QJsonArray reads, std::function<void(QJsonArray)> completed)
{
    const auto devices = validationSmartProtectedDevices(reads);
    if (!m_nvmeSmart || devices.isEmpty()) {
        completed(mergeValidationSmartReads(std::move(reads), {}, m_nvmeSmartError));
        return;
    }
    m_nvmeSmart->requestReads(devices, [this, reads = std::move(reads), completed = std::move(completed)]
        (const QJsonArray& privileged, const QString& error) {
        if (!m_stopReason.isEmpty() || m_phase == Phase::Saving)
            return;
        if (!error.isEmpty()) {
            m_nvmeSmartError = error;
            record(u"nvme_smart_session_ended"_s, {{u"reason"_s, error}});
            m_partialReasons.append(u"nvme_smart_session_ended"_s);
            m_nvmeSmart->deleteLater();
            m_nvmeSmart = nullptr;
        }
        completed(mergeValidationSmartReads(reads, privileged, error));
    });
}

void TelemetryValidationRun::pollReferences(bool smartAtResume)
{
    m_referencePending = true;
    m_lastReferenceMs = m_elapsed.elapsed();
    const auto frequencyEpoch = m_frequencyEpoch;
    const bool skipOrdinaryCpu = m_turbostat || m_referenceCpuUnavailable;
    if (m_turbostat && m_turbostatPhase.isEmpty() && !m_referenceCpuUnavailable) {
        m_turbostatPhase = phaseName();
        m_turbostatFrequencyEpoch = frequencyEpoch;
        m_turbostat->requestSample();
    }
    auto* watcher = new QFutureWatcher<QJsonObject>(this);
    const auto phase = phaseName();
    connect(watcher, &QFutureWatcherBase::finished, this, [this, phase, frequencyEpoch, watcher] {
        auto result = watcher->result();
        watcher->deleteLater();
        if (result.isEmpty() || m_phase == Phase::Saving) {
            m_referencePending = false;
            return;
        }
        result.insert(u"requested_in_phase"_s, phase);
        compareReferences(result);
        if (frequencyEpoch == m_frequencyEpoch)
            queueFrequencyReferences(result);
        if (!result.contains(u"smart_at_resume"_s)) {
            m_referencePending = false;
            record(u"external_references"_s, result);
            return;
        }
        auto ordinary = result.value(u"smart_at_resume"_s).toArray();
        authorizeSmartReferences(std::move(ordinary), [this, result = std::move(result)](QJsonArray smart) mutable {
            m_referencePending = false;
            compareSmart(smart, smartChannels(m_monitoring), u"after_resume"_s);
            result.insert(u"smart_at_resume"_s, smart);
            record(u"external_references"_s, result);
        });
    });
    watcher->setFuture(QtConcurrent::run([cancelled = m_cancelled, options = m_options, preflight = m_preflight,
                                        smartAtResume, cpu = skipOrdinaryCpu, gpu = m_referenceGpuUnavailable] {
        return readReferences(options, preflight, smartAtResume, cpu, gpu, [&] { return cancelled->load(); });
    }));
}

void TelemetryValidationRun::captureBaselineChannels()
{
    m_capturedBaseline = true;
    for (const auto& source : m_monitoring.snapshot()) {
        const auto interval = m_sources.interval(source.id).value_or(1000ms).count();
        for (const auto& item : source.channels) {
            auto& channel = m_channels[item.id];
            channel.before = item.fresh ? u"available"_s : u"unavailable"_s;
            channel.lastReason = MonitoringStatus::reasonCode(item.reason);
            channel.intervalMs = interval;
            channel.staticValue = item.staticReading;
            channel.cached = item.cachedSnapshot;
            channel.intervalValue = isInterval(item.id);
            if (item.lastReading) {
                channel.cacheBefore = item.lastReading->udisksSmartCacheTime.value_or(item.lastReading->receivedAt);
            }
            if (item.logicalCpu)
                m_logicalCpu.insert(item.id, *item.logicalCpu);
            if (item.fresh && !channel.staticValue)
                m_resumeWindowMs = std::max<qint64>(m_resumeWindowMs, interval * (channel.intervalValue ? 3 : 2) + 2000);
        }
    }
}

bool TelemetryValidationRun::afterResume(Clock::time_point sampledAt) const
{
    return m_phase == Phase::Resume && m_realSleep && sampledAt >= m_resume;
}

void TelemetryValidationRun::observeBatch(const SensorReadingBatch& batch)
{
    if (!m_sources.isCurrent(batch.source) || !batch.telemetry || m_phase == Phase::Saving)
        return;
    for (const auto& query : batch.telemetry->queries) {
        if (!query.sensor || !isInterval(*query.sensor))
            continue;
        const auto data = query.result;
        const auto pair = data.value(u"pair"_s).toArray();
        if (pair.size() != 2)
            continue;
        const auto first = pair[0].toObject();
        const auto last = pair[1].toObject();
        const auto start = first.value(u"monotonic_ns"_s).toString().toLongLong();
        const auto end = last.value(u"monotonic_ns"_s).toString().toLongLong();
        const auto rawStart = first.value(u"monotonic_raw_ns"_s).toString().toLongLong();
        const auto rawEnd = last.value(u"monotonic_raw_ns"_s).toString().toLongLong();
        const auto it = std::ranges::find_if(batch.samples, [&](const auto& sample) { return sample.id == *query.sensor; });
        if (it == batch.samples.end() || !it->reading.isFresh() || !it->reading.sampledAt)
            continue;
        const auto offset = ns(Clock::now()) - rawNs();
        if ((start > 0 && end > start) || (rawStart > 0 && rawEnd > rawStart)) {
            const auto window = CounterWindow{start > 0 ? start : rawStart + offset,
                end > 0 ? end : rawEnd + offset, ns(*it->reading.sampledAt)};
            m_counterWindows.insert(*query.sensor, window);
            // RDPRU emits the shared pair on the effective-frequency query only.
            if (data.value(u"api"_s).toString() == u"linux-hw-monitor-rdpru" && query.sensor->quantity == u"effective-frequency") {
                const auto cpu = m_logicalCpu.value(*query.sensor, -1);
                for (auto channel = m_logicalCpu.cbegin(); cpu >= 0 && channel != m_logicalCpu.cend(); ++channel) {
                    const auto& id = channel.key();
                    if (channel.value() != cpu || id.source != query.sensor->source || id.quantity != u"busy-frequency")
                        continue;
                    const auto busy = std::ranges::find_if(batch.samples, [&](const auto& sample) { return sample.id == id; });
                    if (busy != batch.samples.end() && busy->reading.isFresh() && busy->reading.sampledAt)
                        m_counterWindows.insert(id, {window.startNs, window.endNs, ns(*busy->reading.sampledAt)});
                }
            }
        }
        if (query.sensor->source == u"rapl-power" && end > start) {
            bool beforeValid = false;
            bool afterValid = false;
            const auto before = first.value(u"count"_s).toString().toULongLong(&beforeValid);
            const auto after = last.value(u"count"_s).toString().toULongLong(&afterValid);
            const auto unit = data.value(u"amount_per_count_joules"_s).toDouble();
            if (beforeValid && afterValid && after >= before && unit > 0 && it->reading.value) {
                const auto ticks = static_cast<long double>(after - before);
                if (data.value(u"api"_s).toString() != u"powercap_energy_uj") {
                    const auto delta = [&](const QString& key) {
                        const auto from = first.value(key).toString().toULongLong();
                        const auto to = last.value(key).toString().toULongLong();
                        return to >= from ? to - from : quint64{0};
                    };
                    const auto enabled = delta(u"enabled_ns"_s);
                    const auto running = delta(u"running_ns"_s);
                    if (running == 0 || enabled != running)
                        continue;
                }
                const auto calculated = static_cast<double>(ticks * static_cast<long double>(unit) * 1e9L
                    / static_cast<long double>(end - start));
                auto& channel = m_channels[*query.sensor];
                ++channel.comparisons;
                channel.maxDifference = std::max(channel.maxDifference, std::abs(calculated - *it->reading.value));
            }
        }
    }
}

void TelemetryValidationRun::observeReadings(const QList<AcceptedSensorReading>& readings)
{
    if (m_phase == Phase::Saving)
        return;
    const auto cutoff = ns(Clock::now() - 8s);
    bool frequencyAccepted = false;
    for (const auto& accepted : readings) {
        const auto& sample = accepted.reading;
        const auto& id = accepted.id;
        auto value = sample.value;
        if (!value && id.source == u"nvidia-nvml" && id.channel == u"pstate") {
            const auto* storage = sample.storageValue();
            const auto* state = storage ? std::get_if<LocalizedText>(&storage->value) : nullptr;
            bool valid = false;
            if (state && state->source == "P%1") {
                const auto number = state->argument.toDouble(&valid);
                if (valid)
                    value = number;
            }
        }
        if (value && sample.isFresh() && sample.sampledAt && accepted.kind == AcceptedReadingKind::Live) {
            const auto sampleNs = ns(*sample.sampledAt);
            if (id.source == u"nvidia-nvml")
                m_recent.append({id, *value, sampleNs});
            if (isFrequency(id) && m_phase != Phase::Sleep) {
                const auto window = m_counterWindows.value(id);
                if (sampleNs == window.acceptedNs && window.startNs > 0 && window.endNs > window.startNs
                    && (!m_realSleep || window.startNs >= ns(m_resume))) {
                    auto& endpoints = m_frequencyEndpoints[id];
                    endpoints.removeIf([cutoff](const auto& entry) { return entry.window.acceptedNs < cutoff; });
                    endpoints.append({window, *value});
                    frequencyAccepted = true;
                }
            }
        }
        if (m_phase != Phase::Resume || !m_realSleep)
            continue;
        auto& result = m_channels[id];
        if (result.before.isEmpty()) {
            result.before = u"discovered_after_resume"_s;
            result.intervalMs = m_sources.interval(id.source).value_or(1000ms).count();
            result.intervalValue = isInterval(id);
            result.cached = accepted.kind == AcceptedReadingKind::Snapshot;
        }
        result.lastReason = MonitoringStatus::reasonCode(sample.availabilityReason);
        if (result.cached) {
            const auto updated = sample.udisksSmartCacheTime.value_or(sample.receivedAt);
            if (sample.isFresh() && updated.isValid() && updated > result.cacheBefore && updated.toSecsSinceEpoch() >= m_resumeUtc.toSecsSinceEpoch()
                && !result.cacheResumeMs)
                result.cacheResumeMs = m_elapsed.elapsed();
            if (accepted.kind == AcceptedReadingKind::Snapshot && sample.isFresh() && !result.resumeMs)
                result.resumeMs = m_elapsed.elapsed();
            continue;
        }
        if (result.staticValue || !sample.sampledAt || !afterResume(*sample.sampledAt) || !sample.isFresh()
            || accepted.kind != AcceptedReadingKind::Live || result.resumeMs)
            continue;
        if (result.intervalValue) {
            // Explicit hardware counter pairs carry their own boundary evidence.
            if (id.source == u"rapl-power" || isFrequency(id)) {
                const auto pair = m_counterWindows.value(id);
                if (pair.acceptedNs != ns(*sample.sampledAt) || pair.startNs < ns(m_resume))
                    continue;
            } else {
                const auto at = ns(*sample.sampledAt);
                if (!result.firstPostResumeSampleNs)
                    result.firstPostResumeSampleNs = at;
                if (at <= *result.firstPostResumeSampleNs)
                    continue;
            }
        }
        result.resumeMs = m_elapsed.elapsed();
    }
    m_recent.removeIf([cutoff](const auto& entry) { return entry.atNs < cutoff; });
    if (frequencyAccepted)
        matchFrequencyReferences();
}

void TelemetryValidationRun::observeSleep(bool sleeping, bool actualGap)
{
    if (sleeping) {
        if (m_phase != Phase::Sleep) {
            stop(u"unexpected_sleep"_s);
            return;
        }
        captureBaselineChannels();
        m_sleepStarted = true;
        return;
    }
    if (m_phase != Phase::Sleep || (!m_sleepStarted && !actualGap))
        return;
    if (!actualGap) {
        stop(u"sleep_not_observed"_s);
        return;
    }
    m_realSleep = true;
    m_resume = Clock::now();
    m_resumeUtc = QDateTime::currentDateTimeUtc();
    m_counterWindows.clear();
    m_referenceCpuUnavailable = false;
    m_referenceGpuUnavailable = false;
    m_pendingResumeSmart = true;
    enter(Phase::Resume);
}

void TelemetryValidationRun::compare(const SensorId& id, const QString& reference, double value, qint64 atNs, qint64 maxGapNs)
{
    const Endpoint* nearest = nullptr;
    auto distance = maxGapNs;
    for (const auto& item : m_recent) {
        if (item.id != id)
            continue;
        const auto separation = std::abs(atNs - item.atNs);
        if (separation > distance)
            continue;
        distance = separation;
        nearest = &item;
    }
    if (!nearest)
        return;
    auto& channel = m_channels[id];
    ++channel.comparisons;
    channel.maxDifference = std::max(channel.maxDifference, std::abs(nearest->value - value));
    record(u"reference_pair"_s, {{u"sensor_id"_s, sensorKey(id)}, {u"reference"_s, reference},
        {u"lhm"_s, nearest->value}, {u"reference_value"_s, value},
        {u"offset_ns"_s, QString::number(nearest->atNs - atNs)}, {u"overlap_ns"_s, QJsonValue(QJsonValue::Null)}});
}

void TelemetryValidationRun::compareReferences(const QJsonObject& record)
{
    const auto nvidia = record.value(u"nvidia_smi"_s).toArray();
    if (!nvidia.isEmpty()) {
        const auto sample = nvidia.last().toObject();
        m_referenceGpuUnavailable = sample.value(u"status"_s).toString() != u"read";
        const auto fields = sample.value(u"fields"_s).toString().split(u',');
        const auto values = sample.value(u"stdout"_s).toString().trimmed().split(u',');
        if (!m_referenceGpuUnavailable && fields.size() == values.size() && values[0].trimmed().startsWith(u"GPU-")) {
            m_gpuComponent = u"gpu/"_s + values[0].trimmed();
            const auto start = sample.value(u"start_monotonic_ns"_s).toString().toLongLong();
            const auto end = sample.value(u"end_monotonic_ns"_s).toString().toLongLong();
            const auto samplePhase = record.value(u"requested_in_phase"_s).toString();
            double instantPower = -1;
            double averagePower = -1;
            double enforcedLimit = -1;
            for (qsizetype index = 2; index < fields.size(); ++index) {
                QString value = values[index].trimmed();
                SensorId id{u"nvidia-nvml"_s, m_gpuComponent, {}, {}};
                const auto& field = fields[index];
                if (field == u"pstate") {
                    id.channel = u"pstate"_s;
                    id.quantity = u"gpu-performance"_s;
                    if (value.startsWith(u'P'))
                        value.remove(0, 1);
                } else if (field == u"utilization.gpu") {
                    id.channel = u"gpu"_s;
                    id.quantity = u"gpu-utilization"_s;
                } else {
                    id.channel = field == u"enforced.power.limit" ? u"limit-enforced"_s
                        : field == u"power.draw.average" ? u"gpu-average-1s"_s : u"gpu_power"_s;
                    id.quantity = u"power"_s;
                }
                bool numeric = false;
                const auto number = value.toDouble(&numeric);
                if (!numeric) {
                    this->record(u"reference_field_unavailable"_s, {{u"field"_s, field}, {u"value"_s, value}});
                    continue;
                }
                if (field == u"power.draw.instant")
                    instantPower = number;
                else if (field == u"power.draw.average")
                    averagePower = number;
                else if (field == u"enforced.power.limit")
                    enforcedLimit = number;
                if (field == u"utilization.gpu" && samplePhase == phaseName()) {
                    if (m_phase == Phase::Idle || m_phase == Phase::CpuRecovery)
                        m_gpuIdlePeak = std::max(m_gpuIdlePeak, number);
                    else if (m_phase == Phase::Gpu && m_gpuWorkStartNs > 0 && start >= m_gpuWorkStartNs)
                        m_gpuLoadPeak = std::max(m_gpuLoadPeak, number);
                }
                // Averaged driver power is a different measurement from an instantaneous sample.
                if (field != u"power.draw")
                    compare(id, field, number, start + (end - start) / 2, 1000000000);
            }
            const bool instantShare = m_channels.contains({u"nvidia-nvml"_s, m_gpuComponent, u"gpu_power"_s, u"power"_s});
            const auto power = instantShare ? instantPower : averagePower;
            if (power >= 0 && enforcedLimit > 0) {
                compare({u"nvidia-nvml"_s, m_gpuComponent, u"share-enforced-limit"_s, u"power"_s},
                    instantShare ? u"nvidia-smi/instant_power_divided_by_enforced_limit"_s
                                 : u"nvidia-smi/average_power_divided_by_enforced_limit"_s,
                    100 * power / enforcedLimit, start + (end - start) / 2, 1000000000);
            }
        }
    }
}

void TelemetryValidationRun::queueFrequencyReferences(const QJsonObject& record)
{
    const auto samples = record.value(u"turbostat"_s).toArray();
    if (samples.isEmpty() || m_phase == Phase::Sleep)
        return;
    const auto sample = samples.last().toObject();
    const auto status = sample.value(u"status"_s).toString();
    if (status == u"suspend_boundary")
        return;
    m_referenceCpuUnavailable = status != u"read";
    if (m_referenceCpuUnavailable)
        return;
    const auto startNs = sample.value(u"start_monotonic_ns"_s).toString().toLongLong();
    if (startNs <= 0 || (m_realSleep && startNs < ns(m_resume)))
        return;
    const auto started = QDateTime::fromString(sample.value(u"started_utc"_s).toString(), Qt::ISODateWithMs);
    const auto phase = record.value(u"requested_in_phase"_s).toString();
    static const QRegularExpression space(u"\\s+"_s);
    QStringList headings;
    for (const auto& line : sample.value(u"stdout"_s).toString().split(u'\n', Qt::SkipEmptyParts)) {
        const auto columns = line.trimmed().split(space);
        if (columns.contains(u"CPU"_s)) {
            headings = columns;
            continue;
        }
        const auto cpuColumn = headings.indexOf(u"CPU"_s);
        if (cpuColumn < 0 || columns.size() != headings.size())
            continue;
        bool validCpu = false;
        const auto cpu = columns[cpuColumn].toInt(&validCpu);
        const auto timeColumn = headings.indexOf(u"Time_Of_Day_Seconds"_s);
        bool validTime = false;
        const auto time = timeColumn >= 0 ? columns[timeColumn].toDouble(&validTime) : 0.0;
        if (!validCpu || !validTime || !started.isValid())
            continue;
        const auto offsetSeconds = time - static_cast<double>(started.toMSecsSinceEpoch()) / 1000.0;
        if (!std::isfinite(offsetSeconds) || offsetSeconds <= 0 || offsetSeconds > 4)
            continue;
        const auto end = startNs + static_cast<qint64>(offsetSeconds * 1e9);
        const auto start = end - 1000000000;
        if (start <= 0 || (m_realSleep && start < ns(m_resume)))
            continue;
        for (auto channel = m_logicalCpu.cbegin(); channel != m_logicalCpu.cend(); ++channel) {
            if (channel.value() != cpu)
                continue;
            const auto& id = channel.key();
            const auto field = id.quantity == u"effective-frequency" ? u"Avg_MHz"_s
                : id.quantity == u"busy-frequency" ? u"Bzy_MHz"_s : QString{};
            const auto column = headings.indexOf(field);
            if (column < 0)
                continue;
            bool valid = false;
            const auto value = columns[column].toDouble(&valid);
            if (valid && std::isfinite(value))
                m_frequencyReferences.append({id, phase, value, start, end});
        }
    }
    matchFrequencyReferences();
}

void TelemetryValidationRun::matchFrequencyReferences()
{
    const auto cutoff = ns(Clock::now() - 8s);
    m_frequencyReferences.removeIf([&](const FrequencyReference& reference) {
        const auto endpoints = m_frequencyEndpoints.constFind(reference.id);
        if (endpoints == m_frequencyEndpoints.cend())
            return reference.endNs < cutoff;
        const FrequencyEndpoint* best = nullptr;
        qint64 bestOverlap = 0;
        bool bracketed = false;
        for (const auto& endpoint : endpoints.value()) {
            const auto& window = endpoint.window;
            if (window.acceptedNs < cutoff)
                continue;
            bracketed |= window.endNs >= reference.endNs;
            const auto span = std::max(reference.endNs - reference.startNs, window.endNs - window.startNs);
            const auto overlap = std::min(reference.endNs, window.endNs) - std::max(reference.startNs, window.startNs);
            if (overlap >= span * 3 / 4 && overlap > bestOverlap) {
                best = &endpoint;
                bestOverlap = overlap;
            }
        }
        // A reference can finish before the overlapping LHM window is published.
        if (!best && !bracketed && reference.endNs >= cutoff)
            return false;
        if (best) {
            auto& channel = m_channels[reference.id];
            ++channel.comparisons;
            channel.maxDifference = std::max(channel.maxDifference, std::abs(best->value - reference.value));
            record(u"reference_pair"_s, {{u"sensor_id"_s, sensorKey(reference.id)},
                {u"reference"_s, reference.id.quantity == u"effective-frequency" ? u"turbostat/Avg_MHz"_s : u"turbostat/Bzy_MHz"_s},
                {u"requested_in_phase"_s, reference.phase}, {u"lhm"_s, best->value}, {u"reference_value"_s, reference.value},
                {u"offset_ns"_s, QString::number(best->window.endNs - reference.endNs)},
                {u"overlap_ns"_s, QString::number(bestOverlap)},
                {u"lhm_start_monotonic_ns"_s, QString::number(best->window.startNs)},
                {u"lhm_end_monotonic_ns"_s, QString::number(best->window.endNs)},
                {u"reference_start_monotonic_ns"_s, QString::number(reference.startNs)},
                {u"reference_end_monotonic_ns"_s, QString::number(reference.endNs)}});
        }
        return true;
    });
}

std::optional<ValidationSmartComparison> compareValidationSmartChannel(const ValidationSmartChannel& channel,
                                                                       const QJsonObject& data)
{
    static const QHash<QString, QString> smartKeys{{u"SmartPowerOnHours"_s, u"power_on_hours"_s},
        {u"avail_spare"_s, u"avail_spare"_s}, {u"spare_thresh"_s, u"spare_thresh"_s},
        {u"percent_remaining"_s, u"percent_used"_s}, {u"total_data_read"_s, u"data_units_read"_s},
        {u"total_data_written"_s, u"data_units_written"_s}, {u"ctrl_busy_time"_s, u"controller_busy_time"_s},
        {u"power_cycles"_s, u"power_cycles"_s}, {u"unsafe_shutdowns"_s, u"unsafe_shutdowns"_s},
        {u"media_errors"_s, u"media_errors"_s}, {u"num_err_log_entries"_s, u"num_err_log_entries"_s},
        {u"warning_temp_time"_s, u"warning_temp_time"_s}, {u"critical_temp_time"_s, u"critical_comp_time"_s}};
    const auto& name = channel.id.channel;
    const bool temperature = channel.id.quantity == u"temperature";
    QString key = smartKeys.value(name);
    if (temperature && name == u"temp1") {
        key = u"temperature"_s;
    } else if (temperature && name.startsWith(u"temp")) {
        bool valid = false;
        const auto index = name.sliced(4).toInt(&valid);
        if (valid && index >= 2 && index <= 9)
            key = u"temperature_sensor_%1"_s.arg(index - 1);
    }
    if (key.isEmpty())
        return std::nullopt;

    const auto value = data.value(key);
    const bool endurance = name == u"percent_remaining";
    const bool bytes = key.startsWith(u"data_units_");
    constexpr quint64 bytesPerDataUnit = 512000;
    if (const auto* counter = std::get_if<quint64>(&channel.value)) {
        const auto integer = value.toInteger(-1);
        bool valid = integer >= 0;
        auto external = valid ? static_cast<quint64>(integer) : value.toString().toULongLong(&valid);
        if (!valid || temperature || (bytes && external > std::numeric_limits<quint64>::max() / bytesPerDataUnit))
            return std::nullopt;
        if (endurance)
            external = 100 - std::min<quint64>(100, external);
        else if (bytes)
            external *= bytesPerDataUnit;
        const auto jsonCounter = [](quint64 counterValue) -> QJsonValue {
            if (counterValue <= static_cast<quint64>(std::numeric_limits<qint64>::max()))
                return static_cast<qint64>(counterValue);
            return QString::number(counterValue);
        };
        const auto difference = std::max(*counter, external) - std::min(*counter, external);
        return ValidationSmartComparison{key, jsonCounter(*counter), jsonCounter(external), static_cast<double>(difference)};
    }

    bool valid = value.isDouble();
    auto external = valid ? value.toDouble() : value.toString().toDouble(&valid);
    if (!valid || !std::isfinite(external) || (temperature && external <= 0))
        return std::nullopt;
    if (temperature)
        external -= 273.15;
    else if (endurance)
        external = std::max(0.0, 100 - external);
    else if (bytes)
        external *= bytesPerDataUnit;
    const auto lhm = std::get<double>(channel.value);
    return ValidationSmartComparison{key, lhm, external, std::abs(lhm - external)};
}

void TelemetryValidationRun::compareSmart(const QJsonArray& references, const QList<ValidationSmartChannel>& channels,
                                         const QString& boundary)
{
    for (const auto& item : references) {
        const auto reference = item.toObject();
        if (reference.value(u"status"_s).toString() != u"read") {
            const auto name = QFileInfo(reference.value(u"device"_s).toString()).fileName();
            const auto reason = u"nvme_smart_read_unavailable/"_s + name;
            if (!m_partialReasons.contains(reason))
                m_partialReasons.append(reason);
            continue;
        }
        const auto pci = reference.value(u"pci_address"_s).toString();
        const auto started = QDateTime::fromString(reference.value(u"started_utc"_s).toString(), Qt::ISODateWithMs);
        const auto data = QJsonDocument::fromJson(reference.value(u"stdout"_s).toString().toUtf8()).object();
        if (pci.isEmpty() || data.isEmpty())
            continue;
        for (const auto& channel : channels) {
            if (channel.pci != pci)
                continue;
            const auto comparison = compareValidationSmartChannel(channel, data);
            if (!comparison)
                continue;
            const auto age = channel.at.isValid() && started.isValid() ? QJsonValue(channel.at.msecsTo(started))
                : QJsonValue(QJsonValue::Null);
            auto& result = m_channels[channel.id];
            ++result.comparisons;
            result.maxDifference = std::max(result.maxDifference, comparison->absoluteDifference);
            m_smartCompared = true;
            record(u"nvme_reference_pair"_s, {{u"sensor_id"_s, sensorKey(channel.id)}, {u"pci_address"_s, pci},
                {u"boundary"_s, boundary}, {u"field"_s, comparison->field}, {u"lhm"_s, comparison->lhm},
                {u"reference_value"_s, comparison->reference}, {u"lhm_sample_age_ms"_s, age}});
        }
    }
}

void TelemetryValidationRun::stop(const QString& reason)
{
    if (m_phase == Phase::Saving)
        return;
    m_timer.stop();
    m_stopPhase = phaseName();
    m_stopReason = reason;
    if (m_nvmeSmart) {
        m_nvmeSmart->deleteLater();
        m_nvmeSmart = nullptr;
    }
    if (m_turbostat) {
        m_turbostat->disconnect(this);
        m_turbostat->deleteLater();
        m_turbostat = nullptr;
    }
    m_cancelled->store(true);
    if (m_gpu.state() != QProcess::NotRunning) {
        m_gpu.kill();
        m_gpu.waitForFinished(300);
    }
    if (!m_capturedBaseline)
        captureBaselineChannels();
    QJsonArray channels;
    for (auto entry = m_channels.cbegin(); entry != m_channels.cend(); ++entry) {
        const auto& channel = entry.value();
        QString resume;
        if (!m_options.sleep)
            resume = u"sleep_not_requested"_s;
        else if (!m_realSleep)
            resume = u"sleep_not_observed"_s;
        else if (channel.staticValue)
            resume = u"static_snapshot"_s;
        else if (channel.cached)
            resume = channel.cacheResumeMs ? u"new_cache"_s : channel.resumeMs ? u"same_cache"_s : u"cache_not_observed"_s;
        else if (channel.resumeMs)
            resume = channel.intervalValue ? u"post_resume_interval"_s : u"fresh"_s;
        else if (channel.before == u"unavailable")
            resume = u"unavailable_before_sleep"_s;
        else {
            resume = u"no_fresh_reading"_s;
            if (!m_partialReasons.contains(u"some_channels_did_not_recover"_s))
                m_partialReasons.append(u"some_channels_did_not_recover"_s);
        }
        channels.append(QJsonObject{{u"sensor_id"_s, sensorKey(entry.key())}, {u"before"_s, channel.before},
            {u"poll_interval_ms"_s, channel.intervalMs}, {u"resume"_s, resume}, {u"last_availability_reason"_s, channel.lastReason},
            {u"first_reading_ms"_s, channel.resumeMs ? QJsonValue(*channel.resumeMs) : QJsonValue(QJsonValue::Null)},
            {u"first_new_cache_ms"_s, channel.cacheResumeMs ? QJsonValue(*channel.cacheResumeMs) : QJsonValue(QJsonValue::Null)},
            {u"cache_time_before"_s, channel.cacheBefore.toString(Qt::ISODateWithMs)},
            {u"external_or_counter_pairs"_s, channel.comparisons},
            {u"max_absolute_difference"_s, channel.comparisons > 0 ? QJsonValue(channel.maxDifference) : QJsonValue(QJsonValue::Null)}});
    }
    enter(Phase::Saving);
    for (const auto& tool : m_preflight.utilities) {
        if (tool.state == ValidationUtilityState::Missing || tool.state == ValidationUtilityState::Unavailable)
            m_partialReasons.append(u"utility_unavailable/"_s + tool.name);
    }
    if (!m_options.inventory.nvmeControllers.isEmpty() && !m_smartCompared)
        m_partialReasons.append(u"nvme_smart_comparison_unavailable"_s);
    if (m_referenceCpuUnavailable)
        m_partialReasons.append(u"turbostat_reference_unavailable"_s);
    if (m_referenceGpuUnavailable)
        m_partialReasons.append(u"nvidia_smi_reference_unavailable"_s);
    const auto result = QJsonObject{{u"schema_version"_s, 1}, {u"reason"_s, reason}, {u"stop_phase"_s, m_stopPhase},
        {u"sleep_requested"_s, m_options.sleep}, {u"sleep_observed"_s, m_realSleep}, {u"cpu_confirmed"_s, m_cpuConfirmed},
        {u"gpu_confirmed"_s, m_gpuConfirmed}, {u"partial_reasons"_s, QJsonArray::fromStringList(m_partialReasons)},
        {u"channels"_s, channels}};
    const QDir directory(m_session.recordingDirectory());
    QString error;
    if (!save(directory.filePath(u"telemetry-validation.json"_s), QJsonDocument(result).toJson(), error)) {
        if (!error.isEmpty())
            m_outputError = diagnosticOutputError(QFileInfo(directory.path()).absolutePath(), error);
        m_partialReasons.append(u"validation_summary_save_failed"_s);
        record(u"summary_save_failed"_s, result);
    }
    m_session.finish(reason == u"completed" && !m_partialReasons.isEmpty() ? u"validation_partial"_s : reason,
        reason != u"completed" || !m_partialReasons.isEmpty());
}
}
