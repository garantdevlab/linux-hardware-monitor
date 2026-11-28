#include "ui/HardwareDiagnosticsDialog.h"
#include "ui/DialogTitleBar.h"
#include "app/DiagnosticOutput.h"
#include "app/DiagnosticReport.h"
#include "app/DiagnosticSessionWriter.h"
#include "core/ApplicationSettings.h"
#include "models/SensorModelCoordinator.h"
#include "sensors/SmuPmFrameReader.h"
#include "sensors/UmcTimingSnapshot.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QMessageBox>
#include <QProcess>
#include <QPushButton>
#include <QRegularExpression>
#include <QSaveFile>
#include <QTimer>
#include <algorithm>
#include <chrono>
#include <exception>
#include <optional>
#include <unistd.h>

namespace lhm {
namespace {
using namespace Qt::StringLiterals;

const auto helper = u"/usr/libexec/linux-hw-monitor/lhm-hardware-diagnostics"_s;
const auto action = u"/usr/share/polkit-1/actions/io.garantdevlab.LinuxHardwareMonitor.diagnostics.policy"_s;
const auto pkexec = u"/usr/bin/pkexec"_s;

QString collectorOption(HardwareDiagnosticAction mode)
{
    switch (mode) {
    case HardwareDiagnosticAction::Collect: return {};
    case HardwareDiagnosticAction::CollectPmTable: return u"--pm-table"_s;
    case HardwareDiagnosticAction::MemoryTimings: return u"--memory-timings"_s;
    case HardwareDiagnosticAction::ConnectPmTable: return u"--connect-pm-table"_s;
    case HardwareDiagnosticAction::StartPinnaclePower: return u"--start-pinnacle-power"_s;
    case HardwareDiagnosticAction::StopPinnaclePower: return u"--stop-pinnacle-power"_s;
    case HardwareDiagnosticAction::BoardSensors: return u"--board-sensors"_s;
    }
    return {};
}

QString userCollector(const QString& applicationDirectory = QCoreApplication::applicationDirPath())
{
    const QDir directory(applicationDirectory);
    const auto name = QFileInfo(helper).fileName();
    for (const auto& path : {directory.filePath(u"diagnostics/"_s + name),
                            directory.filePath(u"../libexec/linux-hw-monitor/"_s + name), helper}) {
        const QFileInfo file(path);
        if (file.isFile() && file.isExecutable())
            return file.absoluteFilePath();
    }
    return {};
}

bool trustedFile(const QString& path)
{
    const QFileInfo file(path);
    return file.canonicalFilePath() == path && file.ownerId() == 0
        && !(file.permissions() & (QFileDevice::WriteGroup | QFileDevice::WriteOther));
}

bool canAuthorize()
{
    return ::geteuid() != 0 && QFileInfo(pkexec).isExecutable() && QFileInfo(helper).isExecutable()
        && trustedFile(u"/usr"_s) && trustedFile(u"/usr/libexec"_s)
        && trustedFile(u"/usr/libexec/linux-hw-monitor"_s) && trustedFile(helper)
        && trustedFile(u"/usr/share"_s) && trustedFile(u"/usr/share/polkit-1"_s)
        && trustedFile(u"/usr/share/polkit-1/actions"_s) && trustedFile(action);
}

void configurePinnaclePower(QWidget& owner, HardwareDiagnosticAction mode,
                            const std::function<void(const QString&)>& result)
{
    const auto tr = [](const char* text) { return QCoreApplication::translate("lhm::HardwareDiagnosticsDialog", text); };
    const auto title = tr(QT_TRANSLATE_NOOP("lhm::HardwareDiagnosticsDialog", "Continuous CPU power telemetry"));
    if (!canAuthorize()) {
        result(tr("The installed diagnostic helper or Polkit action could not be verified."));
        return;
    }
    static constexpr auto processName = "pinnaclePowerServiceSetup";
    auto* processOwner = owner.parentWidget() ? owner.parentWidget() : &owner;
    if (processOwner->findChild<QProcess*>(QString::fromLatin1(processName), Qt::FindDirectChildrenOnly)) {
        result(tr("A service action is already running."));
        return;
    }

    const bool start = mode == HardwareDiagnosticAction::StartPinnaclePower;
    const auto text = start
        ? tr(QT_TRANSLATE_NOOP("lhm::HardwareDiagnosticsDialog", "Allow an administrator-authorized service to read CPU VID and SMU telemetry every second, including after reboot?"))
        : tr(QT_TRANSLATE_NOOP("lhm::HardwareDiagnosticsDialog", "Stop continuous CPU power telemetry and disable its startup at boot? Administrator authorization is required."));
    QMessageBox confirmation(QMessageBox::Question, title, text, QMessageBox::Yes | QMessageBox::No, &owner);
    confirmation.setPalette(owner.palette());
    confirmation.setTextFormat(Qt::PlainText);
    confirmation.setDefaultButton(QMessageBox::No);
    installDialogTitleBar(confirmation);
    if (confirmation.exec() != QMessageBox::Yes) {
        result(tr("Cancelled."));
        return;
    }

    auto* process = new QProcess(processOwner);
    process->setObjectName(QString::fromLatin1(processName));
    QObject::connect(process, &QProcess::errorOccurred, process, [process, result, tr](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart)
            return;
        process->deleteLater();
        result(tr("Could not start the authorization helper."));
    });
    QObject::connect(process, &QProcess::finished, process,
        [process, result, start, tr](int code, QProcess::ExitStatus status) {
            process->deleteLater();
            if (status == QProcess::NormalExit && code == 0) {
                result(start ? tr("The service is enabled. Turn on Experimental sensors to see the live readings.")
                             : tr("The service is disabled."));
            } else if (status == QProcess::NormalExit && code == 126) {
                result(tr("Cancelled."));
            } else if (status == QProcess::NormalExit && code == 127) {
                result(tr("Authorization was denied or unavailable."));
            } else {
                result(tr("The service action failed. Check the hardware profile and the system journal."));
            }
        });
    process->start(pkexec, {u"--disable-internal-agent"_s, helper, u"--privileged"_s, collectorOption(mode)});
}

class HardwareDiagnosticsDialog final : public QMessageBox {
    Q_DECLARE_TR_FUNCTIONS(lhm::HardwareDiagnosticsDialog)
public:
    using Snapshot = std::function<std::shared_ptr<const DiagnosticSnapshot>()>;

    HardwareDiagnosticsDialog(QWidget& owner, SensorModelCoordinator& coordinator, HardwareDiagnosticAction mode,
                              Snapshot snapshot, std::function<void(const QString&, const QString&)> result, QString outputDirectory)
        : QMessageBox(QMessageBox::Information, tr("Hardware diagnostics"),
              tr("Checking available hardware interfaces…"), QMessageBox::Close, &owner),
          m_writer(outputDirectory.isEmpty() ? diagnosticOutputDirectory({}) : std::move(outputDirectory),
                   64 * 1024 * 1024, nullptr, diagnosticPurpose(mode)),
          m_snapshot(std::move(snapshot)), m_result(std::move(result)), m_mode(mode)
    {
        setObjectName(u"hardwareDiagnosticsDialog"_s);
        setTextFormat(Qt::PlainText);
        setPalette(owner.palette());
        setAttribute(Qt::WA_DeleteOnClose);
        button(QMessageBox::Close)->setEnabled(false);
        installDialogTitleBar(*this, false, button(QMessageBox::Close));
        connect(&m_process, &QProcess::readyReadStandardOutput, this, [this] { readProbes(); });
        connect(&m_process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
            if (error == QProcess::FailedToStart) {
                m_writer.record({{u"type"_s, u"hardware_collector_error"_s},
                    {u"privileged"_s, m_privileged}, {u"message"_s, m_process.errorString()}});
                finish(m_privileged ? u"authorization_unavailable"_s : u"collector_unavailable"_s, m_process.errorString());
            }
        });
        connect(&m_process, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
            completed(code, status);
        });
        connect(&coordinator, &SensorModelCoordinator::readingsAccepted, this, &HardwareDiagnosticsDialog::captureLive);
        connect(&m_writer, &DiagnosticSessionWriter::finished, this,
            [this](const QString& archive, const QString& error) {
                if (archive.isEmpty()) {
                    complete(tr("The diagnostic archive could not be saved."), error + u'\n' + m_writer.directory());
                } else {
                    auto detail = m_resultDetail;
                    if (detail.isEmpty() && m_partial)
                        detail = tr("Some checks could not run. The archive includes the available data and reasons.");
                    if (!error.isEmpty()) {
                        if (!detail.isEmpty())
                            detail += u'\n';
                        detail += error;
                    }
                    complete(tr("Diagnostic archive saved."), detail.isEmpty() ? archive : detail + u'\n' + archive, archive);
                }
            });
    }

    void start()
    {
        QString error;
        if (!m_writer.start(error)) {
            complete(tr("The diagnostic archive could not be saved."), error);
            return;
        }
        const auto option = collectorOption(m_mode);
        m_writer.record({{u"type"_s, u"session_started"_s}, {u"mode"_s, u"hardware_diagnostics"_s},
            {u"collector_option"_s, option}, {u"pm_table_requested"_s, pmTableRequested()},
            {u"application_version"_s, QCoreApplication::applicationVersion()}});
        auto args = arguments(u"--user"_s);
        const auto collector = userCollector();
        if (collector.isEmpty()) {
            finish(u"collector_missing"_s, tr("Install the current Linux Hardware Monitor .deb to run hardware diagnostics."));
            return;
        }
        m_process.start(collector, args);
    }

private:
    bool pmTableRequested() const
    {
        return m_mode == HardwareDiagnosticAction::CollectPmTable || m_mode == HardwareDiagnosticAction::ConnectPmTable;
    }

    QStringList arguments(const QString& access) const
    {
        QStringList args{access};
        const auto option = collectorOption(m_mode);
        if (!option.isEmpty())
            args << option;
        if (m_mode == HardwareDiagnosticAction::BoardSensors && access == u"--user")
            args << u"--board-output"_s << QCoreApplication::applicationFilePath() << m_writer.directory();
        return args;
    }

    void captureLive(const QList<AcceptedSensorReading>& readings)
    {
        if (m_waitingForMemory && std::ranges::any_of(readings, [](const auto& entry) {
                return entry.id.source == u"system-telemetry" && entry.id.quantity == u"memory-timings";
            })) {
            QMetaObject::invokeMethod(this, [this] { finishMemory(false); }, Qt::QueuedConnection);
            return;
        }
        if (!m_liveWindowStart || m_liveSnapshot)
            return;
        for (const auto& entry : readings) {
            const auto& reading = entry.reading;
            if (entry.id.source != u"pinnacle-cpu-power" || entry.kind != AcceptedReadingKind::Live
                || !reading.isFresh() || !reading.value || !reading.sampledAt
                || reading.sampledAt->time_since_epoch() < *m_liveWindowStart
                || !(entry.id.channel.startsWith(u"core/") || entry.id.channel.startsWith(u"svi2/"))) {
                continue;
            }
            m_liveSnapshot = true;
            // Allow the table projection and status to finish applying this batch.
            QMetaObject::invokeMethod(this, [this] { saveSnapshot(u"live"_s); }, Qt::QueuedConnection);
            return;
        }
    }

    void readProbes()
    {
        while (m_process.canReadLine()) {
            const auto line = m_process.readLine(512 * 1024);
            auto data = QJsonDocument::fromJson(line).object();
            if (data.isEmpty()) {
                m_writer.record({{u"type"_s, u"hardware_collector_error"_s},
                    {u"privileged"_s, m_privileged}, {u"message"_s, u"invalid_probe_record"_s}});
                continue;
            }
            const auto probe = data.value(u"probe"_s).toString();
            const auto status = data.value(u"status"_s).toString();
            if (m_mode == HardwareDiagnosticAction::BoardSensors && m_privileged
                && probe == u"board_aml" && status == u"read") {
                if (saveBoardAml(data))
                    data.remove(u"payload_base64"_s);
                else
                    m_partial = true;
            }
            if (!m_privileged && probe == u"authorization") {
                m_needsAuthorization = status == u"required";
                m_retryPerf = data.value(u"aperf_retry"_s).toBool();
                m_retryPublications = data.value(u"publication_retry"_s).toBool();
            }
            if (probe == u"stage_result")
                m_stages.insert(data.value(u"stage"_s).toString(), data);
            if (probe == u"pinnacle_umc_snapshot" && status == u"published" && m_privileged)
                m_memoryDigest = data.value(u"snapshot_sha256").toString();
            if (status == u"privileged_session_busy" || status == u"audited_module_missing_or_untrusted"
                || (m_privileged && status == u"access_denied")
                || (m_privileged && status == u"failed" && probe != u"pinnacle_profile" && probe != u"aperf_perf"
                    && probe != u"pm_provider_kernel_trace")) {
                m_partial = true;
            }
            if (probe == u"aperf_mperf") {
                m_countersIncomplete = status == u"msr_interface_missing" || (status == u"no_complete_window"
                    && data.value(u"expected_logical_cpus"_s).toInt() > 0);
            }
            m_writer.record({{u"type"_s, u"hardware_probe"_s}, {u"privileged"_s, m_privileged}, {u"result"_s, data}});
            if (probe == u"pinnacle_power" && status == u"live_window_started") {
                bool valid = false;
                const auto timestamp = data.value(u"monotonic_ns"_s).toString().toLongLong(&valid);
                if (valid && timestamp > 0)
                    m_liveWindowStart = std::chrono::nanoseconds(timestamp);
            }
        }
    }

    bool saveBoardAml(QJsonObject& data)
    {
        static const QRegularExpression namePattern(u"\\A(?:static/(?:DSDT|SSDT[0-9]*)|dynamic/SSDT[0-9]*)\\.aml\\z"_s);
        const auto table = data.value(u"table"_s).toString();
        const auto decoded = QByteArray::fromBase64Encoding(data.value(u"payload_base64"_s).toString().toLatin1(),
            QByteArray::AbortOnBase64DecodingErrors);
        if (!namePattern.match(table).hasMatch() || !decoded || decoded.decoded.isEmpty()
            || QCryptographicHash::hash(decoded.decoded, QCryptographicHash::Sha256).toHex()
                != data.value(u"sha256"_s).toString().toLatin1()) {
            data.insert(u"archive_status"_s, u"invalid_aml_record"_s);
            return false;
        }
        const auto relative = u"board/acpi/"_s + table;
        const auto path = QDir(m_writer.directory()).filePath(relative);
        QSaveFile file(path);
        if (!QDir().mkpath(QFileInfo(path).absolutePath()) || !file.open(QIODevice::WriteOnly)
            || !file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)
            || file.write(decoded.decoded) != decoded.decoded.size() || !file.commit()) {
            data.insert(u"archive_status"_s, u"aml_file_write_failed"_s);
            return false;
        }
        data.insert(u"file"_s, relative);
        return true;
    }

    void completed(int code, QProcess::ExitStatus status)
    {
        readProbes();
        const auto error = QString::fromUtf8(m_process.readAllStandardError().left(8192));
        m_writer.record({{u"type"_s, u"hardware_collector_exit"_s}, {u"privileged"_s, m_privileged},
            {u"exit_code"_s, code}, {u"crashed"_s, status != QProcess::NormalExit}, {u"message"_s, error}});
        if (m_privileged && status == QProcess::NormalExit && (code == 126 || code == 127)) {
            finish(code == 126 ? u"authorization_cancelled"_s : u"authorization_denied_or_unavailable"_s);
        } else if (code != 0 || status != QProcess::NormalExit) {
            finish(u"collector_failed"_s);
        } else if (!m_privileged && m_needsAuthorization) {
            authorize();
        } else if (m_mode == HardwareDiagnosticAction::MemoryTimings && (!m_memoryDigest.isEmpty()
                   || m_stages.value(u"umc"_s).toObject().value(u"status"_s) == u"completed"_s)) {
            m_waitingForMemory = true;
            setText(tr("Waiting for the memory sensor table to update…"));
            QMetaObject::invokeMethod(this, [this] { finishMemory(false); }, Qt::QueuedConnection);
            QTimer::singleShot(MonitoringSettings::mainIntervals.back() + std::chrono::seconds(1), this,
                [this] { finishMemory(true); });
        } else {
            finish(u"hardware_diagnostics_complete"_s);
        }
    }

    void finishMemory(bool lastAttempt)
    {
        if (!m_waitingForMemory)
            return;
        const auto snapshot = m_snapshot();
        const auto projection = verifyMemoryProjection(*snapshot, m_memoryDigest);
        // Static values are retained when the same pair is published again; a new
        // row notification is therefore optional. Check the captured model itself.
        if (!lastAttempt && (!projection.snapshotMatched || !projection.timingRow))
            return;
        m_waitingForMemory = false;
        if (projection.timingRow)
            m_writer.snapshot(u"live"_s, snapshot);
        const auto status = !projection.snapshotMatched ? u"published_snapshot_not_observed"_s
            : !projection.timingRow ? u"no_fresh_memory_rows"_s
            : !projection.multiplierRow ? u"multiplier_row_unavailable"_s : u"verified"_s;
        m_writer.record({{u"type"_s, u"hardware_memory_rows"_s}, {u"status"_s, status},
            {u"snapshot_matched"_s, projection.snapshotMatched}, {u"snapshot_sha256"_s, m_memoryDigest},
            {u"timing_row_accepted"_s, projection.timingRow}, {u"multiplier_row_accepted"_s, projection.multiplierRow}});
        QString detail;
        if (!projection.timingRow || !projection.multiplierRow) {
            m_partial = true;
            detail = tr("Some memory rows are unavailable. The archive contains the controller data and reasons.");
        }
        finish(u"hardware_diagnostics_complete"_s, detail);
    }

    void authorize()
    {
        if (!QFileInfo(helper).isExecutable() || !QFileInfo(action).isFile()) {
            finish(u"authorization_package_missing"_s,
                tr("Install the current Linux Hardware Monitor .deb to authorize protected hardware reads through Polkit."));
            return;
        }
        if (!canAuthorize()) {
            finish(u"authorization_unavailable"_s, tr("The installed diagnostic helper or Polkit action could not be verified."));
            return;
        }
        auto text = m_mode == HardwareDiagnosticAction::BoardSensors
            ? tr("Read the motherboard's protected ACPI tables, SMBIOS records and kernel resource information? The system will ask you to authenticate.")
            : tr("Some hardware reads require administrator access. The system will ask you to authenticate. "
                       "Supported temporary kernel probes may be loaded and removed during the run. Continue?");
        if (pmTableRequested()) {
            text += u"\n\n"_s + tr("The PM Table option can issue read requests through an already configured SMU provider.");
        }
        if (m_mode == HardwareDiagnosticAction::ConnectPmTable) {
            text += u"\n\n"_s + tr("On a qualified CPU and kernel, the test can load the bundled experimental SMU driver temporarily. "
                                   "A driver loaded for the test will be removed afterwards.");
        }
        QMessageBox confirmation(QMessageBox::Question, tr("Allow protected hardware reads?"), text,
                                 QMessageBox::Yes | QMessageBox::No, this);
        confirmation.setObjectName(u"hardwareDiagnosticsConfirmation"_s);
        confirmation.setTextFormat(Qt::PlainText);
        confirmation.setPalette(palette());
        confirmation.setDefaultButton(QMessageBox::No);
        installDialogTitleBar(confirmation);
        if (confirmation.exec() != QMessageBox::Yes) {
            finish(u"authorization_declined"_s);
            return;
        }
        setText(tr("Waiting for system authorization and hardware readings…"));
        m_privileged = true;
        QStringList args{u"--disable-internal-agent"_s, helper};
        args.append(arguments(u"--privileged"_s));
        if (m_retryPerf)
            args << u"--retry-perf"_s;
        if (m_retryPublications)
            args << u"--retry-publications"_s;
        m_process.start(pkexec, args);
    }

    void saveSnapshot(const QString& name, const QString& reason = {})
    {
        try {
            m_writer.snapshot(name, m_snapshot(), reason.isEmpty() ? QJsonObject{}
                : QJsonObject{{u"hardware_diagnostics_status"_s, reason}, {u"hardware_diagnostics_stages"_s, m_stages}});
        } catch (const std::exception& error) {
            m_partial = true;
            m_writer.record({{u"type"_s, u"hardware_snapshot_error"_s}, {u"name"_s, name},
                {u"message"_s, QString::fromLocal8Bit(error.what())}});
        }
    }

    void finish(const QString& reason, const QString& detail = {})
    {
        QStringList incomplete;
        for (auto entry = m_stages.begin(); entry != m_stages.end(); ++entry) {
            auto stage = entry.value().toObject();
            if (stage.value(u"status"_s) == u"completed"_s)
                continue;
            if (stage.value(u"status"_s) == u"pending"_s) {
                stage.insert(u"status"_s, u"skipped"_s);
                stage.insert(u"reason"_s, reason == u"hardware_diagnostics_complete" ? u"stage_result_missing"_s : reason);
                entry.value() = stage;
            }
            const auto name = entry.key().startsWith(u"board_") ? tr("Motherboard sensors")
                : entry.key() == u"umc" ? QStringLiteral("UMC")
                : entry.key() == u"core_vid" ? QStringLiteral("Core VID")
                : entry.key() == u"svi2" ? QStringLiteral("SVI2")
                : entry.key() == u"pm_provider" ? tr("PM Table provider") : QStringLiteral("PM Table");
            auto why = stage.value(u"reason"_s).toString();
            if (why == u"it8665_profile_not_matched")
                why = tr("The IT8665 check requires qualified motherboard firmware.");
            else if (why == u"it8665_inputs_unavailable")
                why = tr("Readable IT8665 fan or temperature inputs are unavailable.");
            else if (why == u"stress_ng_unavailable")
                why = tr("Install stress-ng to run the board sensor load check.");
            else if (why == u"dmidecode_unavailable")
                why = tr("Install dmidecode to read SMBIOS records.");
            else if (why == u"acpi_smbios_interfaces_missing")
                why = tr("The kernel does not expose the ACPI or SMBIOS table interfaces.");
            else if (why == u"temporary_provider_profile_not_matched")
                why = tr("No temporary SMU provider is qualified for this CPU, motherboard firmware and kernel.");
            else if (why == u"temporary_provider_unavailable")
                why = tr("The temporary SMU provider is unavailable for this kernel or PCI driver binding.");
            else if (why == u"publication_missing")
                why = tr("The running service has not published a diagnostic snapshot.");
            else if (why == u"access_denied" || why == u"authorization_denied_or_unavailable")
                why = tr("Access denied or administrator authorization unavailable.");
            const auto step = stage.value(u"blocked_step"_s).toString(stage.value(u"transport_stage"_s).toString());
            incomplete.append(name + u" — "_s + why + (step.isEmpty() ? QString{} : u" ("_s + step + u")"_s));
        }
        m_partial |= m_countersIncomplete || reason != u"hardware_diagnostics_complete";
        m_partial |= !incomplete.isEmpty();
        m_resultDetail = detail;
        if (!incomplete.isEmpty()) {
            if (!m_resultDetail.isEmpty())
                m_resultDetail += u'\n';
            m_resultDetail += incomplete.join(u'\n');
        }
        const auto result = m_partial && reason == u"hardware_diagnostics_complete"
            ? u"hardware_diagnostics_partial"_s : reason;
        setText(tr("Saving the diagnostic archive…"));
        if (m_liveWindowStart && !m_liveSnapshot) {
            m_writer.record({{u"type"_s, u"hardware_live_snapshot_skipped"_s},
                {u"reason"_s, u"no_fresh_pinnacle_rows"_s}});
        }
        saveSnapshot(u"final"_s, result);
        m_writer.record({{u"type"_s, u"hardware_diagnostics_result"_s}, {u"status"_s, result},
            {u"partial"_s, m_partial}, {u"stages"_s, m_stages}});
        m_writer.finish(result, m_partial);
    }

    void complete(const QString& text, const QString& detail, const QString& archive = {})
    {
        setText(text);
        setInformativeText(detail);
        setTextInteractionFlags(Qt::TextSelectableByMouse);
        button(QMessageBox::Close)->setEnabled(true);
        if (m_result)
            m_result(detail.isEmpty() ? text : text + u'\n' + detail, archive);
    }

    DiagnosticSessionWriter m_writer;
    QProcess m_process;
    Snapshot m_snapshot;
    std::function<void(const QString&, const QString&)> m_result;
    HardwareDiagnosticAction m_mode;
    bool m_privileged = false;
    bool m_needsAuthorization = false;
    bool m_retryPerf = false;
    bool m_retryPublications = false;
    bool m_countersIncomplete = false;
    bool m_partial = false;
    bool m_liveSnapshot = false;
    QString m_memoryDigest;
    bool m_waitingForMemory = false;
    std::optional<std::chrono::nanoseconds> m_liveWindowStart;
    QString m_resultDetail;
    QJsonObject m_stages;
};
}

QHash<HardwareDiagnosticAction, HardwareDiagnosticCapability> inspectHardwareDiagnosticCapabilities(
    const QString& applicationDirectory)
{
    using enum HardwareDiagnosticAction;
    const auto tr = [](const char* label) { return QCoreApplication::translate("lhm::HardwareDiagnosticsDialog", label); };
    QHash<HardwareDiagnosticAction, HardwareDiagnosticCapability> result;
    const auto path = userCollector(applicationDirectory);
    QProcess process;
    if (!path.isEmpty())
        process.start(path, {u"--user"_s, u"--capabilities"_s}, QIODevice::ReadOnly);
    if (!path.isEmpty() && !process.waitForFinished(5000) && process.state() != QProcess::NotRunning) {
        process.kill();
        process.waitForFinished(250);
    }
    const auto data = QJsonDocument::fromJson(process.readAllStandardOutput()).object();
    if (data.isEmpty()) {
        const auto reason = path.isEmpty()
            ? tr(QT_TRANSLATE_NOOP("lhm::HardwareDiagnosticsDialog", "The hardware diagnostic collector is not installed."))
            : tr(QT_TRANSLATE_NOOP("lhm::HardwareDiagnosticsDialog", "The hardware diagnostic collector could not report capabilities."));
        for (const auto mode : {Collect, CollectPmTable, MemoryTimings, ConnectPmTable, StartPinnaclePower, StopPinnaclePower, BoardSensors})
            result.insert(mode, {false, reason});
        return result;
    }
    const bool auth = canAuthorize();
    const auto authorization = tr(QT_TRANSLATE_NOOP("lhm::HardwareDiagnosticsDialog", "Protected reads require the installed Polkit action and administrator authorization."));
    const auto yes = [&](const QString& key) { return data.value(key).toBool(); };
    const auto status = [&](const QString& key) { return data.value(key).toString(); };
    const bool qualified = yes(u"pinnacle_profile"_s);
    const auto profileReason = status(u"profile_reason"_s) == u"kernel_signature_not_qualified"
        ? tr(QT_TRANSLATE_NOOP("lhm::HardwareDiagnosticsDialog", "The running Linux kernel has not been tested with this reader."))
        : tr(QT_TRANSLATE_NOOP("lhm::HardwareDiagnosticsDialog", "This check only works with tested combinations of processor, motherboard firmware and Linux kernel."));

    const auto umcState = status(u"umc_publication"_s);
    QByteArray umcRefusal;
    const bool umcFrame = umcState == u"read" && (!readHostUmcSnapshotFrame().isEmpty()
        || readHostRenoirUmcTimingSnapshot() || (qualified && readHostPinnacleUmcTimingSnapshot(&umcRefusal)));
    const bool umcProbe = yes(u"temporary_umc"_s);
    const bool umcProtected = umcProbe || umcState == u"access_denied";
    QString umcDetail;
    if (umcFrame)
        umcDetail = tr(QT_TRANSLATE_NOOP("lhm::HardwareDiagnosticsDialog", "A compatible UMC snapshot is available from the current boot."));
    else if (umcProbe)
        umcDetail = tr(QT_TRANSLATE_NOOP("lhm::HardwareDiagnosticsDialog", "The qualified kernel probe can capture a UMC snapshot."));
    else if (umcState == u"read" || umcState == u"untrusted_publication" || umcState == u"publication_size_out_of_range")
        umcDetail = tr(QT_TRANSLATE_NOOP("lhm::HardwareDiagnosticsDialog", "The memory settings could not be verified against this computer or its current boot."));
    else if (umcState == u"access_denied")
        umcDetail = authorization;
    else
        umcDetail = qualified
            ? tr(QT_TRANSLATE_NOOP("lhm::HardwareDiagnosticsDialog", "The UMC snapshot and the qualified probe for this kernel are missing."))
            : tr(QT_TRANSLATE_NOOP("lhm::HardwareDiagnosticsDialog", "A compatible UMC snapshot is required. No temporary probe is qualified for this CPU, firmware and kernel."));
    if (!umcFrame) {
        const auto explanation = renoirUmcAvailabilityDescription(readHostRenoirUmcAvailability());
        if (!explanation.isEmpty())
            umcDetail = explanation;
    }
    if (umcProbe && !auth)
        umcDetail += u'\n' + authorization;
    result.insert(MemoryTimings, {umcFrame || (auth && umcProtected), umcDetail, umcProtected, umcProbe});

    const auto pmState = status(u"pm_publication"_s);
    smu::PmFrameReader reader(smu::PmFrameReader::DefaultPath.toString(), u"/sys"_s, u"/proc"_s);
    const auto pmFrame = pmState == u"read" ? reader.read() : std::optional<smu::PmFrame>{};
    const bool publishedPm = pmFrame && pmFrame->status == SensorStatus::Fresh && pmFrame->table;
    const bool provider = yes(u"pm_provider"_s);
    const bool temporary = yes(u"temporary_pm"_s);
    const bool pmProtected = provider || pmState == u"access_denied";
    QString pmDetail;
    if (publishedPm)
        pmDetail = tr(QT_TRANSLATE_NOOP("lhm::HardwareDiagnosticsDialog", "A compatible PM Table is published by the configured SMU provider."));
    else if (provider)
        pmDetail = tr(QT_TRANSLATE_NOOP("lhm::HardwareDiagnosticsDialog", "The SMU provider exposes a qualified PM Table read interface."));
    else if (pmState == u"read" || pmState == u"untrusted_publication" || pmState == u"publication_size_out_of_range")
        pmDetail = tr(QT_TRANSLATE_NOOP("lhm::HardwareDiagnosticsDialog", "The installed reader did not provide a current power-management table in a format this app can read."));
    else if (pmProtected)
        pmDetail = authorization;
    else
        pmDetail = tr(QT_TRANSLATE_NOOP("lhm::HardwareDiagnosticsDialog", "No active reader provides the AMD power-management table on this computer."));
    if (provider && !auth)
        pmDetail += u'\n' + authorization;
    result.insert(CollectPmTable, {publishedPm || (pmProtected && auth), pmDetail, pmProtected, provider});

    QString experimental = pmDetail;
    if (temporary)
        experimental = tr(QT_TRANSLATE_NOOP("lhm::HardwareDiagnosticsDialog", "A temporary SMU provider is qualified for this hardware and kernel."));
    else if (!provider)
        experimental += u'\n' + (qualified
            ? tr(QT_TRANSLATE_NOOP("lhm::HardwareDiagnosticsDialog", "A temporary SMU provider is unavailable. Check the installed module and PCI driver binding."))
            : profileReason);
    if (temporary && !auth)
        experimental += u'\n' + authorization;
    result.insert(ConnectPmTable, {publishedPm || (auth && (temporary || pmProtected)), experimental,
                                   temporary || pmProtected, temporary || provider});

    const auto service = qualified ? tr(QT_TRANSLATE_NOOP("lhm::HardwareDiagnosticsDialog", "The continuous CPU VID and SMU service is qualified for this hardware."))
                                   : profileReason;
    result.insert(StartPinnaclePower, {qualified && auth, service + (auth ? QString{} : u'\n' + authorization), qualified, qualified});
    result.insert(StopPinnaclePower, {auth, auth ? service : authorization, true});

    const bool board = yes(u"board_available"_s) && yes(u"board_collector"_s);
    const bool stress = yes(u"board_load"_s);
    QString boardDetail = board
        ? tr(QT_TRANSLATE_NOOP("lhm::HardwareDiagnosticsDialog", "Available hwmon sensors and firmware interfaces can be recorded."))
        : tr(QT_TRANSLATE_NOOP("lhm::HardwareDiagnosticsDialog", "The board collector or the hwmon, ACPI and DMI interfaces are unavailable."));
    if (board && !stress)
        boardDetail += u'\n' + tr(QT_TRANSLATE_NOOP("lhm::HardwareDiagnosticsDialog", "Testing the IT8665 fan and temperature readings under load requires a supported board and readable sensors."));
    result.insert(BoardSensors, {board, boardDetail, yes(u"board_protected"_s), false, stress});
    result.insert(Collect, {true, {}});
    return result;
}


void startHardwareDiagnostics(QWidget& owner, SensorModelCoordinator& coordinator, HardwareDiagnosticAction mode,
                              std::function<std::shared_ptr<const DiagnosticSnapshot>()> snapshot,
                              std::function<void(const QString&, const QString&)> result, QString outputDirectory)
{
    if (mode == HardwareDiagnosticAction::StartPinnaclePower || mode == HardwareDiagnosticAction::StopPinnaclePower) {
        configurePinnaclePower(owner, mode, [result](const QString& message) {
            if (result)
                result(message, {});
        });
        return;
    }
    const auto name = u"hardwareDiagnosticsDialog"_s;
    if (auto* existing = owner.findChild<QMessageBox*>(name, Qt::FindDirectChildrenOnly)) {
        existing->raise();
        existing->activateWindow();
        if (result)
            result(QCoreApplication::translate("lhm::HardwareDiagnosticsDialog", "Another diagnostic operation is open."), {});
        return;
    }
    auto* dialog = new HardwareDiagnosticsDialog(owner, coordinator, mode, std::move(snapshot), std::move(result), std::move(outputDirectory));
    dialog->open();
    dialog->start();
}
}
