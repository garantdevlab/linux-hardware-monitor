#pragma once

#include <chrono>

namespace lhm {
inline constexpr auto radeonWarmup = std::chrono::seconds{2};
inline constexpr auto radeonMeasurement = std::chrono::seconds{6};
inline constexpr unsigned radeonWorkerTimeoutSeconds = 12;
inline constexpr int radeonSceneSize(int intensity) { return intensity == 2 ? 1024 : 768; }

enum class DiagnosticGpuExit {
    Success = 0,
    InvalidRequest,
    RuntimeUnavailable,
    DeviceUnavailable,
    AdapterMismatch,
    SoftwareRenderer,
    ContextFailed,
    DrawFailed,
    TimedOut,
    RendererUnverified
};
}
