#include "app/DiagnosticRun.h"
#include "app/DiagnosticAmdTelemetry.h"
#include "app/DiagnosticLoadPhases.h"
#include "app/DiagnosticPmTable.h"
#include "sensors/SysfsInput.h"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonObject>
#include <atomic>
#include <thread>

namespace lhm {
namespace {
using namespace Qt::StringLiterals;

QJsonObject outcome(const QString& status, const QString& reason = {})
{
    QJsonObject result{{u"status"_s, status}};
    if (!reason.isEmpty()) {
        result.insert(u"reason"_s, reason);
    }
    return result;
}

QString availability(const QJsonObject& report, const QString& section)
{
    return report.value(u"sections"_s).toObject().value(section).toObject()
        .value(u"availability"_s).toString();
}

QJsonObject mergeSection(QJsonObject& report, const QByteArray& updated, const QString& key)
{
    const auto section = QJsonDocument::fromJson(updated).object().value(key).toObject();
    if (!section.isEmpty()) {
        report.insert(key, section);
    }
    return section;
}

QJsonObject cpuOutcome(const QJsonObject& section, const DiagnosticCpuEnergy& result)
{
    const auto status = section.value(u"status"_s).toString();
    if (status == u"read") {
        return outcome(u"complete"_s);
    }
    auto reason = status;
    if (status == u"partial") {
        for (const auto& entry : section.value(u"domains"_s).toArray()) {
            const auto domain = entry.toObject();
            const auto domainStatus = domain.value(u"status"_s).toString();
            if (domainStatus != u"read") {
                reason = domain.value(u"reason"_s).toString(domainStatus);
                break;
            }
        }
    }
    if (result.readDomains > 0) {
        return outcome(u"partial"_s, reason);
    }
    const bool unavailable = status == u"helper_unavailable" || status == u"unavailable" || status == u"unsupported_domain";
    return outcome(unavailable ? u"unavailable"_s : u"error"_s,
                   reason.isEmpty() ? u"invalid_cpu_energy_result"_s : reason);
}

QJsonObject amdOutcome(const QJsonObject& section)
{
    const auto gpu = section.value(u"gpu"_s).toObject();
    if (gpu.value(u"status"_s) != u"read"_s) {
        return outcome(u"unavailable"_s, gpu.value(u"reason"_s).toString(u"amd_device_unavailable"_s));
    }
    const auto samples = section.value(u"phases"_s).toObject().value(u"current"_s).toObject().value(u"samples"_s).toArray();
    int reads = 0;
    bool readError = false;
    QString reason;
    for (const auto& entry : samples) {
        for (const auto& key : {u"gpu_busy_percent"_s, u"apu_power"_s, u"gpu_metrics"_s}) {
            const auto channel = entry.toObject().value(key).toObject();
            const auto status = channel.value(u"status"_s).toString();
            if (status == u"read") {
                ++reads;
                continue;
            }
            const bool failedReading = status != u"missing" && status != u"skipped";
            if ((!readError && failedReading) || reason.isEmpty()) {
                reason = channel.value(u"reason"_s).toString(status);
            }
            readError |= failedReading;
        }
    }
    if (reads > 0) {
        return reason.isEmpty() ? outcome(u"complete"_s) : outcome(u"partial"_s, reason);
    }
    return outcome(readError ? u"error"_s : u"unavailable"_s,
                   reason.isEmpty() ? u"no_amd_samples"_s : reason);
}
}

DiagnosticRunResult runDiagnosticReport(const std::function<DiagnosticReport()>& buildBaseline,
    const DiagnosticRoots& roots, const std::function<bool()>& cancelled,
    const std::function<void(DiagnosticRunStage)>& progress, const DiagnosticEnergyCollector& energy)
{
    using Stage = DiagnosticRunStage;
    const auto begin = [&](Stage stage) {
        if (!cancelled() && progress) {
            progress(stage);
        }
        return !cancelled();
    };
    if (!begin(Stage::Baseline)) {
        return {DiagnosticRunStatus::Cancelled};
    }
    const auto startedAt = QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
    // Empty roots are explicit model-only test mode. A real run needs at
    // least one accessible inventory root. Missing sections remain partial.
    const auto accessible = [](const QString& path) {
        return !path.isEmpty() && sysfsInput::PolicyDirectory(path).entries().has_value();
    };
    if ((!roots.sys.isEmpty() || !roots.proc.isEmpty()) && !accessible(roots.sys) && !accessible(roots.proc)) {
        return {cancelled() ? DiagnosticRunStatus::Cancelled : DiagnosticRunStatus::BaselineFailed};
    }
    DiagnosticReport baseline;
    try {
        baseline = buildBaseline();
    } catch (const std::exception&) {
        return {cancelled() ? DiagnosticRunStatus::Cancelled : DiagnosticRunStatus::BaselineFailed};
    }
    if (cancelled()) {
        return {DiagnosticRunStatus::Cancelled};
    }
    auto report = QJsonDocument::fromJson(baseline.json).object();
    if (report.value(u"schema_version"_s).toInt() != 1 || !report.value(u"rows"_s).isArray()) {
        return {DiagnosticRunStatus::BaselineFailed};
    }
    QJsonArray stages;
    bool incomplete = false;
    const auto record = [&](const QString& stage, QJsonObject result) {
        const auto status = result.value(u"status"_s).toString();
        incomplete |= status != u"complete" && status != u"not_applicable" && status != u"deferred";
        result.insert(u"stage"_s, stage);
        stages.append(result);
    };
    record(u"baseline"_s, baseline.isPartial() ? outcome(u"partial"_s, u"see_baseline_issues"_s) : outcome(u"complete"_s));

    if (!begin(Stage::Applicability)) {
        return {DiagnosticRunStatus::Cancelled};
    }
    const auto perf = availability(report, u"rapl_perf"_s);
    const bool raplApplicable = perf != u"missing";
    const auto amd = diagnosticAmdApplicability(report);
    QJsonObject applicability{{u"status"_s, u"complete"_s},
        {u"cpu_energy_ipc"_s, perf == u"available" ? u"applicable"_s : raplApplicable ? u"unknown"_s : u"not_applicable"_s},
        {u"amd_telemetry"_s, !amd ? u"unknown"_s : *amd ? u"applicable"_s : u"not_applicable"_s}};
    record(u"applicability"_s, applicability);

    diagnostics::PmTableCapture pmCapture;
    using PmPhase = diagnostics::PmCapturePhase;
    std::atomic<PmPhase> pmPhase{PmPhase::Current};
    std::jthread pmReader;
    const auto pmPath = roots.pmFrame.isEmpty() && roots.sys == u"/sys" && roots.proc == u"/proc"
        ? smu::PmFrameReader::DefaultPath.toString() : roots.pmFrame;
    if (!pmPath.isEmpty() && diagnostics::hasQualifiedPmPublication(report)) {
        const auto samplePeriod = std::chrono::milliseconds(100);
        pmReader = std::jthread([&pmCapture, &pmPhase, &roots, pmPath, samplePeriod](std::stop_token stop) {
            smu::PmFrameReader reader(pmPath, roots.sys, roots.proc);
            do {
                const auto phase = pmPhase.load();
                pmCapture.observe(reader.read(true), phase);
                if (!stop.stop_requested())
                    std::this_thread::sleep_for(samplePeriod);
            } while (!stop.stop_requested());
        });
    }

    if (!begin(Stage::CpuEnergy)) {
        return {DiagnosticRunStatus::Cancelled};
    }
    QJsonObject cpu = outcome(u"not_applicable"_s, u"no_rapl_perf_domains"_s);
    if (raplApplicable) {
        if (!energy && roots.sys != u"/sys") {
            cpu = outcome(u"unavailable"_s, u"live_ipc_disabled_for_this_root"_s);
        } else {
            try {
                auto result = energy ? energy(baseline.json, cancelled) : collectDiagnosticCpuEnergy(baseline.json, cancelled);
                cpu = result ? cpuOutcome(mergeSection(report, result->json, u"cpu_energy_ipc"_s), *result)
                             : outcome(u"error"_s, u"cpu_energy_no_result"_s);
            } catch (const std::exception&) {
                cpu = outcome(u"error"_s, u"cpu_energy_collection_failed"_s);
            }
        }
    }
    record(u"cpu_energy_ipc"_s, cpu);

    if (!begin(Stage::AmdTelemetry)) {
        return {DiagnosticRunStatus::Cancelled};
    }
    auto amdStatus = amd ? outcome(u"not_applicable"_s, u"no_supported_renoir_device"_s)
                         : outcome(u"unavailable"_s, u"pci_inventory_incomplete"_s);
    if (amd.value_or(false)) {
        try {
            const auto result = collectDiagnosticAmdTelemetry(QJsonDocument(report).toJson(),
                AmdTelemetryPhase::Current, roots, cancelled);
            amdStatus = result ? amdOutcome(mergeSection(report, result->json, u"amd_telemetry"_s))
                               : outcome(u"error"_s, u"amd_telemetry_no_result"_s);
        } catch (const std::exception&) {
            amdStatus = outcome(u"error"_s, u"amd_telemetry_collection_failed"_s);
        }
    }
    record(u"amd_telemetry"_s, amdStatus);

    auto loads = outcome(u"not_applicable"_s, u"live_workloads_disabled_for_this_root"_s);
    if (roots.sys == u"/sys") {
        const bool raplAvailable = report.value(u"cpu_energy_ipc"_s).toObject().value(u"read_domains"_s).toInt() > 0;
        try {
            const auto result = collectDiagnosticLoadPhases(QJsonDocument(report).toJson(), roots, amd, raplAvailable,
                cancelled, [&](DiagnosticLoadPhase phase) {
                    switch (phase) {
                    case DiagnosticLoadPhase::Background:
                        pmPhase = PmPhase::Background;
                        if (progress) progress(Stage::Background);
                        break;
                    case DiagnosticLoadPhase::Cpu:
                        pmPhase = PmPhase::CpuLoad;
                        if (progress) progress(Stage::CpuLoad);
                        break;
                    case DiagnosticLoadPhase::Radeon:
                        pmPhase = PmPhase::RadeonLoad;
                        if (progress) progress(Stage::RadeonLoad);
                        break;
                    }
                });
            if (!result) {
                return {DiagnosticRunStatus::Cancelled};
            }
            loads = *result;
        } catch (const std::exception&) {
            loads = outcome(u"error"_s, u"load_phases_failed"_s);
        }
    }
    record(u"load_phases"_s, loads);
    const bool pmAttempted = pmReader.joinable();
    if (pmAttempted) {
        pmReader.request_stop();
        pmReader.join();
    }
    if (!begin(Stage::Finalize)) {
        return {DiagnosticRunStatus::Cancelled};
    }
    const auto pm = pmCapture.report(report, loads, pmAttempted);
    const auto capture = pm.value(u"capture"_s).toObject();
    auto pmOutcome = outcome(capture.value(u"status"_s).toString(), capture.value(u"reason"_s).toString());
    pmOutcome.insert(u"frames"_s, capture.value(u"retained_frames"_s));
    record(u"amd_pm_table"_s, pmOutcome);
    report.insert(u"amd_pm_table"_s, pm);
    record(u"finalize"_s, outcome(u"complete"_s));
    report.insert(u"diagnostic_run"_s, QJsonObject{
        {u"status"_s, incomplete ? u"partial"_s : u"complete"_s},
        {u"started_at"_s, startedAt}, {u"stages"_s, stages}});
    baseline.json = QJsonDocument(report).toJson();
    if (cancelled()) {
        return {DiagnosticRunStatus::Cancelled};
    }
    return {DiagnosticRunStatus::Completed, std::move(baseline)};
}
}
