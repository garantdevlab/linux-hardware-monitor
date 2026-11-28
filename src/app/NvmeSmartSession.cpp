#include "app/NvmeSmartSession.h"

#include <QCoreApplication>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QRegularExpression>
#include <algorithm>
#include <utility>

namespace lhm {
namespace {
using namespace Qt::StringLiterals;

bool trustedExecutablePath(QString path)
{
    for (;;) {
        const QFileInfo file(path);
        if (file.canonicalFilePath() != path || file.ownerId() != 0
            || (file.permissions() & (QFileDevice::WriteGroup | QFileDevice::WriteOther)))
            return false;
        if (path == u"/")
            return true;
        path = file.absolutePath();
    }
}
}

NvmeSmartSession::NvmeSmartSession(QObject* parent) : QObject(parent)
{
    m_timeout.setSingleShot(true);
    connect(&m_timeout, &QTimer::timeout, this, [this] {
        finish(tr("Authorization or the NVMe SMART read timed out."));
    });
}

NvmeSmartSession::~NvmeSmartSession()
{
    if (m_process) {
        m_process->closeWriteChannel();
        if (!m_granted && m_process->state() != QProcess::NotRunning)
            m_process->terminate();
    }
}

bool NvmeSmartSession::active() const
{
    return m_granted && !m_ended && m_process && m_process->state() != QProcess::NotRunning;
}

void NvmeSmartSession::requestReads(QStringList devices, Completion completed)
{
    static const QRegularExpression controller(u"\\A/dev/nvme[0-9]{1,10}\\z"_s);
    if (m_completed || m_ended || !std::ranges::all_of(devices, [](const auto& device) {
        return controller.match(device).hasMatch();
    })) {
        completed({}, tr("Could not request an NVMe SMART read."));
        return;
    }
    if (devices.isEmpty()) {
        completed({}, {});
        return;
    }
    m_devices = std::move(devices);
    m_completed = std::move(completed);
    if (!m_process) {
        const auto launcher = u"/usr/bin/pkexec"_s;
        const auto reader = u"/usr/libexec/linux-hw-monitor/lhm-nvme-smart-reference"_s;
        const auto policy = u"/usr/share/polkit-1/actions/io.garantdevlab.LinuxHardwareMonitor.nvme-smart.policy"_s;
        if (!trustedExecutablePath(launcher) || !trustedExecutablePath(reader) || !trustedExecutablePath(policy)
            || !QFileInfo(launcher).isExecutable() || !QFileInfo(reader).isExecutable()) {
            finish(tr("The installed NVMe SMART helper or Polkit action could not be verified."));
            return;
        }

        // Closing stdin lets the privileged reader finish the current command and exit.
        auto* process = new QProcess(QCoreApplication::instance());
        m_process = process;
        connect(process, &QProcess::finished, process, &QObject::deleteLater);
        connect(process, &QProcess::errorOccurred, this, [this, process](auto error) {
            if (error == QProcess::FailedToStart) {
                process->deleteLater();
                finish(process->errorString());
            }
        });
        connect(process, &QProcess::finished, this, [this, process](int code, QProcess::ExitStatus) {
            const auto detail = QString::fromUtf8(process->readAllStandardError().left(1024)).trimmed();
            finish(code == 126 ? tr("Authorization cancelled.")
                : code == 127 ? tr("Authorization was denied or unavailable.")
                : detail.isEmpty() ? tr("The NVMe SMART session ended.") : detail);
        });
        connect(process, &QProcess::readyReadStandardOutput, this, [this, process] {
            constexpr qint64 maxLine = 256 * 1024;
            if (m_ended)
                return;
            if (!m_completed || process->bytesAvailable() > maxLine) {
                finish(tr("The NVMe SMART helper returned an invalid response."));
                return;
            }
            if (!process->canReadLine())
                return;
            const auto result = QJsonDocument::fromJson(process->readLine(maxLine)).object();
            if (result.value(u"device"_s).toString() != m_devices.front()
                || result.value(u"authorization"_s).toString() != u"polkit"
                || result.value(u"status"_s).toString().isEmpty() || process->bytesAvailable()) {
                finish(tr("The NVMe SMART helper returned an invalid response."));
                return;
            }
            m_granted = true;
            m_reads.append(result);
            m_devices.removeFirst();
            if (m_devices.isEmpty())
                finish();
            else
                requestNext();
        });
        process->start(launcher, {u"--disable-internal-agent"_s, reader, u"--read"_s});
    }
    if (!m_ended)
        requestNext();
}

void NvmeSmartSession::requestNext()
{
    const QByteArray request = m_devices.front().sliced(5).toLatin1() + '\n';
    m_timeout.start(m_granted ? 5000 : 120000);
    if (m_process->write(request) != request.size())
        finish(tr("Could not request an NVMe SMART read."));
}

void NvmeSmartSession::finish(const QString& error)
{
    if (m_ended)
        return;
    m_timeout.stop();
    if (!error.isEmpty()) {
        m_ended = true;
        if (m_process) {
            m_process->closeWriteChannel();
            if (!m_granted && m_process->state() != QProcess::NotRunning)
                m_process->terminate();
        }
    }
    m_devices.clear();
    auto completed = std::exchange(m_completed, {});
    auto reads = std::exchange(m_reads, {});
    if (completed)
        completed(std::move(reads), error);
}
}
