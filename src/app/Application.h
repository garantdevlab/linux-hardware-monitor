#pragma once

#include <QString>

class QApplication;

namespace lhm {
inline constexpr char desktopApplicationId[] = "io.garantdevlab.LinuxHardwareMonitor";

[[nodiscard]] QString applicationBuildVersion();
void setApplicationIdentity();

class TranslationManager;
class SettingsStore;
int runApplication(QApplication& application, bool detachedData = false,
                   bool startMinimized = false, int dataRows = 0,
                   TranslationManager* translations = nullptr, SettingsStore* store = nullptr,
                   bool reuseRunningWindow = false, const QString& snapshotDirectory = {},
                   bool* restartRequested = nullptr);
}
