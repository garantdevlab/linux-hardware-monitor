#include "ui/TelemetryValidationPage.h"
#include "app/NvmeSmartSession.h"
#include "app/TurbostatSession.h"
#include "ui/UiTheme.h"
#include "ui/SettingsControls.h"

#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QFutureWatcher>
#include <QFontDatabase>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QHash>
#include <QLabel>
#include <QLineEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QSignalBlocker>
#include <QVBoxLayout>
#include <QtConcurrentRun>
#include <algorithm>

namespace lhm {
using namespace Qt::StringLiterals;

namespace {
QString debugList(const QLabel& label, const QColor& themeAccent, const QString& heading, const QStringList& items)
{
    auto font = label.font();
    const bool points = font.pointSizeF() > 0;
    if (points)
        font.setPointSizeF(std::max(1.0, font.pointSizeF() - 1));
    else
        font.setPixelSize(std::max(1, font.pixelSize() - 1));
    const QFontMetrics metrics(font);
    const auto indent = metrics.horizontalAdvance(u"00"_s);
    auto markerFont = font;
    if (points)
        markerFont.setPointSizeF(font.pointSizeF() + 1);
    else
        markerFont.setPixelSize(font.pixelSize() + 1);
    const auto markerWidth = QFontMetrics(markerFont).horizontalAdvance(u'•') + metrics.horizontalAdvance(u'\u00a0');
    const auto size = [points](const QFont& value) {
        return points ? QString::number(value.pointSizeF()) + u"pt"_s : QString::number(value.pixelSize()) + u"px"_s;
    };
    const auto accent = (themeAccent.isValid() ? themeAccent : label.palette().color(QPalette::Accent)).name();
    auto html = u"<b>%1</b>"_s.arg(heading.toHtmlEscaped());
    // Qt gives native HTML lists a large fixed indent. A hanging paragraph
    // keeps wrapped lines aligned with the text and lets us color just the dot.
    for (const auto& item : items) {
        html += u"<p style='margin:3px 0 0 %1px;text-indent:-%2px;font-size:%3'>"
                u"<span style='color:%4;font-size:%5'>•</span>&nbsp;%6</p>"_s
            .arg(indent + markerWidth).arg(markerWidth).arg(size(font), accent, size(markerFont), item);
    }
    return html;
}
}

QString debugDescription(const QLabel& label, const QColor& accent, const QString& introduction,
                         const QString& heading, const QStringList& checks)
{
    QStringList escaped;
    for (const auto& check : checks)
        escaped << check.toHtmlEscaped();
    return u"<p>%1</p>"_s.arg(introduction.toHtmlEscaped()) + debugList(label, accent, heading, escaped);
}

ValidationUtilityPanel::ValidationUtilityPanel(QWidget* parent, const QString& installObjectName,
                                               const QString& refreshObjectName)
    : QWidget(parent)
{
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    const auto label = [this, layout] {
        auto* field = new QLabel(this);
        field->setTextFormat(Qt::PlainText);
        field->setWordWrap(true);
        auto policy = field->sizePolicy();
        policy.setVerticalPolicy(QSizePolicy::Minimum);
        field->setSizePolicy(policy);
        layout->addWidget(field);
        return field;
    };
    m_tools = label();
    m_tools->setTextFormat(Qt::RichText);
    m_tools->setObjectName(u"debugUtilityList"_s);
    m_install = new QLineEdit(this);
    m_install->setLayoutDirection(Qt::LeftToRight);
    m_install->setAlignment(Qt::AlignLeft);
    m_install->setObjectName(installObjectName);
    m_install->setReadOnly(true);
    m_install->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    layout->addWidget(m_install);
    m_packages = label();
    m_packages->setTextFormat(Qt::RichText);
    auto* buttons = new QHBoxLayout;
    m_copy = new QPushButton(this);
    m_refresh = new QPushButton(this);
    m_refresh->setObjectName(refreshObjectName);
    m_copy->setAutoDefault(false);
    m_refresh->setAutoDefault(false);
    buttons->addWidget(m_copy);
    buttons->addWidget(m_refresh);
    buttons->addStretch();
    layout->addLayout(buttons);
    connect(m_refresh, &QPushButton::clicked, this, &ValidationUtilityPanel::refreshRequested);
    connect(m_copy, &QPushButton::clicked, this, [this] {
        QApplication::clipboard()->setText(m_install->text());
    });
    retranslate();
}

void ValidationUtilityPanel::setPreflight(const ValidationPreflight& preflight)
{
    m_preflight = preflight;
    m_checking.clear();
    updateContents();
}

void ValidationUtilityPanel::setCheckingText(const QString& text)
{
    m_checking = text;
    updateContents();
}

void ValidationUtilityPanel::setRefreshEnabled(bool enabled)
{
    m_refresh->setEnabled(enabled);
}

void ValidationUtilityPanel::setTheme(const UiTheme& theme)
{
    setPalette(theme.widgetPalette());
    m_listAccent = theme.widgetPalette().color(QPalette::Accent);
    const auto contrast = [&](QColor color) {
        const auto background = relativeLuminance(theme.alternateRow);
        const auto foreground = relativeLuminance(color);
        return (std::max(background, foreground) + 0.05) / (std::min(background, foreground) + 0.05) >= 4.5
            ? color.name() : theme.text.name();
    };
    m_readyColor = contrast(theme.link);
    m_attentionColor = contrast(theme.favorites.critical);
    updateContents();
}

void ValidationUtilityPanel::retranslate()
{
    m_copy->setText(tr("Copy"));
    m_refresh->setText(tr("Check again"));
    m_install->setAccessibleName(tr("Installation command"));
    updateContents();
}

QString ValidationUtilityPanel::purpose(const QString& tool) const
{
    if (tool == u"turbostat")
        return tr("Compare CPU frequencies");
    if (tool == u"nvme")
        return tr("Read NVMe SMART directly");
    if (tool.startsWith(u"glmark2"))
        return tr("Apply GPU load");
    if (tool == u"nvidia-smi")
        return tr("Compare NVIDIA GPU telemetry");
    if (tool == u"pkexec")
        return tr("Request administrator authorization");
    if (tool == u"setpriv")
        return tr("Limit the counter reader's privileges");
    if (tool == u"python3")
        return tr("Run the diagnostic collector");
    if (tool == u"tar" || tool == u"gzip")
        return tr("Save compressed diagnostic archives");
    if (tool == u"systemctl")
        return tr("Manage the telemetry service");
    if (tool == u"insmod" || tool == u"rmmod" || tool == u"modprobe")
        return tr("Manage temporary kernel probes");
    if (tool == u"journalctl")
        return tr("Read the kernel journal");
    if (tool == u"modinfo")
        return tr("Inspect board sensor drivers");
    if (tool == u"dmidecode")
        return tr("Collect SMBIOS board information");
    if (tool == u"sensors")
        return tr("Capture board sensor readings");
    if (tool == u"stress-ng" || tool == u"timeout")
        return tr("Measure board sensors under CPU load");
    return {};
}

void ValidationUtilityPanel::updateContents()
{
    QStringList lines;
    QStringList packageNames;
    QHash<QString, QStringList> purposes;
    if (!m_checking.isEmpty()) {
        lines << m_checking.toHtmlEscaped();
    } else {
        for (const auto& tool : m_preflight.utilities) {
            QString state;
            switch (tool.state) {
            case ValidationUtilityState::NotRequired: state = tr("Not required"); break;
            case ValidationUtilityState::Missing:
                state = tr("Installation needed");
                if (tool.reason == u"kernel_payload_missing")
                    state += u" · "_s + tr("The utility for the running kernel is missing.");
                if (tool.package.isEmpty())
                    state += u" · "_s + (!m_preflight.aptSupported ? tr("No installation command for this distribution.")
                        : tool.reason == u"package_unavailable" ? tr("The matching package is unavailable in the configured repositories.")
                                                                : tr("No matching package confirmed for this system."));
                else {
                    if (!purposes.contains(tool.package))
                        packageNames << tool.package;
                    auto& packagePurposes = purposes[tool.package];
                    const auto use = purpose(tool.name);
                    if (!use.isEmpty() && !packagePurposes.contains(use))
                        packagePurposes << use;
                }
                break;
            case ValidationUtilityState::Unavailable:
                if (tool.reason == u"execute_permission")
                    state = tr("Permission needed") + u" · "_s + tr("Execution permission is missing.");
                else if (tool.reason == u"counter_access" || (tool.reason == u"device_access"
                    && std::ranges::any_of(m_preflight.nvmeReads, [](const auto& read) {
                        return read.toObject().value(u"status"_s).toString() == u"permission_denied";
                    })))
                    state = tr("Permission needed") + u" · "_s + tr("Approve the system prompt to read protected data.");
                else if (tool.reason == u"graphics_adapter_unselectable")
                    state = tr("The selected adapter cannot be targeted on this system.");
                else if (tool.reason == u"graphics_session_required")
                    state = tr("A graphical session is required.");
                else if (tool.reason == u"system_manager_required")
                    state = tr("A running systemd service manager is required.");
                else if (tool.reason == u"incompatible_output")
                    state = tr("Incompatible utility or output format.");
                else {
                    state = tr("Found, but inaccessible");
                }
                break;
            case ValidationUtilityState::Ready: state = tr("Ready"); break;
            }
            const auto separator = state.indexOf(u" · ");
            const auto note = separator < 0 ? QString{} : state.sliced(separator + 3);
            if (separator >= 0)
                state.truncate(separator);
            const auto color = tool.state == ValidationUtilityState::Ready ? m_readyColor
                : tool.state == ValidationUtilityState::NotRequired ? QString{} : m_attentionColor;
            auto status = u"<b>%1</b>"_s.arg(state.toHtmlEscaped());
            if (!color.isEmpty())
                status = u"<span style=\"color:%1\">%2</span>"_s.arg(color, status);
            auto row = u"<tt>%1</tt> — %2<br>%3"_s.arg(tool.name.toHtmlEscaped(), status,
                purpose(tool.name).toHtmlEscaped());
            if (!note.isEmpty())
                row += u"<br>"_s + note.toHtmlEscaped();
            if (!tool.detail.isEmpty())
                row += u"<br>"_s + tool.detail.toHtmlEscaped().replace(u'\n', u"<br>"_s).replace(u'/', u"/\u200b"_s);
            lines << row;
        }
    }
    m_tools->setText(m_checking.isEmpty() && !lines.isEmpty()
        ? debugList(*m_tools, m_listAccent, tr("External utilities"), lines)
        : lines.join(QString{}));
    m_tools->setVisible(!lines.isEmpty());
    m_install->setText(m_checking.isEmpty() ? m_preflight.installCommand : QString{});
    const bool showInstall = !m_install->text().isEmpty();
    m_install->setVisible(showInstall);
    m_copy->setVisible(showInstall);
    m_packages->setVisible(showInstall);
    QStringList packageLines{tr("Run this command in a terminal. Installing packages requires administrator rights.").toHtmlEscaped()};
    for (const auto& name : packageNames)
        packageLines << u"<tt>%1</tt> — %2"_s.arg(name.toHtmlEscaped(), purposes.value(name).join(u", "_s).toHtmlEscaped());
    m_packages->setText(packageLines.join(u"<br>"_s));
}

TelemetryValidationPage::TelemetryValidationPage(QWidget* parent) : QWidget(parent)
{
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    const auto label = [this, layout] {
        auto* field = new QLabel(this);
        field->setTextFormat(Qt::PlainText);
        field->setWordWrap(true);
        layout->addWidget(field);
        return field;
    };
    m_applicability = label();
    m_applicability->setTextFormat(Qt::RichText);
    auto applicabilityPolicy = m_applicability->sizePolicy();
    applicabilityPolicy.setVerticalPolicy(QSizePolicy::Minimum);
    m_applicability->setSizePolicy(applicabilityPolicy);
    m_gpuLabel = label();
    m_gpu = new SettingsComboBox(this);
    m_gpuLabel->setBuddy(m_gpu);
    layout->addWidget(m_gpu);
    m_sleep = new QCheckBox(this);
    m_sleep->setObjectName(u"telemetryValidationSleep"_s);
    layout->addWidget(m_sleep);
    m_runHint = label();
    auto* actions = new QHBoxLayout;
    m_start = new QPushButton(this);
    m_start->setObjectName(u"startTelemetryValidation"_s);
    m_stop = new QPushButton(this);
    m_stop->setObjectName(u"stopTelemetryValidation"_s);
    actions->addWidget(m_start);
    actions->addWidget(m_stop);
    actions->addStretch();
    layout->addLayout(actions);
    m_utilities = new ValidationUtilityPanel(this, u"telemetryValidationInstallCommand"_s, u"refreshTelemetryValidationTools"_s);
    layout->addWidget(m_utilities);
    m_phase = label();
    m_phase->hide();
    m_progress = new QProgressBar(this);
    m_progress->setObjectName(u"telemetryValidationProgress"_s);
    m_progress->setRange(0, 100);
    m_progress->setTextVisible(false);
    m_progress->setFixedHeight(8);
    layout->addWidget(m_progress);
    m_progress->hide();
    m_result = label();
    m_result->setTextInteractionFlags(Qt::TextSelectableByMouse);
    layout->addStretch();
    for (auto* button : {m_start, m_stop})
        button->setAutoDefault(false);

    connect(m_gpu, &QComboBox::currentIndexChanged, this, [this] { refresh(); });
    connect(m_utilities, &ValidationUtilityPanel::refreshRequested, this, [this] { checkUtilities(Check::Again); });
    connect(m_start, &QPushButton::clicked, this, [this] { checkUtilities(Check::Start); });
    connect(m_stop, &QPushButton::clicked, this, &TelemetryValidationPage::stopRequested);
    retranslate();
    setResult({});
}

void TelemetryValidationPage::setAvailable(bool available)
{
    m_available = available;
    updateActions();
}

void TelemetryValidationPage::refresh()
{
    checkUtilities(Check::Passive);
}

void TelemetryValidationPage::checkUtilities(Check request)
{
    if (!m_available || m_checking || m_busy)
        return;
    m_checking = true;
    m_options.gpu = m_gpu->currentData().toString();
    updateActions();
    showPreflight();
    using Result = std::pair<ValidationOptions, ValidationPreflight>;
    auto* watcher = new QFutureWatcher<Result>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, request] {
        auto result = watcher->result();
        watcher->deleteLater();
        m_options = std::move(result.first);
        m_preflight = std::move(result.second);
        const QSignalBlocker blocker(m_gpu);
        m_gpu->clear();
        for (const auto& gpu : m_options.inventory.gpus)
            m_gpu->addItem(gpu.name, gpu.pciAddress);
        const auto selected = m_gpu->findData(m_options.gpu);
        if (selected >= 0)
            m_gpu->setCurrentIndex(selected);
        m_initialized = true;
        m_checking = false;
        showPreflight();
        updateActions();
        if (request != Check::Passive)
            checkTurbostat(request == Check::Start);
    });
    watcher->setFuture(QtConcurrent::run([selected = m_options.gpu] {
        ValidationOptions options;
        options.inventory = discoverValidationInventory();
        for (const auto& gpu : options.inventory.gpus) {
            if (gpu.pciAddress == selected) {
                options.gpu = selected;
                break;
            }
        }
        if (options.gpu.isEmpty() && !options.inventory.gpus.isEmpty())
            options.gpu = options.inventory.gpus.front().pciAddress;
        auto preflight = validateUtilities(options);
        return Result{std::move(options), std::move(preflight)};
    }));
}

void TelemetryValidationPage::checkTurbostat(bool starting)
{
    const auto utility = std::ranges::find(m_preflight.utilities, u"turbostat"_s, &ValidationUtility::name);
    if (m_turbostat && (!m_turbostat->active() || utility == m_preflight.utilities.end()
            || utility->state == ValidationUtilityState::Missing)) {
        m_turbostat->deleteLater();
        m_turbostat = nullptr;
    }
    if (utility == m_preflight.utilities.end()
        || (utility->executable != u"/usr/bin/turbostat" && utility->executable != u"/usr/sbin/turbostat")
        || ((utility->state != ValidationUtilityState::Unavailable || utility->reason != u"counter_access") && !m_turbostat)
        || (starting && (m_turbostat || m_turbostatRefused))) {
        checkNvmeSmart(starting);
        return;
    }
    m_checking = true;
    if (!m_turbostat)
        m_turbostat = new TurbostatSession(this);
    auto* turbostat = m_turbostat;
    m_utilities->setCheckingText(tr("Waiting for authorization to read CPU counters…"));
    updateActions();
    const auto completed = [this, utility, turbostat, starting](bool success, const QString& detail) {
        turbostat->disconnect(this);
        if (success) {
            m_turbostatRefused = false;
        } else {
            m_turbostatRefused = true;
            utility->detail = detail;
            turbostat->deleteLater();
            m_turbostat = nullptr;
        }
        m_checking = false;
        showPreflight();
        updateActions();
        checkNvmeSmart(starting);
    };
    connect(turbostat, &TurbostatSession::sampled, this, [this, completed](const QJsonArray& rows) {
        const auto last = rows.last().toObject();
        completed(last.value(u"status"_s).toString() == u"read",
            last.value(u"stderr"_s).toString(tr("The turbostat helper did not return CPU counters.")));
    });
    connect(turbostat, &TurbostatSession::failed, this, [completed](const QString& reason) { completed(false, reason); });
    turbostat->requestSample();
}

void TelemetryValidationPage::checkNvmeSmart(bool starting)
{
    const auto devices = validationSmartProtectedDevices(m_preflight.nvmeReads);
    if (devices != m_nvmeRefusedDevices) {
        m_nvmeRefusedDevices.clear();
        m_nvmeRefusal.clear();
    }
    if (m_nvmeSmart && (!m_nvmeSmart->active() || devices.isEmpty())) {
        m_nvmeSmart->deleteLater();
        m_nvmeSmart = nullptr;
    }
    if (devices.isEmpty()) {
        if (starting)
            startRun();
        return;
    }
    const auto update = [this](const QJsonArray& reads, const QString& error) {
        const auto utility = std::ranges::find(m_preflight.utilities, u"nvme"_s, &ValidationUtility::name);
        m_preflight.nvmeReads = mergeValidationSmartReads(std::move(m_preflight.nvmeReads), reads, error);
        if (utility != m_preflight.utilities.end())
            updateValidationSmartUtility(*utility, m_preflight.nvmeReads);
    };
    if (starting && !m_nvmeRefusal.isEmpty()) {
        update({}, m_nvmeRefusal);
        showPreflight();
        startRun();
        return;
    }
    m_checking = true;
    m_utilities->setCheckingText(tr("Waiting for authorization to read NVMe SMART logs…"));
    updateActions();
    if (!m_nvmeSmart)
        m_nvmeSmart = new NvmeSmartSession(this);
    m_nvmeSmart->requestReads(devices, [this, starting, update, devices](const QJsonArray& reads, const QString& error) {
        update(reads, error);
        m_nvmeRefusal = error;
        m_nvmeRefusedDevices = error.isEmpty() ? QStringList{} : devices;
        if (!m_nvmeSmart->active()) {
            m_nvmeSmart->deleteLater();
            m_nvmeSmart = nullptr;
        }
        m_checking = false;
        showPreflight();
        updateActions();
        if (starting)
            startRun();
    });
}

void TelemetryValidationPage::startRun()
{
    auto options = m_options;
    options.sleep = m_sleep->isChecked();
    auto preflight = m_preflight;
    auto* turbostat = m_turbostat && m_turbostat->active() ? m_turbostat : nullptr;
    if (turbostat) {
        auto tool = std::ranges::find(preflight.utilities, u"turbostat"_s, &ValidationUtility::name);
        tool->state = ValidationUtilityState::Ready;
        tool->reason.clear();
        tool->detail.clear();
    }
    auto* nvmeSmart = m_nvmeSmart && m_nvmeSmart->active() ? m_nvmeSmart : nullptr;
    emit startRequested(options, preflight, turbostat, nvmeSmart);
    if (turbostat && turbostat->parent() != this)
        m_turbostat = nullptr;
    if (nvmeSmart && nvmeSmart->parent() != this)
        m_nvmeSmart = nullptr;
}

void TelemetryValidationPage::setBusy(bool busy)
{
    m_busy = busy;
    updateActions();
}

void TelemetryValidationPage::setProgress(const QString& phase, int percent)
{
    m_phase->setText(phase);
    m_phase->show();
    m_progress->setValue(percent);
    m_progress->show();
}

void TelemetryValidationPage::setResult(const QString& result)
{
    m_result->setText(tr("Last result · %1").arg(result.isEmpty() ? tr("No run yet.") : result));
}

void TelemetryValidationPage::retranslate()
{
    m_gpuLabel->setText(tr("Graphics adapter"));
    m_sleep->setText(tr("Include sleep validation"));
    m_runHint->setText(tr("Starting the test applies a processor load and may load the selected graphics adapter. If sleep is enabled, wake the computer to finish the test."));
    m_utilities->retranslate();
    m_start->setText(tr("Start"));
    m_stop->setText(tr("Stop and save"));
    showPreflight();
    updateActions();
}

void TelemetryValidationPage::setTheme(const UiTheme& theme)
{
    m_listAccent = theme.widgetPalette().color(QPalette::Accent);
    m_gpu->setTheme(theme);
    m_utilities->setTheme(theme);
    showPreflight();
}

void TelemetryValidationPage::showPreflight()
{
    m_applicability->setText(debugDescription(*m_applicability, m_listAccent,
        tr("Check how the computer's readings change during a workload and save the results in a diagnostic archive."),
        tr("What this checks"),
        {tr("Wait for the sensors to start reporting."),
         tr("Record idle readings and save a hardware report."),
         tr("Read the health data of detected NVMe drives when access is available."),
         tr("Load the CPU and record its readings."),
         tr("Check the CPU readings after the load stops."),
         tr("Load the selected graphics adapter when supported."),
         tr("Check the graphics readings after the load stops."),
         tr("If enabled, put the computer to sleep and wait for you to wake it."),
         tr("After waking, check that readings update again."),
         tr("Save the diagnostic archive.")}));

    if (m_checking) {
        m_utilities->setCheckingText(tr("Checking external utilities…"));
        return;
    }
    auto preflight = m_initialized ? m_preflight : ValidationPreflight{};
    if (m_turbostat && m_turbostat->active()) {
        const auto tool = std::ranges::find(preflight.utilities, u"turbostat"_s, &ValidationUtility::name);
        if (tool != preflight.utilities.end() && tool->state != ValidationUtilityState::Missing) {
            tool->state = ValidationUtilityState::Ready;
            tool->detail.clear();
        }
    }
    m_utilities->setPreflight(preflight);
}

void TelemetryValidationPage::updateActions()
{
    m_gpuLabel->setVisible(m_gpu->count() > 0);
    m_gpu->setVisible(m_gpu->count() > 0);
    m_gpu->setEnabled(!m_busy && !m_checking && m_gpu->count() > 1);
    m_sleep->setEnabled(m_available && !m_busy);
    m_utilities->setRefreshEnabled(m_available && !m_busy && !m_checking);
    m_start->setEnabled(m_available && m_initialized && !m_busy && !m_checking);
    m_stop->setEnabled(m_busy);
}
}
