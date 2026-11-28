#pragma once

#include "app/TelemetryValidation.h"
#include <QWidget>

class QCheckBox;
class QLabel;
class QLineEdit;
class QProgressBar;
class QPushButton;

namespace lhm {
class SettingsComboBox;
struct UiTheme;
QString debugDescription(const QLabel& label, const QColor& accent, const QString& introduction,
                         const QString& heading, const QStringList& checks);
class NvmeSmartSession;
class TurbostatSession;

class ValidationUtilityPanel final : public QWidget {
    Q_OBJECT

public:
    explicit ValidationUtilityPanel(QWidget* parent, const QString& installObjectName = {},
                                    const QString& refreshObjectName = {});
    void setPreflight(const ValidationPreflight& preflight);
    void setCheckingText(const QString& text);
    void setRefreshEnabled(bool enabled);
    void retranslate();
    void setTheme(const UiTheme& theme);

signals:
    void refreshRequested();

private:
    QString purpose(const QString& tool) const;
    void updateContents();

    ValidationPreflight m_preflight;
    QString m_checking;
    QString m_readyColor;
    QString m_attentionColor;
    QColor m_listAccent;
    QLabel* m_tools;
    QLineEdit* m_install;
    QLabel* m_packages;
    QPushButton* m_copy;
    QPushButton* m_refresh;
};

class TelemetryValidationPage final : public QWidget {
    Q_OBJECT

public:
    explicit TelemetryValidationPage(QWidget* parent);
    void refresh();
    void setAvailable(bool available);
    void setBusy(bool busy);
    void setProgress(const QString& phase, int percent);
    void setResult(const QString& result);
    void retranslate();
    void setTheme(const UiTheme& theme);

signals:
    void startRequested(const lhm::ValidationOptions& options, const lhm::ValidationPreflight& preflight,
                        lhm::TurbostatSession* turbostat, lhm::NvmeSmartSession* nvmeSmart);
    void stopRequested();

private:
    enum class Check { Passive, Again, Start };
    void checkUtilities(Check request);
    void checkTurbostat(bool starting);
    void checkNvmeSmart(bool starting);
    void startRun();
    void showPreflight();
    void updateActions();

    ValidationOptions m_options;
    ValidationPreflight m_preflight;
    bool m_available = false;
    bool m_busy = false;
    bool m_checking = false;
    bool m_initialized = false;
    bool m_turbostatRefused = false;
    QColor m_listAccent;
    TurbostatSession* m_turbostat = nullptr;
    NvmeSmartSession* m_nvmeSmart = nullptr;
    QStringList m_nvmeRefusedDevices;
    QString m_nvmeRefusal;
    QLabel* m_applicability;
    QLabel* m_gpuLabel;
    SettingsComboBox* m_gpu;
    QCheckBox* m_sleep;
    QLabel* m_runHint;
    ValidationUtilityPanel* m_utilities;
    QPushButton* m_start;
    QPushButton* m_stop;
    QLabel* m_phase;
    QProgressBar* m_progress;
    QLabel* m_result;
};
}
