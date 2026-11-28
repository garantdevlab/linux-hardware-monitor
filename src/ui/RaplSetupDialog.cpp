#include "ui/RaplSetupDialog.h"
#include "ui/DialogTitleBar.h"
#include "app/SettingsStore.h"
#include "sensors/RaplIpcClient.h"
#include "tools/RaplSetup.h"

#include <QCoreApplication>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QMessageBox>
#include <QPointer>
#include <QProcess>
#include <QPushButton>
#include <QtConcurrentRun>
#include <thread>
#include <unistd.h>

namespace lhm {
namespace {
using namespace Qt::StringLiterals;
using namespace std::chrono_literals;

enum class Probe { Existing, NeedsSetup, PackageRequired };
constexpr auto pkexecPath = "/usr/bin/pkexec";

bool trustedPackage()
{
    static const QStringList paths{
        u"/usr"_s, u"/usr/libexec"_s, u"/usr/libexec/linux-hw-monitor"_s,
        u"/usr/share"_s, u"/usr/share/polkit-1"_s, u"/usr/share/polkit-1/actions"_s,
        u"/usr/share/polkit-1/actions/io.garantdevlab.LinuxHardwareMonitor.rapl.policy"_s,
        QString::fromLatin1(rapl::setup::executable)};
    for (const auto& path : paths) {
        const QFileInfo file(path);
        if (file.canonicalFilePath() != path || file.ownerId() != 0
            || (file.permissions() & (QFileDevice::WriteGroup | QFileDevice::WriteOther))) {
            return false;
        }
    }
    return ::geteuid() != 0 && QFileInfo(QString::fromLatin1(pkexecPath)).isExecutable()
        && QFileInfo(QString::fromLatin1(rapl::setup::executable)).isExecutable();
}

Probe probe()
{
    using rapl::ipc::Status;
    auto batch = rapl::ipc::pollConfigured();
    if (batch.session.isNull() && (batch.status == Status::Busy || batch.status == Status::TimedOut)) {
        std::this_thread::sleep_for(200ms);
        batch = rapl::ipc::pollConfigured();
    }
    if (!batch.session.isNull()) {
        return Probe::Existing;
    }
    return trustedPackage() ? Probe::NeedsSetup : Probe::PackageRequired;
}

template<class Work, class Finished>
void background(QObject& owner, Work work, Finished finished)
{
    auto* watcher = new QFutureWatcher<std::invoke_result_t<Work>>(&owner);
    QObject::connect(watcher, &QFutureWatcherBase::finished, &owner, [watcher, finished = std::move(finished)] {
        watcher->deleteLater();
        finished(watcher->result());
    });
    watcher->setFuture(QtConcurrent::run(std::move(work)));
}

class RaplSetupDialog final : public QMessageBox {
    Q_DECLARE_TR_FUNCTIONS(lhm::RaplSetupDialog)
public:
    explicit RaplSetupDialog(QWidget* owner) : QMessageBox(owner)
    {
        setObjectName(u"raplSetupDialog"_s);
        setAttribute(Qt::WA_WindowPropagation);
        installDialogTitleBar(*this);
        setWindowTitle(tr("CPU power measurement"));
        setTextFormat(Qt::PlainText);
        setStandardButtons(QMessageBox::Close);
        button(QMessageBox::Close)->setEnabled(false);
        setAttribute(Qt::WA_DeleteOnClose);
    }

    void complete(const QString& text, const QString& detail = {})
    {
        setText(text);
        setInformativeText(detail);
        button(QMessageBox::Close)->setEnabled(true);
    }
};

QString authorizationResult(int code)
{
    using rapl::setup::Result;
    switch (code) {
    case 126: return RaplSetupDialog::tr("System authorization was cancelled.");
    case 127: return RaplSetupDialog::tr("System authorization was denied or unavailable.");
    case int(Result::OtherUser): return RaplSetupDialog::tr("The RAPL helper is configured for another user.");
    case int(Result::CustomConfiguration): return RaplSetupDialog::tr("The RAPL units have a custom configuration that requires an administrator.");
    case int(Result::PackageRequired): return RaplSetupDialog::tr("Install the Linux Hardware Monitor .deb package to connect the RAPL helper.");
    case int(Result::ActivationFailed): return RaplSetupDialog::tr("The RAPL socket could not be enabled or started.");
    case int(Result::Busy): return RaplSetupDialog::tr("RAPL setup is already running. Try again when it finishes.");
    default: return RaplSetupDialog::tr("The RAPL helper configuration could not be saved.");
    }
}

using Baseline = std::function<QByteArray()>;
using Completion = std::function<void(DiagnosticCpuEnergy)>;

void measure(RaplSetupDialog& dialog, const Baseline& baseline, const Completion& completion, bool configured)
{
    dialog.setText(cpuEnergyPendingText());
    background(dialog, [baseline] {
        const auto json = baseline();
        const auto cancelled = [] { return false; };
        auto result = collectDiagnosticCpuEnergy(json, cancelled);
        // The initial request can race socket activation or the monitor's
        // first poll. Two more bounded attempts allow the service to answer.
        for (int attempt = 0; attempt < 2 && result && !result->helperReplied
             && (result->status == CpuEnergyStatus::TimedOut || result->status == CpuEnergyStatus::Busy
                 || result->status == CpuEnergyStatus::HelperUnavailable); ++attempt) {
            std::this_thread::sleep_for(350ms);
            result = collectDiagnosticCpuEnergy(json, cancelled);
        }
        return result;
    }, [&dialog, completion, configured](std::optional<DiagnosticCpuEnergy> result) {
        const auto title = configured ? RaplSetupDialog::tr("The RAPL socket has been enabled.")
                                      : RaplSetupDialog::tr("The RAPL helper is already connected.");
        if (!result || !result->helperReplied) {
            dialog.complete(configured ? title : RaplSetupDialog::tr("CPU power measurement"),
                RaplSetupDialog::tr("The energy check could not connect to the RAPL helper from this account."));
        } else {
            dialog.complete(title, cpuEnergyResultText(*result));
        }
        if (result && completion) {
            completion(std::move(*result));
        }
    });
}

void authorize(RaplSetupDialog& dialog, const Baseline& baseline, const Completion& completion)
{
    dialog.setText(RaplSetupDialog::tr("Waiting for system authorization…"));
    const auto view = QPointer<RaplSetupDialog>(&dialog);
    // The authorized operation can finish even if its progress window closes.
    auto* process = new QProcess(QCoreApplication::instance());
    process->setStandardOutputFile(QProcess::nullDevice());
    process->setStandardErrorFile(QProcess::nullDevice());
    QObject::connect(process, &QProcess::errorOccurred, process, [process, view](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) {
            if (view) {
                view->complete(RaplSetupDialog::tr("Could not start system authorization."));
            }
            process->deleteLater();
        }
    });
    QObject::connect(process, &QProcess::finished, process, [process, view, baseline, completion](int code, QProcess::ExitStatus status) {
        process->deleteLater();
        if (!view) {
            return;
        }
        if (status == QProcess::NormalExit && code == int(rapl::setup::Result::Ready)) {
            measure(*view, baseline, completion, true);
        } else {
            view->complete(authorizationResult(status == QProcess::NormalExit ? code : -1));
        }
    });
    process->start(QString::fromLatin1(pkexecPath),
                   {u"--disable-internal-agent"_s, QString::fromLatin1(rapl::setup::executable)});
}
}

QString connectRaplCaption()
{
    return RaplSetupDialog::tr("Connect CPU power measurement…");
}

QString cpuEnergyPendingText()
{
    return RaplSetupDialog::tr("Checking CPU energy through the RAPL helper…");
}

QString cpuEnergyResultText(const DiagnosticCpuEnergy& result)
{
    using S = CpuEnergyStatus;
    const auto counts = RaplSetupDialog::tr("CPU energy read for %1 of %2 domains.").arg(result.readDomains).arg(result.domains);
    QString detail;
    switch (result.status) {
    case S::Read: return counts;
    case S::Partial: detail = RaplSetupDialog::tr("Some domains could not be measured."); break;
    case S::HelperUnavailable: detail = RaplSetupDialog::tr("The RAPL helper is unavailable."); break;
    case S::Unavailable: detail = RaplSetupDialog::tr("The RAPL helper has no energy data available."); break;
    case S::AccessDenied: detail = RaplSetupDialog::tr("Access to the energy measurement was denied."); break;
    case S::UnsupportedDomain: detail = RaplSetupDialog::tr("The RAPL helper reported no supported domains."); break;
    case S::IncompletePair: detail = RaplSetupDialog::tr("A valid pair of readings was unavailable."); break;
    case S::TimedOut: detail = RaplSetupDialog::tr("The RAPL helper timed out."); break;
    case S::Busy: detail = RaplSetupDialog::tr("The RAPL helper is busy."); break;
    case S::ProtocolError: detail = RaplSetupDialog::tr("The RAPL helper returned an invalid response."); break;
    case S::ReadError: detail = RaplSetupDialog::tr("The energy counters could not be read."); break;
    }
    return counts + u'\n' + detail;
}

void offerRaplSetup(QWidget& owner, SettingsStore& store, std::function<void()> connectHelper)
{
    if (store.raplSetupOffered()) {
        return;
    }
    background(owner, probe, [&owner, &store, connectHelper = std::move(connectHelper)](Probe result) {
        if (result == Probe::Existing) {
            store.rememberRaplSetupOffer();
            return;
        }
        if (result != Probe::NeedsSetup || owner.isMinimized() || !owner.isVisible()) {
            return;
        }
        store.rememberRaplSetupOffer();
        auto* offer = new QMessageBox(&owner);
        offer->setObjectName(u"raplSetupOffer"_s);
        offer->setAttribute(Qt::WA_DeleteOnClose);
        offer->setAttribute(Qt::WA_WindowPropagation);
        installDialogTitleBar(*offer);
        offer->setWindowTitle(RaplSetupDialog::tr("CPU power measurement"));
        offer->setText(RaplSetupDialog::tr("Connect the RAPL helper to measure CPU power when the hardware supports it."));
        auto* connect = offer->addButton(connectRaplCaption(), QMessageBox::AcceptRole);
        auto* later = offer->addButton(RaplSetupDialog::tr("Later"), QMessageBox::RejectRole);
        offer->setDefaultButton(later);
        QObject::connect(connect, &QPushButton::clicked, &owner, [connectHelper, offer] {
            offer->accept();
            connectHelper();
        });
        offer->open();
    });
}

void startRaplSetup(QWidget& owner, Baseline baseline, Completion completion)
{
    auto* dialog = new RaplSetupDialog(&owner);
    dialog->setText(RaplSetupDialog::tr("Checking the RAPL helper…"));
    dialog->open();
    background(*dialog, probe, [dialog, baseline = std::move(baseline), completion = std::move(completion)](Probe result) {
        switch (result) {
        case Probe::Existing: measure(*dialog, baseline, completion, false); break;
        case Probe::NeedsSetup: authorize(*dialog, baseline, completion); break;
        case Probe::PackageRequired: dialog->complete(authorizationResult(int(rapl::setup::Result::PackageRequired))); break;
        }
    });
}
}
