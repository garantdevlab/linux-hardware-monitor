#pragma once

#include "core/ApplicationSettings.h"
#include "core/DiagnosticSessionMode.h"
#include "core/FavoriteSensors.h"
#include "core/LocalizedText.h"
#include "core/SensorScale.h"
#include "app/TelemetryValidation.h"
#include "ui/HardwareDiagnosticsDialog.h"

#include <QDialog>
#include <QLocale>
#include <QPersistentModelIndex>

class QCheckBox;
class QComboBox;
class QDialogButtonBox;
class QRegularExpressionValidator;
class QLineEdit;
class QListWidget;
class QTabWidget;
class QFormLayout;
class QLabel;
class QPushButton;
class QScrollArea;
class QStackedWidget;
class QTreeWidget;

namespace lhm {
class FavoritesPage;
class SensorTreeModel;
class SettingsSection;
class TelemetryValidationPage;
class ValidationUtilityPanel;
struct UiTheme;

class SettingsDialog final : public QDialog {
    Q_OBJECT

public:
    struct AppearanceGroup {
        QString id;
        QString parent;
        QString name;

        friend bool operator==(const AppearanceGroup&, const AppearanceGroup&) = default;
    };

    struct ThresholdSensor {
        SensorId id;
        QString component;
        QString name;
        QString unit;

        friend bool operator==(const ThresholdSensor&, const ThresholdSensor&) = default;
    };

    struct ScaleSensor {
        ThresholdSensor details;
        QPersistentModelIndex row;

        friend bool operator==(const ScaleSensor&, const ScaleSensor&) = default;
    };

    explicit SettingsDialog(const ApplicationSettings& settings, bool autostartAvailable,
                            bool allowStatisticsReset, QWidget* parent, const FavoriteSensors& favorites = {},
                            bool favoriteColorsEnabled = false);
    ~SettingsDialog() override;
    void accept() override;
    void setTheme(const UiTheme& theme);
    void showApplyError(const QList<LocalizedText>& errors, bool autostartEnabled, bool thresholdsApplied = false);
    void setRaplSetupAvailable(bool available);
    void setHardwareDiagnosticPlatform(bool host);
    [[nodiscard]] DiagnosticSettings diagnosticDraft() const;
    void setHardwareDiagnosticResult(HardwareDiagnosticAction action, const QString& result);
    [[nodiscard]] TelemetryValidationPage& telemetryValidationPage() const { return *m_telemetryValidation; }
    void setDiagnosticSessionOptions(bool running);
    void setGroupCatalog(QList<AppearanceGroup> groups);
    void setThresholdCatalog(QList<ThresholdSensor> sensors);
    void setFavoriteCatalog(FavoriteSensors sensors);
    void setScaleSettings(SensorTreeModel& model, const QHash<SensorId, SensorScaleCandidate>& scales);
    void setScaleCatalog(QList<ScaleSensor> sensors);
    [[nodiscard]] const QHash<SensorId, SensorScaleCandidate>& manualScalesDraft() const;
    [[nodiscard]] const FavoriteSensors& favoritesDraft() const;
    [[nodiscard]] bool favoriteColorsDraft() const;
    void setFactoryDefaultMonitoring(FavoriteSensors favorites, FavoriteLayoutSettings layout, bool deferred = false);
    [[nodiscard]] bool factoryResetDraft() const { return m_factoryReset; }
    [[nodiscard]] bool factoryMonitoringEdited() const { return m_factoryMonitoringEdited; }
    [[nodiscard]] bool factoryMonitoringDeferred() const { return m_factoryMonitoringDeferred; }
    [[nodiscard]] const FavoriteLayoutSettings& factoryLayoutDraft() const { return m_factoryLayout; }
    void focusThresholdSensor(const SensorId& id);
    void focusScaleSensor(const SensorId& id);
    void focusMonitoring();

signals:
    void settingsApplied(const lhm::ApplicationSettings& settings);
    void factoryDefaultsRequested();
    void resetStatisticsRequested();
    void diagnosticReportRequested();
    void savedSensorVerificationsRequested();
    void advancedDiagnosticReportRequested();
    void diagnosticSessionRestartRequested(lhm::DiagnosticSessionMode mode);
    void hardwareDiagnosticsRequested(lhm::HardwareDiagnosticAction action);
    void raplSetupRequested();

protected:
    void changeEvent(QEvent* event) override;

private:
    struct ThresholdDraft {
        QString unit;
        bool enabled = false;
        std::array<QString, 4> bounds;

        friend bool operator==(const ThresholdDraft&, const ThresholdDraft&) = default;
    };

    struct ScaleDraft {
        SensorScaleCandidate range;
        std::array<std::optional<QString>, 2> invalidInput;
    };

    void retranslateUi();
    void showAboutApplication();
    QWidget* setupDebugFolder(QWidget* parent);
    enum class DiagnosticPage { Report, Advanced, Recording, CpuAutotest, Hardware, Telemetry };
    static constexpr int diagnosticPageRole = Qt::UserRole + 1;
    static constexpr int debugGroupRow = 4;
    QWidget* setupDiagnosticCommands(QWidget* parent);
    [[nodiscard]] DiagnosticPage diagnosticPage() const;
    void refreshDiagnosticCommand();
    void refreshStandardDiagnostics();
    void chooseAdvancedDiagnostics();
    void checkStandardUtilities(DiagnosticPage page);
    void recheckDeveloperOperation();
    void adjustHeightToContents();
    void refreshApplyError();
    void loadDraft(const ApplicationSettings& settings);
    void refreshGroupList();
    void refreshMoveButtons();
    void moveGroup(int offset);
    void setupThresholdEditor(QWidget* parent);
    void retranslateThresholdEditor();
    void refreshThresholdList(std::optional<SensorId> selection = std::nullopt);
    void loadThresholdEditor();
    void updateThresholdButtons();
    void editThreshold(std::optional<std::size_t> field = std::nullopt);
    void revertThreshold();
    void removeThreshold();
    void loadThresholdDrafts(const UserSensorThresholds& rules);
    void clearThresholdError();
    void markThresholdsApplied();
    QWidget* setupScaleEditor(QWidget* parent);
    void refreshScaleList(std::optional<SensorId> selection = std::nullopt);
    void loadScaleEditor();
    void refreshAutomaticScale();
    void changeScaleMode(int index);
    void editScaleBound(std::size_t bound, const QString& text);
    [[nodiscard]] std::optional<SensorId> selectedScale() const;
    [[nodiscard]] QString scaleBoundText(long double bound, const QString& unit) const;
    [[nodiscard]] bool validateScaleDrafts();
    [[nodiscard]] std::optional<SensorId> selectedThreshold() const;
    [[nodiscard]] std::optional<UserSensorThresholds> validatedThresholdDraft();
    [[nodiscard]] ApplicationSettings draft() const;
    bool applyDraft();

    QCheckBox* m_autostart;
    QCheckBox* m_startMinimized;
    QCheckBox* m_restoreWindowPosition;
    QCheckBox* m_showSplashScreen;
    QCheckBox* m_experimentalSensors;
    QComboBox* m_mainInterval;
    std::chrono::seconds m_slowInterval;
    QComboBox* m_panelCount;
    QComboBox* m_theme;
    QComboBox* m_density;
    QComboBox* m_fontPointSize;
    QComboBox* m_memoryVolumeUnit;
    QCheckBox* m_alternatingRows;
    QCheckBox* m_rowHover;
    std::array<QCheckBox*, InterfaceSettings::tableColumnIds.size()> m_tableColumns;
    QCheckBox* m_sensorIcons;
    QComboBox* m_sensorIconSet;
    QLabel* m_applyError;
    QLabel* m_autostartHelp;
    QLabel* m_experimentalSensorsHelp;
    QLabel* m_pollingHelp;
    std::array<QLabel*, 4> m_standardDescriptions{};
    std::array<QLabel*, 4> m_standardHints{};
    std::array<QPushButton*, 4> m_standardActions{};
    std::array<ValidationUtilityPanel*, 3> m_standardUtilities{};
    bool m_canRestartForRecording = false;
    bool m_diagnosticSessionRunning = false;
    bool m_checkedArchiveUtilities = false;
    bool m_checkedAdvancedUtilities = false;
    bool m_hardwareArchiveReady = false;
    QString m_hardwareArchiveDetail;
    QCheckBox* m_developerToggle;
    QPushButton* m_savedSensorVerifications;
    QLabel* m_debugFolderLabel;
    QLineEdit* m_debugFolderPath;
    QPushButton* m_openDebugFolder;
    QPushButton* m_changeDebugFolder;
    QLabel* m_debugFolderError;
    QString m_debugFolderDraft;
    QListWidget* m_developerOperations;
    QLabel* m_developerDescription;
    QColor m_debugListAccent;
    QLabel* m_developerApplicability;
    QLabel* m_developerPermissions;
    QLabel* m_developerResult;
    QPushButton* m_developerRun;
    QStackedWidget* m_developerDetails;
    TelemetryValidationPage* m_telemetryValidation;
    ValidationUtilityPanel* m_developerUtilities;
    HardwareDiagnosticCapability m_developerCapability{};
    ValidationPreflight m_developerPreflight;
    quint64 m_developerCheck = 0;
    bool m_checkingDeveloperOperation = false;
    QHash<HardwareDiagnosticAction, QString> m_developerResults;
    std::optional<HardwareDiagnosticAction> m_runningDeveloperOperation;
    QString m_pinnacleActiveState;
    QString m_pinnacleUnitState;
    bool m_liveDiagnostics = false;
    QPushButton* m_connectRapl;
    QPushButton* m_resetStatistics = nullptr;
    QFormLayout* m_pollingLayout;
    QFormLayout* m_tableLayout;
    SettingsSection* m_pollingGroup;
    SettingsSection* m_tableGroup;
    SettingsSection* m_sectionsGroup;
    QFormLayout* m_styleLayout;
    QFormLayout* m_valueFormatLayout;
    SettingsSection* m_styleGroup;
    SettingsSection* m_valueFormatGroup;
    SettingsSection* m_visualizationsGroup;
    QCheckBox* m_favoriteColors;
    bool m_factoryReset = false;
    bool m_factoryMonitoringEdited = false;
    bool m_factoryMonitoringDeferred = false;
    FavoriteLayoutSettings m_factoryLayout;
    QTreeWidget* m_groupTree;
    QPushButton* m_moveGroupUp;
    QPushButton* m_moveGroupDown;
    GroupAppearance m_groupAppearance;
    QList<AppearanceGroup> m_groupCatalog;
    SettingsSection* m_thresholdGroup;
    QWidget* m_thresholdEditor;
    QLineEdit* m_thresholdSearch;
    QCheckBox* m_thresholdConfiguredOnly;
    QListWidget* m_thresholdList;
    QLabel* m_thresholdSensorLabel;
    QLabel* m_thresholdUnit;
    QLabel* m_thresholdHelp;
    QCheckBox* m_thresholdEnabled;
    QFormLayout* m_thresholdForm;
    std::array<QLineEdit*, 4> m_thresholdFields;
    QPushButton* m_thresholdRevert;
    QPushButton* m_thresholdRemove;
    const QLocale m_thresholdLocale;
    QRegularExpressionValidator* m_integerPercent = nullptr;
    QList<ThresholdSensor> m_thresholdCatalog;
    QHash<SensorId, ThresholdDraft> m_thresholdDrafts;
    QHash<SensorId, ThresholdDraft> m_appliedThresholds;
    LocalizedText m_thresholdError;
    bool m_loadingThresholdEditor = false;
    QList<LocalizedText> m_errors;
    QTabWidget* m_tabs;
    QScrollArea* m_generalPage;
    QScrollArea* m_diagnosticsPage;
    QPushButton* m_about;
    QWidget* m_sensorsPage;
    QWidget* m_warningsPage;
    QScrollArea* m_appearancePage;
    QLabel* m_scaleHeading;
    QLineEdit* m_scaleSearch;
    QListWidget* m_scaleList;
    QWidget* m_scaleEditor;
    QLabel* m_scaleSensorLabel;
    QLabel* m_scaleAutomaticTitle;
    QLabel* m_scaleAutomatic;
    QLabel* m_scaleError;
    QFormLayout* m_scaleForm;
    QComboBox* m_scaleMode;
    std::array<QLineEdit*, 2> m_scaleBounds;
    SensorTreeModel* m_scaleModel = nullptr;
    QList<ScaleSensor> m_scaleCatalog;
    QPersistentModelIndex m_scaleRow;
    QHash<SensorId, ScaleDraft> m_scaleDrafts;
    QHash<SensorId, SensorScaleCandidate> m_validatedScales;
    bool m_loadingScaleEditor = false;
    FavoritesPage* m_favoritesPage;
    QDialogButtonBox* m_buttons = nullptr;
    QLabel* m_languageLabel;
    QComboBox* m_language;
};
}
