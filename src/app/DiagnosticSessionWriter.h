#pragma once

#include "app/DiagnosticOutput.h"

#include <QJsonObject>
#include <QObject>
#include <QString>
#include <memory>

namespace lhm {
struct DiagnosticSnapshot;

class DiagnosticSessionWriter final : public QObject {
    Q_OBJECT
public:
    explicit DiagnosticSessionWriter(QString baseDirectory, qint64 maxBytes = 64 * 1024 * 1024,
                                     QObject* parent = nullptr, DiagnosticPurpose purpose = DiagnosticPurpose::SensorLog);
    ~DiagnosticSessionWriter() override;

    [[nodiscard]] bool start(QString& error);
    [[nodiscard]] QString directory() const;
    void record(QJsonObject event);
    void snapshot(QString name, std::shared_ptr<const DiagnosticSnapshot> snapshot, QJsonObject context = {});
    void finish(QString reason, bool partial = false);

signals:
    // On archive failure, directory() still contains the recoverable files.
    void finished(QString archivePath, QString error);

private:
    struct State;
    void enqueue(QByteArray line, QString name = {}, std::shared_ptr<const DiagnosticSnapshot> snapshot = {},
                 QJsonObject context = {});
    void writeSession();

    const QString m_baseDirectory;
    const qint64 m_maxBytes;
    const DiagnosticPurpose m_purpose;
    std::unique_ptr<State> m_state;
};
}
