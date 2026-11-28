#pragma once

#include "sensors/ISensorSource.h"

#include <functional>
#include <memory>

namespace lhm {
class StorageIoSource final : public ISensorSource {
public:
    using Clock = std::chrono::steady_clock;
    using Now = std::function<Clock::time_point()>;

    explicit StorageIoSource(QString sysRoot = QStringLiteral("/sys"),
        QString udevData = QStringLiteral("/run/udev/data"), Now now = Clock::now);
    ~StorageIoSource() override;

    [[nodiscard]] QString sourceId() const override;
    [[nodiscard]] std::chrono::milliseconds pollInterval() const override;
    [[nodiscard]] QList<SensorMetadata> discover() override;
    [[nodiscard]] QList<SensorSample> read() override;
    [[nodiscard]] std::optional<QList<SensorMetadata>> takeUpdatedCatalog() override;
    [[nodiscard]] std::optional<telemetry::SourceObservation> telemetryObservation() const override;
    void suspend() noexcept override;

private:
    struct State;
    std::unique_ptr<State> m_state;
};
}
