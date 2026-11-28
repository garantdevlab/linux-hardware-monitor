#pragma once

#include "sensors/ISensorSource.h"

#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QMap>
#include <QVariantMap>
#include <functional>
#include <memory>

namespace lhm::storageSmart {
using Interfaces = QMap<QString, QVariantMap>;
using Objects = QMap<QDBusObjectPath, Interfaces>;

struct AtaAttribute {
    uchar id = 0;
    QString name;
    ushort flags = 0;
    int value = 0;
    int worst = 0;
    int threshold = 0;
    qlonglong pretty = 0;
    int prettyUnit = 0;
    QVariantMap extra;
};
}

namespace lhm {
class AtaSmartPolling;

class StorageSmartSource final : public ISensorSource {
public:
    using Call = std::function<QDBusMessage(const QDBusMessage&, int timeoutMs)>;
    using Now = std::function<std::chrono::steady_clock::time_point()>;

    explicit StorageSmartSource(QString sysRoot = QStringLiteral("/sys"),
        QString udevData = QStringLiteral("/run/udev/data"), Call call = {},
        std::shared_ptr<AtaSmartPolling> ata = {}, Now now = std::chrono::steady_clock::now);
    ~StorageSmartSource() override;

    [[nodiscard]] QString sourceId() const override;
    [[nodiscard]] std::chrono::milliseconds pollInterval() const override;
    [[nodiscard]] QList<SensorMetadata> discover() override;
    [[nodiscard]] QList<SensorSample> read() override;
    [[nodiscard]] QList<SensorSample> readForMode(bool experimentalEnabled) override;
    [[nodiscard]] std::optional<QList<SensorMetadata>> takeUpdatedCatalog() override;
    [[nodiscard]] std::optional<telemetry::SourceObservation> telemetryObservation() const override;

private:
    struct State;
    std::unique_ptr<State> m_state;
};
}
