#pragma once

#include "core/AcceptedSensorReading.h"
#include "models/SensorTreeModel.h"

#include <QHash>
#include <QSet>
#include <functional>
#include <variant>

namespace lhm {
class SensorSourceManager;
struct SensorDiscovery;
struct SensorReadingBatch;
struct SensorSourceError;
struct SensorSourceRun;
struct SensorSourceStateChange;

class SensorModelCoordinator final : public QObject {
    Q_OBJECT

public:
    SensorModelCoordinator(SensorSourceManager& manager, SensorTreeModel& model);
    void resetStatistics();
    void setUserThresholds(const UserSensorThresholds& rules);

signals:
    // Notifications from the source-model thread, after the model is updated.
    void readingsAccepted(const QList<lhm::AcceptedSensorReading>& readings);
    void statisticsReset(std::chrono::steady_clock::time_point at);

private:
    struct SensorRow {
        QPersistentModelIndex index;
        SensorStatistics statistics;
        // SMU slot history has a stable ID even if the slot is later mapped to a core.
        std::optional<SensorStatistics> confirmedCoreStatistics;
        std::optional<CpuSensorLocation> temperatureCoreLocation;
        quint64 lastSequence = 0;
        std::optional<quint64> experimentalGeneration;
        QString knownDeviceName;
        std::optional<LogicalCpuTopology> knownCpu;
        std::optional<CpuFrequencyPolicyTopology> knownPolicy;
        std::optional<PhysicalCpuCore> knownCore;
        bool minimumTrusted = false;
        bool maximumTrusted = false;
        bool hasThresholds = false;
        bool staticReading = false;
        bool trackStatistics = true;
        bool cachedSnapshot = false;
    };

    struct SourceRows {
        QSet<QString> groups;
        QHash<SensorId, SensorRow> sensors;
        SensorTreeModel::GroupSummaries summaries;
        quint64 generation = 0;
    };

    using AcceptedReadings = QList<AcceptedSensorReading>;
    using Observation = std::variant<AcceptedReadings, std::chrono::steady_clock::time_point>;

    template <typename Update>
    void observeAfter(Observation observation, Update&& update);
    void discover(const SensorDiscovery& discovery);
    void applyBatch(const SensorReadingBatch& batch, bool expiresExistingReadings = false);
    void applyError(const SensorSourceError& error);
    void applyState(const SensorSourceStateChange& change);
    void applySourceStatus(const SensorSourceRun& source, SensorStatus status, quint64 sequence = 0);
    void changeStructure(std::function<void()> change);
    void pruneGroups(const QSet<QString>& candidates);
    void syncGroupSummaries();
    void refreshPackagePptScale();
    void refreshUserThresholds(const QSet<SensorId>& sensors);

    SensorSourceManager& m_manager;
    SensorTreeModel& m_model;
    QHash<QString, SourceRows> m_sources;
    QHash<QString, QPersistentModelIndex> m_groups;
    UserSensorThresholds m_userThresholds;
    QList<std::function<void()>> m_pendingModelEvents;
    bool m_changingStructure = false;
    QList<Observation> m_pendingObservations;
    bool m_observingModel = false;
    std::optional<std::chrono::steady_clock::time_point> m_resetAt;
};
}
