#include "app/DiagnosticSessionWriter.h"
#include "app/DiagnosticAmdTelemetry.h"
#include "app/DiagnosticInventory.h"

#include "app/DiagnosticReport.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSysInfo>
#include <QTemporaryDir>
#include <QTemporaryFile>
#include <QThread>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <utility>

namespace lhm {
namespace {
using namespace Qt::StringLiterals;

constexpr qsizetype maxQueuedBytes = 8 * 1024 * 1024;
constexpr std::size_t maxQueuedJobs = 2048;
constexpr int maxQueuedSnapshots = 8;

bool save(const QString& name, const QByteArray& data, QString& error)
{
    QSaveFile file(name);
    if (!file.open(QIODevice::WriteOnly)
        || !file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)
        || file.write(data) != data.size() || !file.commit()) {
        error = file.errorString();
        return false;
    }
    return true;
}

QString fileLabel(QString input)
{
    static const QRegularExpression unsafe(u"[^a-zA-Z0-9_-]"_s);
    return input.left(48).replace(unsafe, u"_"_s);
}

QString makeArchive(const QDir& directory, const QString& prefix, DiagnosticPurpose purpose, bool partial, QString& error)
{
    const QDir parent(QFileInfo(directory.path()).absolutePath());
    QTemporaryFile temporary(parent.filePath(u".lhm-diagnostic-archive.XXXXXX"_s));
    if (!temporary.open()) {
        error = diagnosticOutputError(parent.path(), temporary.errorString());
        return {};
    }
    temporary.close();
    QProcess tar;
    auto environment = QProcessEnvironment::systemEnvironment();
    environment.remove(u"TAR_OPTIONS"_s);
    environment.remove(u"GZIP"_s);
    tar.setProcessEnvironment(environment);
    tar.setStandardOutputFile(QProcess::nullDevice());
    tar.setStandardErrorFile(QProcess::nullDevice());
    tar.start(u"tar"_s, {u"-czf"_s, temporary.fileName(), u"-C"_s, directory.path(), u"--"_s, u"."_s});
    if (!tar.waitForStarted(3000) || !tar.waitForFinished(45000)
        || tar.exitStatus() != QProcess::NormalExit || tar.exitCode() != 0) {
        if (tar.state() != QProcess::NotRunning) {
            tar.kill();
            tar.waitForFinished(3000);
        }
        error = DiagnosticSessionWriter::tr("Could not create the diagnostic archive.");
        return {};
    }
    const auto archive = publishDiagnosticFile(temporary, parent, diagnosticFileStem(prefix, purpose, partial),
        u".tar.gz"_s, error);
    if (archive.isEmpty())
        error = diagnosticOutputError(parent.path(), error);
    return archive;
}
}

struct DiagnosticSessionWriter::State {
    struct Job {
        QByteArray line;
        QString snapshotName;
        std::shared_ptr<const DiagnosticSnapshot> snapshot;
        QJsonObject context;
    };

    QString directory;
    QString hardwarePrefix;
    bool partial = false;
    QDateTime startedAt;
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<Job> jobs;
    qsizetype queuedBytes = 0;
    int queuedSnapshots = 0;
    qint64 droppedJobs = 0;
    QString stopReason;
    std::unique_ptr<QThread> thread;
};

DiagnosticSessionWriter::DiagnosticSessionWriter(QString baseDirectory, qint64 maxBytes, QObject* parent, DiagnosticPurpose purpose)
    : QObject(parent), m_baseDirectory(std::move(baseDirectory)), m_maxBytes(maxBytes), m_purpose(purpose),
      m_state(std::make_unique<State>())
{
}

DiagnosticSessionWriter::~DiagnosticSessionWriter()
{
    finish(u"application_exit"_s, true);
    if (m_state->thread)
        m_state->thread->wait();
}

bool DiagnosticSessionWriter::start(QString& error)
{
    if (m_state->thread || m_baseDirectory.isEmpty() || m_maxBytes < 0) {
        error = tr("Invalid diagnostic session or output directory.");
        return false;
    }
    const auto root = QDir::cleanPath(m_baseDirectory);
    error = prepareDiagnosticOutputDirectory(root);
    if (!error.isEmpty()) {
        return false;
    }
    const auto now = QDateTime::currentDateTimeUtc();
    QTemporaryDir directory(QDir(root).filePath(u"lhm-diagnostic-%1-XXXXXX"_s.arg(now.toString(u"yyyyMMdd-hhmmss"_s))));
    if (!directory.isValid()) {
        error = diagnosticOutputError(root, directory.errorString());
        return false;
    }
    const QDir session(directory.path());
    QFile journal(session.filePath(u"events.jsonl"_s));
    if (!journal.open(QIODevice::WriteOnly | QIODevice::NewOnly)
        || !journal.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)) {
        error = diagnosticOutputError(root, journal.errorString());
        return false;
    }
    if (!session.mkdir(u"snapshots"_s)) {
        error = diagnosticOutputError(root, tr("Could not prepare files for the diagnostic session."));
        return false;
    }
    journal.close();
    // A process interruption can leave the journal without its final summary.
    const QJsonObject initial{{u"schema_version"_s, 1}, {u"status"_s, u"recording"_s},
        {u"kernel"_s, QSysInfo::kernelVersion()}, {u"started_at_utc"_s, now.toString(Qt::ISODateWithMs)}};
    if (!save(session.filePath(u"summary.json"_s), QJsonDocument(initial).toJson(), error)) {
        error = diagnosticOutputError(root, error);
        return false;
    }
    m_state->directory = directory.path();
    m_state->startedAt = now;
    m_state->hardwarePrefix = diagnosticHardwarePrefix(diagnostics::collectDiagnosticPlatformIdentity());
    directory.setAutoRemove(false);
    m_state->thread.reset(QThread::create([this] { writeSession(); }));
    m_state->thread->start();
    return true;
}

QString DiagnosticSessionWriter::directory() const
{
    return m_state->directory;
}

void DiagnosticSessionWriter::record(QJsonObject event)
{
    auto line = QJsonDocument(std::move(event)).toJson(QJsonDocument::Compact);
    line.append('\n');
    enqueue(std::move(line));
}

void DiagnosticSessionWriter::snapshot(QString name, std::shared_ptr<const DiagnosticSnapshot> snapshot, QJsonObject context)
{
    if (snapshot)
        enqueue({}, fileLabel(std::move(name)), std::move(snapshot), std::move(context));
}

void DiagnosticSessionWriter::enqueue(QByteArray line, QString name, std::shared_ptr<const DiagnosticSnapshot> snapshot,
                                      QJsonObject context)
{
    auto& state = *m_state;
    {
        std::lock_guard lock(state.mutex);
        if (!state.thread || !state.stopReason.isEmpty())
            return;
        if (line.size() > m_maxBytes) {
            state.stopReason = u"size_limit"_s;
            ++state.droppedJobs;
        } else if (state.jobs.size() >= maxQueuedJobs || line.size() > maxQueuedBytes - state.queuedBytes
                   || (snapshot && state.queuedSnapshots >= maxQueuedSnapshots)) {
            state.stopReason = u"backlog_limit"_s;
            ++state.droppedJobs;
        } else {
            state.queuedBytes += line.size();
            if (snapshot)
                ++state.queuedSnapshots;
            state.jobs.push_back({std::move(line), std::move(name), std::move(snapshot), std::move(context)});
        }
    }
    state.wake.notify_one();
}

void DiagnosticSessionWriter::finish(QString reason, bool partial)
{
    auto& state = *m_state;
    {
        std::lock_guard lock(state.mutex);
        if (!state.thread || !state.stopReason.isEmpty())
            return;
        state.partial = partial;
        state.stopReason = reason.isEmpty() ? u"finished"_s : reason.left(96);
    }
    state.wake.notify_one();
}

void DiagnosticSessionWriter::writeSession()
{
    auto& state = *m_state;
    const QDir directory(state.directory);
    QFile journal(directory.filePath(u"events.jsonl"_s));
    qint64 bytes = 0;
    qint64 events = 0;
    QJsonArray snapshots;
    QString error;
    const auto stop = [&](const QString& reason, qint64 jobsLost) {
        std::lock_guard lock(state.mutex);
        state.stopReason = reason;
        state.droppedJobs += jobsLost + static_cast<qint64>(state.jobs.size());
        state.jobs.clear();
        state.queuedBytes = 0;
        state.queuedSnapshots = 0;
    };

    if (!journal.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Unbuffered)) {
        error = journal.errorString();
        stop(u"write_error"_s, 0);
    }
    while (journal.isOpen()) {
        State::Job job;
        {
            std::unique_lock lock(state.mutex);
            state.wake.wait(lock, [&] { return !state.jobs.empty() || !state.stopReason.isEmpty(); });
            if (state.jobs.empty())
                break;
            job = std::move(state.jobs.front());
            state.jobs.pop_front();
            state.queuedBytes -= job.line.size();
            if (job.snapshot)
                --state.queuedSnapshots;
        }
        if (job.snapshot) {
            auto report = buildDiagnosticReport(*job.snapshot);
            if (!report.json.isEmpty() && diagnosticAmdApplicability(QJsonDocument::fromJson(report.json).object()).value_or(false)) {
                const auto radeon = collectDiagnosticAmdTelemetry(report.json, AmdTelemetryPhase::Current, {},
                    [] { return false; }, {.rapl = false, .samples = 1});
                if (radeon)
                    report.json = radeon->json;
            }
            if (report.json.isEmpty()) {
                error = tr("Could not export the diagnostic snapshot.");
                stop(u"snapshot_error"_s, 1);
                break;
            }
            if (!job.context.isEmpty()) {
                auto document = QJsonDocument::fromJson(report.json).object();
                document.insert(u"diagnostic_phase_snapshot"_s, job.context);
                report.json = QJsonDocument(document).toJson();
            }
            if (report.json.size() > m_maxBytes - bytes) {
                stop(u"size_limit"_s, 1);
                break;
            }
            const auto relative = u"snapshots/%1-%2.json"_s
                .arg(snapshots.size() + 1, 4, 10, u'0').arg(job.snapshotName);
            if (!save(directory.filePath(relative), report.json, error)) {
                stop(u"write_error"_s, 1);
                break;
            }
            bytes += report.json.size();
            snapshots.append(QJsonObject{{u"name"_s, job.snapshotName}, {u"file"_s, relative}});
            continue;
        }
        if (job.line.size() > m_maxBytes - bytes) {
            stop(u"size_limit"_s, 1);
            break;
        }
        const auto offset = journal.size();
        if (journal.write(job.line) != job.line.size() || !journal.flush()) {
            error = journal.errorString();
            journal.resize(offset); // Keep a short write out of the JSON Lines stream.
            stop(u"write_error"_s, 1);
            break;
        }
        bytes += job.line.size();
        ++events;
    }
    journal.close();

    QJsonObject summary;
    bool partial;
    {
        std::lock_guard lock(state.mutex);
        partial = state.partial || state.droppedJobs > 0 || !error.isEmpty()
            || state.stopReason == u"write_error" || state.stopReason == u"snapshot_error";
        summary = {{u"schema_version"_s, 1}, {u"status"_s, u"finished"_s}, {u"reason"_s, state.stopReason},
            {u"partial"_s, partial},
            {u"kernel"_s, QSysInfo::kernelVersion()}, {u"started_at_utc"_s, state.startedAt.toString(Qt::ISODateWithMs)},
            {u"ended_at_utc"_s, QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs)},
            {u"event_count"_s, events}, {u"snapshot_count"_s, snapshots.size()}, {u"snapshots"_s, snapshots},
            {u"dropped_jobs"_s, state.droppedJobs}, {u"data_bytes"_s, bytes}, {u"size_limit_bytes"_s, m_maxBytes}};
    }
    if (!error.isEmpty())
        summary.insert(u"error"_s, error);
    QString finalError;
    const auto summaryPath = directory.filePath(u"summary.json"_s);
    QString archive;
    if (save(summaryPath, QJsonDocument(summary).toJson(), finalError)) {
        archive = makeArchive(directory, state.hardwarePrefix, m_purpose, partial, finalError);
        if (archive.isEmpty()) {
            summary.insert(u"archive_error"_s, finalError);
            QString unused;
            save(summaryPath, QJsonDocument(summary).toJson(), unused);
        } else {
            QDir(directory).removeRecursively();
        }
    } else {
        finalError = diagnosticOutputError(m_baseDirectory, finalError);
    }
    if (!error.isEmpty() && summary.value(u"reason"_s).toString() == u"write_error")
        error = diagnosticOutputError(m_baseDirectory, error);
    if (!finalError.isEmpty()) {
        if (!error.isEmpty())
            error += u'\n';
        error += finalError;
    }
    QMetaObject::invokeMethod(this, [this, archive, error] { emit finished(archive, error); }, Qt::QueuedConnection);
}
}
