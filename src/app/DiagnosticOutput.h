#pragma once

#include "core/DiagnosticSessionMode.h"

#include <QDateTime>
#include <QString>

class QDir;
class QJsonObject;
class QTemporaryFile;

namespace lhm {
struct DiagnosticSettings;

enum class DiagnosticPurpose {
    Report, Extended, SensorLog, CpuTest, Umc, PmTable, PmExperimental, CpuPower, BoardSensors, LoadResume
};

[[nodiscard]] DiagnosticPurpose diagnosticPurpose(DiagnosticSessionMode mode);
[[nodiscard]] DiagnosticPurpose diagnosticPurpose(HardwareDiagnosticAction action);
[[nodiscard]] QString diagnosticHardwarePrefix(const QJsonObject& platform);
[[nodiscard]] QString diagnosticFileStem(const QString& prefix, DiagnosticPurpose purpose, bool partial = false,
    const QDateTime& created = QDateTime::currentDateTime());
[[nodiscard]] QString availableDiagnosticFile(const QDir& directory, const QString& stem, const QString& extension);
[[nodiscard]] QString publishDiagnosticFile(QTemporaryFile& file, const QDir& directory,
    const QString& stem, const QString& extension, QString& error);

[[nodiscard]] QString diagnosticOutputDirectory(const DiagnosticSettings& settings);
[[nodiscard]] QString prepareDiagnosticOutputDirectory(const QString& directory);
[[nodiscard]] QString diagnosticOutputError(const QString& directory, const QString& reason);
}
