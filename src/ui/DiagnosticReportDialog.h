#pragma once

#include "app/DiagnosticReport.h"

#include <QDialog>
#include <optional>

class QLabel;
class QCheckBox;
class QJsonArray;
class QProgressBar;
class QPushButton;

namespace lhm {
enum class DiagnosticRunStage;

class DiagnosticReportDialog final : public QDialog {
    Q_OBJECT

public:
    explicit DiagnosticReportDialog(QWidget* parent, QString outputDirectory = {}, bool extended = false);
    [[nodiscard]] bool extended() const { return m_extended; }
    void beginRun();
    void setStartAvailable(bool available);
    void setRunStage(DiagnosticRunStage stage);
    void showReport(DiagnosticReport report);
    void showCollectionError();

signals:
    void runRequested();
    void reportSaved(const QString& path);

protected:
    void changeEvent(QEvent* event) override;

private:
    void saveReport();
    void updateControls();
    void retranslate();
    void updateSummary();
    [[nodiscard]] QString stageLabel(DiagnosticRunStage stage) const;
    [[nodiscard]] QString stageSummary(const QJsonArray& stages) const;
    [[nodiscard]] QString issueSummary(const DiagnosticReport& report) const;

    QLabel* m_hint;
    QLabel* m_status;
    QLabel* m_progress;
    QProgressBar* m_bar;
    QWidget* m_summary;
    QLabel* m_countTitles[3];
    QLabel* m_counts[3];
    QLabel* m_stages;
    QLabel* m_issues;
    QCheckBox* m_verificationComments;
    QCheckBox* m_verificationLogs;
    QPushButton* m_run;
    QPushButton* m_save;
    QPushButton* m_close;
    std::optional<DiagnosticReport> m_report;
    std::optional<DiagnosticRunStage> m_stage;
    const QString m_outputDirectory;
    const bool m_extended;
    bool m_startAvailable = true;
    bool m_choosingFile = false;
    bool m_failed = false;
};
}
