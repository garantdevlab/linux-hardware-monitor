#pragma once

#include "sensors/ISensorSource.h"

#include <QByteArray>
#include <functional>
#include <memory>
#include <utility>

namespace lhm {
struct PhysicalNetworkEndpoint {
    QByteArray name;
    int index;
    std::pair<quint64, quint64> directory;

    friend bool operator==(const PhysicalNetworkEndpoint&, const PhysicalNetworkEndpoint&) = default;
};

// A direct, unambiguous netdev of the already verified PCI function. Used by
// polling and by the report so their link validation stays identical.
[[nodiscard]] std::optional<PhysicalNetworkEndpoint> physicalNetworkEndpoint(const QString& sysRoot, const QString& pci);

class NetworkIoSource final : public ISensorSource {
public:
    using Clock = std::chrono::steady_clock;
    struct LinkCounters {
        quint64 received;
        quint64 sent;
    };
    using ReadCounters = std::function<std::optional<LinkCounters>(int ifindex, const QByteArray& name)>;
    using Now = std::function<Clock::time_point()>;

    explicit NetworkIoSource(QString sysRoot = QStringLiteral("/sys"), ReadCounters readCounters = {},
                             Now now = Clock::now);
    ~NetworkIoSource() override;

    [[nodiscard]] QString sourceId() const override;
    [[nodiscard]] std::chrono::milliseconds pollInterval() const override;
    [[nodiscard]] QList<SensorMetadata> discover() override;
    [[nodiscard]] QList<SensorSample> read() override;
    [[nodiscard]] std::optional<telemetry::SourceObservation> telemetryObservation() const override;
    [[nodiscard]] std::optional<QList<SensorMetadata>> takeUpdatedCatalog() override;
    void suspend() noexcept override;

private:
    struct State;
    std::unique_ptr<State> m_state;
};
}
