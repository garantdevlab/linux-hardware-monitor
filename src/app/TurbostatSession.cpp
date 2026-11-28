#include "app/TurbostatSession.h"

#include <QCoreApplication>
#include <QFileInfo>
#include <QJsonDocument>
#include <QProcess>

namespace lhm {
using namespace Qt::StringLiterals;

TurbostatSession::TurbostatSession(QObject* parent) : QObject(parent)
{
    m_timeout.setSingleShot(true);
    connect(&m_timeout, &QTimer::timeout, this, [this] {
        fail(tr("Authorization or turbostat timed out."));
    });
}

TurbostatSession::~TurbostatSession()
{
    if (m_process) {
        m_process->closeWriteChannel();
        if (!m_granted && m_process->state() != QProcess::NotRunning)
            m_process->terminate();
    }
}

bool TurbostatSession::active() const
{
    return !m_failed && m_process && m_process->state() != QProcess::NotRunning;
}

void TurbostatSession::requestSample()
{
    if (m_waiting || m_failed)
        return;
    m_waiting = true;
    const auto reader = u"/usr/libexec/linux-hw-monitor/lhm-turbostat-reference"_s;
    const auto policy = u"/usr/share/polkit-1/actions/io.garantdevlab.LinuxHardwareMonitor.turbostat.policy"_s;
    if (!m_process) {
        const auto trusted = [](QString path) {
            for (;;) {
                const QFileInfo file(path);
                if (file.canonicalFilePath() != path || file.ownerId() != 0
                    || (file.permissions() & (QFileDevice::WriteGroup | QFileDevice::WriteOther)))
                    return false;
                if (path == u"/")
                    return true;
                path = file.absolutePath();
            }
        };
        if (!trusted(reader) || !trusted(policy) || !QFileInfo(reader).isExecutable()) {
            fail(tr("The installed turbostat helper or Polkit action could not be verified."));
            return;
        }

        // The reader drains any in-flight sample and exits when the UI closes its pipe.
        auto* process = new QProcess(QCoreApplication::instance());
        m_process = process;
        connect(process, &QProcess::finished, process, &QObject::deleteLater);
        connect(process, &QProcess::errorOccurred, this, [this, process](auto error) {
            if (error == QProcess::FailedToStart) {
                process->deleteLater();
                fail(process->errorString());
            }
        });
        connect(process, &QProcess::finished, this, [this, process](int code, QProcess::ExitStatus) {
            const auto detail = QString::fromUtf8(process->readAllStandardError().left(1024)).trimmed();
            fail(code == 126 ? tr("Authorization cancelled.")
                : code == 127 ? tr("Authorization was denied or unavailable.")
                : detail.isEmpty() ? tr("The turbostat session ended.") : detail);
        });
        connect(process, &QProcess::readyReadStandardOutput, this, [this, process] {
            constexpr qint64 maxLine = 4 * 1024 * 1024;
            if (process->bytesAvailable() > maxLine) {
                fail(tr("The turbostat helper returned an invalid response."));
                return;
            }
            if (!m_waiting || !process->canReadLine())
                return;
            const auto result = QJsonDocument::fromJson(process->readLine(maxLine)).array();
            if (result.isEmpty() || !result.last().isObject()) {
                fail(tr("The turbostat helper returned an invalid response."));
                return;
            }
            m_granted = true;
            m_waiting = false;
            m_timeout.stop();
            emit sampled(result);
        });
        process->start(u"/usr/bin/pkexec"_s, {u"--disable-internal-agent"_s, reader, u"--read"_s});
        m_timeout.start(120000);
    } else {
        m_timeout.start(8000);
    }
    if (!m_failed && m_process && m_process->write("sample\n") != 7)
        fail(tr("Could not request a turbostat sample."));
}

void TurbostatSession::fail(const QString& reason)
{
    if (m_failed)
        return;
    m_failed = true;
    m_waiting = false;
    m_timeout.stop();
    if (m_process) {
        m_process->closeWriteChannel();
        if (!m_granted && m_process->state() != QProcess::NotRunning)
            m_process->terminate();
    }
    emit failed(reason);
}
}
