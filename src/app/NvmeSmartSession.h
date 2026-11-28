#pragma once

#include <QJsonArray>
#include <QObject>
#include <QPointer>
#include <QStringList>
#include <QTimer>
#include <functional>

class QProcess;

namespace lhm {
class NvmeSmartSession final : public QObject {
    Q_OBJECT
public:
    using Completion = std::function<void(QJsonArray reads, const QString& error)>;

    explicit NvmeSmartSession(QObject* parent);
    ~NvmeSmartSession() override;
    [[nodiscard]] bool active() const;
    void requestReads(QStringList devices, Completion completed);

private:
    void requestNext();
    void finish(const QString& error = {});

    QPointer<QProcess> m_process;
    QTimer m_timeout;
    QStringList m_devices;
    QJsonArray m_reads;
    Completion m_completed;
    bool m_granted = false;
    bool m_ended = false;
};
}
