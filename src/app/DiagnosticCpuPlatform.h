#pragma once

#include <QJsonObject>
#include <functional>

namespace lhm {
struct CpuPlatformSnapshot;

namespace diagnostics {
class ReportText;

[[nodiscard]] QJsonObject serializeCpuPlatformReport(const CpuPlatformSnapshot& snapshot, const ReportText& privacy,
    const std::function<bool()>& cancelled);
}
}
