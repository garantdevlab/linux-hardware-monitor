#pragma once

#include "core/UserSensorThreshold.h"
#include "core/WindowLayout.h"

#include <QDir>
#include <QStringList>
#include <algorithm>
#include <array>
#include <chrono>

namespace lhm {
// Append values: existing settings and language item data keep their meanings.
enum class UiLanguage { English, Russian, German, French, Spanish, SimplifiedChinese, Arabic };

enum class TableDensity { Compact, Standard, Spacious };
enum class MemoryVolumeUnit { Megabytes, Mebibytes };
enum class SensorIconSet { Standard, Colored };
enum class InterfaceTheme { SoftBlueDark, SoftBlueLight, System };

struct StartupSettings {
    bool autostart = true;
    bool startMinimized = false;
    bool restoreWindowPosition = true;
    bool showSplashScreen = true;

    friend bool operator==(const StartupSettings&, const StartupSettings&) = default;
};

struct MonitoringSettings {
    inline static constexpr std::array mainIntervals{
        std::chrono::milliseconds{1000},
        std::chrono::milliseconds{2000}, std::chrono::milliseconds{5000}};
    inline static constexpr std::array slowIntervals{
        std::chrono::seconds{5}, std::chrono::seconds{10},
        std::chrono::seconds{30}, std::chrono::seconds{60}};

    // Intervals for reading sources. Views update through model notifications.
    std::chrono::milliseconds mainInterval{2000};
    std::chrono::seconds slowInterval{10};

    friend bool operator==(const MonitoringSettings&, const MonitoringSettings&) = default;
};

struct GroupAppearance {
    QStringList hiddenGroups = {};
    QStringList order = {};

    friend bool operator==(const GroupAppearance&, const GroupAppearance&) = default;
};

struct InterfaceSettings {
    inline static constexpr std::array tableColumnIds{
        QLatin1StringView("minimum"),
        QLatin1StringView("maximum"), QLatin1StringView("average")};
    using HiddenTableColumns = std::array<bool, tableColumnIds.size()>;

    int panelCount = 3;
    TableDensity density = TableDensity::Compact;
    int fontPointSize = 9;
    bool alternatingRows = true;
    bool rowHover = true;
    bool sensorIcons = true;
    GroupAppearance groups = {};
    MemoryVolumeUnit memoryVolumeUnit = MemoryVolumeUnit::Mebibytes;
    InterfaceTheme theme = InterfaceTheme::SoftBlueDark;
    SensorIconSet sensorIconSet = SensorIconSet::Colored;
    HiddenTableColumns hiddenTableColumns = {};

    friend bool operator==(const InterfaceSettings&, const InterfaceSettings&) = default;
};

struct DiagnosticSettings {
    bool debugMode = false;
    // The system Documents folder is resolved when this setting is empty.
    QString outputDirectory = {};

    friend bool operator==(const DiagnosticSettings&, const DiagnosticSettings&) = default;
};

struct ApplicationSettings {
    StartupSettings startup;
    MonitoringSettings monitoring;
    InterfaceSettings interface;
    UiLanguage language = UiLanguage::English;
    UserSensorThresholds userThresholds = {};
    bool experimentalSensorsEnabled = true;
    DiagnosticSettings diagnostics = {};

    [[nodiscard]] bool isValid() const
    {
        return std::ranges::find(MonitoringSettings::mainIntervals, monitoring.mainInterval)
                != MonitoringSettings::mainIntervals.end()
            && std::ranges::find(MonitoringSettings::slowIntervals, monitoring.slowInterval)
                != MonitoringSettings::slowIntervals.end()
            && language >= UiLanguage::English && language <= UiLanguage::Arabic
            && interface.panelCount >= 1 && interface.panelCount <= maximumSensorPanels
            && interface.fontPointSize >= 9 && interface.fontPointSize <= 12
            && interface.density >= TableDensity::Compact && interface.density <= TableDensity::Spacious
            && interface.memoryVolumeUnit >= MemoryVolumeUnit::Megabytes
            && interface.memoryVolumeUnit <= MemoryVolumeUnit::Mebibytes
            && interface.theme >= InterfaceTheme::SoftBlueDark && interface.theme <= InterfaceTheme::System
            && (interface.sensorIconSet == SensorIconSet::Standard || interface.sensorIconSet == SensorIconSet::Colored)
            && (diagnostics.outputDirectory.isEmpty() || QDir::isAbsolutePath(diagnostics.outputDirectory))
            && std::ranges::all_of(userThresholds.asKeyValueRange(), [](const auto& rule) {
                return validUserSensorId(rule.first) && rule.second.isValid();
            });
    }

    friend bool operator==(const ApplicationSettings&, const ApplicationSettings&) = default;
};
}
