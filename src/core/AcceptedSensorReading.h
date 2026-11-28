#pragma once

#include "core/SensorTypes.h"

#include <QMetaType>

namespace lhm {
// Snapshot timestamps can refer to an earlier cached or static reading.
// Availability, discontinuity and removal events do not add new measurements.
enum class AcceptedReadingKind { Live, Snapshot, Availability, Discontinuity, Removed };

struct AcceptedSensorReading {
    SensorId id;
    SensorReading reading;
    quint64 generation = 0;
    AcceptedReadingKind kind = AcceptedReadingKind::Live;
};
}

Q_DECLARE_METATYPE(lhm::AcceptedSensorReading)
