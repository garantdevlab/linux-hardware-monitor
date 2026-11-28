#include "app/DiagnosticLoadPhases.h"
#include "app/DiagnosticAmdTelemetry.h"
#include "app/DiagnosticCpuLoad.h"
#include "app/DiagnosticInventory.h"
#include "app/DiagnosticLoadGpuProtocol.h"
#include "sensors/SysfsInput.h"
#include "sensors/SystemTelemetrySource.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QProcess>
#include <QScopeGuard>
#include <algorithm>
#include <array>
#include <chrono>
#include <thread>
#include <vector>

namespace lhm {
namespace {
using namespace Qt::StringLiterals;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Ns = std::chrono::nanoseconds;

constexpr auto cpuLimit = 2600ms;
constexpr auto settleTime = 1s;
constexpr int noticeableActivity = 15;
constexpr int noticeableThreadActivity = 50;

qint64 stamp(Clock::time_point time)
{
    return std::chrono::duration_cast<Ns>(time.time_since_epoch()).count();
}

QJsonObject interval(qint64 start, qint64 end)
{
    return {{u"start_monotonic_ns"_s, diagnostics::unsignedValue(static_cast<quint64>(start))},
            {u"end_monotonic_ns"_s, diagnostics::unsignedValue(static_cast<quint64>(end))},
            {u"duration_ns"_s, diagnostics::unsignedValue(static_cast<quint64>(end - start))}};
}

QJsonObject interval(Clock::time_point start, Clock::time_point end)
{
    return interval(stamp(start), stamp(end));
}

qint64 readStamp(const QJsonValue& value, qint64 fallback)
{
    if (value.isObject()) {
        const auto encoded = value.toObject().value(u"uint64"_s).toString().toLatin1();
        return sysfsInput::unsignedNumber<qint64>(encoded).value_or(fallback);
    }
    return value.toInteger(fallback);
}

QJsonObject loadStatus(const QString& status, const QString& reason = {})
{
    QJsonObject result{{u"status"_s, status}};
    if (!reason.isEmpty()) {
        result.insert(u"reason"_s, reason);
    }
    return result;
}

using CpuCounters = QMap<int, std::optional<CpuTimeCounters>>;

CpuCounters cpuCounters(const DiagnosticRoots& roots)
{
    if (roots.proc.isEmpty()) {
        return {};
    }
    return parseCpuTimeCounters(sysfsInput::readFile(roots.proc + u"/stat", 4 * 1024 * 1024));
}

QJsonObject cpuObservation(const CpuCounters& before, const DiagnosticRoots& roots)
{
    const auto after = cpuCounters(roots);
    auto result = loadStatus(u"unavailable"_s, u"cpu_counter_delta_unavailable"_s);
    double peak = -1;
    for (auto it = before.cbegin(); it != before.cend(); ++it) {
        const auto end = after.constFind(it.key());
        if (!it.value() || end == after.cend() || !end.value()) {
            continue;
        }
        const auto delta = cpuActivityDelta(*it.value(), *end.value());
        if (!delta || delta->total <= 0) {
            continue;
        }
        const auto busy = static_cast<double>(100 * delta->busy / delta->total);
        if (it.key() < 0) {
            result = {{u"status"_s, u"read"_s}, {u"busy_percent"_s, busy}};
        } else {
            peak = std::max(peak, busy);
        }
    }
    if (peak >= 0) {
        result.insert(u"peak_logical_cpu_busy_percent"_s, peak);
    }
    return result;
}

QString gpuExitReason(int status)
{
    switch (static_cast<DiagnosticGpuExit>(status)) {
    case DiagnosticGpuExit::InvalidRequest: return u"invalid_graphics_worker_request"_s;
    case DiagnosticGpuExit::RuntimeUnavailable: return u"egl_or_gles_unavailable"_s;
    case DiagnosticGpuExit::DeviceUnavailable: return u"target_adapter_not_available_in_egl"_s;
    case DiagnosticGpuExit::AdapterMismatch: return u"adapter_mismatch"_s;
    case DiagnosticGpuExit::SoftwareRenderer: return u"software_renderer"_s;
    case DiagnosticGpuExit::ContextFailed: return u"egl_context_failed"_s;
    case DiagnosticGpuExit::DrawFailed: return u"draw_failed"_s;
    case DiagnosticGpuExit::TimedOut: return u"graphics_worker_timed_out"_s;
    case DiagnosticGpuExit::RendererUnverified: return u"renderer_identity_unverified"_s;
    case DiagnosticGpuExit::Success: break;
    }
    return u"invalid_graphics_worker_result"_s;
}

QByteArray readWorkerLine(QProcess& process, Clock::time_point deadline, const std::function<bool()>& cancelled)
{
    while (!process.canReadLine() && process.state() != QProcess::NotRunning
           && Clock::now() < deadline && !cancelled()) {
        process.waitForReadyRead(25);
    }
    return process.canReadLine() ? process.readLine(128).trimmed() : QByteArray{};
}

QString workerFailure(const QProcess& process, const QString& timeout)
{
    if (process.error() == QProcess::FailedToStart) {
        return u"graphics_worker_unavailable"_s;
    }
    if (process.state() != QProcess::NotRunning) {
        return timeout;
    }
    return process.exitStatus() == QProcess::NormalExit ? gpuExitReason(process.exitCode()) : u"graphics_worker_crashed"_s;
}
}

QJsonObject diagnostics::runRadeonWorkload(const QString& program, const DiagnosticRadeonTarget& target,
    int intensity, Clock::time_point deadline, const std::function<bool()>& cancelled,
    const std::function<void(Clock::time_point)>& collect)
{
    auto result = QJsonObject{{u"intensity"_s, intensity}, {u"scene_width"_s, radeonSceneSize(intensity)},
        {u"scene_height"_s, radeonSceneSize(intensity)}, {u"completion_method"_s, u"glFinish_per_draw"_s},
        {u"surface"_s, u"egl_pbuffer_no_swap"_s}};
    const auto finish = [&](const QString& status, const QString& reason = {}) {
        result.insert(u"status"_s, status);
        if (!reason.isEmpty()) {
            result.insert(u"reason"_s, reason);
        }
        if (!result.contains(u"rendering"_s)) {
            result.insert(u"rendering"_s, loadStatus(status, reason));
        }
        return result;
    };
    if (!target.reason.isEmpty()) {
        return finish(u"unavailable"_s, target.reason);
    }
    if (cancelled()) {
        return finish(u"cancelled"_s);
    }
    result.insert(u"selected_adapter"_s, QJsonObject{{u"vendor"_s, u"0x1002"_s}, {u"device"_s, u"0x1636"_s},
        {u"render_major"_s, static_cast<qint64>(target.renderMajor)}, {u"render_minor"_s, static_cast<qint64>(target.renderMinor)},
        {u"device_id"_s, target.deviceId}});

    QProcess process;
    process.setStandardErrorFile(QProcess::nullDevice());
    process.start(program, {QString::number(target.renderMajor), QString::number(target.renderMinor),
        QString::number(getpid()), QString::number(intensity)}, QIODevice::ReadOnly);
    const auto cleanup = qScopeGuard([&] {
        if (process.state() != QProcess::NotRunning) {
            process.kill();
            process.waitForFinished(250);
        }
    });
    const auto startupDeadline = std::min(deadline, Clock::now() + 3s);
    const auto ready = readWorkerLine(process, startupDeadline, cancelled).split(' ');
    if (cancelled()) {
        return finish(u"cancelled"_s);
    }
    if (ready.size() != 4 || ready[0] != "ready") {
        return finish(u"unavailable"_s, workerFailure(process, u"graphics_worker_start_timeout"_s));
    }
    const auto major = sysfsInput::unsignedNumber<unsigned>(ready[1]);
    const auto minor = sysfsInput::unsignedNumber<unsigned>(ready[2]);
    if (major != target.renderMajor || minor != target.renderMinor) {
        return finish(u"unverified"_s, u"adapter_mismatch"_s);
    }
    const auto probe = sysfsInput::unsignedNumber<qint64>(ready[3]);
    if (!probe || *probe <= 0 || *probe > stamp(Clock::now())) {
        return finish(u"unverified"_s, u"invalid_graphics_worker_timestamp"_s);
    }
    auto adapter = result.value(u"selected_adapter"_s).toObject();
    adapter.insert(u"verification"_s, u"egl_render_node"_s);
    adapter.insert(u"driver"_s, u"radeonsi"_s);
    result.insert(u"adapter"_s, adapter);
    result.insert(u"rendering"_s, QJsonObject{{u"status"_s, u"confirmed"_s}, {u"probe_completed_frames"_s, 1},
        {u"probe_completed_monotonic_ns"_s, diagnostics::unsignedValue(static_cast<quint64>(*probe))}});

    const auto steadyFields = readWorkerLine(process, std::min(deadline, Clock::now() + radeonWarmup + 1s), cancelled).split(' ');
    if (cancelled()) {
        return finish(u"cancelled"_s);
    }
    if (steadyFields.size() != 3 || steadyFields[0] != "steady") {
        return finish(u"unverified"_s, workerFailure(process, u"graphics_worker_warmup_timeout"_s));
    }
    const auto warmup = sysfsInput::unsignedNumber<qint64>(steadyFields[1]);
    const auto steady = sysfsInput::unsignedNumber<qint64>(steadyFields[2]);
    if (!warmup || !steady || *warmup < *probe || *steady > stamp(Clock::now())
        || *steady - *warmup < std::chrono::duration_cast<Ns>(radeonWarmup).count()) {
        return finish(u"unverified"_s, u"invalid_graphics_worker_timestamp"_s);
    }
    const auto measurementStart = Clock::time_point(Ns(*steady));
    const auto measurementEnd = measurementStart + radeonMeasurement;
    result.insert(u"warmup_interval"_s, interval(*warmup, *steady));
    result.insert(u"measurement_interval"_s, interval(measurementStart, measurementEnd));
    collect(std::min(deadline, measurementEnd));
    const auto done = readWorkerLine(process, deadline, cancelled).split(' ');
    while (process.state() != QProcess::NotRunning && !cancelled() && Clock::now() < deadline) {
        process.waitForFinished(25);
    }
    if (cancelled()) {
        return finish(u"cancelled"_s);
    }
    const auto frames = done.size() == 3 && done[0] == "done" ? sysfsInput::unsignedNumber<unsigned>(done[1]) : std::nullopt;
    const auto ended = done.size() == 3 ? sysfsInput::unsignedNumber<qint64>(done[2]) : std::nullopt;
    if (!frames || *frames == 0 || !ended || *ended < stamp(measurementEnd) || *ended > stamp(Clock::now())
        || *ended > stamp(deadline) || process.state() != QProcess::NotRunning
        || process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
        return finish(u"unverified"_s, workerFailure(process, u"graphics_worker_finish_timeout"_s));
    }
    result.insert(u"completed_frames"_s, static_cast<qint64>(*frames));
    result.insert(u"work_interval"_s, interval(*warmup, *ended));
    return finish(u"completed"_s);
}

namespace {
QJsonObject capture(const QByteArray& baseline, const DiagnosticRoots& roots, AmdTelemetryPhase phase,
                    const QString& key, DiagnosticAmdSampling sampling, const std::function<bool()>& cancelled)
{
    try {
        if (const auto result = collectDiagnosticAmdTelemetry(baseline, phase, roots, cancelled, sampling)) {
            return QJsonDocument::fromJson(result->json).object().value(u"amd_telemetry"_s).toObject()
                .value(u"phases"_s).toObject().value(key).toObject();
        }
    } catch (const std::exception&) {
    }
    return loadStatus(u"error"_s, u"phase_telemetry_collection_failed"_s);
}

QJsonObject backgroundActivity(const QJsonObject& cpu, const QJsonObject& telemetry)
{
    const auto cpuBusy = cpu.value(u"busy_percent"_s);
    int gpuMax = -1;
    for (const auto& entry : telemetry.value(u"samples"_s).toArray()) {
        const auto reading = entry.toObject().value(u"gpu_busy_percent"_s).toObject();
        if (reading.value(u"status"_s) == u"read"_s) {
            gpuMax = std::max(gpuMax, reading.value(u"value"_s).toInt(-1));
        }
    }
    const auto cpuPeak = cpu.value(u"peak_logical_cpu_busy_percent"_s);
    const bool active = cpuBusy.toDouble(-1) >= noticeableActivity || gpuMax >= noticeableActivity
        || cpuPeak.toDouble(-1) >= noticeableThreadActivity;
    const bool observed = cpuBusy.isDouble() || cpuPeak.isDouble() || gpuMax >= 0;
    auto result = loadStatus(active ? u"activity_detected"_s
        : observed ? u"no_notable_activity_in_available_channels"_s : u"unverified"_s,
        observed ? QString{} : u"no_cpu_or_gpu_activity_reading"_s);
    result.insert(u"threshold_percent"_s, noticeableActivity);
    result.insert(u"logical_cpu_threshold_percent"_s, noticeableThreadActivity);
    if (gpuMax >= 0) {
        result.insert(u"gpu_peak_percent"_s, gpuMax);
    }
    return result;
}
}

void diagnostics::markDiagnosticPhaseOverlap(QJsonObject& workload, QJsonObject& telemetry, const QString& window)
{
    const auto work = workload.value(window).toObject();
    const auto start = readStamp(work.value(u"start_monotonic_ns"_s), -1);
    const auto end = readStamp(work.value(u"end_monotonic_ns"_s), -1);
    if (start < 0 || end <= start) {
        return;
    }
    int overlap = 0;
    int energyWindows = 0;
    QJsonArray samples;
    for (const auto& entry : telemetry.value(u"samples"_s).toArray()) {
        auto sample = entry.toObject();
        const auto time = readStamp(sample.value(u"monotonic_ns"_s), -1);
        const auto last = readStamp(sample.value(u"sample_end_monotonic_ns"_s), time);
        const auto inside = [start, end](qint64 begin, qint64 finish) {
            return begin >= start && finish >= begin && finish <= end;
        };
        const bool duringWork = inside(time, last);
        sample.insert(u"during_work"_s, duringWork);
        overlap += duringWork;
        for (const auto& key : {u"gpu_busy_percent"_s, u"gpu_core_frequency"_s, u"apu_power"_s, u"gpu_metrics"_s}) {
            auto channel = sample.value(key).toObject();
            if (!channel.isEmpty()) {
                channel.insert(u"during_work"_s, inside(readStamp(channel.value(u"read_start_monotonic_ns"_s), time),
                    readStamp(channel.value(u"read_end_monotonic_ns"_s), last)));
                sample.insert(key, channel);
            }
        }
        auto energy = sample.value(u"rapl"_s).toObject();
        if (energy.contains(u"domains"_s)) {
            QJsonArray domains;
            for (const auto& record : energy.value(u"domains"_s).toArray()) {
                auto domain = record.toObject();
                const auto pair = domain.value(u"samples"_s).toArray();
                if (domain.value(u"status"_s) == u"read"_s && pair.size() == 2) {
                    const auto first = readStamp(pair.first().toObject().value(u"monotonic_ns"_s), -1);
                    const auto last = readStamp(pair.last().toObject().value(u"monotonic_ns"_s), -1);
                    const bool pairDuringWork = last > first && inside(first, last);
                    domain.insert(u"during_work"_s, pairDuringWork);
                    energyWindows += pairDuringWork;
                }
                domains.append(domain);
            }
            energy.insert(u"domains"_s, domains);
            sample.insert(u"rapl"_s, energy);
        }
        samples.append(sample);
    }
    telemetry.insert(u"samples"_s, samples);
    workload.insert(u"samples_during_work"_s, overlap);
    workload.insert(u"rapl_domain_windows_during_work"_s, energyWindows);
    if (overlap == 0 && workload.value(u"status"_s) == u"confirmed"_s) {
        workload.insert(u"status"_s, u"unverified"_s);
        workload.insert(u"reason"_s, u"no_samples_during_work"_s);
    }
}

std::optional<QJsonObject> collectDiagnosticLoadPhases(const QByteArray& baseline, const DiagnosticRoots& roots,
    std::optional<bool> radeon, bool rapl, const std::function<bool()>& cancelled, const std::function<void(DiagnosticLoadPhase)>& progress)
{
    const auto begin = [&](DiagnosticLoadPhase phase) {
        if (!cancelled() && progress) {
            progress(phase);
        }
        return !cancelled();
    };
    const auto describe = [](const QString& id, Clock::time_point start, Clock::time_point end,
                             const QJsonObject& cpu, const QJsonObject& telemetry, const QJsonObject& validation) {
        auto phase = interval(start, end);
        phase.insert(u"id"_s, id);
        phase.insert(u"cpu_activity"_s, cpu);
        phase.insert(u"telemetry"_s, telemetry);
        phase.insert(u"load_validation"_s, validation);
        return phase;
    };

    if (!begin(DiagnosticLoadPhase::Background)) {
        return std::nullopt;
    }
    const DiagnosticAmdSampling sampling{radeon.value_or(false), rapl, radeon.value_or(false) ? 4 : 3,
        radeon.value_or(false) ? 1000ms : 500ms};
    const DiagnosticAmdSampling underLoad{sampling.radeon, sampling.rapl, 2};
    const auto backgroundStart = Clock::now();
    const auto backgroundBefore = cpuCounters(roots);
    auto idle = capture(baseline, roots, AmdTelemetryPhase::Idle, u"idle"_s, sampling, cancelled);
    const auto backgroundCpu = cpuObservation(backgroundBefore, roots);
    const auto backgroundEnd = Clock::now();
    QJsonObject backgroundWindow{{u"work_interval"_s, interval(backgroundStart, backgroundEnd)}};
    diagnostics::markDiagnosticPhaseOverlap(backgroundWindow, idle, u"work_interval"_s);
    const auto backgroundCheck = backgroundActivity(backgroundCpu, idle);
    QJsonArray phases{describe(u"background"_s, backgroundStart, backgroundEnd, backgroundCpu, idle, backgroundCheck)};

    if (!begin(DiagnosticLoadPhase::Cpu)) {
        return std::nullopt;
    }
    const auto cpuStart = Clock::now();
    const auto cpuBefore = cpuCounters(roots);
    QJsonObject cpu;
    QJsonObject validation;
    try {
        DiagnosticCpuLoad load(cpuLimit, cancelled);
        cpu = capture(baseline, roots, AmdTelemetryPhase::CpuLoad, u"cpu_load"_s, underLoad, cancelled);
        load.stop();
        validation = load.result();
        diagnostics::markDiagnosticPhaseOverlap(validation, cpu, u"work_interval"_s);
    } catch (const std::system_error&) {
        validation = loadStatus(u"error"_s, u"cpu_worker_start_failed"_s);
    }
    const auto cpuActivity = cpuObservation(cpuBefore, roots);
    const auto cpuEnd = Clock::now();
    phases.append(describe(u"cpu_load"_s, cpuStart, cpuEnd, cpuActivity, cpu, validation));

    const auto settleDeadline = cpuEnd + settleTime;
    while (!cancelled() && Clock::now() < settleDeadline) {
        std::this_thread::sleep_until(std::min(settleDeadline, Clock::now() + 25ms));
    }
    if (!begin(DiagnosticLoadPhase::Radeon)) {
        return std::nullopt;
    }

    const auto gpuStart = Clock::now();
    const auto gpuBefore = cpuCounters(roots);
    QJsonObject gpu;
    auto checked = radeon ? loadStatus(u"not_applicable"_s, u"no_supported_renoir_device"_s)
                          : loadStatus(u"unavailable"_s, u"pci_inventory_incomplete"_s);
    if (radeon.value_or(false)) {
        const auto target = diagnosticRadeonTarget(baseline, roots);
        const auto program = QCoreApplication::applicationDirPath() + u"/linux-hw-monitor-diagnostic-gpu";
        const auto totalDeadline = gpuStart + 24s;
        const auto run = [&](int intensity) {
            gpu = {};
            auto work = diagnostics::runRadeonWorkload(program, target, intensity,
                std::min(totalDeadline, Clock::now() + std::chrono::seconds{radeonWorkerTimeoutSeconds}), cancelled,
                [&](Clock::time_point windowEnd) {
                    gpu = capture(baseline, roots, AmdTelemetryPhase::IgpuLoad, u"igpu_load"_s,
                                  {true, rapl, 6, 1s, windowEnd}, cancelled);
                });
            const bool completed = work.value(u"status"_s) == u"completed"_s;
            if (completed) {
                diagnostics::markDiagnosticPhaseOverlap(work, gpu, u"measurement_interval"_s);
            }
            const auto evidence = diagnostics::compareRadeonPhases(idle, gpu, completed);
            const auto growth = evidence.value(u"activity_growth"_s).toObject();
            work.insert(u"activity_growth"_s, growth);
            work.insert(u"sensor_response"_s, evidence.value(u"sensor_response"_s));
            if (completed) {
                work.insert(u"status"_s, growth.value(u"status"_s) == u"confirmed"_s ? u"confirmed"_s : u"unverified"_s);
                if (growth.contains(u"reason"_s)) {
                    work.insert(u"reason"_s, growth.value(u"reason"_s));
                }
            }
            return work;
        };
        checked = run(1);
        if (!cancelled() && checked.value(u"activity_growth"_s).toObject().value(u"status"_s) == u"not_detected"_s
            && Clock::now() + radeonWarmup + radeonMeasurement + 1s < totalDeadline) {
            const QJsonObject initial{{u"load_validation"_s, checked}, {u"telemetry"_s, gpu}};
            auto boosted = run(2);
            if (boosted.contains(u"completed_frames"_s)) {
                checked = std::move(boosted);
                checked.insert(u"other_attempt"_s, initial);
            } else {
                checked.insert(u"other_attempt"_s, QJsonObject{{u"load_validation"_s, boosted}, {u"telemetry"_s, gpu}});
                gpu = initial.value(u"telemetry"_s).toObject();
            }
        }
    }
    if (cancelled()) {
        return std::nullopt;
    }
    if (gpu.isEmpty()) {
        gpu = loadStatus(u"skipped"_s, u"no_verified_graphics_work_started"_s);
    }
    const auto gpuActivity = cpuObservation(gpuBefore, roots);
    phases.append(describe(u"igpu_load"_s, gpuStart, Clock::now(), gpuActivity, gpu, checked));

    const bool complete = validation.value(u"status"_s) == u"confirmed"_s
        && (checked.value(u"status"_s) == u"confirmed"_s || checked.value(u"status"_s) == u"not_applicable"_s)
        && idle.contains(u"samples"_s) && backgroundCheck.value(u"status"_s) != u"unverified"_s;
    auto result = loadStatus(complete ? u"complete"_s : u"partial"_s,
                             complete ? QString{} : u"see_phase_load_validation"_s);
    result.insert(u"phases"_s, phases);
    result.insert(u"cpu_to_radeon_settle"_s, interval(cpuEnd, gpuStart));
    return result;
}
}
