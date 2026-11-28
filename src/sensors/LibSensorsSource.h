#pragma once

#include "sensors/ISensorSource.h"

#include <QMap>
#include <functional>
#include <memory>

namespace lhm {
struct CpuPlatformSnapshot;

// hwmonPath identifies one coretemp instance. Keys are the original tempN_input attributes.
[[nodiscard]] QMap<QString, CoretempTemperature> coretempTemperatureBindings(const QString& hwmonPath,
    const CpuPlatformSnapshot& snapshot, const std::function<bool()>& cancelled = {});

class LibSensorsSource final : public ISensorSource {
public:
    LibSensorsSource();
    explicit LibSensorsSource(QString configurationFile);
    ~LibSensorsSource() override;

    [[nodiscard]] QString sourceId() const override;
    [[nodiscard]] std::chrono::milliseconds pollInterval() const override;
    [[nodiscard]] QList<SensorMetadata> discover() override;
    [[nodiscard]] QList<SensorSample> read() override;
    [[nodiscard]] QList<SensorSample> readForMode(bool experimentalEnabled) override;

private:
    struct State;
    QString m_configurationFile;
    std::unique_ptr<State> m_state;
};
}
