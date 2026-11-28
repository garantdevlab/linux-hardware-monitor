#pragma once

#include "core/SensorTypes.h"

#include <QJsonArray>
#include <QJsonObject>

class QModelIndex;

namespace lhm {
class SensorTreeModel;

struct VerificationCapture {
    SensorId id;
    QJsonObject hardware;
    QJsonObject source;
    QJsonValue value;
    QString unit;
    QDateTime sampledAt;
    QDateTime capturedAt;
    SensorStatus status = SensorStatus::Unavailable;
    bool inputFault = false;
    QString applicationVersion;
    QString kernel;

    [[nodiscard]] bool canCompare() const;
};

struct VerificationComparison {
    enum class Result { Matches, Differs };
    Result result;
    QString source;
    QJsonValue value;
    QString unit;
};

struct VerificationAssignment {
    QString label;
    QString source;
};

struct SensorVerification {
    VerificationCapture capture;
    std::optional<VerificationComparison> comparison;
    std::optional<VerificationAssignment> assignment;
    QString comment;
    QString log;
    QString logName;
};

enum class VerificationCurrency { Current, NeedsReverification, SourceUnavailable };

[[nodiscard]] VerificationCapture captureSensorVerification(const SensorTreeModel& model, const QModelIndex& row,
                                                               const QJsonObject& platform);
[[nodiscard]] VerificationCurrency verificationCurrency(const VerificationCapture& recorded,
                                                         const VerificationCapture& current);
[[nodiscard]] QJsonArray exportSensorVerifications(const QList<SensorVerification>& marks, const SensorTreeModel& model,
                                                   const QJsonObject& platform);
[[nodiscard]] QJsonArray filterSensorVerificationDetails(QJsonArray marks, bool includeComments, bool includeLogs);

class SensorVerificationStore final {
public:
    explicit SensorVerificationStore(QString path);
    [[nodiscard]] std::optional<QList<SensorVerification>> load() const;
    // Verify that the record still equals the one the dialog opened with.
    [[nodiscard]] bool update(const std::optional<SensorVerification>& previous,
                              const std::optional<SensorVerification>& replacement) const;

private:
    QString m_path;
};

inline constexpr qsizetype verificationLogLimit = 1024 * 1024;
}
