#pragma once

#include "core/ApplicationSettings.h"

#include <QIcon>

class QModelIndex;
class QPalette;

namespace lhm {
// The index must refer to the original model's sensor name column.
[[nodiscard]] QIcon sensorIconFor(const QModelIndex& sourceIndex, const QPalette& palette,
                                  int extent, SensorIconSet set);
}
