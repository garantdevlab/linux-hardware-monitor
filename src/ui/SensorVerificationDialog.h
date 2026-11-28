#pragma once

#include "app/SensorVerification.h"

#include <QDialog>
#include <functional>

class QCheckBox;
class QDialogButtonBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;

namespace lhm {
class SettingsComboBox;
class SettingsSection;
struct UiTheme;

class SensorVerificationDialog final : public QDialog {
    Q_OBJECT

public:
    using ReadCurrent = std::function<std::optional<VerificationCapture>()>;
    using Commit = std::function<bool(const std::optional<SensorVerification>&)>;

    SensorVerificationDialog(QWidget& parent, const QString& sensorName, VerificationCapture current,
                             bool experimental, bool boardInput, std::optional<SensorVerification> previous,
                             ReadCurrent readCurrent, Commit commit);
    void setTheme(const UiTheme& theme);
    [[nodiscard]] static QString currencyText(VerificationCurrency currency);

private:
    void updateSnapshot(VerificationCurrency currency);
    void updateSave();
    void attachLog();
    void save();
    [[nodiscard]] QJsonValue referenceValue() const;

    VerificationCapture m_capture;
    QString m_log;
    QString m_logName;
    Commit m_commit;
    QLabel* m_reading;
    QLabel* m_timestamp;
    QLabel* m_status;
    QLabel* m_source;
    QLabel* m_currency;
    SettingsSection* m_comparisonSection;
    QCheckBox* m_comparison;
    SettingsComboBox* m_result;
    QLineEdit* m_referenceSource;
    QLineEdit* m_referenceValue;
    QLineEdit* m_referenceUnit;
    QCheckBox* m_assignment;
    QLineEdit* m_inputLabel;
    QLineEdit* m_inputSource;
    QPlainTextEdit* m_comment;
    QLabel* m_logLabel;
    QPushButton* m_removeLog;
    QLabel* m_error;
    QDialogButtonBox* m_buttons;
    QPushButton* m_save;
};
}
