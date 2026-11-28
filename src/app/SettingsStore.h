#pragma once

#include "core/LocalizedText.h"

#include "core/ApplicationSettings.h"
#include "core/DiagnosticSessionMode.h"
#include "core/FavoriteSensors.h"
#include "core/WindowLayout.h"

#include <QSettings>
#include <optional>

namespace lhm {
enum class DefaultMonitoringState { Ineligible, Pending, Complete };

struct DefaultMonitoringSaveResult {
    bool applied = false;
    LocalizedText error;
};

class SettingsStore final {
public:
    SettingsStore();
    [[nodiscard]] DefaultMonitoringState defaultMonitoringState(bool detachedData = false) const;
    [[nodiscard]] LocalizedText beginDefaultMonitoring(bool detachedData = false);
    [[nodiscard]] DefaultMonitoringSaveResult initializeDefaultMonitoring(
        const FavoriteSensors& favorites, const FavoriteLayoutSettings& layout,
        const FavoriteColorSettings& colors, bool detachedData = false);
    [[nodiscard]] UiLanguage loadLanguage();
    [[nodiscard]] bool raplSetupOffered() const;
    void rememberRaplSetupOffer();
    [[nodiscard]] ApplicationSettings loadSettings();
    [[nodiscard]] bool takeDefaultAutostart(LocalizedText& error);
    [[nodiscard]] bool hasPendingDiagnosticSession() const;
    [[nodiscard]] DiagnosticSessionMode diagnosticSessionMode() const;
    [[nodiscard]] LocalizedText armDiagnosticSession(DiagnosticSessionMode mode, const QString& outputDirectory = {});
    [[nodiscard]] std::optional<DiagnosticSessionMode> takeDiagnosticSession(LocalizedText& error, QString* outputDirectory = nullptr);
    [[nodiscard]] LocalizedText disarmDiagnosticSession();
    [[nodiscard]] WindowLayout loadLayout(bool detachedData) const;
    [[nodiscard]] MainWindowMode loadMainWindowMode(bool detachedData = false) const;
    [[nodiscard]] static QString sensorVerificationPath(bool detachedData = false);
    [[nodiscard]] FavoriteSensors loadFavorites(bool detachedData = false);
    [[nodiscard]] FavoriteLayoutSettings loadFavoriteLayout(bool detachedData = false) const;
    [[nodiscard]] FavoriteColorSettings loadFavoriteColors(const FavoriteSensors& favorites, bool detachedData = false) const;
    [[nodiscard]] FavoriteChartSettings loadFavoriteChartSettings(bool detachedData = false) const;
    [[nodiscard]] LocalizedText saveFavorites(const FavoriteSensors& favorites, bool detachedData = false,
                                               const FavoriteColorSettings* colors = nullptr);
    [[nodiscard]] LocalizedText saveFavoriteLayout(const FavoriteLayoutSettings& layout, bool detachedData = false);
    [[nodiscard]] LocalizedText saveFavoriteColors(const FavoriteColorSettings& colors, bool detachedData = false);
    // Include lists only when the settings draft changes them.
    [[nodiscard]] LocalizedText saveSettings(const ApplicationSettings& settings, bool saveThresholds = true,
                                              const FavoriteSensors* favorites = nullptr, bool detachedData = false,
                                              const FavoriteColorSettings* colors = nullptr,
                                              const QHash<SensorId, SensorScaleCandidate>* scales = nullptr);
    [[nodiscard]] LocalizedText saveAutostart(bool enabled);
    [[nodiscard]] LocalizedText restoreDefaults(const ApplicationSettings& settings,
        const FavoriteSensors& favorites, const FavoriteLayoutSettings& layout,
        const FavoriteColorSettings& colors, bool detachedData = false, bool pendingMonitoring = false);
    [[nodiscard]] LocalizedText savePanelCount(int count);
    [[nodiscard]] LocalizedText saveMainWindowMode(MainWindowMode mode, bool detachedData = false);
    [[nodiscard]] LocalizedText saveLayout(const WindowLayout& layout, bool detachedData);

private:
    [[nodiscard]] LocalizedText saveValues(QVariantMap values,
                                           const UserSensorThresholds* userThresholds = nullptr,
                                           bool replaceProfile = false) const;
    mutable bool m_malformedIni = false;
    bool m_newProfile = false;
};
}
