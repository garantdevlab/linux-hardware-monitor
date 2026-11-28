#pragma once

#include "core/DiagnosticSessionMode.h"

#include "core/ApplicationSettings.h"
#include "core/FavoriteSampleHistory.h"
#include "core/FavoriteSensors.h"
#include "core/WindowLayout.h"
#include "app/XdgAutostart.h"
#include "app/SensorVerification.h"
#include "ui/MonitoringStatus.h"
#include "ui/UiTheme.h"

#include <QMainWindow>
#include <QPersistentModelIndex>
#include <QTimer>

class QActionGroup;
class QMenu;
class QLabel;
class QPushButton;
class QStackedWidget;

namespace lhm {
struct DiagnosticRoots;
class FavoritesMonitorPage;
class SensorModelCoordinator;
class SensorPanelLayout;
class SensorTreeModel;
class TranslationManager;
class SensorSourceManager;
class SettingsStore;
class SettingsDialog;
class DiagnosticReportDialog;
class DiagnosticSession;
class DiagnosticStatus;
class TelemetryValidationRun;
class NvmeSmartSession;
class TurbostatSession;
struct ValidationOptions;
struct ValidationPreflight;
class StatusControls;
class SystemAppearance;

class MainWindow final : public QMainWindow {
    Q_OBJECT

public:
    explicit MainWindow(QWidget* parent = nullptr, bool detachedData = false,
                        SettingsStore* store = nullptr, int dataRows = 0,
                        TranslationManager* translations = nullptr);
    ~MainWindow() override;
    [[nodiscard]] const ApplicationSettings& settings() const { return m_settings; }
    [[nodiscard]] SensorSourceManager& sensorSources() { return *m_sources; }
    [[nodiscard]] SensorPanelLayout* sensorPanelLayout() const { return m_panels; }
    [[nodiscard]] const FavoriteSensors& favorites() const { return m_favorites; }
    [[nodiscard]] const FavoriteSampleHistory& favoriteSampleHistory() const { return m_favoriteHistory; }
    void setMonitoringError(LocalizedText error);
    void checkRaplSetupOnStartup();
    bool applySettings(const ApplicationSettings& settings);
    // Call on the window's thread after the user chooses a destination.
    [[nodiscard]] bool exportDiagnosticReport(const QString& path) const;
    [[nodiscard]] bool startDiagnosticSession(DiagnosticSessionMode mode, const QString& outputDirectory = {},
                                              QString* failure = nullptr);
    void recordDiagnosticSleep(bool sleeping);

signals:
    void favoritesChanged();
    void monitoringIntervalApplied(std::chrono::milliseconds interval);
    void diagnosticReportBusyChanged(bool busy);
    void diagnosticRunCancelRequested();
    void diagnosticRestartRequested();
    void diagnosticSessionFinished();

protected:
    void changeEvent(QEvent* event) override;
    void closeEvent(QCloseEvent* event) override;
    void showEvent(QShowEvent* event) override;

private:
    enum class SettingsTarget { Default, Thresholds, ScaleRange, Monitoring };

    void setupStatusControls();
    void syncFavoriteControls();
    void updateStatusControlsMinimum();
    void retranslateUi();
    void applyTheme();
    void applyStatusBarTheme();
    void refreshMonitoringStatus();
    [[nodiscard]] DiagnosticRoots diagnosticRoots() const;
    void showDiagnosticSaved(const QString& path, const QString& message);
    void openDiagnosticReport(SettingsDialog& parent, bool extended = false);
    void startDiagnosticReport(DiagnosticReportDialog& dialog);
    void addVerificationActions(QMenu& menu, const QModelIndex& row);
    void openSavedVerifications(SettingsDialog& parent);
    void openSensorVerification(QWidget& parent, const QPersistentModelIndex& row,
                                std::optional<SensorVerification> previous = {});
    [[nodiscard]] QJsonArray verificationReportEntries() const;
    void startTelemetryValidation(SettingsDialog& dialog, const ValidationOptions& options,
                                  const ValidationPreflight& preflight, TurbostatSession* turbostat,
                                  NvmeSmartSession* nvmeSmart);
    void openSettings(SettingsTarget target = SettingsTarget::Default, const SensorId& sensor = {});
    void switchWindowMode(MainWindowMode mode);
    void showWindowMode(MainWindowMode mode);
    void scheduleFavoriteCatalogRefresh();
    void refreshFavoriteCatalog();
    void updateFavoriteMarker(const QModelIndex& index, bool favorite);
    void toggleFavorite(const FavoriteSensor& sensor);
    void refreshFavoriteLabels(FavoriteSensors& favorites) const;
    void applyFavorites(FavoriteSensors favorites);
    void scheduleDefaultMonitoring();
    void initializeDefaultMonitoring();
    void applyFavoriteColors(FavoriteColorSettings colors);
    void commitFavoriteAccent(const SensorId& id, int accent);
    [[nodiscard]] LocalizedText commitFavorites(FavoriteSensors favorites);
    void commitFavoriteLayout(FavoriteLayoutSettings layout);
    [[nodiscard]] QList<LocalizedText> commitSettings(ApplicationSettings settings, FavoriteSensors favorites,
        bool colorsEnabled, const QHash<SensorId, SensorScaleCandidate>& scales,
        const FavoriteLayoutSettings* factoryLayout = nullptr, bool pendingMonitoring = false,
        bool* autostartAttempted = nullptr);
    void restoreWindowLayout(const WindowLayout& layout);
    void fitVisibleSize(const QRect& available);

    SettingsStore* m_store;
    bool m_detachedData;
    int m_dataRows;
    TranslationManager* m_translations;
    SensorTreeModel* m_model = nullptr;
    SensorModelCoordinator* m_coordinator = nullptr;
    MonitoringStatus m_monitoringStatus;
    LocalizedText m_monitoringError;
    LocalizedText m_statusOverride;
    QTimer m_statusTimer;
    XdgAutostart m_autostart;
    ApplicationSettings m_settings;
    FavoriteSensors m_favorites;
    FavoriteSampleHistory m_favoriteHistory;
    FavoriteLayoutSettings m_favoriteLayout;
    FavoriteColorSettings m_favoriteColors;
    bool m_favoriteColorsNeedSave = false;
    QHash<SensorId, QPersistentModelIndex> m_favoriteRows;
    bool m_favoriteCatalogPending = false;
    bool m_defaultMonitoringPending = false;
    bool m_defaultMonitoringQueued = false;
    SensorSourceManager* m_sources = nullptr;
    SensorPanelLayout* m_panels = nullptr;
    FavoritesMonitorPage* m_favoritesMonitor = nullptr;
    QStackedWidget* m_pages = nullptr;
    QAction* m_showSensors = nullptr;
    QAction* m_showFavorites = nullptr;
    QActionGroup* m_panelActions = nullptr;
    QAction* m_gridMode = nullptr;
    QAction* m_tilesMode = nullptr;
    QAction* m_gridTilesGap = nullptr;
    QAction* m_autoLayoutAction = nullptr;
    QPushButton* m_autoLayoutButton = nullptr;
    QAction* m_autoSeparator = nullptr;
    QLabel* m_statusText = nullptr;
    DiagnosticStatus* m_savedDiagnosticStatus = nullptr;
    StatusControls* m_statusControls = nullptr;
    QMetaObject::Connection m_sensorFocusConnection;
    bool m_switchingPage = false;
    MainWindowMode m_windowMode = MainWindowMode::Sensors;
    QAction* m_settingsAction = nullptr;
    bool m_diagnosticReportBusy = false;
    DiagnosticSession* m_diagnosticSession = nullptr;
    TelemetryValidationRun* m_telemetryValidation = nullptr;
    bool m_closeAfterDiagnosticSave = false;
    SystemAppearance* m_systemAppearance = nullptr;
    std::optional<UiTheme> m_theme;
    QMetaObject::Connection m_screenAreaChanged;
    bool m_trackingScreen = false;
    bool m_favoriteCardsMaterialized = false;
};
}
