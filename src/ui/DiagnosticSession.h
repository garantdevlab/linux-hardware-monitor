#pragma once

#include "core/DiagnosticSessionMode.h"

#include <QDBusUnixFileDescriptor>
#include <QElapsedTimer>
#include <QJsonObject>
#include <QSet>
#include <QTimer>
#include <QWidget>
#include <functional>
#include <memory>
#include <optional>

class QEvent;
class QLabel;
class QPushButton;

namespace lhm {
class DiagnosticSessionWriter;
class DiagnosticCpuLoad;
class SensorModelCoordinator;
class SensorSourceManager;
struct DiagnosticSnapshot;

class DiagnosticStatus : public QWidget {
    Q_OBJECT

public:
    explicit DiagnosticStatus(QWidget* parent);
    void setSavedResult(const QString& folder, const QString& message);

signals:
    void dismissed();

protected:
    void setStatusText(const QString& message);
    void changeEvent(QEvent* event) override;
    QPushButton* m_finish;

private:
    void retranslate();
    QLabel* m_label;
    QPushButton* m_open;
    QPushButton* m_dismiss;
    QString m_folder;
};

class DiagnosticSession final : public DiagnosticStatus {
    Q_OBJECT

public:
    using Snapshot = std::function<std::shared_ptr<const DiagnosticSnapshot>()>;
    using BootClockOffsetReader = std::function<std::optional<qint64>()>;
    DiagnosticSession(DiagnosticSessionMode mode, SensorSourceManager& sources, SensorModelCoordinator& coordinator,
                      Snapshot snapshot, QWidget* parent, BootClockOffsetReader readBootClockOffset = {},
                      const QString& outputDirectory = {});
    ~DiagnosticSession() override;
    [[nodiscard]] bool start(QString& error);
    [[nodiscard]] bool busy() const { return m_recording || m_saving; }
    void finish(const QString& reason, bool partial = false);
    void recordValidationEvent(QJsonObject event);
    void recordValidationPhase(const QString& phase);
    // A detected gap is recorded before validationSleepChanged is emitted.
    [[nodiscard]] bool observeSleepGap();
    [[nodiscard]] QString recordingDirectory() const;
    [[nodiscard]] QString archivePath() const { return m_archivePath; }
    [[nodiscard]] QString archiveError() const { return m_writeError; }

signals:
    void sessionFinished();
    void validationStopRequested();
    void validationSleepChanged(bool sleeping, bool actualGap);

protected:
    void changeEvent(QEvent* event) override;

public slots:
    void prepareForSleep(bool sleeping);

private:
    enum class CpuPhase { WaitingForSources, Idle, Load, Recovery };
    void append(QJsonObject event);
    void markPhase(const QString& phase, const QString& partialReason = {});
    void saveBoundary(const QString& name, QJsonObject context = {});
    void tick();
    void advanceAutotest();
    void freshCpuReading();
    void stopWorkload(const QString& reason);
    [[nodiscard]] qint64 secondsRemaining() const;
    void updateText();
    void saved(const QString& archivePath, const QString& error);

    DiagnosticSessionWriter* m_writer;
    Snapshot m_snapshot;
    BootClockOffsetReader m_readBootClockOffset;
    QTimer m_timer;
    QTimer m_phaseTimer;
    QElapsedTimer m_elapsed;
    QElapsedTimer m_phaseElapsed;
    const DiagnosticSessionMode m_mode;
    CpuPhase m_phase = CpuPhase::WaitingForSources;
    QSet<QString> m_discoveringSources;
    bool m_phaseSnapshotSaved = false;
    bool m_loadConfirmed = false;
    int m_recoveryUpdates = 0;
    std::unique_ptr<DiagnosticCpuLoad> m_workload;
    QDBusUnixFileDescriptor m_sleepDelay;
    int m_boundary = 0;
    bool m_recording = false;
    bool m_saving = false;
    bool m_partial = false;
    bool m_sleeping = false;
    std::optional<qint64> m_clockOffset;
    QString m_archivePath;
    QString m_writeError;
};
}
