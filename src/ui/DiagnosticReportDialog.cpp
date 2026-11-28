#include "ui/DiagnosticReportDialog.h"
#include "ui/DialogTitleBar.h"
#include "app/DiagnosticOutput.h"
#include "app/DiagnosticRun.h"
#include "core/ApplicationSettings.h"
#include "sensors/UmcTimingSnapshot.h"
#include <QJsonDocument>

#include <QCheckBox>
#include <QComboBox>
#include <QEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QLineEdit>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonObject>
#include <QLabel>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollArea>
#include <QDir>
#include <QTemporaryFile>
#include <QVBoxLayout>
#include <algorithm>
#include <utility>

namespace lhm {
namespace {
using namespace Qt::StringLiterals;

QLabel* textLabel(QWidget* parent, const QString& name = {})
{
    auto* label = new QLabel(parent);
    label->setObjectName(name);
    label->setTextFormat(Qt::PlainText);
    label->setWordWrap(true);
    return label;
}
}

DiagnosticReportDialog::DiagnosticReportDialog(QWidget* parent, QString outputDirectory, bool extended)
    : QDialog(parent), m_outputDirectory(std::move(outputDirectory)), m_extended(extended)
{
    setObjectName(u"diagnosticReportSummary"_s);
    setAttribute(Qt::WA_WindowPropagation);
    installDialogTitleBar(*this);
    setMinimumWidth(400);

    auto* layout = new QVBoxLayout(this);
    m_hint = textLabel(this, u"diagnosticReportHint"_s);
    m_hint->setProperty("secondaryText", true);
    layout->addWidget(m_hint);

    m_progress = textLabel(this, u"diagnosticReportProgress"_s);
    layout->addWidget(m_progress);
    m_bar = new QProgressBar(this);
    m_bar->setObjectName(u"diagnosticReportProgressBar"_s);
    m_bar->setFixedHeight(6);
    m_bar->setTextVisible(false);
    // Collection reports stage transitions without an estimate for individual stages.
    m_bar->setRange(0, 0);
    layout->addWidget(m_bar);

    m_status = textLabel(this, u"diagnosticReportStatus"_s);
    auto font = m_status->font();
    font.setBold(true);
    m_status->setFont(font);
    layout->addWidget(m_status);

    auto* scroll = new QScrollArea(this);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->viewport()->setAutoFillBackground(false);
    scroll->setMinimumHeight(160);
    auto* details = new QWidget(scroll);
    scroll->setWidget(details);
    details->setAutoFillBackground(false);
    m_summary = scroll;
    layout->addWidget(m_summary, 1);

    auto* results = new QVBoxLayout(details);
    results->setContentsMargins(0, 0, 6, 0);
    auto* counts = new QFormLayout;
    const QString names[]{u"diagnosticReportRowCount"_s, u"diagnosticReportSensorCount"_s, u"diagnosticReportDeviceCount"_s};
    for (int i = 0; i < 3; ++i) {
        m_countTitles[i] = new QLabel(details);
        m_counts[i] = textLabel(details, names[i]);
        counts->addRow(m_countTitles[i], m_counts[i]);
    }
    results->addLayout(counts);
    m_stages = textLabel(details, u"diagnosticReportStages"_s);
    m_issues = textLabel(details, u"diagnosticReportIssues"_s);
    results->addWidget(m_stages);
    results->addWidget(m_issues);
    results->addStretch();

    m_verificationComments = new QCheckBox(this);
    m_verificationComments->setObjectName(u"includeVerificationComments"_s);
    m_verificationLogs = new QCheckBox(this);
    m_verificationLogs->setObjectName(u"includeVerificationLogs"_s);
    layout->addWidget(m_verificationComments);
    layout->addWidget(m_verificationLogs);

    auto* footer = new QFrame(this);
    footer->setObjectName(u"settingsFooter"_s);
    auto* buttons = new QHBoxLayout(footer);
    buttons->setContentsMargins(0, 8, 0, 0);
    buttons->addStretch();
    m_run = new QPushButton(footer);
    m_run->setObjectName(u"runDiagnosticReport"_s);
    m_save = new QPushButton(footer);
    m_save->setObjectName(u"saveDiagnosticReport"_s);
    m_close = new QPushButton(footer);
    m_close->setObjectName(u"closeDiagnosticReport"_s);
    for (auto* button : {m_run, m_save, m_close}) {
        button->setAutoDefault(false);
        buttons->addWidget(button);
    }
    layout->addWidget(footer);

    connect(m_run, &QPushButton::clicked, this, &DiagnosticReportDialog::beginRun);
    connect(m_save, &QPushButton::clicked, this, &DiagnosticReportDialog::saveReport);
    connect(m_close, &QPushButton::clicked, this, &QDialog::reject);
    retranslate();
    updateControls();
}

void DiagnosticReportDialog::setStartAvailable(bool available)
{
    m_startAvailable = available;
    updateControls();
}

void DiagnosticReportDialog::setRunStage(DiagnosticRunStage stage)
{
    if (m_stage) {
        m_stage = stage;
        m_progress->setText(stageLabel(stage));
    }
}

void DiagnosticReportDialog::showReport(DiagnosticReport report)
{
    m_stage.reset();
    m_report = std::move(report);
    m_verificationComments->setChecked(false);
    m_verificationLogs->setChecked(false);
    updateSummary();
    updateControls();
    adjustSize();
}

void DiagnosticReportDialog::showCollectionError()
{
    m_stage.reset();
    m_report.reset();
    m_failed = true;
    updateSummary();
    updateControls();
    adjustSize();
}

void DiagnosticReportDialog::changeEvent(QEvent* event)
{
    QDialog::changeEvent(event);
    if (event->type() == QEvent::LanguageChange) {
        retranslate();
    }
}

void DiagnosticReportDialog::beginRun()
{
    if (!m_startAvailable || m_stage || m_choosingFile)
        return;
    m_report.reset();
    m_failed = false;
    m_stage = DiagnosticRunStage::Baseline;
    m_progress->setText(stageLabel(*m_stage));
    updateControls();
    adjustSize();
    emit runRequested();
}

void DiagnosticReportDialog::saveReport()
{
    if (!m_report || m_stage || m_choosingFile) {
        return;
    }
    const auto showError = [this](const QString& message) {
        auto* error = new QMessageBox(QMessageBox::Warning, windowTitle(), message, QMessageBox::Close, this);
        error->setTextFormat(Qt::PlainText);
        error->setObjectName(u"diagnosticReportSaveError"_s);
        error->setAttribute(Qt::WA_DeleteOnClose);
        error->setAttribute(Qt::WA_WindowPropagation);
        installDialogTitleBar(*error);
        error->open();
    };
    const auto directory = m_outputDirectory.isEmpty() ? diagnosticOutputDirectory({}) : m_outputDirectory;
    if (const auto error = prepareDiagnosticOutputDirectory(directory); !error.isEmpty()) {
        showError(error);
        return;
    }
    const auto purpose = m_extended ? DiagnosticPurpose::Extended : DiagnosticPurpose::Report;
    const QDir folder(directory);
    const auto extension = u".json"_s;
    const auto suggested = availableDiagnosticFile(folder, diagnosticFileStem(m_report->hardwarePrefix, purpose), extension);
    const auto json = m_report->jsonWithVerificationDetails(m_verificationComments->isChecked(),
                                                           m_verificationLogs->isChecked());
    m_choosingFile = true;
    updateControls();
    auto* chooser = new QFileDialog(this, tr("Save diagnostic report"), directory, tr("JSON files (*.json)"));
    chooser->setObjectName(u"diagnosticReportFileChooser"_s);
    // The translated Qt dialog keeps the application language under Wayland.
    chooser->setOption(QFileDialog::DontUseNativeDialog);
    if (auto* location = chooser->findChild<QComboBox*>(u"lookInCombo"_s))
        location->setLayoutDirection(Qt::LeftToRight);
    if (auto* filename = chooser->findChild<QLineEdit*>(u"fileNameEdit"_s)) {
        filename->setLayoutDirection(Qt::LeftToRight);
        filename->setAlignment(Qt::AlignLeft);
    }
    chooser->setAttribute(Qt::WA_WindowPropagation);
    chooser->setAttribute(Qt::WA_DeleteOnClose);
    chooser->setAcceptMode(QFileDialog::AcceptSave);
    chooser->setOption(QFileDialog::DontConfirmOverwrite);
    chooser->setDefaultSuffix(u"json"_s);
    chooser->selectFile(suggested);
    connect(chooser, &QDialog::finished, this, [this] {
        m_choosingFile = false;
        updateControls();
    });
    connect(chooser, &QFileDialog::fileSelected, this,
        [this, showError, json, hardwarePrefix = m_report->hardwarePrefix, suggested, purpose, extension](const QString& path) {
            const QFileInfo selected(path);
            const QDir target = selected.absoluteDir();
            const bool useDefault = path == suggested;
            const auto suffix = useDefault ? extension
                : selected.suffix().isEmpty() ? QString{} : u'.' + selected.suffix();
            QString error;
            QString savedPath;
            QTemporaryFile temporary(target.filePath(u".lhm-diagnostic-report.XXXXXX"_s));
            if (temporary.open() && temporary.write(json) == json.size() && temporary.flush()) {
                temporary.close();
                const auto stem = useDefault ? diagnosticFileStem(hardwarePrefix, purpose) : selected.completeBaseName();
                savedPath = publishDiagnosticFile(temporary, target, stem, suffix, error);
            } else {
                error = temporary.errorString();
            }
            if (savedPath.isEmpty())
                showError(diagnosticOutputError(target.absolutePath(), error));
            else
                emit reportSaved(savedPath);
        });
    chooser->QDialog::open();
}

void DiagnosticReportDialog::updateControls()
{
    const bool running = m_stage.has_value();
    m_run->setEnabled(m_startAvailable && !running && !m_choosingFile);
    m_save->setEnabled(m_report.has_value() && !running && !m_choosingFile);
    m_hint->setVisible(!running && !m_report);
    m_progress->setVisible(running);
    m_bar->setVisible(running);
    m_status->setVisible(m_report.has_value() || m_failed);
    m_summary->setVisible(m_report.has_value());
    const auto hasDetail = [this](const QString& field) {
        return m_report && std::ranges::any_of(m_report->sensorVerificationDetails,
            [&](const auto& entry) { return entry.toObject().contains(field); });
    };
    m_verificationComments->setVisible(hasDetail(u"comment"_s));
    m_verificationLogs->setVisible(hasDetail(u"log"_s));
    m_verificationComments->setEnabled(!m_choosingFile);
    m_verificationLogs->setEnabled(!m_choosingFile);
}

void DiagnosticReportDialog::retranslate()
{
    setWindowTitle(tr("Diagnostic report"));
    m_hint->setText(m_extended
        ? tr("The report records sensor readings at idle and under a short processor load. It also tests a supported graphics adapter when available.")
        : tr("Collect current readings and hardware information, then save the report as JSON."));
    m_run->setText(tr("Diagnostics"));
    m_save->setText(tr("Save report"));
    m_close->setText(tr("Close"));
    m_verificationComments->setText(tr("Include verification comments in the JSON"));
    m_verificationLogs->setText(tr("Include attached verification logs in the JSON"));
    m_countTitles[0]->setText(tr("Table rows"));
    m_countTitles[1]->setText(tr("Sensors in report"));
    m_countTitles[2]->setText(tr("Devices"));
    if (m_stage) {
        m_progress->setText(stageLabel(*m_stage));
    }
    updateSummary();
}

void DiagnosticReportDialog::updateSummary()
{
    if (!m_report) {
        m_status->setText(m_failed ? tr("The diagnostic report could not be collected.") : QString{});
        return;
    }
    const auto automatic = QJsonDocument::fromJson(m_report->json).object().value(u"diagnostic_run"_s).toObject();
    const bool partial = m_report->isPartial() || automatic.value(u"status"_s) == u"partial"_s;
    m_status->setText(partial ? tr("Partial report") : tr("Complete report"));
    m_counts[0]->setText(QString::number(m_report->rowCount));
    m_counts[1]->setText(QString::number(m_report->sensorCount));
    m_counts[2]->setText(QString::number(m_report->deviceCount));
    m_stages->setText(stageSummary(automatic.value(u"stages"_s).toArray()));
    m_stages->setVisible(!m_stages->text().isEmpty());
    m_issues->setText(issueSummary(*m_report));
    m_issues->setVisible(!m_issues->text().isEmpty());
}

QString DiagnosticReportDialog::stageLabel(DiagnosticRunStage stage) const
{
    switch (stage) {
    case DiagnosticRunStage::Baseline: return tr("Collecting diagnostic report…");
    case DiagnosticRunStage::Applicability: return tr("Checking diagnostic sources…");
    case DiagnosticRunStage::CpuEnergy: return tr("Measuring CPU energy…");
    case DiagnosticRunStage::AmdTelemetry: return tr("Collecting AMD telemetry…");
    case DiagnosticRunStage::Background: return tr("Measuring background activity…");
    case DiagnosticRunStage::CpuLoad: return tr("Running the CPU test…");
    case DiagnosticRunStage::RadeonLoad: return tr("Running the graphics adapter test…");
    case DiagnosticRunStage::Finalize: return tr("Preparing the final report…");
    }
    return {};
}

QString DiagnosticReportDialog::stageSummary(const QJsonArray& stages) const
{
    QStringList lines;
    const auto add = [&](const QString& name, const QJsonObject& outcome) {
        const auto status = outcome.value(u"status"_s).toString();
        if (status.isEmpty() || status == u"deferred") {
            return;
        }
        QString result;
        if (status == u"complete") {
            result = tr("Complete");
        } else if (status == u"partial") {
            result = tr("Partial");
        } else if (status == u"not_applicable") {
            result = tr("Not applicable");
        } else if (status == u"unavailable" || status == u"skipped") {
            result = tr("Unavailable");
        } else if (status == u"error") {
            result = tr("Error");
        } else if (status == u"confirmed") {
            result = tr("Load verified");
        } else if (status == u"activity_detected") {
            result = tr("Activity detected");
        } else if (status == u"no_notable_activity_in_available_channels") {
            result = tr("No notable activity in the measured channels");
        } else {
            result = tr("Unverified");
        }
        const auto reason = outcome.value(u"reason"_s).toString();
        if (reason == u"helper_unavailable") {
            result = tr("RAPL helper unavailable");
        } else if (reason == u"no_rapl_perf_domains") {
            result = tr("No compatible processor energy counters");
        } else if (reason == u"no_supported_renoir_device") {
            result = tr("This check requires a supported integrated Renoir graphics adapter.");
        } else if (reason == u"pci_inventory_incomplete") {
            result = tr("The graphics adapter could not be identified.");
        } else if (reason == u"runtime_suspended") {
            result = tr("The graphics adapter is suspended");
        } else if (reason == u"software_renderer") {
            result = tr("Software renderer");
        } else if (reason == u"adapter_mismatch") {
            result = tr("A different adapter was selected");
        }
        lines.append(tr("%1 — %2").arg(name, result));
    };

    for (const auto& entry : stages) {
        const auto stage = entry.toObject();
        const auto kind = stage.value(u"stage"_s).toString();
        if (kind == u"baseline") {
            add(tr("Base snapshot"), stage);
        } else if (kind == u"cpu_energy_ipc") {
            add(tr("CPU energy"), stage);
        } else if (kind == u"amd_telemetry") {
            add(tr("AMD telemetry"), stage);
        } else if (kind == u"amd_pm_table") {
            add(tr("AMD PM Table (%n frame(s))", nullptr, stage.value(u"frames"_s).toInt()), stage);
        } else if (kind == u"load_phases") {
            const auto phases = stage.value(u"phases"_s).toArray();
            if (phases.isEmpty()) {
                add(tr("Load tests"), stage);
            }
            for (const auto& entry : phases) {
                const auto phase = entry.toObject();
                const auto id = phase.value(u"id"_s).toString();
                const auto validation = phase.value(u"load_validation"_s).toObject();
                if (id == u"background") {
                    add(tr("Background activity"), validation);
                } else if (id == u"cpu_load") {
                    add(tr("CPU test"), validation);
                } else if (id == u"igpu_load") {
                    const auto rendering = validation.value(u"rendering"_s).toObject();
                    if (rendering.value(u"status"_s) == u"confirmed"_s) {
                        lines.append(tr("Rendering on the graphics adapter verified"));
                    } else if (rendering.isEmpty()) {
                        add(tr("Graphics adapter test"), validation);
                    } else {
                        add(tr("Graphics rendering"), rendering);
                    }
                    const auto growth = validation.value(u"activity_growth"_s).toObject();
                    const auto status = growth.value(u"status"_s).toString();
                    const auto reason = growth.value(u"reason"_s).toString();
                    if (status == u"confirmed") {
                        lines.append(tr("Increase in graphics load verified"));
                    } else if (status == u"not_detected") {
                        lines.append(tr("No sustained increase in graphics load was measured"));
                    } else if (!growth.isEmpty()) {
                        const auto description = reason == u"high_background_activity" ? tr("Background load was already high")
                            : reason == u"insufficient_background_samples" ? tr("Too few valid background readings")
                            : reason == u"insufficient_load_samples" ? tr("Too few valid readings under load")
                            : tr("The sustained load phase did not complete");
                        lines.append(tr("%1 — %2").arg(tr("Graphics load comparison inconclusive"), description));
                    }
                }
            }
        }
    }
    return lines.join(u'\n');
}

QString DiagnosticReportDialog::issueSummary(const DiagnosticReport& report) const
{
    QStringList lines;
    if (!report.issues.isEmpty())
        lines.append(tr("Sections with incomplete data"));
    for (const auto& issue : report.issues) {
        QString section;
        switch (issue.section) {
        case DiagnosticSection::Platform: section = tr("System and firmware"); break;
        case DiagnosticSection::Pci: section = tr("PCI devices"); break;
        case DiagnosticSection::Storage: section = tr("Storage"); break;
        case DiagnosticSection::Hwmon: section = tr("Hardware monitoring (hwmon)"); break;
        case DiagnosticSection::Graphics: section = tr("Graphics interfaces"); break;
        case DiagnosticSection::Network: section = tr("Network interfaces"); break;
        case DiagnosticSection::Battery: section = tr("Batteries"); break;
        case DiagnosticSection::Cpu: section = tr("CPU counters"); break;
        case DiagnosticSection::CpuTime: section = tr("CPU time counters"); break;
        case DiagnosticSection::Powercap: section = tr("Powercap energy counters"); break;
        case DiagnosticSection::RaplPerf: section = tr("RAPL perf event discovery"); break;
        case DiagnosticSection::Sources: section = tr("Sensor sources (%1)").arg(issue.source); break;
        }
        QString reason;
        switch (issue.reason) {
        case DiagnosticIssueReason::AccessDenied: reason = tr("Access denied"); break;
        case DiagnosticIssueReason::ReadError: reason = tr("Read error"); break;
        case DiagnosticIssueReason::UnrecognizedFormat: reason = tr("Unrecognized data format"); break;
        case DiagnosticIssueReason::DiscoveryError: reason = tr("Discovery failed"); break;
        case DiagnosticIssueReason::Unknown: reason = tr("Unknown cause"); break;
        }
        lines.append(tr("%1 (%2)").arg(section, reason));
    }
    const auto umc = QJsonDocument::fromJson(report.json).object().value(QStringLiteral("renoir_umc")).toObject();
    const auto explanation = umc.value(QStringLiteral("status")).toString() == QStringLiteral("ready")
        ? QString{} : renoirUmcAvailabilityDescription(umc.value(QStringLiteral("availability")).toObject());
    if (!explanation.isEmpty())
        lines.append(explanation);
    return lines.join(u'\n');
}
}
