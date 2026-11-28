#pragma once

#include "sensors/TelemetryContracts.h"

#include <QByteArray>
#include <QStringView>
#include <chrono>

namespace lhm::telemetry {
inline constexpr auto renoirQ0MaxAge = std::chrono::seconds(6);
inline constexpr QStringView renoirTdcSnapshotAttribute = u"renoir_tdc_snapshot";
inline constexpr QStringView renoirStapmSnapshotAttribute = u"renoir_stapm_snapshot";

[[nodiscard]] RenoirStapmObservation inspectRenoirStapm(const QByteArray& bytes, const RenoirQ0Snapshot& tdc);

class RenoirQ0Reader {
public:
    [[nodiscard]] RenoirQ0Observation inspect(const QByteArray& bytes, quint64 monotonicNow,
                                             std::optional<quint64> gpuMetricsClock);
    [[nodiscard]] RenoirQ0Observation invalidate(RenoirQ0State state,
        std::optional<RenoirQ0Snapshot> snapshot = std::nullopt);
    void requireNewGeneration();

private:
    // Keep the watermark through failures and mode changes. An invalidated
    // cached frame must not come back as a new point after transport recovery.
    std::optional<RenoirQ0Snapshot> m_previous;
    bool m_repeatAllowed = false;
    bool m_waitForGeneration = false;
};
}
