#pragma once

#include "core/ApplicationSettings.h"
#include "core/GroupSummary.h"
#include "core/SensorStatistics.h"
#include "core/SensorScale.h"
#include "core/UserSensorThreshold.h"

#include <QCoreApplication>
#include <QHash>
#include <QSet>
#include <QStandardItemModel>
#include <array>

class QLocale;

namespace lhm {
enum class SensorKind { Temperature, Voltage, Power, Frequency, Load, Fan, Memory, Drive, Information };
class SensorTreeModel final : public QStandardItemModel {
    Q_DECLARE_TR_FUNCTIONS(SensorTreeModel)

public:
    enum Column { Sensor, Current, Minimum, Maximum, Average, ColumnCount };

    // GroupIdRole is a logical layout key supplied on the original group.
    // Keep it stable across runs and free of hardware identifiers and enumeration indices.
    enum Role {
        ComponentRole = Qt::UserRole + 1, KindRole, StatusRole, SensorIdRole, GroupIdRole,
        TranslationSourceRole, TooltipTranslationRole, ReceivedAtRole, InterpretationRole,
        DisplayOrderRole, FrequencyDetailsRole, SummaryCoverageRole, StatisticsUnitRole,
        WarningLevelRole, WarningLimitRole, UserWarningLimitRole, SensorUnitRole, SummaryOnlyRole, MemoryMiBTextRole,
        SnapshotColumnEndRole, DecimalPlacesRole, UserDescriptionRole, FavoriteRole, ReadingStatisticsRole,
        NumericHistoryRole, BeforeGroupRole, MonitorTitleRole, CpuPackageRole, CpuSensorLocationRole, ConfirmedRangeRole,
        ComponentAbbreviationRole, ManualScaleRole, HardwareScaleRole, FallbackScaleRole, PackagePptScaleRole,
        SmartSnapshotAgeRole, MeasurementDiagnosticsRole, StorageDiagnosticsRole = MeasurementDiagnosticsRole,
        DiagnosticValueRole, DiagnosticUnitRole, DiagnosticAttributeRole, DiagnosticComponentRole, DiagnosticPciRole,
        DisplayFrequencyInMHzRole, ExperimentalRole, PhysicalLocationRole, SensorPlacementRole, SemanticCaveatRole,
        GroupSummaryIdRole, BoardControllerRole, ReadMethodRole, SensorComponentNameRole, BoardInputRole
    };

    enum class ReadingStatistics { None, Session, Snapshot };

    enum class StatisticsPolicy { Accumulate, Skip, NewContributor };

    struct ReadingUpdate {
        QPersistentModelIndex sensor;
        SensorReading reading;
        bool expiresExistingReading = false;
        StatisticsPolicy statisticsPolicy = StatisticsPolicy::Accumulate;
        std::optional<std::array<SensorWarningState, 2>> extremaWarnings = std::nullopt;
        std::optional<std::array<SensorWarningState, 3>> userWarnings = std::nullopt;
        bool fillSnapshotColumns = false;
    };

    struct StatisticsUpdate {
        QPersistentModelIndex sensor;
        SensorStatistics statistics;
        std::optional<SensorStatistics> confirmedCoreStatistics = std::nullopt;
    };

    struct UserThresholdUpdate {
        QPersistentModelIndex sensor;
        std::optional<UserSensorThreshold> rule;
        std::array<SensorWarningState, 2> extrema;
    };

    struct GroupSummaryBinding {
        GroupSummaryRule rule;
        QList<QPersistentModelIndex> contributors;

        friend bool operator==(const GroupSummaryBinding&, const GroupSummaryBinding&) = default;
    };
    using GroupSummaries = QHash<QPersistentModelIndex, GroupSummaryBinding>;

    explicit SensorTreeModel(QObject* parent = nullptr);
    static QString formatValue(double value, QStringView unit, const QLocale& locale,
                               std::optional<int> decimalPlaces = std::nullopt);
    static QString formatDataRate(double bytesPerSecond, MemoryVolumeUnit preference, const QLocale& locale);
    [[nodiscard]] static bool supportsUserThresholds(const QModelIndex& sensor);
    QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    // Borrowed until the model changes.
    [[nodiscard]] const SensorReading* currentReading(const QModelIndex& sensor) const;
    [[nodiscard]] std::optional<SensorScale> sensorScale(const QModelIndex& sensor, bool includeManual = true) const;
    void setManualSensorScales(const QHash<SensorId, SensorScaleCandidate>& scales);
    [[nodiscard]] std::optional<ScalarRange> sessionExtrema(const QModelIndex& sensor, QStringView unit) const;
    [[nodiscard]] std::optional<SensorStatistics::MemoryVolumes> sessionMemoryVolumes(
        const QModelIndex& sensor, QStringView unit) const;
    [[nodiscard]] std::optional<ScalarRange> confirmedCoreSessionExtrema(const QModelIndex& sensor, QStringView unit) const;
    [[nodiscard]] std::optional<double> sessionMaximum(const QModelIndex& sensor, QStringView unit) const;
    [[nodiscard]] std::optional<bool> numericHistorySupport(const QModelIndex& sensor) const;
    void retranslate();
    void setMemoryVolumeUnit(MemoryVolumeUnit unit);
    void setGroupSummaries(GroupSummaries groups);
    void relocateSensorRow(QStandardItem& item, QStandardItem& destination, int position);
    void applyReadings(const QList<ReadingUpdate>& updates, const QList<StatisticsUpdate>& statistics = {},
                       const QDateTime& smartPollTime = {});
    void resetStatistics(const QList<StatisticsUpdate>& statistics);
    void applyUserThresholds(const QList<UserThresholdUpdate>& updates);

private:
    QHash<SensorId, SensorScaleCandidate> m_manualSensorScales;
    using ChangedColumns = std::array<QList<int>, ColumnCount>;
    using Changes = QHash<QModelIndex, ChangedColumns>;

    struct SummaryDependency {
        GroupSummaryInput input;
        QList<QPersistentModelIndex> groups;
        std::optional<ScalarRange> scalarSessionExtrema = std::nullopt;
        std::optional<ScalarRange> confirmedCoreSessionExtrema = std::nullopt;
        std::optional<SensorStatistics::MemoryVolumes> sessionMemoryVolumes = std::nullopt;
        std::optional<std::pair<long double, long double>> observedScaleRange = std::nullopt;
        QString observedScaleUnit = {};
    };

    void applyUpdates(const QList<ReadingUpdate>& updates, const QList<StatisticsUpdate>& statistics,
                      QSet<QPersistentModelIndex> dirtyGroups, const QDateTime& smartPollTime = {});
    void updateGroupSummary(const QPersistentModelIndex& group, quint64 statisticsWindow, ChangedColumns& changed);
    void updateStatisticsText(const QPersistentModelIndex& row, const std::array<QString, 3>& text,
                              ChangedColumns& changed, const std::array<QString, 3>& mebibytes = {},
                              const std::array<QVariant, 3>& values = {});
    bool updateWarningCell(const QModelIndex& index, SensorWarningLevel level, const SensorWarningState& numeric,
                           Changes& changed, const SensorWarningState& user = {});
    void updateCurrentWarnings(const QPersistentModelIndex& sensor, SensorWarningLevel level,
                               const SensorWarningState& hardware, const SensorWarningState& user,
                               bool diagnosticsChanged, QSet<QPersistentModelIndex>& groups, Changes& changed);
    void updateGroupWarnings(const QSet<QPersistentModelIndex>& groups, Changes& changed);
    void removeInvalidWarnings();
    [[nodiscard]] QStringList warningReasons(const QModelIndex& index) const;
    void publishChanges(Changes& changed, bool warningsOnly = false);

    GroupSummaries m_summaryGroups;
    QHash<QPersistentModelIndex, SensorReading> m_groupReadings;
    QHash<QPersistentModelIndex, SummaryDependency> m_summaryInputs;
    QHash<QPersistentModelIndex, SensorStatistics> m_aggregateStatistics;
    QHash<QPersistentModelIndex, QSet<QPersistentModelIndex>> m_warningChildren;
    quint64 m_summaryWindow = 0;
    MemoryVolumeUnit m_memoryVolumeUnit = MemoryVolumeUnit::Megabytes;
};
}

Q_DECLARE_METATYPE(lhm::SensorId)
Q_DECLARE_METATYPE(lhm::CpuFrequencyDetails)
Q_DECLARE_METATYPE(lhm::CpuSensorLocation)
Q_DECLARE_METATYPE(lhm::ScalarRange)
Q_DECLARE_METATYPE(lhm::SensorScaleCandidate)
Q_DECLARE_METATYPE(lhm::SensorWarningState)
Q_DECLARE_METATYPE(lhm::SensorPhysicalLocation)
Q_DECLARE_METATYPE(lhm::SensorPlacement)
Q_DECLARE_METATYPE(lhm::SensorReadMethod)
