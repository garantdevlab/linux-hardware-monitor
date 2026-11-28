#pragma once

#include <QByteArray>
#include <functional>
#include <optional>

class QDateTime;

namespace lhm {
namespace rapl::ipc {
struct SnapshotPair;
}

enum class CpuEnergyStatus {
    Read, Partial, HelperUnavailable, Unavailable, AccessDenied, UnsupportedDomain,
    IncompletePair, TimedOut, Busy, ProtocolError, ReadError
};

struct DiagnosticCpuEnergy {
    QByteArray json;
    CpuEnergyStatus status;
    qsizetype readDomains;
    qsizetype domains;
    bool helperReplied;
};

[[nodiscard]] DiagnosticCpuEnergy addDiagnosticCpuEnergy(const QByteArray& baseline, const rapl::ipc::SnapshotPair& pair,
                                                          const QDateTime& capturedAt);
[[nodiscard]] std::optional<DiagnosticCpuEnergy> collectDiagnosticCpuEnergy(const QByteArray& baseline,
                                                                           const std::function<bool()>& cancelled);
}
