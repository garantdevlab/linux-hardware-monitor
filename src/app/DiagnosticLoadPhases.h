#pragma once

#include "app/DiagnosticReport.h"

#include <QJsonObject>
#include <chrono>
#include <functional>
#include <optional>

namespace lhm {
struct DiagnosticRadeonTarget;
enum class DiagnosticLoadPhase { Background, Cpu, Radeon };

[[nodiscard]] std::optional<QJsonObject> collectDiagnosticLoadPhases(const QByteArray& baseline,
    const DiagnosticRoots& roots, std::optional<bool> radeon, bool rapl, const std::function<bool()>& cancelled,
    const std::function<void(DiagnosticLoadPhase)>& progress);

namespace diagnostics {
void markDiagnosticPhaseOverlap(QJsonObject& workload, QJsonObject& telemetry, const QString& window);
[[nodiscard]] QJsonObject compareRadeonPhases(const QJsonObject& background, const QJsonObject& loaded,
                                              bool sustainedWorkCompleted);
[[nodiscard]] QJsonObject runRadeonWorkload(const QString& program, const DiagnosticRadeonTarget& target,
    int intensity, std::chrono::steady_clock::time_point deadline, const std::function<bool()>& cancelled,
    const std::function<void(std::chrono::steady_clock::time_point)>& collect);
}
}
