#pragma once

#include <QJsonArray>
#include <QObject>
#include <QPointer>
#include <QTimer>

class QProcess;

namespace lhm {
class TurbostatSession final : public QObject {
    Q_OBJECT
public:
    explicit TurbostatSession(QObject* parent);
    ~TurbostatSession() override;
    void requestSample();
    [[nodiscard]] bool active() const;

signals:
    void sampled(const QJsonArray& attempts);
    void failed(const QString& reason);

private:
    void fail(const QString& reason);

    QPointer<QProcess> m_process;
    QTimer m_timeout;
    bool m_waiting = false;
    bool m_granted = false;
    bool m_failed = false;
};
}
