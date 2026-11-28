#pragma once

#include "sensors/AtaSmartProtocol.h"
#include "sensors/ISensorSource.h"

#include <functional>
#include <memory>

namespace lhm {
class AtaSmartPolling;

class AtaVolumeSource final : public ISensorSource {
public:
    static constexpr auto Id = "storage-ata";
    using Read = std::function<std::optional<ata::Reply>()>;
    using Now = std::function<qint64()>;

    explicit AtaVolumeSource(QString sysRoot = QStringLiteral("/sys"),
        QString udevData = QStringLiteral("/run/udev/data"), Read read = {}, Now now = QDateTime::currentSecsSinceEpoch);
    explicit AtaVolumeSource(std::shared_ptr<AtaSmartPolling> polling);
    ~AtaVolumeSource() override;

    [[nodiscard]] QString sourceId() const override;
    [[nodiscard]] std::chrono::milliseconds pollInterval() const override;
    [[nodiscard]] QList<SensorMetadata> discover() override;
    [[nodiscard]] QList<SensorSample> read() override;
    [[nodiscard]] std::optional<QList<SensorMetadata>> takeUpdatedCatalog() override;

private:
    struct State;
    std::unique_ptr<State> m_state;
};
}
