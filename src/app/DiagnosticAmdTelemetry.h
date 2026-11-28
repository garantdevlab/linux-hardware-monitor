#pragma once

#include <QByteArray>
#include <QString>
#include <chrono>
#include <functional>
#include <optional>

class QJsonObject;

namespace lhm {
struct DiagnosticRoots;

enum class AmdTelemetryPhase { Idle, CpuLoad, IgpuLoad, Current };

struct DiagnosticAmdTelemetry {
    QByteArray json;
    qsizetype phases;
    bool radeonFound;
};

struct DiagnosticAmdSampling {
    bool radeon = true;
    bool rapl = true;
    int samples = 3;
    std::chrono::milliseconds cadence{500};
    std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt;
};

struct DiagnosticRadeonTarget {
    unsigned renderMajor = 0;
    unsigned renderMinor = 0;
    QString deviceId;
    QString reason;
};

[[nodiscard]] DiagnosticRadeonTarget diagnosticRadeonTarget(const QByteArray& baseline, const DiagnosticRoots& roots);
[[nodiscard]] std::optional<bool> diagnosticAmdApplicability(const QJsonObject& baseline);

[[nodiscard]] std::optional<DiagnosticAmdTelemetry> collectDiagnosticAmdTelemetry(const QByteArray& baseline,
    AmdTelemetryPhase phase, const DiagnosticRoots& roots, const std::function<bool()>& cancelled,
    DiagnosticAmdSampling sampling = {});
}
