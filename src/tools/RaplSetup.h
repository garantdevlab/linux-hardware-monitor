#pragma once

#include <functional>
#include <optional>
#include <string>
#include <sys/types.h>

namespace lhm::rapl::setup {
inline constexpr auto executable = "/usr/libexec/linux-hw-monitor/lhm-rapl-setup";

// Values form the exit-status contract with the ordinary-user GUI.
enum class Result { Ready = 0, InvalidCaller = 2, OtherUser = 3, CustomConfiguration = 4,
                    ConfigurationFailed = 5, ActivationFailed = 6, PackageRequired = 7, Busy = 8 };
enum class Systemd { Reload, InspectSocket, InspectService, EnableSocket, StartSocket };
using Manager = std::function<std::optional<std::string>(Systemd)>;

[[nodiscard]] std::optional<uid_t> parseUid(const std::string& text);
[[nodiscard]] Result configure(const std::string& root, uid_t caller, uid_t administrator, const Manager& manager);
}
