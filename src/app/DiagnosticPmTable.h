#pragma once

#include "sensors/SmuPmFrameReader.h"

#include <QJsonObject>
#include <array>

namespace lhm::diagnostics {

enum class PmCapturePhase { Current, Background, CpuLoad, RadeonLoad };

[[nodiscard]] bool hasQualifiedPmPublication(const QJsonObject& report);

class PmTableCapture {
public:
    static constexpr qsizetype MaximumFrames = 12;
    static constexpr qsizetype MaximumFramesPerPhase = 4;
    static constexpr qsizetype MaximumTotalBytes = 32 * 1024;

    // Accept only results from the publication reader. The owner stops sampling
    // before building the report.
    void observe(std::optional<smu::PmFrame> frame, PmCapturePhase phase = PmCapturePhase::Current);
    [[nodiscard]] QJsonObject report(const QJsonObject& baseline, const QJsonObject& loadPhases = {},
                                     bool attempted = true) const;

private:
    QList<smu::PmFrame> m_frames;
    std::array<qsizetype, 4> m_phaseCounts{};
    std::optional<telemetry::RsmuFrameObservation> m_identity;
    QJsonObject m_lastPublication;
    QJsonObject m_lastFormat;
    QString m_readStatus = QStringLiteral("unavailable");
    QString m_firstFailure;
    qsizetype m_totalBytes = 0;
    qsizetype m_duplicates = 0;
    qsizetype m_limitDrops = 0;
    qsizetype m_sessionChanges = 0;
    qsizetype m_previousSessionDrops = 0;
};

}
