#include "models/SensorTreeModel.h"
#include "sensors/AtaVolumeSource.h"
#include "core/LocalizedText.h"

#include <QHash>
#include <QCoreApplication>
#include <QLocale>
#include <QSignalBlocker>
#include <QThread>
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <utility>

namespace lhm {
namespace {
bool isDataUnit(QStringView unit)
{
    if (unit.endsWith(u"/s") || unit.endsWith(u"ps")) {
        unit.chop(2);
    }
    if (unit.endsWith(u"bit")) {
        unit.chop(3);
    } else if (unit.endsWith(u"byte")) {
        unit.chop(4);
    } else if (unit.endsWith(u'B') || unit.endsWith(u'b')) {
        unit.chop(1);
    } else {
        return false;
    }
    if (unit.size() == 2 && unit.endsWith(u'i')) {
        unit.chop(1);
    }
    return unit.isEmpty() || (unit.size() == 1 && QStringView(u"kKMGTPEZY").contains(unit.front()));
}

QString trimFraction(QString text, const QLocale& locale)
{
    const auto zero = locale.zeroDigit();
    while (text.endsWith(zero)) {
        text.chop(zero.size());
    }
    const auto decimalPoint = locale.decimalPoint();
    if (text.endsWith(decimalPoint)) {
        text.chop(decimalPoint.size());
    }
    return text;
}

QString formatMemoryVolume(long double bytes, const QLocale& locale, MemoryVolumeUnit unit)
{
    const bool binary = unit == MemoryVolumeUnit::Mebibytes;
    const auto amount = static_cast<qulonglong>(std::round(bytes / (binary ? 1'048'576.0L : 1'000'000.0L)));
    return locale.toString(amount) + (binary ? QStringLiteral(" MiB") : QStringLiteral(" MB"));
}

QString displayValue(QString text, SensorStatus status)
{
    if (status == SensorStatus::Error) {
        return QStringLiteral("! Error");
    }
    if (text.isEmpty() || status == SensorStatus::Unavailable) {
        return QStringLiteral("—");
    }
    if (status == SensorStatus::Stale) {
        text.prepend(QStringLiteral("[~] "));
    }
    return text;
}

QString decimalStorageText(long double amount, const QLocale& locale)
{
    constexpr std::array units{u"B", u"kB", u"MB", u"GB", u"TB", u"PB", u"EB"};
    std::size_t scale = 0;
    while (std::abs(amount) >= 1000.0L && scale + 1 < units.size()) {
        amount /= 1000.0L;
        ++scale;
    }
    auto text = trimFraction(locale.toString(static_cast<double>(amount), 'f', 2), locale);
    text += QLatin1Char(' ');
    text += QStringView(units[scale]);
    return text;
}

const char* nvmeWarningReason(QStringView token)
{
    using Warning = std::pair<QStringView, const char*>;
    static constexpr Warning warnings[]{
        {u"spare", QT_TRANSLATE_NOOP("StorageSmartSource", "Available spare below threshold")},
        {u"temperature", QT_TRANSLATE_NOOP("StorageSmartSource", "Temperature outside threshold")},
        {u"degraded", QT_TRANSLATE_NOOP("StorageSmartSource", "Reliability degraded")},
        {u"readonly", QT_TRANSLATE_NOOP("StorageSmartSource", "Media is read-only")},
        {u"volatile_mem", QT_TRANSLATE_NOOP("StorageSmartSource", "Volatile memory backup failed")},
        {u"pmr_readonly", QT_TRANSLATE_NOOP("StorageSmartSource", "Persistent memory region is read-only or unreliable")},
    };
    const auto match = std::ranges::find(warnings, token, &Warning::first);
    return match == std::end(warnings) ? nullptr : match->second;
}

LocalizedText nvmeWarningLabel(const QStringList& tokens)
{
    if (tokens.isEmpty()) {
        return {"StorageSmartSource", QT_TRANSLATE_NOOP("StorageSmartSource", "None")};
    }
    QStringList reasons;
    for (const auto& token : tokens) {
        const auto* reason = nvmeWarningReason(token);
        reasons.append(reason ? QCoreApplication::translate("StorageSmartSource", reason)
            : QCoreApplication::translate("StorageSmartSource", "Unrecognized warning"));
    }
    reasons.removeDuplicates();
    return {"StorageSmartSource", QT_TRANSLATE_NOOP("StorageSmartSource", "Warning · %1"),
            reasons.join(QStringLiteral(", "))};
}

QString storageValueText(const StorageValue& reading, QStringView unit, const QLocale& locale)
{
    if (const auto* count = std::get_if<quint64>(&reading.value)) {
        if (unit == u"B" && *count >= 1000) {
            return decimalStorageText(static_cast<long double>(*count), locale);
        }
        auto text = locale.toString(*count);
        if (!unit.isEmpty()) {
            text += QLatin1Char(' ');
            if (unit == u"blocks") {
                text += QCoreApplication::translate("SensorTreeModel", "blocks");
            } else if (unit == u"min") {
                text += QCoreApplication::translate("SensorTreeModel", "min", "SMART counter in minutes");
            } else {
                text += unit;
            }
        }
        return text;
    }
    if (const auto* warnings = std::get_if<NvmeWarningTokens>(&reading.value)) {
        return nvmeWarningLabel(warnings->tokens).translated();
    }
    return std::get<LocalizedText>(reading.value).translated();
}

QString storageTimeText(const QDateTime& timestamp)
{
    return timestamp.toLocalTime().toString(QStringLiteral("dd.MM.yyyy, HH:mm:ss t"));
}

QString tooltipTitle(const QString& title, const QString& description)
{
    return QStringLiteral("<b>%1</b><br>%2").arg(title.toHtmlEscaped(), description.toHtmlEscaped());
}

QStringList measurementTooltipDetails(const SensorReading& reading, const SensorId& id)
{
    QStringList lines;
    if (reading.receivedAt.isValid()
        && (reading.udisksSmartCacheTime || (id.channel == u"SmartTemperature" && reading.value))) {
        const auto* source = reading.udisksSmartCacheTime
            ? QT_TRANSLATE_NOOP("SensorTreeModel", "Measured on the drive · %1")
            : QT_TRANSLATE_NOOP("SensorTreeModel", "From saved SMART data · %1");
        lines.append(QCoreApplication::translate("SensorTreeModel", source)
            .arg(storageTimeText(reading.receivedAt)));
    }
    if (const auto* storage = reading.storageValue()) {
        if (const auto* tokens = std::get_if<NvmeWarningTokens>(&storage->value); tokens && !tokens->tokens.isEmpty()) {
            lines.append(nvmeWarningLabel(tokens->tokens).translated());
        } else if (const auto* bytes = std::get_if<quint64>(&storage->value); bytes && reading.unit == u"B") {
            lines.append(QCoreApplication::translate("SensorTreeModel", "Exact bytes · %1")
                             .arg(QLocale().toString(*bytes) + QStringLiteral(" B")));
            if (id.source == QLatin1StringView(AtaVolumeSource::Id) && reading.receivedAt.isValid()) {
                lines.append(QCoreApplication::translate("SensorTreeModel", "Measured on the drive · %1")
                    .arg(storageTimeText(reading.receivedAt)));
            }
        }
    }
    return lines;
}

LocalizedText intrusionText(const SensorReading& reading)
{
    const auto* intrusion = reading.raw ? std::get_if<ChassisIntrusion>(&*reading.raw) : nullptr;
    if (!intrusion) {
        return {};
    }
    return {"SensorTreeModel", intrusion->active ? QT_TRANSLATE_NOOP("SensorTreeModel", "Alarm")
                                                : QT_TRANSLATE_NOOP("SensorTreeModel", "No alarm")};
}

std::optional<int> decimalPlaces(const QModelIndex& sensor)
{
    const auto value = sensor.data(SensorTreeModel::DecimalPlacesRole);
    return value.isValid() ? std::optional(value.toInt()) : std::nullopt;
}

QString formatDisplayedScalar(double value, QStringView unit, const QLocale& locale,
                              std::optional<int> precision, bool frequencyInMHz)
{
    if (frequencyInMHz && unit == u"Hz") {
        return SensorTreeModel::formatValue(value / 1'000'000.0, u"MHz", locale, precision);
    }
    return SensorTreeModel::formatValue(value, unit, locale, precision);
}

QString displayReading(const SensorReading& reading, MemoryVolumeUnit memoryUnit,
                       std::optional<int> precision = std::nullopt, bool frequencyInMHz = false)
{
    const QLocale locale;
    QString text;
    if (const auto bytes = reading.memoryBytes()) {
        text = formatMemoryVolume(static_cast<long double>(*bytes), locale, memoryUnit);
    } else if (reading.value) {
        text = reading.unit == u"B/s" ? SensorTreeModel::formatDataRate(*reading.value, memoryUnit, locale)
                                     : formatDisplayedScalar(*reading.value, reading.unit, locale, precision, frequencyInMHz);
    } else if (const auto* storage = reading.storageValue()) {
        text = storageValueText(*storage, reading.unit, locale);
    } else if (const auto* banks = reading.raw ? std::get_if<Ddr4RefreshBanks>(&*reading.raw) : nullptr) {
        text = locale.toString(banks->bank260) + QStringLiteral(" / ")
            + SensorTreeModel::formatValue(banks->bank264, reading.unit, locale);
    } else {
        text = intrusionText(reading).translated();
    }
    return displayValue(std::move(text), reading.status);
}

std::array<QString, 3> displayStatistics(const SensorStatistics* statistics,
                                         MemoryVolumeUnit memoryUnit = MemoryVolumeUnit::Megabytes,
                                         std::optional<int> precision = std::nullopt, bool frequencyInMHz = false)
{
    if (!statistics || statistics->count() == 0) {
        const auto missing = QStringLiteral("—");
        return {missing, missing, missing};
    }
    const QLocale locale;
    if (const auto memory = statistics->memoryVolumes()) {
        return {formatMemoryVolume(static_cast<long double>(memory->minimum), locale, memoryUnit),
                formatMemoryVolume(static_cast<long double>(memory->maximum), locale, memoryUnit),
                formatMemoryVolume(memory->average, locale, memoryUnit)};
    }
    if (statistics->unit() == u"B/s") {
        return {SensorTreeModel::formatDataRate(statistics->minimum(), memoryUnit, locale),
                SensorTreeModel::formatDataRate(statistics->maximum(), memoryUnit, locale),
                SensorTreeModel::formatDataRate(statistics->average(), memoryUnit, locale)};
    }
    return {formatDisplayedScalar(statistics->minimum(), statistics->unit(), locale, precision, frequencyInMHz),
            formatDisplayedScalar(statistics->maximum(), statistics->unit(), locale, precision, frequencyInMHz),
            formatDisplayedScalar(statistics->average(), statistics->unit(), locale, precision, frequencyInMHz)};
}

std::array<QVariant, 3> numericStatistics(const SensorStatistics& statistics)
{
    if (const auto memory = statistics.memoryVolumes()) {
        return {QVariant::fromValue(memory->minimum), QVariant::fromValue(memory->maximum),
                static_cast<double>(memory->average)};
    }
    if (statistics.count() == 0) {
        return {};
    }
    return {statistics.minimum(), statistics.maximum(), statistics.average()};
}

bool sameAggregateScope(const SensorTreeModel::GroupSummaryBinding& before,
                        const SensorTreeModel::GroupSummaryBinding& after)
{
    const auto& first = before.rule;
    const auto& second = after.rule;
    return first.strategy == second.strategy && first.quantity == second.quantity
        && first.unit == second.unit && first.weight == second.weight
        && first.requiredFreshInputs == second.requiredFreshInputs
        && QSet<QPersistentModelIndex>(before.contributors.cbegin(), before.contributors.cend())
            == QSet<QPersistentModelIndex>(after.contributors.cbegin(), after.contributors.cend());
}

SensorWarningLevel currentWarningLevel(const SensorReading& reading, SensorWarningLevel numeric)
{
    if (reading.status == SensorStatus::Stale) {
        return SensorWarningLevel::Unknown;
    }
    if (hasActiveSensorFlag(reading.hardwareFaults) || (reading.isFresh() && reading.inputFault)) {
        return SensorWarningLevel::SensorFault;
    }
    if (hasActiveSensorFlag(reading.hardwareAlarms)) {
        return SensorWarningLevel::HardwareAlarm;
    }
    const auto flagReadable = [](const SensorHardwareFlag& flag) { return flag.active.has_value(); };
    if (numeric == SensorWarningLevel::Unknown && reading.isFresh() && reading.thresholdComparable
        && (!reading.hardwareAlarms.isEmpty() || !reading.hardwareFaults.isEmpty())
        && std::ranges::all_of(reading.hardwareAlarms, flagReadable)
        && std::ranges::all_of(reading.hardwareFaults, flagReadable)) {
        return SensorWarningLevel::Normal;
    }
    return numeric;
}

QString describeThreshold(const SensorThreshold& threshold)
{
    if (threshold.unit == u"%") {
        return QStringLiteral("%1 · %2").arg(threshold.attribute,
            SensorTreeModel::formatValue(threshold.value, threshold.unit, QLocale{}));
    }
    return QStringLiteral("%1 · %2 %3").arg(threshold.attribute, QLocale().toString(threshold.value, 'g', 12),
                                           threshold.unit);
}

QStringList cpuTelemetryDetails(const SensorReading& reading)
{
    if (reading.status != SensorStatus::Fresh || !reading.raw) {
        return {};
    }
    const QLocale locale;
    if (const auto* cppc = std::get_if<CpuCppcCounters>(&*reading.raw)) {
        QStringList details{SensorTreeModel::tr("CPPC reference performance · %1 CPPC")
                                .arg(locale.toString(cppc->referencePerf))};
        if (cppc->nominalMHz) {
            details.append(SensorTreeModel::tr("CPPC nominal frequency · %1 MHz").arg(locale.toString(*cppc->nominalMHz)));
        }
        return details;
    }
    if (const auto* idle = std::get_if<CpuIdleCounters>(&*reading.raw)) {
        return {SensorTreeModel::tr("Accumulated idle time · %1 µs").arg(locale.toString(idle->timeUs)),
                SensorTreeModel::tr("Idle state entries · %1").arg(locale.toString(idle->usage))};
    }
    return {};
}

QString availabilityTooltip(SensorStatus status)
{
    switch (status) {
    case SensorStatus::Fresh: return {};
    case SensorStatus::Stale:
        return QCoreApplication::translate("SensorTreeModel", "This is the last successful reading. A new reading is overdue.");
    case SensorStatus::Unavailable:
        return QCoreApplication::translate("SensorTreeModel", "The channel is currently unavailable.");
    case SensorStatus::Error:
        return QCoreApplication::translate("SensorTreeModel", "The reading could not be obtained.");
    }
    return {};
}
}

QString SensorTreeModel::formatDataRate(double bytesPerSecond, MemoryVolumeUnit preference, const QLocale& locale)
{
    const auto scale = dataRateScale(bytesPerSecond, preference);
    auto text = trimFraction(locale.toString(static_cast<double>(bytesPerSecond / scale.divisor), 'f', 2), locale);
    text += u' ';
    text += scale.unit;
    return text;
}

QString SensorTreeModel::formatValue(double value, QStringView unit, const QLocale& locale,
                                    std::optional<int> decimalPlaces)
{
    if (unit == u"B/s") {
        return formatDataRate(value, MemoryVolumeUnit::Megabytes, locale);
    }
    const bool temperature = unit == u"°C" || unit == u"°F" || unit == u"K";
    const int precision = unit == u"%" ? 0 : decimalPlaces.value_or(temperature || unit == u"MHz" || unit == u"GT/s"
        ? 1 : (unit == u"RPM" || isDataUnit(unit) ? 0 : 3));
    QString text = locale.toString(value, 'f', precision);
    if (precision == 3 && !decimalPlaces) {
        text = trimFraction(std::move(text), locale);
    }
    if (!unit.isEmpty()) {
        text += QLatin1Char(' ');
        text += unit;
    }
    return text;
}

const SensorReading* SensorTreeModel::currentReading(const QModelIndex& sensor) const
{
    if (sensor.model() != this || sensor.column() != Sensor) {
        return nullptr;
    }
    const auto input = m_summaryInputs.constFind(sensor);
    if (input != m_summaryInputs.cend())
        return &input->input.reading;
    const auto group = m_groupReadings.constFind(sensor);
    return group == m_groupReadings.cend() ? nullptr : &group.value();
}

std::optional<ScalarRange> SensorTreeModel::sessionExtrema(const QModelIndex& sensor, QStringView unit) const
{
    if (sensor.model() == this && sensor.data(GroupSummaryIdRole).isValid()
        && sensor.siblingAtColumn(Current).data(DiagnosticUnitRole).toString() == unit) {
        const auto minimum = sensor.siblingAtColumn(Minimum).data(DiagnosticValueRole);
        const auto maximum = sensor.siblingAtColumn(Maximum).data(DiagnosticValueRole);
        if (minimum.isValid() && maximum.isValid())
            return ScalarRange{minimum.toDouble(), maximum.toDouble()};
    }
    if (sensor.model() != this || sensor.column() != Sensor
        || sensor.data(ReadingStatisticsRole).toInt() != static_cast<int>(ReadingStatistics::Session)
        || sensor.data(StatisticsUnitRole).toString() != unit) {
        return std::nullopt;
    }
    const auto input = m_summaryInputs.constFind(sensor);
    return input == m_summaryInputs.cend() ? std::nullopt : input->scalarSessionExtrema;
}

std::optional<double> SensorTreeModel::sessionMaximum(const QModelIndex& sensor, QStringView unit) const
{
    const auto extrema = sessionExtrema(sensor, unit);
    return extrema ? std::optional{extrema->maximum} : std::nullopt;
}

std::optional<SensorStatistics::MemoryVolumes> SensorTreeModel::sessionMemoryVolumes(
    const QModelIndex& sensor, QStringView unit) const
{
    if (sensor.model() != this || sensor.column() != Sensor
        || sensor.data(ReadingStatisticsRole).toInt() != static_cast<int>(ReadingStatistics::Session)
        || sensor.data(StatisticsUnitRole).toString() != unit) {
        return std::nullopt;
    }
    const auto input = m_summaryInputs.constFind(sensor);
    return input == m_summaryInputs.cend() ? std::nullopt : input->sessionMemoryVolumes;
}

std::optional<ScalarRange> SensorTreeModel::confirmedCoreSessionExtrema(const QModelIndex& sensor, QStringView unit) const
{
    if (sensor.model() != this || sensor.column() != Sensor
        || sensor.data(ReadingStatisticsRole).toInt() != static_cast<int>(ReadingStatistics::Session)
        || sensor.data(StatisticsUnitRole).toString() != unit) {
        return std::nullopt;
    }
    const auto input = m_summaryInputs.constFind(sensor);
    return input == m_summaryInputs.cend() ? std::nullopt : input->confirmedCoreSessionExtrema;
}

bool SensorTreeModel::supportsUserThresholds(const QModelIndex& sensor)
{
    return validUserSensorId(sensor.data(SensorIdRole).value<SensorId>())
        && !sensor.data(SensorUnitRole).toString().isEmpty();
}

std::optional<bool> SensorTreeModel::numericHistorySupport(const QModelIndex& sensor) const
{
    if (sensor.model() != this) {
        return std::nullopt;
    }
    if (sensor.data(GroupSummaryIdRole).isValid())
        return true;
    const auto statistics = sensor.data(ReadingStatisticsRole);
    const auto candidate = sensor.data(NumericHistoryRole);
    if ((candidate.isValid() && !candidate.toBool())
        || (statistics.isValid() && statistics.toInt() == static_cast<int>(ReadingStatistics::Snapshot))
        || sensor.siblingAtColumn(Current).data(SnapshotColumnEndRole).isValid()) {
        return false;
    }
    const auto input = m_summaryInputs.constFind(sensor);
    if (input != m_summaryInputs.cend()) {
        const auto& reading = input->input.reading;
        if (reading.memoryBytes() || reading.value) {
            return true;
        }
        if (const auto* storage = reading.storageValue()) {
            return std::holds_alternative<quint64>(storage->value);
        }
        if (reading.raw) {
            return false;
        }
    }
    if (candidate.toBool() || sensor.data(SensorUnitRole).isValid()) {
        return true;
    }
    return std::nullopt;
}

SensorTreeModel::SensorTreeModel(QObject* parent)
    : QStandardItemModel(0, ColumnCount, parent)
{
    connect(this, &QAbstractItemModel::modelReset, this, [this] {
        m_summaryGroups.clear();
        m_groupReadings.clear();
        m_summaryInputs.clear();
        m_aggregateStatistics.clear();
        m_warningChildren.clear();
    });
    connect(this, &QAbstractItemModel::rowsRemoved, this, &SensorTreeModel::removeInvalidWarnings);
    retranslate();
}

void SensorTreeModel::retranslate()
{
    setHorizontalHeaderLabels({QCoreApplication::translate("SensorTreeModel", "Sensor"),
                               QCoreApplication::translate("SensorTreeModel", "Current"),
                               QCoreApplication::translate("SensorTreeModel", "Minimum"),
                               QCoreApplication::translate("SensorTreeModel", "Maximum"),
                               QCoreApplication::translate("SensorTreeModel", "Average")});
    const auto refresh = [&](auto&& self, const QModelIndex& parent) -> void {
        int first = -1;
        int last = -1;
        for (int row = 0; row < rowCount(parent); ++row) {
            const auto name = index(row, Sensor, parent);
            bool changed = name.data(ComponentRole).toBool() || name.data(MonitorTitleRole).isValid()
                || name.data(ExperimentalRole).toBool();
            for (int column = Sensor; column < ColumnCount && !changed; ++column) {
                const auto cell = name.siblingAtColumn(column);
                changed = cell.data(TranslationSourceRole).isValid() || cell.data(TooltipTranslationRole).isValid()
                    || cell.data(MemoryMiBTextRole).isValid();
                if (column == Current && !changed) {
                    const auto status = static_cast<SensorStatus>(cell.data(StatusRole).toInt());
                    const auto interpretation = cell.data(InterpretationRole);
                    const bool suspicious = interpretation.toInt() == static_cast<int>(SensorInterpretation::Suspicious);
                    changed = status == SensorStatus::Error
                        || (interpretation.isValid() && (status != SensorStatus::Fresh || suspicious));
                }
            }
            if (changed) {
                first = first < 0 ? row : first;
                last = row;
            }
            if (hasChildren(name)) {
                self(self, name);
            }
        }
        if (first >= 0) {
            emit dataChanged(index(first, Sensor, parent), index(last, Average, parent),
                             {Qt::DisplayRole, Qt::ToolTipRole});
        }
    };
    refresh(refresh, QModelIndex{});
}

void SensorTreeModel::setMemoryVolumeUnit(MemoryVolumeUnit unit)
{
    if (m_memoryVolumeUnit == unit) {
        return;
    }
    m_memoryVolumeUnit = unit;
    Changes changed;
    const auto refresh = [&](auto&& self, const QModelIndex& parent) -> void {
        for (int row = 0; row < rowCount(parent); ++row) {
            const auto name = index(row, Sensor, parent);
            for (int column = Current; column <= Average; ++column) {
                if (QStandardItemModel::data(name.siblingAtColumn(column), MemoryMiBTextRole).isValid()) {
                    changed[parent][static_cast<std::size_t>(column)].append(row);
                }
            }
            if (hasChildren(name)) {
                self(self, name);
            }
        }
    };
    refresh(refresh, {});
    publishChanges(changed);
}

QVariant SensorTreeModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid()) {
        return {};
    }
    if (role == GroupSummaryIdRole && index.column() == Sensor) {
        const auto group = m_summaryGroups.constFind(index);
        const auto key = QStandardItemModel::data(index, GroupIdRole).toString();
        if (group != m_summaryGroups.cend() && !key.isEmpty() && !group->rule.quantity.isEmpty()) {
            return QVariant::fromValue(SensorId{QStringLiteral("group-summary"), key,
                                                QStringLiteral("summary"), group->rule.quantity});
        }
        return {};
    }
    if (role == ManualScaleRole && index.column() == Sensor && !m_manualSensorScales.isEmpty()) {
        auto id = QStandardItemModel::data(index, SensorIdRole).value<SensorId>();
        if (!validUserSensorId(id))
            id = data(index, GroupSummaryIdRole).value<SensorId>();
        if (const auto rule = m_manualSensorScales.constFind(id); rule != m_manualSensorScales.cend()) {
            return QVariant::fromValue(*rule);
        }
    }
    if (role == MonitorTitleRole) {
        const auto title = QStandardItemModel::data(index, role).value<LocalizedText>();
        if (title.isEmpty()) {
            return {};
        }
        const auto id = QStandardItemModel::data(index, SensorIdRole).value<SensorId>();
        return id.quantity == u"cpu-idle"
            ? data(index, Qt::DisplayRole)
            : QVariant(title.translated());
    }
    if (role == Qt::TextAlignmentRole) {
        return static_cast<int>((index.column() == Sensor ? Qt::AlignLeft : Qt::AlignRight) | Qt::AlignVCenter);
    }
    if (index.column() >= Minimum
        && (role == Qt::DisplayRole || role == Qt::EditRole || role == Qt::ToolTipRole || role == StatusRole)
        && QStandardItemModel::data(index, SnapshotColumnEndRole).isValid()) {
        return data(index.siblingAtColumn(Current), role);
    }
    if (role == TranslationSourceRole && index.column() == Current) {
        const auto translation = QStandardItemModel::data(index, role);
        if (translation.metaType() == QMetaType::fromType<QStringList>()) {
            return QVariant::fromValue(nvmeWarningLabel(translation.toStringList()));
        }
        return translation;
    }
    if (role == Qt::DisplayRole || role == Qt::EditRole) {
        const auto source = data(index, TranslationSourceRole).value<LocalizedText>();
        if (index.column() == Sensor && QStandardItemModel::data(index, SensorIdRole).value<SensorId>().quantity == u"cpu-idle") {
            const auto thread = QStandardItemModel::data(index, MonitorTitleRole).value<LocalizedText>();
            if (!thread.isEmpty()) {
                const auto state = source.isEmpty() ? QStandardItemModel::data(index, role).toString() : source.translated();
                return QStringLiteral("%1 · %2").arg(thread.translated(), state);
            }
        }
        if (!source.isEmpty()) {
            return index.column() == Current
                ? displayValue(source.translated(), static_cast<SensorStatus>(
                      QStandardItemModel::data(index, StatusRole).toInt()))
                : source.translated();
        }
        const auto value = QStandardItemModel::data(index, role);
        if (index.column() > Sensor) {
            if (m_memoryVolumeUnit == MemoryVolumeUnit::Mebibytes) {
                const auto binary = QStandardItemModel::data(index, MemoryMiBTextRole);
                if (binary.isValid()) {
                    return binary;
                }
            }
            auto text = value.toString();
            if (text.endsWith(u" h")) {
                const auto id = QStandardItemModel::data(index.siblingAtColumn(Sensor), SensorIdRole).value<SensorId>();
                if (id.source == u"storage-smart"
                    && (id.channel == u"SmartPowerOnHours" || id.channel == u"SmartPowerOnSeconds")) {
                    text.chop(1);
                    text += tr("h", "drive power-on hours");
                    return text;
                }
            }
            if (text.endsWith(u" MB")) {
                text.chop(2);
                text += QCoreApplication::translate("SensorTreeModel", "MB");
                return text;
            }
            if (text.endsWith(u" MHz")) {
                const auto name = index.siblingAtColumn(Sensor);
                if (name.data(DisplayFrequencyInMHzRole).toBool()
                    || name.data(SensorIdRole).value<SensorId>().quantity == u"memory-timings") {
                    text.chop(3);
                    text += tr("MHz");
                    return text;
                }
            }
            if (index.column() == Current && text == u"! Error"
                && QStandardItemModel::data(index, StatusRole).toInt() == static_cast<int>(SensorStatus::Error)) {
                return QCoreApplication::translate("SensorTreeModel", "! Error");
            }
        }
        return value;
    }
    if (role == Qt::ToolTipRole || role == MeasurementDiagnosticsRole) {
        const auto name = index.siblingAtColumn(Sensor);
        const auto id = QStandardItemModel::data(name, SensorIdRole).value<SensorId>();
        const bool storageCounters = id.quantity == u"storage-smart" || id.quantity == u"storage-activity";
        const bool storageTemperature = id.source == u"libsensors" && id.quantity == u"temperature"
            && (id.component.startsWith(u"nvme@") || id.component.startsWith(u"drivetemp@"));
        const auto description = QStandardItemModel::data(name, UserDescriptionRole).value<LocalizedText>();
        const bool frequencyInMHz = name.data(DisplayFrequencyInMHzRole).toBool();
        const bool laptopMeasurement = description.context == "RenoirGpuMetricsSource"
            || description.context == "RadeonPresentation" || description.context == "AsusPresentation";
        const bool explainedMeasurement = storageCounters || storageTemperature || description.context == "StoragePresentation"
            || id.quantity == u"network-activity" || description.context == "NetworkPresentation" || laptopMeasurement;
        if (role == MeasurementDiagnosticsRole) {
            if ((!explainedMeasurement && !frequencyInMHz) || id.source.isEmpty()) {
                return {};
            }
            QStringList details{QStandardItemModel::data(name, Qt::ToolTipRole).toString()};
            if (laptopMeasurement) {
                details.append(QStandardItemModel::data(name, TooltipTranslationRole).value<LocalizedText>().translated());
                details.append(QStandardItemModel::data(name, SemanticCaveatRole).value<LocalizedText>().translated());
                details.append(tr("Source · %1").arg(id.source));
                details.append(tr("Device · %1").arg(id.component));
            }
            if (const auto* reading = currentReading(name)) {
                details.append(reading->detail.translated());
                if (frequencyInMHz && reading->unit == u"Hz" && reading->value && std::isfinite(*reading->value)) {
                    const auto exact = QString::number(*reading->value, 'g', std::numeric_limits<double>::max_digits10)
                        + QStringLiteral(" Hz");
                    details.append(tr("Raw clock · %1").arg(exact));
                }
                if (const auto* value = reading->storageValue()) {
                    if (const auto* tokens = std::get_if<NvmeWarningTokens>(&value->value)) {
                        details.append(tokens->tokens);
                    }
                }
            }
            details.removeAll(QString{});
            return details.join(QLatin1Char('\n'));
        }
        const auto caveat = QStandardItemModel::data(name, SemanticCaveatRole).value<LocalizedText>();
        const auto experimental = caveat.isEmpty() && QStandardItemModel::data(name, ExperimentalRole).toBool()
            ? tr("Experimental measurement. Confirmed for this hardware configuration. Availability and accuracy may depend on firmware and data source.")
            : QString{};
        const auto qualification = caveat.isEmpty() ? experimental : caveat.translated();
        QStringList boardControllerDetails;
        const auto controller = QStandardItemModel::data(name, BoardControllerRole).toStringList();
        if (controller.size() == 2) {
            boardControllerDetails = {tr("Controller · %1").arg(controller.at(0)),
                tr("Driver · %1").arg(controller.at(1).isEmpty() ? tr("Unknown") : controller.at(1)),
                tr("Channel · %1").arg(QStandardItemModel::data(name, DiagnosticAttributeRole).toString())};
        }
        if (explainedMeasurement) {
            const auto note = description.isEmpty()
                ? QStandardItemModel::data(name, TooltipTranslationRole).value<LocalizedText>() : description;
            auto text = tooltipTitle(data(name, Qt::DisplayRole).toString(), note.translated());
            QStringList lines{qualification};
            lines.append(boardControllerDetails);
            if (laptopMeasurement) {
                lines.append(tr("A dash (—) means no current reading is available."));
            }
            const auto age = QStandardItemModel::data(name, SmartSnapshotAgeRole);
            if (age.isValid()) {
                if (age.toLongLong() >= 0) {
                    lines.append(tr("Last SMART update — %1 min ago (%2)")
                        .arg(QLocale().toString(age.toLongLong()), storageTimeText(
                            QStandardItemModel::data(name, ReceivedAtRole).toDateTime())));
                } else {
                    const auto reason = QStandardItemModel::data(name, TooltipTranslationRole).value<LocalizedText>();
                    lines.append(reason.isEmpty() ? tr("Snapshot unavailable") : reason.translated());
                }
            } else if (!id.source.isEmpty()) {
                const auto current = name.siblingAtColumn(Current);
                const auto status = static_cast<SensorStatus>(QStandardItemModel::data(current, StatusRole).toInt());
                const auto* reading = currentReading(name);
                lines.append(laptopMeasurement && status == SensorStatus::Unavailable && reading
                        && reading->availabilityReason == AvailabilityReason::Stale
                    ? tr("A new reading is overdue.") : availabilityTooltip(status));
                if (reading) {
                    lines.append(measurementTooltipDetails(*reading, id));
                    if ((reading->value || reading->raw) && reading->unit == u"h") {
                        lines.append(data(current, Qt::DisplayRole).toString());
                    }
                }
            }
            lines.removeAll(QString{});
            for (const auto& line : lines) {
                text += QStringLiteral("<br>") + line.toHtmlEscaped();
            }
            return text;
        }
        const bool board = description.context == "BoardPresentation";
        const auto detailsIndex = (board || !caveat.isEmpty()) && index.column() == Sensor
            ? name.siblingAtColumn(Current) : index;
        const auto warnings = [&]() -> QStringList {
            const auto group = m_warningChildren.constFind(name);
            if (group != m_warningChildren.cend()) {
                QStringList details;
                for (const auto& child : *group) {
                    auto childName = child.data().toString();
                    const auto parent = child.parent();
                    if (parent != group.key()) {
                        const auto id = child.data(SensorIdRole).value<SensorId>();
                        if ((id.quantity == u"cpu-idle" && !child.data(MonitorTitleRole).isValid())
                            || id.quantity == u"effective-frequency"
                            || id.quantity == u"busy-frequency") {
                            childName = QStringLiteral("%1 · %2").arg(parent.data().toString(), childName);
                        }
                    }
                    for (const auto& reason : warningReasons(child.sibling(child.row(), Current))) {
                        details.append(QStringLiteral("%1 · %2").arg(childName, reason));
                    }
                }
                details.sort();
                details.prepend(tr("Active warnings · %1").arg(QLocale().toString(static_cast<qlonglong>(group->size()))));
                return details;
            }
            return warningReasons(detailsIndex);
        };
        if (!description.isEmpty() && !board) {
            const auto current = name.siblingAtColumn(Current);
            const auto status = QStandardItemModel::data(current, StatusRole);
            auto text = tooltipTitle(data(name, Qt::DisplayRole).toString(), description.translated());
            if (id.quantity == u"memory-timings" || id.quantity == u"memory-secondary-timings") {
                const auto* reading = currentReading(name);
                if (reading && !reading->detail.isEmpty()) {
                    text += QStringLiteral("<br>") + reading->detail.translated().toHtmlEscaped();
                }
            }
            if (!qualification.isEmpty()) {
                text += QStringLiteral("<br>") + qualification.toHtmlEscaped();
            }
            if (frequencyInMHz) {
                const auto value = data(index.column() == Sensor ? current : index, Qt::DisplayRole).toString();
                if (!value.isEmpty()) {
                    text += QStringLiteral("<br>") + value.toHtmlEscaped();
                }
            }
            if (status.isValid()) {
                const auto message = availabilityTooltip(static_cast<SensorStatus>(status.toInt()));
                if (!message.isEmpty()) {
                    text += QStringLiteral("<br>") + message.toHtmlEscaped();
                }
            }
            if (description.context == "CpuPresentation") {
                if (current.data(InterpretationRole).toInt() == static_cast<int>(SensorInterpretation::Suspicious)) {
                    text += QStringLiteral("<br>") + tr("The driver reports an input fault. Treat this reading with caution.").toHtmlEscaped();
                }
                const auto reading = m_summaryInputs.constFind(QPersistentModelIndex(name));
                if (reading != m_summaryInputs.cend() && reading->input.reading.detail.context == "CpuPresentation") {
                    text += QStringLiteral("<br>") + reading->input.reading.detail.translated().toHtmlEscaped();
                }
                const auto coverage = current.data(SummaryCoverageRole).toList();
                if (coverage.size() == 2) {
                    text += QStringLiteral("<br>") + tr("Partial summary · %1 of %2 readings used.")
                        .arg(coverage[0].toLongLong()).arg(coverage[1].toLongLong()).toHtmlEscaped();
                }
            }
            if (id.source.isEmpty() || description.context == "CpuPresentation") {
                for (const auto& warning : warnings()) {
                    text += QStringLiteral("<br>") + warning.toHtmlEscaped();
                }
            }
            return text;
        }
        const auto note = QStandardItemModel::data(index, TooltipTranslationRole).value<LocalizedText>().translated();
        const auto rawInfo = QStandardItemModel::data(index, Qt::ToolTipRole).toString();
        QStringList lines = board ? QStringList{description.translated()}
            : QStringList{data(index, Qt::DisplayRole).toString(), rawInfo, note};
        lines.append(qualification);
        lines.append(boardControllerDetails);
        if (boardControllerDetails.isEmpty() && (!caveat.isEmpty() || id.source == u"amdgpu-renoir-metrics")) {
            lines.append(tr("Source · %1").arg(id.source));
            lines.append(tr("Device · %1").arg(id.component));
            lines.append(QStandardItemModel::data(name, DiagnosticAttributeRole).toString());
        }
        if (detailsIndex.column() == Current) {
            const auto dependency = m_summaryInputs.constFind(name);
            const auto* reading = dependency == m_summaryInputs.cend() ? nullptr : &dependency->input.reading;
            if (reading) {
                lines.append(reading->detail.translated());
                if (const auto& pwm = reading->pwmDetails) {
                    if (pwm->mode) {
                        switch (*pwm->mode) {
                        case 0: lines.append(tr("PWM mode · Full speed (0)")); break;
                        case 1: lines.append(tr("PWM mode · Manual (1)")); break;
                        case 2: lines.append(tr("PWM mode · Automatic (2)")); break;
                        default: lines.append(tr("PWM mode · Unknown (%1)").arg(*pwm->mode)); break;
                        }
                    }
                    if (pwm->frequencyHz) {
                        lines.append(tr("PWM frequency · %1 Hz").arg(QLocale().toString(*pwm->frequencyHz)));
                    }
                }
            }
            const auto frequency = QStandardItemModel::data(detailsIndex, FrequencyDetailsRole);
            if (frequency.isValid()) {
                const auto details = frequency.value<CpuFrequencyDetails>();
                if (details.driver == u"intel_pstate") {
                    lines.append(tr("intel_pstate (active) · policy frequency. The driver reports a P-state average when the kernel uses its reading."));
                } else if (!details.driver.isEmpty()) {
                    lines.append(tr("%1 · CPUFreq policy value, usually the last requested frequency.").arg(details.driver));
                }
                if (details.intelHwpEnabled.value_or(false)) {
                    lines.append(tr("Hardware-managed P-states (HWP) enabled."));
                }
                if (const auto& affected = details.affectedCpus) {
                    QStringList cpus;
                    for (const int cpu : *affected) {
                        cpus.append(QString::number(cpu));
                    }
                    lines.append(cpus.isEmpty()
                        ? QCoreApplication::translate("SensorTreeModel", "No online CPUs in this policy.")
                        : QCoreApplication::translate("SensorTreeModel", "Online CPUs · %1").arg(cpus.join(QStringLiteral(", "))));
                }
                const auto appendLimit = [&](const char* label, std::optional<quint64> limit) {
                    if (limit) {
                        lines.append(QCoreApplication::translate("SensorTreeModel", label)
                            .arg(formatValue(static_cast<double>(*limit) / 1000.0, u"MHz", QLocale{})));
                    }
                };
                appendLimit(QT_TRANSLATE_NOOP("SensorTreeModel", "Policy minimum · %1"), details.scalingMinKHz);
                appendLimit(QT_TRANSLATE_NOOP("SensorTreeModel", "Policy maximum · %1"), details.scalingMaxKHz);
                appendLimit(QT_TRANSLATE_NOOP("SensorTreeModel", "Driver minimum · %1"), details.driverMinKHz);
                appendLimit(QT_TRANSLATE_NOOP("SensorTreeModel", "Driver maximum · %1"), details.driverMaxKHz);
                appendLimit(QT_TRANSLATE_NOOP("SensorTreeModel", "Userspace request · %1"), details.requestedKHz);
                appendLimit(QT_TRANSLATE_NOOP("SensorTreeModel", "Hardware current frequency · %1"), details.hardwareCurrentKHz);
                appendLimit(QT_TRANSLATE_NOOP("SensorTreeModel", "Hardware average frequency · %1"), details.hardwareAverageKHz);
            }
            const auto interpretation = QStandardItemModel::data(detailsIndex, InterpretationRole);
            const auto status = QStandardItemModel::data(detailsIndex, StatusRole);
            if (interpretation.isValid() || (status.isValid() && QStandardItemModel::data(index, ComponentRole).toBool())) {
                if (!reading || reading->detail.isEmpty()) {
                    lines.append(availabilityTooltip(static_cast<SensorStatus>(status.toInt())));
                }
                if (interpretation.toInt() == static_cast<int>(SensorInterpretation::Suspicious)) {
                    lines.append(QCoreApplication::translate("SensorTreeModel",
                        "The driver reports an input fault. Treat this reading with caution."));
                }
            }
            const auto coverage = QStandardItemModel::data(detailsIndex, SummaryCoverageRole).toList();
            if (coverage.size() == 2) {
                const QLocale locale;
                lines.append(QCoreApplication::translate("SensorTreeModel", "Partial summary · %1 of %2 readings used.")
                    .arg(locale.toString(coverage[0].toLongLong()), locale.toString(coverage[1].toLongLong())));
            }
            lines.append(warnings());
            if (!m_warningChildren.contains(name)) {
                if (reading) {
                    // On-demand diagnostics follow the latest snapshot without repainting an unchanged value.
                    lines.append(cpuTelemetryDetails(*reading));
                }
                if (reading && reading->thresholds && index.column() == Current) {
                    const auto& thresholds = *reading->thresholds;
                    lines.append(tr("Hardware limits · %1").arg(thresholds.source));
                    const auto append = [&](const std::optional<SensorThreshold>& bound, const QString& label) {
                        if (bound) {
                            auto detail = QStringLiteral("%1 · %2 (%3)").arg(label, describeThreshold(*bound),
                                tr("Source unit · %1").arg(bound->originalUnit));
                            if (!bound->confirmed || !bound->applicable) {
                                detail += QStringLiteral(" · ") + tr("Diagnostic only");
                            }
                            lines.append(detail);
                        }
                    };
                    append(thresholds.lower, tr("Lower limit"));
                    append(thresholds.upper, tr("Upper limit"));
                    append(thresholds.criticalLower, tr("Critical lower limit"));
                    append(thresholds.criticalUpper, tr("Critical upper limit"));
                }
            }
        } else if (index.column() == Minimum || index.column() == Maximum) {
            lines.append(warningReasons(index));
        }
        lines.removeAll(QString{});
        lines.removeDuplicates();
        if (board) {
            auto text = QStringLiteral("<b>%1</b>").arg(data(name, Qt::DisplayRole).toString().toHtmlEscaped());
            for (const auto& line : lines) {
                text += QStringLiteral("<br>") + line.toHtmlEscaped();
            }
            return text;
        }
        return lines.join(QLatin1Char('\n'));
    }
    return QStandardItemModel::data(index, role);
}

QStringList SensorTreeModel::warningReasons(const QModelIndex& index) const
{
    if (!index.isValid()) {
        return {};
    }
    QStringList reasons;
    const auto warning = QStandardItemModel::data(index, WarningLimitRole).value<SensorWarningState>();
    if (warning.limit) {
        const auto critical = warning.level == SensorWarningLevel::Critical;
        const auto reason = index.column() == Current
            ? (critical ? tr("Critical limit reached · %1") : tr("Warning limit reached · %1"))
            : (critical ? tr("Historical critical limit reached · %1") : tr("Historical warning limit reached · %1"));
        reasons.append(reason.arg(describeThreshold(*warning.limit)));
    }
    const auto custom = QStandardItemModel::data(index, UserWarningLimitRole).value<SensorWarningState>();
    if (custom.limit) {
        const auto critical = custom.level == SensorWarningLevel::Critical;
        const auto reason = index.column() == Current
            ? (critical ? tr("User critical limit reached · %1") : tr("User warning limit reached · %1"))
            : (critical ? tr("Historical user critical limit reached · %1") : tr("Historical user warning limit reached · %1"));
        const auto& limit = *custom.limit;
        const auto text = limit.unit == u"%" ? formatValue(limit.value, limit.unit, QLocale{})
            : QStringLiteral("%1 %2").arg(QLocale().toString(limit.value, 'g', QLocale::FloatingPointShortest), limit.unit);
        reasons.append(reason.arg(text));
    }
    if (index.column() == Current) {
        const auto dependency = m_summaryInputs.constFind(index.siblingAtColumn(Sensor));
        if (dependency != m_summaryInputs.cend() && dependency->input.reading.status != SensorStatus::Stale) {
            const auto& reading = dependency->input.reading;
            for (const auto& flag : reading.hardwareAlarms) {
                if (flag.active.value_or(false)) {
                    reasons.append(tr("Hardware alarm · %1").arg(flag.attribute));
                }
            }
            for (const auto& flag : reading.hardwareFaults) {
                if (flag.active.value_or(false)) {
                    reasons.append(tr("Sensor fault · %1").arg(flag.attribute));
                }
            }
            if (reading.isFresh() && reading.inputFault && !hasActiveSensorFlag(reading.hardwareFaults)) {
                reasons.append(tr("Sensor fault · %1").arg(dependency->input.id.channel));
            }
        }
    }
    return reasons;
}

void SensorTreeModel::relocateSensorRow(QStandardItem& item, QStandardItem& destination, int position)
{
    Q_ASSERT(QThread::currentThread() == thread());
    // takeRow invalidates the old index. Preserve the reading and its
    // accumulated state so only actual measurements can advance the series.
    std::optional<SummaryDependency> dependency;
    if (const auto input = m_summaryInputs.find(item.index()); input != m_summaryInputs.end()) {
        dependency.emplace(std::move(input.value()));
        m_summaryInputs.erase(input);
    }
    auto* origin = item.parent();
    destination.insertRow(position, origin->takeRow(item.row()));
    const QPersistentModelIndex index(item.index());
    if (dependency) {
        m_summaryInputs.insert(index, std::move(*dependency));
    }
    const auto current = index.sibling(index.row(), Current);
    if (current.data(WarningLevelRole).toInt() > static_cast<int>(SensorWarningLevel::Normal)) {
        QSet<QPersistentModelIndex> groups;
        for (auto parent = index.parent(); parent.isValid(); parent = parent.parent()) {
            groups.insert(parent);
            m_warningChildren[parent].insert(index);
        }
        Changes changed;
        {
            const QSignalBlocker blocker(this);
            updateGroupWarnings(groups, changed);
        }
        publishChanges(changed, true);
    }
    if (index.isValid()) {
        emit dataChanged(index, index.sibling(index.row(), Average));
    }
}

void SensorTreeModel::setGroupSummaries(GroupSummaries groups)
{
    Q_ASSERT(QThread::currentThread() == thread());
    groups.removeIf([](auto group) {
        return !group.key().isValid() || group->rule.strategy == GroupSummaryStrategy::None;
    });
    m_summaryInputs.removeIf([](auto input) { return !input.key().isValid(); });
    if (m_summaryGroups == groups) {
        return;
    }
    // Presentation-only changes preserve the history of the same measurement.
    m_aggregateStatistics.removeIf([&](auto history) {
        const auto next = groups.constFind(history.key());
        return next == groups.cend() || !sameAggregateScope(m_summaryGroups.value(history.key()), next.value());
    });
    m_groupReadings.removeIf([&](auto reading) { return !groups.contains(reading.key()); });
    QSet<QPersistentModelIndex> dirtyGroups(m_summaryGroups.keyBegin(), m_summaryGroups.keyEnd());
    for (auto& dependency : m_summaryInputs) {
        dependency.groups.clear();
    }
    m_summaryGroups = std::move(groups);
    for (auto group = m_summaryGroups.cbegin(); group != m_summaryGroups.cend(); ++group) {
        dirtyGroups.insert(group.key());
        for (const auto& sensor : group->contributors) {
            auto dependency = m_summaryInputs.find(sensor);
            if (dependency == m_summaryInputs.end()) {
                const auto id = sensor.data(SensorIdRole);
                if (!id.isValid()) {
                    continue;
                }
                dependency = m_summaryInputs.insert(sensor, {{id.value<SensorId>()}, {}});
            }
            dependency->groups.append(group.key());
        }
    }
    applyUpdates({}, {}, dirtyGroups);
    for (const auto& group : dirtyGroups) {
        if (group.isValid())
            emit dataChanged(group, group, {GroupSummaryIdRole});
    }
}

void SensorTreeModel::updateGroupSummary(const QPersistentModelIndex& group, quint64 statisticsWindow,
                                         ChangedColumns& changed)
{
    auto* cell = itemFromIndex(group.sibling(group.row(), Current));
    if (!cell) {
        return;
    }

    QString text;
    QVariant status;
    QVariant description;
    QVariant coverage;
    QVariant interpretation;
    std::array<QString, 3> statisticsText;
    std::array<QVariant, 3> statisticsValues;
    QVariant value;
    QVariant unit;
    if (const auto binding = m_summaryGroups.constFind(group); binding != m_summaryGroups.cend()) {
        QList<GroupSummaryInput> inputs;
        inputs.reserve(binding->contributors.size());
        QPersistentModelIndex primary;
        for (const auto& sensor : binding->contributors) {
            if (const auto input = m_summaryInputs.constFind(sensor); input != m_summaryInputs.cend()) {
                inputs.append(input->input);
                if (input->input.id == binding->rule.primary && input->input.id.quantity == binding->rule.quantity) {
                    primary = sensor;
                }
            }
        }
        const auto summary = summarizeGroup(binding->rule, inputs);
        SensorReading reading{summary.value, binding->rule.unit, {}, summary.status, summary.inputFault};
        if (reading.isFresh()) {
            for (const auto& input : inputs) {
                const bool contributes = binding->rule.primary ? input.id == *binding->rule.primary
                    : summary.statisticsWindow != 0 && input.window == summary.statisticsWindow;
                if (contributes && input.reading.sampledAt > reading.sampledAt && input.reading.isFresh()
                    && input.reading.unit == reading.unit && input.id.quantity == binding->rule.quantity) {
                    reading.sampledAt = input.reading.sampledAt;
                    reading.receivedAt = input.reading.receivedAt;
                }
            }
        }
        m_groupReadings.insert(group, std::move(reading));
        const auto precision = primary.isValid() ? decimalPlaces(primary) : decimalPlaces(group);
        text = displayValue(summary.value ? formatValue(*summary.value, binding->rule.unit, QLocale{},
                                                        precision) : QString{},
                            summary.status);
        status = static_cast<int>(summary.status);
        value = summary.value ? QVariant(*summary.value) : QVariant{};
        unit = binding->rule.unit;
        description = QVariant::fromValue(binding->rule.description);
        if (summary.inputFault) {
            interpretation = static_cast<int>(SensorInterpretation::Suspicious);
        }
        if (summary.partial()) {
            text.prepend(QStringLiteral("* "));
            coverage = QVariantList{static_cast<qlonglong>(summary.used), static_cast<qlonglong>(summary.expected)};
        }
        if (binding->rule.strategy == GroupSummaryStrategy::PrimarySensor) {
            // Leaf statistics have already been applied for this batch.
            statisticsText = displayStatistics(nullptr);
            if (primary.isValid()) {
                const auto unit = primary.data(StatisticsUnitRole);
                if (unit.isValid() && unit.toString() == binding->rule.unit) {
                    for (int column = Minimum; column <= Average; ++column) {
                        const auto offset = static_cast<std::size_t>(column - Minimum);
                        const auto source = primary.sibling(primary.row(), column);
                        statisticsText[offset] = source.data().toString();
                        statisticsValues[offset] = source.data(DiagnosticValueRole);
                    }
                }
            }
        } else {
            // A rebind, expiry, or statistics-only update cannot republish a sample.
            if (statisticsWindow != 0 && summary.statisticsWindow == statisticsWindow) {
                m_aggregateStatistics[group].add(*summary.value, binding->rule.unit, inputs.first().reading.receivedAt);
            }
            const auto history = m_aggregateStatistics.constFind(group);
            statisticsText = displayStatistics(history != m_aggregateStatistics.cend() ? &history.value() : nullptr,
                                               MemoryVolumeUnit::Megabytes, precision);
            if (history != m_aggregateStatistics.cend()) {
                statisticsValues = numericStatistics(*history);
            }
        }
    }
    if (cell->text() != text || cell->data(StatusRole) != status || cell->data(TooltipTranslationRole) != description
        || cell->data(SummaryCoverageRole) != coverage || cell->data(InterpretationRole) != interpretation) {
        cell->setText(text);
        cell->setData(status, StatusRole);
        cell->setData(description, TooltipTranslationRole);
        cell->setData(coverage, SummaryCoverageRole);
        cell->setData(interpretation, InterpretationRole);
        changed[Current].append(group.row());
    }
    cell->setData(value, DiagnosticValueRole);
    cell->setData(unit, DiagnosticUnitRole);
    updateStatisticsText(group, statisticsText, changed, {}, statisticsValues);
}

void SensorTreeModel::updateStatisticsText(const QPersistentModelIndex& row, const std::array<QString, 3>& text,
                                          ChangedColumns& changed, const std::array<QString, 3>& mebibytes,
                                          const std::array<QVariant, 3>& values)
{
    for (int column = Minimum; column <= Average; ++column) {
        auto* cell = itemFromIndex(row.sibling(row.row(), column));
        const auto offset = static_cast<std::size_t>(column - Minimum);
        const auto& value = text[offset];
        const auto binary = mebibytes[offset].isNull() ? QVariant{} : QVariant(mebibytes[offset]);
        if (cell) {
            cell->setData(values[offset], DiagnosticValueRole);
        }
        if (cell && (cell->text() != value || cell->data(MemoryMiBTextRole) != binary)) {
            cell->setText(value);
            cell->setData(binary, MemoryMiBTextRole);
            changed[static_cast<std::size_t>(column)].append(row.row());
        }
    }
}

bool SensorTreeModel::updateWarningCell(const QModelIndex& index, SensorWarningLevel level,
                                        const SensorWarningState& numeric, Changes& changed, const SensorWarningState& user)
{
    auto* cell = itemFromIndex(index);
    const QVariant indicator = level == SensorWarningLevel::Unknown ? QVariant{} : QVariant(static_cast<int>(level));
    const QVariant limit = numeric.level != SensorWarningLevel::Unknown ? QVariant::fromValue(numeric) : QVariant{};
    const QVariant custom = user.level != SensorWarningLevel::Unknown ? QVariant::fromValue(user) : QVariant{};
    if (!cell || (cell->data(WarningLevelRole) == indicator && cell->data(WarningLimitRole) == limit
        && cell->data(UserWarningLimitRole) == custom)) {
        return false;
    }
    cell->setData(indicator, WarningLevelRole);
    cell->setData(limit, WarningLimitRole);
    cell->setData(custom, UserWarningLimitRole);
    changed[index.parent()][static_cast<std::size_t>(index.column())].append(index.row());
    return true;
}

void SensorTreeModel::updateCurrentWarnings(const QPersistentModelIndex& sensor, SensorWarningLevel level,
                                            const SensorWarningState& hardware, const SensorWarningState& user,
                                            bool diagnosticsChanged, QSet<QPersistentModelIndex>& groups, Changes& changed)
{
    const auto index = sensor.sibling(sensor.row(), Current);
    const bool wasActive = index.data(WarningLevelRole).toInt() > static_cast<int>(SensorWarningLevel::Normal);
    level = std::max(level, user.level);
    const bool active = level > SensorWarningLevel::Normal;
    const bool warningChanged = updateWarningCell(index, level, hardware, changed, user);
    if (!(active || wasActive) || !(warningChanged || diagnosticsChanged)) {
        return;
    }
    for (auto parent = index.parent(); parent.isValid(); parent = parent.parent()) {
        const QPersistentModelIndex group(parent);
        if (active) {
            m_warningChildren[group].insert(sensor);
        } else if (const auto entry = m_warningChildren.find(group); entry != m_warningChildren.end()) {
            entry->remove(sensor);
            if (entry->isEmpty()) {
                m_warningChildren.erase(entry);
            }
        }
        groups.insert(group);
    }
}

void SensorTreeModel::updateGroupWarnings(const QSet<QPersistentModelIndex>& groups, Changes& changed)
{
    for (const auto& group : groups) {
        if (!group.isValid()) {
            continue;
        }
        auto level = SensorWarningLevel::Unknown;
        if (const auto active = m_warningChildren.constFind(group); active != m_warningChildren.cend()) {
            for (const auto& child : *active) {
                const auto cell = child.sibling(child.row(), Current);
                level = std::max(level, static_cast<SensorWarningLevel>(cell.data(WarningLevelRole).toInt()));
            }
        }
        if (!updateWarningCell(group.sibling(group.row(), Current), level, {}, changed)) {
            // A contributing channel or its cause can change at the same level.
            changed[group.parent()][Current].append(group.row());
        }
    }
}

void SensorTreeModel::removeInvalidWarnings()
{
    QSet<QPersistentModelIndex> affected;
    m_warningChildren.removeIf([&](auto group) {
        if (!group.key().isValid()) {
            return true;
        }
        if (group->removeIf([](const auto& child) { return !child.isValid(); }) > 0) {
            affected.insert(group.key());
        }
        return group->isEmpty();
    });
    if (!affected.isEmpty()) {
        Changes changed;
        {
            const QSignalBlocker blocker(this);
            updateGroupWarnings(affected, changed);
        }
        publishChanges(changed, true);
    }
}

void SensorTreeModel::applyReadings(const QList<ReadingUpdate>& updates, const QList<StatisticsUpdate>& statistics,
                                    const QDateTime& smartPollTime)
{
    applyUpdates(updates, statistics, {}, smartPollTime);
}

void SensorTreeModel::resetStatistics(const QList<StatisticsUpdate>& statistics)
{
    QSet<QPersistentModelIndex> dirtyGroups(m_aggregateStatistics.keyBegin(), m_aggregateStatistics.keyEnd());
    m_aggregateStatistics.clear();
    Changes changedScales;
    for (auto it = m_summaryInputs.begin(); it != m_summaryInputs.end(); ++it) {
        if (it->observedScaleRange) {
            const auto policy = it.key().data(FallbackScaleRole).value<SensorScaleCandidate>();
            const auto& [minimum, maximum] = *it->observedScaleRange;
            if (policy.unit == it->observedScaleUnit
                && ((policy.origin == SensorScaleOrigin::CaseFan && maximum > policy.maximum)
                    || (policy.origin == SensorScaleOrigin::Temperature && minimum < 0))) {
                changedScales[it.key().parent()][Sensor].append(it.key().row());
            }
        }
        it->observedScaleRange.reset();
    }
    applyUpdates({}, statistics, std::move(dirtyGroups));
    publishChanges(changedScales);
}

void SensorTreeModel::applyUserThresholds(const QList<UserThresholdUpdate>& updates)
{
    Q_ASSERT(QThread::currentThread() == thread());
    Changes changed;
    {
        const QSignalBlocker blocker(this);
        QSet<QPersistentModelIndex> groups;
        for (const auto& update : updates) {
            if (update.sensor.model() != this) {
                continue;
            }
            const auto current = update.sensor.sibling(update.sensor.row(), Current);
            const auto hardware = current.data(WarningLimitRole).value<SensorWarningState>();
            auto level = hardware.level;
            SensorWarningState user;
            if (const auto dependency = m_summaryInputs.constFind(update.sensor); dependency != m_summaryInputs.cend()) {
                const auto& reading = dependency->input.reading;
                level = currentWarningLevel(reading, hardware.level);
                if (update.rule) {
                    user = compareUserReading(*update.rule, reading);
                }
            } else {
                const auto previous = static_cast<SensorWarningLevel>(current.data(WarningLevelRole).toInt());
                if (previous >= SensorWarningLevel::HardwareAlarm) {
                    level = previous;
                }
            }
            updateCurrentWarnings(update.sensor, level, hardware, user, false, groups, changed);
            for (int column = Minimum; column <= Maximum; ++column) {
                const auto index = current.siblingAtColumn(column);
                const auto numeric = index.data(WarningLimitRole).value<SensorWarningState>();
                const auto& custom = update.extrema[static_cast<std::size_t>(column - Minimum)];
                updateWarningCell(index, std::max(numeric.level, custom.level), numeric, changed, custom);
            }
        }
        updateGroupWarnings(groups, changed);
    }
    publishChanges(changed, true);
}

void SensorTreeModel::applyUpdates(const QList<ReadingUpdate>& updates, const QList<StatisticsUpdate>& statistics,
                                   QSet<QPersistentModelIndex> dirtyGroups, const QDateTime& smartPollTime)
{
    Q_ASSERT(QThread::currentThread() == thread());
    Changes changed;
    QList<QPersistentModelIndex> changedSnapshots;
    {
        const QSignalBlocker blocker(this);
        const auto window = ++m_summaryWindow;
        QSet<QPersistentModelIndex> skippedGroups;
        QSet<QPersistentModelIndex> warningGroups;
        struct SmartSnapshot {
            QDateTime timestamp;
            LocalizedText reason;
        };
        QHash<QModelIndex, SmartSnapshot> snapshots;
        for (const auto& update : updates) {
            if (update.sensor.model() != this) {
                continue;
            }
            const auto index = update.sensor.sibling(update.sensor.row(), Current);
            auto* cell = itemFromIndex(index);
            if (!cell) {
                continue;
            }
            if (smartPollTime.isValid()) {
                const auto group = index.parent();
                if (group.data(SmartSnapshotAgeRole).isValid()) {
                    auto& snapshot = snapshots[group];
                    const auto cacheTime = update.reading.udisksSmartCacheTime.value_or(update.reading.receivedAt);
                    if (cacheTime.isValid()) {
                        snapshot.timestamp = cacheTime;
                    } else if (!update.reading.udisksSmartCacheTime && snapshot.reason.isEmpty()
                               && !update.reading.detail.isEmpty()) {
                        snapshot.reason = update.reading.detail;
                        if (snapshot.reason.source == "UDisks2 unavailable") {
                            snapshot.reason = {"SensorTreeModel", QT_TRANSLATE_NOOP("SensorTreeModel",
                                "Saved SMART data is unavailable.")};
                        }
                    }
                }
            }
            auto dependency = m_summaryInputs.find(update.sensor);
            const bool firstReading = dependency == m_summaryInputs.end();
            if (dependency == m_summaryInputs.end()) {
                const auto id = update.sensor.data(SensorIdRole);
                if (id.isValid()) {
                    dependency = m_summaryInputs.insert(update.sensor, {{id.value<SensorId>()}, {}});
                }
            }
            bool diagnosticsChanged = false;
            if (dependency != m_summaryInputs.end()) {
                const auto& previous = dependency->input.reading;
                diagnosticsChanged = previous.thresholds != update.reading.thresholds
                    || previous.hardwareAlarms != update.reading.hardwareAlarms
                    || previous.hardwareFaults != update.reading.hardwareFaults
                    || previous.inputFault != update.reading.inputFault
                    || previous.detail != update.reading.detail
                    || previous.udisksSmartCacheTime != update.reading.udisksSmartCacheTime
                    || (update.reading.udisksSmartCacheTime && previous.receivedAt != update.reading.receivedAt)
                    || previous.pwmDetails != update.reading.pwmDetails
                    || previous.coreFrequencyRange != update.reading.coreFrequencyRange;
                const auto& reading = update.reading;
                if (auto* sensor = itemFromIndex(update.sensor); sensor && previous.hardwareScale != reading.hardwareScale) {
                    sensor->setData(
                        reading.hardwareScale ? QVariant::fromValue(*reading.hardwareScale) : QVariant{}, HardwareScaleRole);
                    changed[update.sensor.parent()][Sensor].append(update.sensor.row());
                }
                if (reading.isFresh() && (!update.sensor.data(SensorUnitRole).isValid()
                    || reading.unit == update.sensor.data(SensorUnitRole).toString())) {
                    // A faulty tachometer sample cannot widen this session's scale.
                    if (const auto value = sensorScaleValue(reading);
                        value && (!reading.inputFault || reading.unit != u"RPM")) {
                        auto& range = dependency->observedScaleRange;
                        const bool newUnit = !range || dependency->observedScaleUnit != reading.unit;
                        if ((reading.unit == u"°C" && *value < 0 && (newUnit || range->first >= 0))
                            || (reading.unit == u"RPM" && (newUnit || *value > range->second))) {
                            const auto policy = update.sensor.data(FallbackScaleRole).value<SensorScaleCandidate>();
                            if (policy.origin == SensorScaleOrigin::Temperature
                                || (policy.origin == SensorScaleOrigin::CaseFan && *value > policy.maximum)) {
                                changed[update.sensor.parent()][Sensor].append(update.sensor.row());
                            }
                        }
                        if (newUnit) {
                            range.emplace(*value, *value);
                            dependency->observedScaleUnit = reading.unit;
                        } else {
                            range->first = std::min(range->first, *value);
                            range->second = std::max(range->second, *value);
                        }
                    }
                }
                dependency->input.reading = update.reading;
                if (!update.expiresExistingReading || dependency->input.window == 0) {
                    dependency->input.window = window;
                }
                for (const auto& group : dependency->groups) {
                    dirtyGroups.insert(group);
                    if (update.statisticsPolicy == StatisticsPolicy::NewContributor) {
                        m_aggregateStatistics.remove(group);
                    }
                    if (update.statisticsPolicy != StatisticsPolicy::Accumulate || update.expiresExistingReading) {
                        skippedGroups.insert(group);
                    }
                }
            }
            const auto text = displayReading(update.reading, MemoryVolumeUnit::Megabytes, decimalPlaces(update.sensor),
                                             update.sensor.data(DisplayFrequencyInMHzRole).toBool());
            const bool networkRate = update.reading.unit == u"B/s"
                && update.sensor.data(SensorIdRole).value<SensorId>().source == u"network-activity";
            const QVariant binary = (update.reading.memoryBytes() || networkRate)
                && (update.reading.status == SensorStatus::Fresh || update.reading.status == SensorStatus::Stale)
                ? QVariant(displayReading(update.reading, MemoryVolumeUnit::Mebibytes)) : QVariant{};
            if (update.fillSnapshotColumns) {
                const bool fresh = update.reading.status == SensorStatus::Fresh;
                const auto value = fresh ? text : QString{};
                const auto average = update.reading.unit == u"T" ? QString{} : value;
                const auto binaryValue = fresh ? binary.toString() : QString{};
                updateStatisticsText(update.sensor, {value, value, average}, changed[index.parent()],
                                     {binaryValue, binaryValue, binaryValue});
            }
            const QVariant status = static_cast<int>(update.reading.status);
            const auto interpretation = update.reading.inputFault
                ? QVariant(static_cast<int>(SensorInterpretation::Suspicious)) : update.sensor.data(InterpretationRole);
            const auto frequency = update.reading.frequencyDetails
                ? QVariant::fromValue(*update.reading.frequencyDetails) : QVariant{};
            QVariant translation;
            const auto intrusion = intrusionText(update.reading);
            if (!intrusion.isEmpty()) {
                translation = QVariant::fromValue(intrusion);
            }
            if (const auto* storage = update.reading.storageValue()) {
                if (const auto* localized = std::get_if<LocalizedText>(&storage->value)) {
                    translation = QVariant::fromValue(*localized);
                } else if (const auto* warnings = std::get_if<NvmeWarningTokens>(&storage->value)) {
                    // Store untranslated tokens so language changes also update cached warnings.
                    translation = warnings->tokens;
                }
            }
            SensorWarningState numeric;
            if (update.reading.thresholds && update.reading.value && comparableThresholdReading(update.reading)) {
                numeric = compareSensorThresholds(*update.reading.thresholds, *update.reading.value, update.reading.unit);
            }
            const auto level = currentWarningLevel(update.reading, numeric.level);
            const auto user = update.userWarnings ? (*update.userWarnings)[0] : SensorWarningState{};
            updateCurrentWarnings(update.sensor, level, numeric, user, firstReading || diagnosticsChanged, warningGroups, changed);
            if (update.extremaWarnings || update.userWarnings) {
                for (int column = Minimum; column <= Maximum; ++column) {
                    const auto extremum = index.siblingAtColumn(column);
                    const auto hardware = update.extremaWarnings
                        ? (*update.extremaWarnings)[static_cast<std::size_t>(column - Minimum)]
                        : extremum.data(WarningLimitRole).value<SensorWarningState>();
                    const auto custom = update.userWarnings
                        ? (*update.userWarnings)[static_cast<std::size_t>(column - Current)]
                        : extremum.data(UserWarningLimitRole).value<SensorWarningState>();
                    updateWarningCell(extremum, std::max(hardware.level, custom.level), hardware, changed, custom);
                }
            }
            if (cell->data(ReceivedAtRole).toDateTime() != update.reading.receivedAt) {
                // Keep freshness metadata current without repainting an unchanged cell.
                cell->setData(update.reading.receivedAt, ReceivedAtRole);
            }
            if (cell->text() != text || cell->data(MemoryMiBTextRole) != binary
                || cell->data(StatusRole) != status || cell->data(InterpretationRole) != interpretation
                || cell->data(FrequencyDetailsRole) != frequency || cell->data(TranslationSourceRole) != translation
                || diagnosticsChanged) {
                cell->setText(text);
                cell->setData(binary, MemoryMiBTextRole);
                cell->setData(status, StatusRole);
                cell->setData(interpretation, InterpretationRole);
                cell->setData(frequency, FrequencyDetailsRole);
                cell->setData(translation, TranslationSourceRole);
                auto& columns = changed[index.parent()];
                columns[Current].append(index.row());
                const auto snapshotEnd = cell->data(SnapshotColumnEndRole).toInt();
                for (int column = Minimum; column <= snapshotEnd; ++column) {
                    columns[static_cast<std::size_t>(column)].append(index.row());
                }
            }
        }
        for (const auto& update : statistics) {
            if (update.sensor.model() != this) {
                continue;
            }
            auto* sensor = itemFromIndex(update.sensor);
            if (sensor) {
                sensor->setData(update.statistics.count() != 0 ? QVariant(update.statistics.unit()) : QVariant{},
                                StatisticsUnitRole);
            }
            const auto memoryVolumes = update.statistics.memoryVolumes();
            if (const auto dependency = m_summaryInputs.find(update.sensor); dependency != m_summaryInputs.end()) {
                dependency->sessionMemoryVolumes = memoryVolumes;
                dependency->scalarSessionExtrema = update.statistics.count() != 0 && !memoryVolumes
                    ? std::optional{ScalarRange{update.statistics.minimum(), update.statistics.maximum()}} : std::nullopt;
                const auto& confirmed = update.confirmedCoreStatistics;
                dependency->confirmedCoreSessionExtrema = confirmed && confirmed->count() != 0
                    && confirmed->unit() == update.statistics.unit()
                    ? std::optional{ScalarRange{confirmed->minimum(), confirmed->maximum()}} : std::nullopt;
                for (const auto& group : dependency->groups) {
                    dirtyGroups.insert(group);
                }
            }
            const bool networkRate = update.statistics.unit() == u"B/s"
                && update.sensor.data(SensorIdRole).value<SensorId>().source == u"network-activity";
            const auto binary = memoryVolumes || networkRate
                ? displayStatistics(&update.statistics, MemoryVolumeUnit::Mebibytes) : std::array<QString, 3>{};
            const auto text = displayStatistics(&update.statistics, MemoryVolumeUnit::Megabytes, decimalPlaces(update.sensor),
                                                update.sensor.data(DisplayFrequencyInMHzRole).toBool());
            updateStatisticsText(update.sensor, text, changed[update.sensor.parent()], binary,
                                 numericStatistics(update.statistics));
            if (update.statistics.count() == 0) {
                updateWarningCell(update.sensor.sibling(update.sensor.row(), Minimum), SensorWarningLevel::Unknown, {}, changed);
                updateWarningCell(update.sensor.sibling(update.sensor.row(), Maximum), SensorWarningLevel::Unknown, {}, changed);
            }
        }
        for (const auto& group : dirtyGroups) {
            if (group.isValid()) {
                updateGroupSummary(group, skippedGroups.contains(group) ? 0 : window, changed[group.parent()]);
            }
        }
        updateGroupWarnings(warningGroups, changed);
        for (auto it = snapshots.cbegin(); it != snapshots.cend(); ++it) {
            const auto group = it.key();
            auto* item = itemFromIndex(group);
            const auto timestamp = it->timestamp.isValid() && it->timestamp <= smartPollTime ? it->timestamp : QDateTime{};
            const auto reason = timestamp.isValid() || it->reason.isEmpty() ? QVariant{} : QVariant::fromValue(it->reason);
            const auto minutes = timestamp.isValid() ? timestamp.secsTo(smartPollTime) / 60 : -1;
            if (item->data(SmartSnapshotAgeRole).toLongLong() != minutes
                || item->data(ReceivedAtRole).toDateTime() != timestamp
                || item->data(TooltipTranslationRole) != reason) {
                item->setData(minutes, SmartSnapshotAgeRole);
                item->setData(reason, TooltipTranslationRole);
                item->setData(timestamp, ReceivedAtRole);
                changedSnapshots.append(group);
            }
        }
    }
    publishChanges(changed);
    for (const auto& group : changedSnapshots) {
        if (group.isValid()) {
            emit dataChanged(group, group, {Qt::ToolTipRole, SmartSnapshotAgeRole, ReceivedAtRole});
        }
    }
}

void SensorTreeModel::publishChanges(Changes& changed, bool warningsOnly)
{
    // Publish consecutive siblings once all values in the batch are visible.
    // The panel projections already forward these ranges without changing their layout.
    QList<std::pair<QPersistentModelIndex, QPersistentModelIndex>> ranges;
    for (auto it = changed.begin(); it != changed.end(); ++it) {
        for (int column = Sensor; column <= Average; ++column) {
            auto& rows = it.value()[static_cast<std::size_t>(column)];
            std::ranges::sort(rows);
            for (qsizetype first = 0; first < rows.size();) {
                auto last = first;
                while (last + 1 < rows.size() && rows[last + 1] <= rows[last] + 1) {
                    ++last;
                }
                ranges.emplaceBack(index(rows[first], column, it.key()), index(rows[last], column, it.key()));
                first = last + 1;
            }
        }
    }
    for (const auto& [first, last] : ranges) {
        if (first.isValid() && last.isValid()) {
            if (warningsOnly) {
                emit dataChanged(first, last, {Qt::ToolTipRole, WarningLevelRole, WarningLimitRole, UserWarningLimitRole});
            } else if (first.column() == Sensor) {
                emit dataChanged(first, last, {HardwareScaleRole, FallbackScaleRole});
            } else if (first.column() == Current) {
                emit dataChanged(first, last, {Qt::DisplayRole, Qt::EditRole, Qt::ToolTipRole,
                                              StatusRole, ReceivedAtRole, InterpretationRole, FrequencyDetailsRole,
                                              SummaryCoverageRole, WarningLevelRole, WarningLimitRole, UserWarningLimitRole});
            } else if (first.column() == Minimum || first.column() == Maximum) {
                emit dataChanged(first, last, {Qt::DisplayRole, Qt::EditRole, Qt::ToolTipRole,
                                              WarningLevelRole, WarningLimitRole, UserWarningLimitRole});
            } else {
                emit dataChanged(first, last, {Qt::DisplayRole, Qt::EditRole, Qt::ToolTipRole});
            }
        }
    }
}
}
