#pragma once

#include "app/DiagnosticCpuEnergy.h"
#include "app/DiagnosticReport.h"

namespace lhm {
enum class DiagnosticRunStage { Baseline = 1, Applicability, CpuEnergy, AmdTelemetry, Background, CpuLoad, RadeonLoad, Finalize };
enum class DiagnosticRunStatus { Completed, Cancelled, BaselineFailed };

struct DiagnosticRunResult {
    DiagnosticRunStatus status;
    std::optional<DiagnosticReport> report = std::nullopt;
};

using DiagnosticEnergyCollector = std::function<std::optional<DiagnosticCpuEnergy>(
    const QByteArray&, const std::function<bool()>&)>;

[[nodiscard]] DiagnosticRunResult runDiagnosticReport(const std::function<DiagnosticReport()>& buildBaseline,
    const DiagnosticRoots& roots, const std::function<bool()>& cancelled,
    const std::function<void(DiagnosticRunStage)>& progress = {}, const DiagnosticEnergyCollector& energy = {});
}
