#pragma once

#include "app/TelemetryValidation.h"
#include "core/AcceptedSensorReading.h"

#include <QElapsedTimer>
#include <QHash>
#include <QObject>
#include <QProcess>
#include <QTimer>
#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <variant>

namespace lhm {
class DiagnosticCpuLoad;
class NvmeSmartSession;
class TurbostatSession;
class DiagnosticSession;
class MonitoringStatus;
class SensorModelCoordinator;
class SensorSourceManager;
struct SensorReadingBatch;
namespace storage { struct Disk; }

struct ValidationSmartChannel {
    QString pci;
    SensorId id;
    QDateTime at;
    std::variant<double, quint64> value;
};

struct ValidationSmartComparison {
    QString field;
    QJsonValue lhm;
    QJsonValue reference;
    double absoluteDifference;
};

[[nodiscard]] QList<ValidationSmartChannel> validationSmartChannels(
    const MonitoringStatus& monitoring, const QList<storage::Disk>& disks);
[[nodiscard]] std::optional<ValidationSmartComparison> compareValidationSmartChannel(
    const ValidationSmartChannel& channel, const QJsonObject& reference);

class TelemetryValidationRun final : public QObject {
    Q_OBJECT
public:
    TelemetryValidationRun(ValidationOptions options, ValidationPreflight preflight, DiagnosticSession& session,
        SensorSourceManager& sources, SensorModelCoordinator& coordinator, const MonitoringStatus& monitoring,
        std::function<std::shared_ptr<const struct DiagnosticSnapshot>()> snapshot, TurbostatSession* turbostat,
        NvmeSmartSession* nvmeSmart, QObject* parent);
    ~TelemetryValidationRun() override;

    void start();
    void stop(const QString& reason);

signals:
    void progressChanged(const QString& phase, int percent);
    void saved(const QString& result);

private:
    enum class Phase { Waiting, Idle, Cpu, CpuRecovery, Gpu, GpuRecovery, SleepCountdown, Sleep, Resume, Saving };
    using Clock = std::chrono::steady_clock;
    struct Channel {
        QString before;
        QString lastReason;
        qint64 intervalMs = 0;
        bool staticValue = false;
        bool cached = false;
        bool intervalValue = false;
        QDateTime cacheBefore;
        std::optional<qint64> firstPostResumeSampleNs;
        std::optional<qint64> resumeMs;
        std::optional<qint64> cacheResumeMs;
        int comparisons = 0;
        double maxDifference = 0;
    };
    struct Endpoint {
        SensorId id;
        double value;
        qint64 atNs;
    };
    struct CounterWindow {
        qint64 startNs;
        qint64 endNs;
        qint64 acceptedNs;
    };
    struct FrequencyEndpoint {
        CounterWindow window;
        double value;
    };
    struct FrequencyReference {
        SensorId id;
        QString phase;
        double value;
        qint64 startNs;
        qint64 endNs;
    };
    void enter(Phase phase);
    void tick();
    void exportBaseline();
    void pollReferences(bool smartAtResume = false);
    void authorizeSmartReferences(QJsonArray reads, std::function<void(QJsonArray)> completed);
    void compareReferences(const QJsonObject& record);
    void queueFrequencyReferences(const QJsonObject& record);
    void matchFrequencyReferences();
    void compareSmart(const QJsonArray& references, const QList<ValidationSmartChannel>& channels, const QString& boundary);
    void compare(const SensorId& id, const QString& reference, double value, qint64 atNs, qint64 maxGapNs);
    void captureBaselineChannels();
    void observeBatch(const SensorReadingBatch& batch);
    void observeReadings(const QList<AcceptedSensorReading>& readings);
    void observeSleep(bool sleeping, bool actualGap);
    void record(QString type, QJsonObject fields = {});
    [[nodiscard]] QString phaseName() const;
    [[nodiscard]] QString phaseLabel() const;
    [[nodiscard]] qint64 phaseDurationMs() const;
    [[nodiscard]] bool afterResume(Clock::time_point sampledAt) const;

    const ValidationOptions m_options;
    const ValidationPreflight m_preflight;
    DiagnosticSession& m_session;
    SensorSourceManager& m_sources;
    const MonitoringStatus& m_monitoring;
    std::function<std::shared_ptr<const DiagnosticSnapshot>()> m_snapshot;
    QTimer m_timer;
    QElapsedTimer m_elapsed;
    Phase m_phase = Phase::Waiting;
    std::shared_ptr<std::atomic_bool> m_cancelled = std::make_shared<std::atomic_bool>(false);
    std::unique_ptr<DiagnosticCpuLoad> m_cpu;
    QProcess m_gpu;
    QHash<SensorId, Channel> m_channels;
    QList<Endpoint> m_recent;
    QHash<SensorId, QList<FrequencyEndpoint>> m_frequencyEndpoints;
    QList<FrequencyReference> m_frequencyReferences;
    QHash<SensorId, CounterWindow> m_counterWindows;
    QHash<SensorId, int> m_logicalCpu;
    Clock::time_point m_resume{};
    QDateTime m_resumeUtc;
    qint64 m_gpuWorkStartNs = 0;
    qint64 m_resumeWindowMs = 20000;
    qint64 m_lastReferenceMs = -10000;
    QStringList m_partialReasons;
    QString m_outputError;
    QString m_stopReason;
    QString m_stopPhase;
    bool m_baselinePending = false;
    bool m_capturedBaseline = false;
    bool m_referencePending = false;
    bool m_pendingResumeSmart = false;
    bool m_cpuConfirmed = false;
    bool m_gpuConfirmed = false;
    bool m_sleepStarted = false;
    bool m_realSleep = false;
    bool m_smartCompared = false;
    TurbostatSession* m_turbostat;
    NvmeSmartSession* m_nvmeSmart;
    QString m_nvmeSmartError;
    QString m_turbostatPhase;
    quint64 m_frequencyEpoch = 0;
    quint64 m_turbostatFrequencyEpoch = 0;
    bool m_referenceCpuUnavailable = false;
    bool m_referenceGpuUnavailable = false;
    QString m_gpuComponent;
    double m_gpuIdlePeak = -1;
    double m_gpuLoadPeak = -1;
};
}
