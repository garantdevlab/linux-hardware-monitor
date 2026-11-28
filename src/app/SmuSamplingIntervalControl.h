#pragma once

#include <QByteArray>
#include <QString>
#include <chrono>
#include <optional>

namespace lhm {
class SmuSamplingIntervalControl {
public:
    explicit SmuSamplingIntervalControl(const QString& socketPath = QStringLiteral("/run/lhm-rsmu-diagnostic/control.sock"));

    // Forced synchronization handles explicit Apply. Periodic synchronization
    // retries a failed send and reapplies settings to a replacement socket.
    void synchronize(std::chrono::milliseconds interval, bool force = false);

private:
    struct Delivery {
        quint64 device;
        quint64 inode;
        qint64 changedAt;
        long changedAtNanoseconds;
        std::chrono::milliseconds interval;

        friend bool operator==(const Delivery&, const Delivery&) = default;
    };

    const QByteArray m_socketPath;
    std::optional<Delivery> m_lastDelivery;
};
}
