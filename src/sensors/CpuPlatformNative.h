#pragma once

#include "sensors/CpuPlatformSnapshot.h"

namespace lhm {
[[nodiscard]] CpuField<QList<int>> readCpuPlatformAffinity();
[[nodiscard]] QMap<int, CpuCpuidData> readCpuPlatformCpuid(const QList<int>& cpus);
}
