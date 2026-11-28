#pragma once

#include <QMetaType>

namespace lhm {
enum class DiagnosticSessionMode { Ordinary, CpuAutotest, TelemetryValidation };
enum class HardwareDiagnosticAction {
    Collect, CollectPmTable, MemoryTimings, ConnectPmTable, StartPinnaclePower, StopPinnaclePower, BoardSensors
};
}

Q_DECLARE_METATYPE(lhm::DiagnosticSessionMode)
Q_DECLARE_METATYPE(lhm::HardwareDiagnosticAction)
