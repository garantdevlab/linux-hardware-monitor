#pragma once

#include "sensors/TelemetryContracts.h"

#include <QJsonObject>

namespace lhm::diagnostics {
[[nodiscard]] QJsonObject renoirQ0Diagnostic(const QJsonObject& report,
    const telemetry::RenoirQ0Observation* observation, bool experimentalEnabled, quint64 capturedMonotonicNs);
[[nodiscard]] QJsonObject renoirQ0FrameIdentity(const telemetry::RenoirQ0Snapshot& frame);
[[nodiscard]] QJsonObject renoirStapmDiagnostic(const telemetry::RenoirQ0Observation& observation,
    telemetry::RenoirQ0State q0State);
[[nodiscard]] QJsonObject replayRenoirQ0(const QString& directory, QString& failure);
[[nodiscard]] bool matchesRenoirQ0Report(const QJsonObject& report);
}
