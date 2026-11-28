#pragma once

#include "core/SensorTypes.h"
#include "sensors/TelemetryContracts.h"

#include <QList>
#include <chrono>

namespace lhm {
// Registration calls the two configuration getters in the manager's thread.
// They must be cheap and must not perform hardware I/O. Once registered,
// discover(), read() and destruction run on a single worker without a Qt event
// loop. Implementations only read hardware state and should bound blocking I/O.
class ISensorSource {
public:
    virtual ~ISensorSource() = default;

    [[nodiscard]] virtual QString sourceId() const = 0;
    // Each source requests a positive interval. The manager may override it.
    [[nodiscard]] virtual std::chrono::milliseconds pollInterval() const = 0;
    [[nodiscard]] virtual QList<SensorMetadata> discover() = 0;
    [[nodiscard]] virtual QList<SensorSample> read() = 0;
    // Mixed sources may skip optional I/O when experimental sensors are disabled.
    [[nodiscard]] virtual QList<SensorSample> readForMode(bool) { return read(); }
    // Called on the worker after read(). An updated catalog precedes its samples.
    [[nodiscard]] virtual std::optional<QList<SensorMetadata>> takeUpdatedCatalog() { return std::nullopt; }
    // Optional, localized source availability detail, delivered with the catalog.
    [[nodiscard]] virtual LocalizedText diagnostic() const { return {}; }
    // Optional typed evidence from the last read, copied on the worker with its batch.
    [[nodiscard]] virtual std::optional<telemetry::SourceObservation> telemetryObservation() const
    { return std::nullopt; }
    // Called on the worker when a run stops or is replaced while still registered.
    virtual void suspend() noexcept {}
};
}
