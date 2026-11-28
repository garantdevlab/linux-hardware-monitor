#include "app/SettingsStore.h"
#include "app/TranslationManager.h"
#include "core/SensorScale.h"
#include "sensors/HardwareComponentDiscovery.h"

#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSet>
#include <QUrl>
#include <algorithm>
#include <array>
#include <optional>
#include <tuple>
#include <utility>

namespace {
constexpr int schemaVersion = 1;
constexpr QLatin1StringView versionKey("schemaVersion");
constexpr QLatin1StringView defaultMonitoringStateKey("favorites/defaultMonitoringState");
constexpr QLatin1StringView experimentalSensorsKey("sensors/experimentalEnabled");
constexpr QLatin1StringView diagnosticSessionModeKey("diagnostics/sessionMode");
constexpr QLatin1StringView nextDiagnosticSessionModeKey("diagnostics/nextSessionMode");
constexpr QLatin1StringView nextDiagnosticDirectoryKey("diagnostics/nextSessionDirectory");
constexpr QLatin1StringView legacyDiagnosticSessionArmedKey("diagnostics/sessionAtNextLaunch");
constexpr QLatin1StringView diagnosticDebugModeKey("diagnostics/debugMode");
constexpr QLatin1StringView diagnosticOutputDirectoryKey("diagnostics/outputDirectory");
constexpr std::array diagnosticSessionModes{
    std::pair{lhm::DiagnosticSessionMode::Ordinary, QLatin1StringView("ordinary")},
    std::pair{lhm::DiagnosticSessionMode::CpuAutotest, QLatin1StringView("cpu_autotest")},
};
constexpr QLatin1StringView userThresholdsKey("monitoring/userThresholds");
constexpr QLatin1StringView hiddenTableColumnsKey("interface/hiddenTableColumns");
constexpr std::array userThresholdBounds{
    std::pair{QLatin1StringView("warningLow"), &lhm::UserSensorThreshold::warningLow},
    std::pair{QLatin1StringView("warningHigh"), &lhm::UserSensorThreshold::warningHigh},
    std::pair{QLatin1StringView("criticalLow"), &lhm::UserSensorThreshold::criticalLow},
    std::pair{QLatin1StringView("criticalHigh"), &lhm::UserSensorThreshold::criticalHigh},
};

QSettings userIni()
{
    return QSettings(QSettings::IniFormat, QSettings::UserScope, QStringLiteral("GarantDevLab"),
                     QStringLiteral("LinuxHardwareMonitor"));
}

int integer(const QSettings& ini, QLatin1StringView key, int fallback)
{
    bool ok = false;
    const auto value = ini.value(key).toInt(&ok);
    return ok ? value : fallback;
}

bool boolean(const QSettings& ini, QAnyStringView key, bool fallback)
{
    const auto value = ini.value(key).toString().toLower();
    if (value == QLatin1StringView("true") || value == QLatin1StringView("1")) {
        return true;
    }
    if (value == QLatin1StringView("false") || value == QLatin1StringView("0")) {
        return false;
    }
    return fallback;
}

std::optional<lhm::DiagnosticSessionMode> readDiagnosticSessionMode(QStringView value)
{
    for (const auto& [mode, name] : diagnosticSessionModes) {
        if (value == name)
            return mode;
    }
    return std::nullopt;
}

template<typename T>
void useIfValid(const lhm::ApplicationSettings& settings, T& field, T candidate)
{
    const auto previous = field;
    field = candidate;
    if (!settings.isValid()) {
        field = previous;
    }
}

QString layoutPrefix(bool detachedData)
{
    return detachedData ? QStringLiteral("detachedLayout/") : QStringLiteral("layout/");
}

QString favoritesPrefix(bool detachedData)
{
    return detachedData ? QStringLiteral("detachedFavorites/") : QStringLiteral("favorites/");
}

lhm::SensorId readFavoriteId(const QJsonObject& entry)
{
    return {entry.value(QLatin1StringView("source")).toString(),
            entry.value(QLatin1StringView("component")).toString(),
            entry.value(QLatin1StringView("channel")).toString(),
            entry.value(QLatin1StringView("quantity")).toString()};
}

QJsonObject favoriteIdEntry(const lhm::SensorId& id)
{
    return {{QStringLiteral("source"), id.source},
            {QStringLiteral("component"), id.component},
            {QStringLiteral("channel"), id.channel},
            {QStringLiteral("quantity"), id.quantity}};
}

QList<lhm::SensorId> sortedIds(QList<lhm::SensorId> ids)
{
    std::ranges::sort(ids, {}, [](const lhm::SensorId& id) {
        return std::tie(id.source, id.component, id.channel, id.quantity);
    });
    return ids;
}

std::optional<QByteArray> manualScaleValues(const QHash<lhm::SensorId, lhm::SensorScaleCandidate>& scales)
{
    QJsonArray entries;
    for (const auto& id : sortedIds(scales.keys())) {
        const auto& scale = scales.value(id);
        if (!lhm::validUserSensorId(id) || !lhm::validManualSensorScale(scale)) {
            return std::nullopt;
        }
        auto entry = favoriteIdEntry(id);
        entry.insert(QStringLiteral("unit"), scale.unit);
        entry.insert(QStringLiteral("minimum"), static_cast<double>(scale.minimum));
        entry.insert(QStringLiteral("maximum"), static_cast<double>(scale.maximum));
        entries.append(entry);
    }
    return QJsonDocument(entries).toJson(QJsonDocument::Compact);
}

using Visualization = lhm::FavoriteVisualizationMode;
constexpr std::array visualizationNames{
    std::pair{Visualization::None, QLatin1StringView("none")},
    std::pair{Visualization::Chart, QLatin1StringView("chart")},
    std::pair{Visualization::Speedometer, QLatin1StringView("speedometer")},
    std::pair{Visualization::CircularIndicator, QLatin1StringView("circularIndicator")},
    std::pair{Visualization::HeatMap, QLatin1StringView("heatMap")},
    std::pair{Visualization::IndicatorBar, QLatin1StringView("indicatorBar")},
};

constexpr QLatin1StringView barOrientationsKey("indicatorBarOrientations");
constexpr QLatin1StringView cardHistoryMinutesKey("cardHistoryMinutes");
constexpr QLatin1StringView manualScalesKey("manualScales");
constexpr QLatin1StringView chartSensorRangesKey("chartSensorRanges");

std::optional<Visualization> readVisualization(QStringView name)
{
    for (const auto& [mode, key] : visualizationNames) {
        if (name == key) {
            return mode;
        }
    }
    return std::nullopt;
}

QString visualizationName(Visualization mode)
{
    for (const auto& [value, key] : visualizationNames) {
        if (value == mode) {
            return key.toString();
        }
    }
    return {};
}

QList<int> positiveList(const QSettings& ini, const QString& key, int count, int upperBound)
{
    const auto strings = ini.value(key).toStringList();
    if (strings.size() != count) {
        return {};
    }
    QList<int> values;
    for (const auto& string : strings) {
        bool ok = false;
        const int value = string.toInt(&ok);
        if (!ok || value <= 0 || value > upperBound) {
            return {};
        }
        values.append(value);
    }
    return values;
}

bool supportedSchema(const QSettings& ini)
{
    return !ini.contains(versionKey) || integer(ini, versionKey, 0) == schemaVersion;
}

QStringList groupKeys(QStringList keys)
{
    keys.removeAll(QString{});
    keys.removeDuplicates();
    return keys;
}

QStringList migrateHardwareGroupKeys(const QStringList& keys, const QStringList& preferredKeys = {})
{
    // Before 06.3, only the metrics source stored a literal graphics/BDF key.
    // Preserve choices for the groups that now share the hwmon GPU component.
    static const QRegularExpression previous(QStringLiteral(
        R"(\Ahardware/libsensors/graphics%2F([0-9a-f]{4}%3A[0-9a-f]{2}%3A[0-9a-f]{2}\.[0-7])(/(?:frequency|gpu-utilization))?\z)"),
        QRegularExpression::CaseInsensitiveOption);
    const QSet<QString> existing(keys.cbegin(), keys.cend());
    const QSet<QString> preferred(preferredKeys.cbegin(), preferredKeys.cend());
    QStringList migrated;
    migrated.reserve(keys.size());
    for (const auto& key : keys) {
        constexpr auto previousBoard = u"hardware/libsensors/board%2F";
        if (key.startsWith(previousBoard) && !QStringView(key).sliced(QStringView(previousBoard).size()).contains(u'/')) {
            migrated.append(QStringLiteral("hardware/libsensors/motherboard"));
            continue;
        }
        const auto match = previous.match(key);
        if (!match.hasMatch()) {
            migrated.append(key);
            continue;
        }
        const auto bdf = QUrl::fromPercentEncoding(match.captured(1).toLatin1()).toLower();
        const auto component = lhm::renoirGraphicsComponent(bdf);
        const auto canonical = QStringLiteral("hardware/libsensors/") + component.key + match.captured(2).toLower();
        if (!existing.contains(canonical) && !preferred.contains(canonical)) {
            migrated.append(canonical);
        }
    }
    return groupKeys(std::move(migrated));
}

void storeList(QVariantMap& entries, const QString& key, const QList<int>& values)
{
    if (values.isEmpty()) {
        return;
    }
    QStringList strings;
    for (const int value : values) {
        strings.append(QString::number(value));
    }
    entries.insert(key, strings);
}

struct StoredUserThresholds {
    lhm::UserSensorThresholds rules;
    bool damaged = false;
};

std::optional<lhm::UserSensorThreshold> readUserThreshold(const QJsonObject& entry)
{
    const auto enabled = entry.value(QLatin1StringView("enabled"));
    if (!enabled.isBool()) {
        return std::nullopt;
    }
    lhm::UserSensorThreshold rule{entry.value(QLatin1StringView("unit")).toString(), enabled.toBool()};
    for (const auto& [key, bound] : userThresholdBounds) {
        const auto value = entry.value(key);
        if (value.isUndefined()) {
            continue;
        }
        if (!value.isDouble()) {
            return std::nullopt;
        }
        rule.*bound = value.toDouble();
    }
    return rule.isValid() ? std::optional{rule} : std::nullopt;
}

StoredUserThresholds readUserThresholds(const QSettings& ini)
{
    if (!ini.contains(userThresholdsKey)) {
        return {};
    }
    const auto document = QJsonDocument::fromJson(ini.value(userThresholdsKey).toByteArray());
    if (!document.isArray()) {
        return {{}, true};
    }

    StoredUserThresholds stored;
    QSet<lhm::SensorId> seen;
    for (const auto& value : document.array()) {
        const auto entry = value.toObject();
        const lhm::SensorId id{entry.value(QLatin1StringView("source")).toString(),
                               entry.value(QLatin1StringView("component")).toString(),
                               entry.value(QLatin1StringView("channel")).toString(),
                               entry.value(QLatin1StringView("quantity")).toString()};
        if (!lhm::validUserSensorId(id)) {
            stored.damaged = true;
            continue;
        }
        if (seen.contains(id)) {
            // A duplicate identity is ambiguous, even if only one rule is valid.
            stored.rules.remove(id);
            stored.damaged = true;
            continue;
        }
        seen.insert(id);
        if (const auto rule = readUserThreshold(entry)) {
            stored.rules.insert(id, *rule);
        } else {
            stored.damaged = true;
        }
    }
    return stored;
}

QByteArray encodeUserThresholds(const lhm::UserSensorThresholds& rules)
{
    auto ids = rules.keys();
    const auto identity = [](const lhm::SensorId& id) {
        return std::tie(id.source, id.component, id.channel, id.quantity);
    };
    std::ranges::sort(ids, [&](const auto& lhs, const auto& rhs) { return identity(lhs) < identity(rhs); });

    QJsonArray entries;
    for (const auto& id : ids) {
        const auto rule = rules.value(id);
        QJsonObject entry{
            {QStringLiteral("source"), id.source},
            {QStringLiteral("component"), id.component},
            {QStringLiteral("channel"), id.channel},
            {QStringLiteral("quantity"), id.quantity},
            {QStringLiteral("unit"), rule.unit},
            {QStringLiteral("enabled"), rule.enabled},
        };
        for (const auto& [key, bound] : userThresholdBounds) {
            if (const auto& limit = rule.*bound) {
                entry.insert(key, *limit);
            }
        }
        entries.append(entry);
    }
    return QJsonDocument(entries).toJson(QJsonDocument::Compact);
}
}

namespace lhm {
SettingsStore::SettingsStore()
    : m_newProfile(!QFileInfo::exists(userIni().fileName()) && !QFileInfo(userIni().fileName()).isSymLink())
{
}

DefaultMonitoringState SettingsStore::defaultMonitoringState(bool detachedData) const
{
    if (detachedData || m_malformedIni)
        return DefaultMonitoringState::Ineligible;
    auto ini = userIni();
    ini.setFallbacksEnabled(false);
    ini.sync();
    const auto keys = ini.allKeys();
    // QSettings may share parsed data with later readers without repeating its format error.
    m_malformedIni |= ini.status() == QSettings::FormatError;
    if (ini.status() != QSettings::NoError || !supportedSchema(ini))
        return DefaultMonitoringState::Ineligible;
    const auto state = ini.value(defaultMonitoringStateKey).toString();
    if (state == u"complete")
        return DefaultMonitoringState::Complete;
    // Only an explicit factory reset can leave saved empty monitoring defaults
    // while asking the first-discovery transaction to populate their sensors.
    if (state == u"factory-pending")
        return DefaultMonitoringState::Pending;
    // Any saved monitoring preference belongs to the user, including an empty list.
    if (std::ranges::any_of(keys, [](const QString& key) {
            return key.startsWith(u"favorites/") && key != defaultMonitoringStateKey;
        }))
        return DefaultMonitoringState::Ineligible;
    if (state == u"pending" || (!ini.contains(defaultMonitoringStateKey) && m_newProfile))
        return DefaultMonitoringState::Pending;
    return DefaultMonitoringState::Ineligible;
}

LocalizedText SettingsStore::beginDefaultMonitoring(bool detachedData)
{
    if (defaultMonitoringState(detachedData) != DefaultMonitoringState::Pending)
        return {};
    auto ini = userIni();
    ini.setFallbacksEnabled(false);
    const auto state = ini.value(defaultMonitoringStateKey).toString();
    if (state == u"pending" || state == u"factory-pending")
        return {};
    return saveValues({{defaultMonitoringStateKey.toString(), QStringLiteral("pending")}});
}

QString SettingsStore::sensorVerificationPath(bool detachedData)
{
    return QFileInfo(userIni().fileName()).absoluteDir().filePath(detachedData
        ? QStringLiteral("sensor-verifications-detached.json") : QStringLiteral("sensor-verifications.json"));
}

UiLanguage SettingsStore::loadLanguage()
{
    auto ini = userIni();
    ini.setFallbacksEnabled(false);
    (void)ini.allKeys();
    m_malformedIni |= ini.status() == QSettings::FormatError;
    return supportedSchema(ini)
        ? TranslationManager::fromCode(ini.value(QStringLiteral("interface/language")).toString())
        : UiLanguage::English;
}

DiagnosticSessionMode SettingsStore::diagnosticSessionMode() const
{
    auto ini = userIni();
    ini.setFallbacksEnabled(false);
    const auto name = ini.value(diagnosticSessionModeKey).toString();
    return ini.status() == QSettings::NoError && supportedSchema(ini)
        ? readDiagnosticSessionMode(name).value_or(DiagnosticSessionMode::Ordinary)
        : DiagnosticSessionMode::Ordinary;
}

bool SettingsStore::hasPendingDiagnosticSession() const
{
    auto ini = userIni();
    ini.setFallbacksEnabled(false);
    ini.sync();
    return !ini.value(nextDiagnosticSessionModeKey).toString().isEmpty()
        || boolean(ini, legacyDiagnosticSessionArmedKey, false);
}

LocalizedText SettingsStore::armDiagnosticSession(DiagnosticSessionMode mode, const QString& outputDirectory)
{
    if (!outputDirectory.isEmpty() && !QDir::isAbsolutePath(outputDirectory))
        return {"SettingsStore", QT_TRANSLATE_NOOP("SettingsStore", "Invalid settings values.")};
    for (const auto& [valid, name] : diagnosticSessionModes) {
        if (mode == valid) {
            return saveValues({{diagnosticSessionModeKey.toString(), name.toString()},
                               {nextDiagnosticSessionModeKey.toString(), name.toString()},
                               {nextDiagnosticDirectoryKey.toString(), outputDirectory},
                               {legacyDiagnosticSessionArmedKey.toString(), false}});
        }
    }
    return {"SettingsStore", QT_TRANSLATE_NOOP("SettingsStore", "Invalid settings values.")};
}

std::optional<DiagnosticSessionMode> SettingsStore::takeDiagnosticSession(LocalizedText& error, QString* outputDirectory)
{
    error = {};
    if (outputDirectory)
        outputDirectory->clear();
    auto ini = userIni();
    ini.setFallbacksEnabled(false);
    ini.sync();
    const auto armed = ini.value(nextDiagnosticSessionModeKey).toString();
    const auto directory = ini.value(nextDiagnosticDirectoryKey).toString();
    const bool legacyArmed = boolean(ini, legacyDiagnosticSessionArmedKey, false);
    if (armed.isEmpty() && !legacyArmed)
        return std::nullopt;

    error = disarmDiagnosticSession();
    if (!error.isEmpty())
        return std::nullopt;

    // The former checkbox requested recording only. A persisted selection
    // cannot authorize a workload without a new one-shot mode.
    if (armed.isEmpty())
        return DiagnosticSessionMode::Ordinary;

    const auto mode = readDiagnosticSessionMode(armed);
    if (!mode || (!directory.isEmpty() && !QDir::isAbsolutePath(directory))) {
        error = {"SettingsStore", QT_TRANSLATE_NOOP("SettingsStore", "Invalid settings values.")};
        return std::nullopt;
    }
    if (outputDirectory)
        *outputDirectory = directory;
    return mode;
}

LocalizedText SettingsStore::disarmDiagnosticSession()
{
    return saveValues({{nextDiagnosticSessionModeKey.toString(), QString{}},
                       {nextDiagnosticDirectoryKey.toString(), QString{}},
                       {legacyDiagnosticSessionArmedKey.toString(), false}});
}

ApplicationSettings SettingsStore::loadSettings()
{
    auto ini = userIni();
    ini.setFallbacksEnabled(false);
    (void)ini.allKeys(); // Force QSettings to parse even sections that this version does not use.
    m_malformedIni |= ini.status() == QSettings::FormatError;
    ApplicationSettings settings;
    // Earlier profiles keep their historical fallback values for absent keys.
    // Fresh profiles persist the current factory defaults before startup setup.
    if (!m_newProfile) {
        settings.startup.autostart = false;
        settings.monitoring.mainInterval = std::chrono::milliseconds{1000};
        settings.interface.memoryVolumeUnit = MemoryVolumeUnit::Megabytes;
        settings.interface.sensorIconSet = SensorIconSet::Standard;
        settings.experimentalSensorsEnabled = false;
    }
    if (!supportedSchema(ini)) {
        qWarning().noquote() << QCoreApplication::translate("SettingsStore", "Unsupported settings schema in %1.").arg(ini.fileName());
        return settings;
    }
    auto& startup = settings.startup;
    startup.autostart = boolean(ini, QStringLiteral("startup/autostart"), startup.autostart);
    startup.startMinimized = boolean(ini, QStringLiteral("startup/startMinimized"), startup.startMinimized);
    startup.restoreWindowPosition = boolean(ini, QStringLiteral("startup/restoreWindowPosition"),
                                            startup.restoreWindowPosition);
    startup.showSplashScreen = boolean(ini, QStringLiteral("startup/showSplashScreen"), startup.showSplashScreen);

    auto& diagnostics = settings.diagnostics;
    diagnostics.debugMode = boolean(ini, diagnosticDebugModeKey, false);
    const auto outputDirectory = ini.value(diagnosticOutputDirectoryKey).toString();
    if (QDir::isAbsolutePath(outputDirectory))
        diagnostics.outputDirectory = QDir::cleanPath(outputDirectory);

    auto& monitoring = settings.monitoring;
    useIfValid(settings, monitoring.mainInterval, std::chrono::milliseconds{integer(
        ini, QLatin1StringView("monitoring/mainIntervalMs"), static_cast<int>(monitoring.mainInterval.count()))});
    useIfValid(settings, monitoring.slowInterval, std::chrono::seconds{integer(
        ini, QLatin1StringView("monitoring/slowIntervalSeconds"), static_cast<int>(monitoring.slowInterval.count()))});

    settings.language = TranslationManager::fromCode(ini.value(QStringLiteral("interface/language")).toString());
    auto& ui = settings.interface;
    useIfValid(settings, ui.panelCount, integer(ini, QLatin1StringView("interface/panelCount"), ui.panelCount));
    useIfValid(settings, ui.density, static_cast<TableDensity>(integer(
        ini, QLatin1StringView("interface/density"), static_cast<int>(ui.density))));
    useIfValid(settings, ui.fontPointSize, integer(ini, QLatin1StringView("interface/fontPointSize"), ui.fontPointSize));
    useIfValid(settings, ui.memoryVolumeUnit, static_cast<MemoryVolumeUnit>(integer(
        ini, QLatin1StringView("interface/memoryVolumeUnit"), static_cast<int>(ui.memoryVolumeUnit))));
    useIfValid(settings, ui.theme, static_cast<InterfaceTheme>(integer(
        ini, QLatin1StringView("interface/theme"), static_cast<int>(ui.theme))));
    useIfValid(settings, ui.sensorIconSet, static_cast<SensorIconSet>(integer(
        ini, QLatin1StringView("interface/sensorIconSet"), static_cast<int>(ui.sensorIconSet))));
    ui.alternatingRows = boolean(ini, QStringLiteral("interface/alternatingRows"), ui.alternatingRows);
    ui.rowHover = boolean(ini, QStringLiteral("interface/rowHover"), ui.rowHover);
    ui.sensorIcons = boolean(ini, QStringLiteral("interface/sensorIcons"), ui.sensorIcons);
    const auto hiddenColumns = ini.value(hiddenTableColumnsKey).toStringList();
    for (std::size_t i = 0; i < InterfaceSettings::tableColumnIds.size(); ++i) {
        ui.hiddenTableColumns[i] = hiddenColumns.contains(InterfaceSettings::tableColumnIds[i]);
    }
    const auto groupOrder = ini.value(QStringLiteral("appearance/groupOrder")).toStringList();
    ui.groups.hiddenGroups = migrateHardwareGroupKeys(ini.value(QStringLiteral("appearance/hiddenGroups")).toStringList(), groupOrder);
    ui.groups.order = migrateHardwareGroupKeys(groupOrder);
    auto userThresholds = readUserThresholds(ini);
    settings.userThresholds = std::move(userThresholds.rules);
    // Invalid legacy values remain off; new profiles use the current factory setting.
    settings.experimentalSensorsEnabled = ini.status() == QSettings::NoError
        && boolean(ini, experimentalSensorsKey, settings.experimentalSensorsEnabled);
    if (userThresholds.damaged || ini.status() != QSettings::NoError) {
        qWarning().noquote() << QCoreApplication::translate("SettingsStore", "Could only read part of the settings from %1.").arg(ini.fileName());
    }
    return settings;
}

WindowLayout SettingsStore::loadLayout(bool detachedData) const
{
    auto ini = userIni();
    ini.setFallbacksEnabled(false);
    WindowLayout layout;
    if (!supportedSchema(ini)) {
        return layout;
    }
    const auto prefix = layoutPrefix(detachedData);
    layout.normalGeometry = ini.value(prefix + QStringLiteral("normalGeometry")).toRect();
    layout.maximized = boolean(ini, prefix + QStringLiteral("maximized"), false);
    for (std::size_t mode = 0; mode < layout.panels.splitterWeights.size(); ++mode) {
        const int count = static_cast<int>(mode) + 2;
        layout.panels.splitterWeights[mode] = positiveList(ini,
            prefix + QStringLiteral("splitter%1").arg(count), count, 10000);
    }
    for (std::size_t pane = 0; pane < layout.panels.columnWidths.size(); ++pane) {
        layout.panels.columnWidths[pane] = positiveList(ini,
            prefix + QStringLiteral("columns%1").arg(pane + 1), 5, 16384);
    }
    layout.panels.collapsedGroups = migrateHardwareGroupKeys(ini.value(prefix + QStringLiteral("collapsedGroups")).toStringList(),
        ini.value(QStringLiteral("appearance/groupOrder")).toStringList());
    return layout;
}

MainWindowMode SettingsStore::loadMainWindowMode(bool detachedData) const
{
    auto ini = userIni();
    ini.setFallbacksEnabled(false);
    const auto stored = ini.value(layoutPrefix(detachedData) + QStringLiteral("mainWindowMode")).toString();
    return ini.status() == QSettings::NoError && supportedSchema(ini) && stored == u"favorites"
        ? MainWindowMode::Favorites : MainWindowMode::Sensors;
}

FavoriteSensors SettingsStore::loadFavorites(bool detachedData)
{
    auto ini = userIni();
    ini.setFallbacksEnabled(false);
    (void)ini.allKeys();
    m_malformedIni |= ini.status() == QSettings::FormatError;
    const auto key = favoritesPrefix(detachedData) + QStringLiteral("sensors");
    if (!supportedSchema(ini) || !ini.contains(key)) {
        return {};
    }
    const auto document = QJsonDocument::fromJson(ini.value(key).toByteArray());
    FavoriteSensors favorites;
    bool damaged = !document.isArray();
    for (const auto& value : document.array()) {
        if (favorites.size() == favoriteSensorLimit) {
            break;
        }
        const auto entry = value.toObject();
        const FavoriteSensor sensor{
            readFavoriteId(entry),
            entry.value(QLatin1StringView("name")).toString(),
            entry.value(QLatin1StringView("componentName")).toString(),
        };
        if (sensor.id.source == u"storage-smart" && sensor.id.quantity == u"storage-smart"
            && sensor.id.channel == u"percent_used") {
            continue;
        }
        const auto size = favorites.size();
        if (!addFavorite(favorites, sensor) || favorites.size() == size) {
            damaged = true;
        }
    }
    if (damaged) {
        qWarning().noquote() << QCoreApplication::translate("SettingsStore", "Could only read part of the settings from %1.").arg(ini.fileName());
    }
    return favorites;
}

FavoriteLayoutSettings SettingsStore::loadFavoriteLayout(bool detachedData) const
{
    auto ini = userIni();
    ini.setFallbacksEnabled(false);
    const auto prefix = favoritesPrefix(detachedData);
    const auto mode = ini.value(prefix + QStringLiteral("layoutMode")).toString();
    const auto encodedSizes = ini.value(prefix + QStringLiteral("tileSizes")).toByteArray();
    if (ini.status() != QSettings::NoError || !supportedSchema(ini)) {
        return {};
    }

    FavoriteLayoutSettings layout;
    if (mode == u"tiles") {
        layout.mode = FavoriteLayoutMode::Tiles;
    }
    if (const auto visualization = readVisualization(ini.value(prefix + QStringLiteral("visualizationMode")).toString())) {
        layout.visualization = *visualization;
    } else if (!boolean(ini, prefix + QStringLiteral("chartsEnabled"), true)) {
        layout.visualization = FavoriteVisualizationMode::None;
    }
    const auto cardModes = QJsonDocument::fromJson(ini.value(prefix + QStringLiteral("cardVisualizationModes")).toByteArray());
    for (const auto& value : cardModes.array()) {
        const auto entry = value.toObject();
        const auto id = readFavoriteId(entry);
        const auto visualization = readVisualization(entry.value(QLatin1StringView("mode")).toString());
        if (validUserSensorId(id) && visualization) {
            layout.cardVisualizations.tryInsert(id, *visualization);
        }
    }
    const auto orientations = QJsonDocument::fromJson(ini.value(prefix + barOrientationsKey).toByteArray());
    for (const auto& value : orientations.array()) {
        const auto entry = value.toObject();
        const auto id = readFavoriteId(entry);
        const auto orientation = entry.value(QLatin1StringView("orientation")).toString();
        if (validUserSensorId(id) && (orientation == u"horizontal" || orientation == u"vertical")) {
            layout.indicatorBarOrientations.tryInsert(id, orientation == u"horizontal"
                ? IndicatorBarOrientation::Horizontal : IndicatorBarOrientation::Vertical);
        }
    }
    const auto animations = QJsonDocument::fromJson(ini.value(prefix + QStringLiteral("smoothAnimations")).toByteArray());
    for (const auto& value : animations.array()) {
        const auto entry = value.toObject();
        const auto id = readFavoriteId(entry);
        const auto enabled = entry.value(QLatin1StringView("enabled"));
        if (validUserSensorId(id) && enabled.isBool()) {
            layout.smoothAnimations.tryInsert(id, enabled.toBool());
        }
    }
    const auto manualSamples = QJsonDocument::fromJson(ini.value(prefix + QStringLiteral("cardManualSamples")).toByteArray());
    for (const auto& value : manualSamples.array()) {
        const auto entry = value.toObject();
        const auto id = readFavoriteId(entry);
        const auto component = readVisualization(entry.value(QLatin1StringView("visualization")).toString());
        const int sample = entry.value(QLatin1StringView("sample")).toInt(-1);
        if (validUserSensorId(id) && component && std::ranges::find(manualColorComponents, *component) != manualColorComponents.end()
            && sample >= 0 && sample < favoriteAccentCount) {
            layout.manualSamples[id].tryInsert(*component, sample);
        }
    }
    FavoriteSensors legacyColors;
    const auto colorModes = QJsonDocument::fromJson(ini.value(prefix + QStringLiteral("cardColorModes")).toByteArray());
    for (const auto& value : colorModes.array()) {
        const auto entry = value.toObject();
        const auto id = readFavoriteId(entry);
        const auto mode = entry.value(QLatin1StringView("mode")).toString();
        if (validUserSensorId(id) && (mode == u"manual" || mode == u"by-level")) {
            layout.colorModes.insert(id, FavoriteColorMode::Manual);
            if (mode == u"by-level") {
                addFavorite(legacyColors, {id, {}, {}});
            }
        }
    }
    if (!legacyColors.isEmpty()) {
        const auto colors = loadFavoriteColors(legacyColors, detachedData);
        for (const auto& tile : legacyColors) {
            layout.initializeManualSamples(tile.id, colors.baseAccentIndex(tile.id));
        }
    }
    const auto thickLines = QJsonDocument::fromJson(ini.value(prefix + QStringLiteral("thickChartLines")).toByteArray());
    for (const auto& value : thickLines.array()) {
        const auto id = readFavoriteId(value.toObject());
        if (validUserSensorId(id)) {
            layout.thickChartLines.insert(id);
        }
    }
    const auto manualScales = QJsonDocument::fromJson(ini.value(prefix + manualScalesKey).toByteArray());
    for (const auto& value : manualScales.array()) {
        const auto entry = value.toObject();
        const auto id = readFavoriteId(entry);
        const auto minimum = entry.value(u"minimum");
        const auto maximum = entry.value(u"maximum");
        const auto unit = entry.value(u"unit");
        const SensorScaleCandidate scale{minimum.toDouble(), maximum.toDouble(), unit.toString()};
        if (validUserSensorId(id) && minimum.isDouble() && maximum.isDouble() && unit.isString()
            && validManualSensorScale(scale)) {
            layout.manualScales.tryInsert(id, scale);
        }
    }
    const auto chartRanges = QJsonDocument::fromJson(ini.value(prefix + chartSensorRangesKey).toByteArray());
    for (const auto& value : chartRanges.array()) {
        const auto id = readFavoriteId(value.toObject());
        if (validUserSensorId(id)) {
            layout.chartSensorRanges.insert(id);
        }
    }
    const auto history = QJsonDocument::fromJson(ini.value(prefix + cardHistoryMinutesKey).toByteArray());
    for (const auto& value : history.array()) {
        const auto entry = value.toObject();
        const auto id = readFavoriteId(entry);
        const int minutes = entry.value(QLatin1StringView("minutes")).toInt();
        if (validUserSensorId(id) && FavoriteChartSettings::validHistoryMinutes(minutes)) {
            layout.cardHistoryMinutes.tryInsert(id, minutes);
        }
    }
    layout.tileAutoLayout = boolean(ini, prefix + QStringLiteral("tileAutoLayout"), layout.tileAutoLayout);
    const auto document = QJsonDocument::fromJson(encodedSizes);
    for (const auto& value : document.array()) {
        const auto entry = value.toObject();
        const auto id = readFavoriteId(entry);
        const QSize size(entry.value(QLatin1StringView("width")).toInt(), entry.value(QLatin1StringView("height")).toInt());
        if (validUserSensorId(id) && !size.isEmpty() && size != QSize(1, 1)) {
            layout.tileSizes.tryInsert(id, size);
        }
    }
    const auto heatMaps = QJsonDocument::fromJson(ini.value(prefix + QStringLiteral("heatMapSources")).toByteArray());
    for (const auto& value : heatMaps.array()) {
        const auto entry = value.toObject();
        const auto id = readFavoriteId(entry);
        if (!validUserSensorId(id)) {
            continue;
        }
        const auto kind = entry.value(QLatin1StringView("kind")).toString();
        if (kind == u"cores") {
            layout.heatMapSources.tryInsert(id, HeatMapSource{HeatMapSourceKind::PhysicalCores, {}});
        } else if (kind == u"threads") {
            layout.heatMapSources.tryInsert(id, HeatMapSource{HeatMapSourceKind::LogicalThreads, {}});
        } else if (kind == u"gpuUtilization") {
            layout.heatMapSources.tryInsert(id, HeatMapSource{HeatMapSourceKind::GpuUtilization, {}});
        } else if (kind == u"storageBusy") {
            layout.heatMapSources.tryInsert(id, HeatMapSource{HeatMapSourceKind::StorageBusy, {}});
        } else if (kind == u"coreFrequency") {
            layout.heatMapSources.tryInsert(id, HeatMapSource{HeatMapSourceKind::CoreFrequency, {}});
        } else if (kind == u"coreTemperature") {
            layout.heatMapSources.tryInsert(id, HeatMapSource{HeatMapSourceKind::CoreTemperature, {}});
        } else if (kind == u"ccdTemperature") {
            layout.heatMapSources.tryInsert(id, HeatMapSource{HeatMapSourceKind::CcdTemperature, {}});
        } else if (kind == u"corePower") {
            layout.heatMapSources.tryInsert(id, HeatMapSource{HeatMapSourceKind::CorePower, {}});
        } else if (kind == u"effectiveClock") {
            layout.heatMapSources.tryInsert(id, HeatMapSource{HeatMapSourceKind::EffectiveClock, {}});
        } else if (kind == u"busyClock") {
            layout.heatMapSources.tryInsert(id, HeatMapSource{HeatMapSourceKind::BusyClock, {}});
        } else if (kind == u"l3Clock") {
            layout.heatMapSources.tryInsert(id, HeatMapSource{HeatMapSourceKind::L3Clock, {}});
        } else if (kind == u"cpuGroup") {
            const auto metric = entry.value(QLatin1StringView("metric")).toString();
            if (isCpuGroupFavorite(id) && !metric.isEmpty()) {
                layout.heatMapSources.tryInsert(id, HeatMapSource{HeatMapSourceKind::CpuGroup, id, metric});
            }
        } else if (kind == u"sensor") {
            const auto sensor = readFavoriteId(entry.value(QLatin1StringView("sensor")).toObject());
            if (validUserSensorId(sensor)) {
                layout.heatMapSources.tryInsert(id, HeatMapSource{HeatMapSourceKind::Sensor, sensor});
            }
        }
    }
    return layout;
}

FavoriteColorSettings SettingsStore::loadFavoriteColors(const FavoriteSensors& favorites, bool detachedData) const
{
    auto ini = userIni();
    ini.setFallbacksEnabled(false);
    const auto prefix = favoritesPrefix(detachedData);
    FavoriteColorSettings colors;
    colors.enabled = boolean(ini, prefix + QStringLiteral("colorsEnabled"), colors.enabled);
    if (ini.status() != QSettings::NoError || !supportedSchema(ini)) {
        return {};
    }
    const bool legacySaturated = boolean(ini, prefix + QStringLiteral("saturatedColors"), false);
    const bool oldPalette = !ini.contains(prefix + QStringLiteral("accentPalette"))
        && ini.contains(prefix + QStringLiteral("saturatedColors"));
    // Match the old muted and saturated swatches to the restored color families.
    constexpr std::array previousAccents{0, 1, 2, 3, 4, 5, 9, 7, 5, 4, 0, 0, 4, 3, 3, 5, 5, 8, 5, 6};
    const auto readAccents = [&](const QString& key, QHash<SensorId, int>& accents) {
        const auto document = QJsonDocument::fromJson(ini.value(prefix + key).toByteArray());
        for (const auto& value : document.array()) {
            if (accents.size() == favorites.size()) {
                break;
            }
            const auto entry = value.toObject();
            const auto id = readFavoriteId(entry);
            int accent = entry.value(QLatin1StringView("accent")).toInt(-1);
            if (accent >= 0 && accent < static_cast<int>(previousAccents.size())
                && std::ranges::find(favorites, id, &FavoriteSensor::id) != favorites.end()) {
                if (oldPalette || accent >= favoriteAccentCount) {
                    if (legacySaturated && accent < favoriteAccentCount) {
                        accent += favoriteAccentCount;
                    }
                    accent = previousAccents[static_cast<std::size_t>(accent)];
                }
                accents.tryInsert(id, accent);
            }
        }
    };
    readAccents(QStringLiteral("colorAccents"), colors.accents);
    readAccents(QStringLiteral("manualColorAccents"), colors.manualAccents);
    if (!ini.contains(prefix + QStringLiteral("accentPalette"))) {
        readAccents(QStringLiteral("componentColorAccents"), colors.manualAccents);
    }
    colors.random = boolean(ini, prefix + QStringLiteral("randomColors"), false);
    colors.randomSeed = ini.value(prefix + QStringLiteral("randomColorSeed")).toUInt();
    return colors;
}

FavoriteChartSettings SettingsStore::loadFavoriteChartSettings(bool detachedData) const
{
    auto ini = userIni();
    ini.setFallbacksEnabled(false);
    const auto prefix = favoritesPrefix(detachedData);
    bool validInteger = false;
    const int minutes = ini.value(prefix + QStringLiteral("historyMinutes")).toString().toInt(&validInteger);
    FavoriteChartSettings charts;
    charts.smoothScrolling = boolean(ini, prefix + QStringLiteral("smoothScrolling"), charts.smoothScrolling);
    if (ini.status() != QSettings::NoError || !supportedSchema(ini)) {
        return {};
    }
    if (validInteger && FavoriteChartSettings::validHistoryMinutes(minutes)) {
        charts.historyMinutes = minutes;
    }
    return charts;
}

namespace {
std::optional<QByteArray> encodeFavorites(const FavoriteSensors& favorites)
{
    QSet<SensorId> seen;
    QJsonArray entries;
    if (favorites.size() > favoriteSensorLimit) {
        return std::nullopt;
    }
    for (const auto& sensor : favorites) {
        const auto& id = sensor.id;
        if (!validUserSensorId(id) || seen.contains(id)) {
            return std::nullopt;
        }
        seen.insert(id);
        auto entry = favoriteIdEntry(id);
        entry.insert(QStringLiteral("name"), sensor.name);
        entry.insert(QStringLiteral("componentName"), sensor.component);
        entries.append(entry);
    }
    return QJsonDocument(entries).toJson(QJsonDocument::Compact);
}

std::optional<QByteArray> encodeFavoriteAccents(const QHash<SensorId, int>& accents)
{
    if (accents.size() > favoriteSensorLimit) {
        return std::nullopt;
    }
    auto ids = accents.keys();
    std::ranges::sort(ids, {}, [](const SensorId& id) {
        return std::tie(id.source, id.component, id.channel, id.quantity);
    });
    QJsonArray entries;
    for (const auto& id : ids) {
        const int accent = accents.value(id);
        if (!validUserSensorId(id) || accent < 0 || accent >= favoriteAccentCount) {
            return std::nullopt;
        }
        auto entry = favoriteIdEntry(id);
        entry.insert(QStringLiteral("accent"), accent);
        entries.append(entry);
    }
    return QJsonDocument(entries).toJson(QJsonDocument::Compact);
}

std::optional<QVariantMap> favoriteValues(const FavoriteSensors* favorites, const FavoriteColorSettings* colors,
                                           bool detachedData)
{
    const auto prefix = favoritesPrefix(detachedData);
    QVariantMap values;
    if (favorites) {
        const auto encoded = encodeFavorites(*favorites);
        if (!encoded) {
            return std::nullopt;
        }
        values.insert(prefix + QStringLiteral("sensors"), *encoded);
    }
    if (colors) {
        const auto accents = encodeFavoriteAccents(colors->accents);
        const auto manual = encodeFavoriteAccents(colors->manualAccents);
        if (!accents || !manual) {
            return std::nullopt;
        }
        values.insert(prefix + QStringLiteral("colorsEnabled"), colors->enabled);
        values.insert(prefix + QStringLiteral("colorAccents"), *accents);
        values.insert(prefix + QStringLiteral("manualColorAccents"), *manual);
        values.insert(prefix + QStringLiteral("accentPalette"), QStringLiteral("muted-10"));
        values.insert(prefix + QStringLiteral("randomColors"), colors->random);
        values.insert(prefix + QStringLiteral("randomColorSeed"), colors->randomSeed);
    }
    return values;
}
}

LocalizedText SettingsStore::saveFavorites(const FavoriteSensors& favorites, bool detachedData,
                                           const FavoriteColorSettings* colors)
{
    auto values = favoriteValues(&favorites, colors, detachedData);
    if (!values) {
        return {"SettingsStore", QT_TRANSLATE_NOOP("SettingsStore", "Invalid settings values.")};
    }
    if (!detachedData)
        values->insert(defaultMonitoringStateKey.toString(), QStringLiteral("complete"));
    return saveValues(std::move(*values));
}

LocalizedText SettingsStore::saveFavoriteColors(const FavoriteColorSettings& colors, bool detachedData)
{
    auto values = favoriteValues(nullptr, &colors, detachedData);
    if (!values) {
        return {"SettingsStore", QT_TRANSLATE_NOOP("SettingsStore", "Invalid settings values.")};
    }
    if (!detachedData)
        values->insert(defaultMonitoringStateKey.toString(), QStringLiteral("complete"));
    return saveValues(std::move(*values));
}

namespace {
std::optional<QVariantMap> favoriteLayoutValues(const FavoriteLayoutSettings& layout, bool detachedData)
{
    if (layout.mode != FavoriteLayoutMode::Grid && layout.mode != FavoriteLayoutMode::Tiles) {
        return std::nullopt;
    }
    const auto visualization = visualizationName(layout.visualization);
    if (visualization.isEmpty()) {
        return std::nullopt;
    }
    auto cardIds = layout.cardVisualizations.keys();
    std::ranges::sort(cardIds, {}, [](const SensorId& id) {
        return std::tie(id.source, id.component, id.channel, id.quantity);
    });
    QJsonArray cardModes;
    for (const auto& id : cardIds) {
        const auto name = visualizationName(layout.cardVisualizations.value(id));
        if (!validUserSensorId(id) || name.isEmpty()) {
            return std::nullopt;
        }
        auto entry = favoriteIdEntry(id);
        entry.insert(QStringLiteral("mode"), name);
        cardModes.append(entry);
    }
    auto barIds = layout.indicatorBarOrientations.keys();
    std::ranges::sort(barIds, {}, [](const SensorId& id) {
        return std::tie(id.source, id.component, id.channel, id.quantity);
    });
    QJsonArray orientations;
    for (const auto& id : barIds) {
        const auto orientation = layout.indicatorBarOrientations.value(id);
        if (orientation == IndicatorBarOrientation::Auto) {
            continue;
        }
        if (!validUserSensorId(id) || (orientation != IndicatorBarOrientation::Horizontal
                                      && orientation != IndicatorBarOrientation::Vertical)) {
            return std::nullopt;
        }
        auto entry = favoriteIdEntry(id);
        entry.insert(QStringLiteral("orientation"), orientation == IndicatorBarOrientation::Horizontal
            ? QStringLiteral("horizontal") : QStringLiteral("vertical"));
        orientations.append(entry);
    }
    auto ids = layout.tileSizes.keys();
    std::ranges::sort(ids, {}, [](const SensorId& id) {
        return std::tie(id.source, id.component, id.channel, id.quantity);
    });
    QJsonArray entries;
    for (const auto& id : ids) {
        const auto size = layout.tileSizes.value(id);
        if (!validUserSensorId(id) || size.isEmpty()) {
            return std::nullopt;
        }
        if (size == QSize(1, 1)) {
            continue;
        }
        auto entry = favoriteIdEntry(id);
        entry.insert(QStringLiteral("width"), size.width());
        entry.insert(QStringLiteral("height"), size.height());
        entries.append(entry);
    }
    auto mapIds = layout.heatMapSources.keys();
    std::ranges::sort(mapIds, {}, [](const SensorId& id) {
        return std::tie(id.source, id.component, id.channel, id.quantity);
    });
    QJsonArray heatMaps;
    for (const auto& id : mapIds) {
        const auto& source = layout.heatMapSources[id];
        if (!validUserSensorId(id)) {
            return std::nullopt;
        }
        auto entry = favoriteIdEntry(id);
        QString kind;
        switch (source.kind) {
        case HeatMapSourceKind::PhysicalCores: kind = QStringLiteral("cores"); break;
        case HeatMapSourceKind::LogicalThreads: kind = QStringLiteral("threads"); break;
        case HeatMapSourceKind::GpuUtilization: kind = QStringLiteral("gpuUtilization"); break;
        case HeatMapSourceKind::StorageBusy: kind = QStringLiteral("storageBusy"); break;
        case HeatMapSourceKind::CoreFrequency: kind = QStringLiteral("coreFrequency"); break;
        case HeatMapSourceKind::CoreTemperature: kind = QStringLiteral("coreTemperature"); break;
        case HeatMapSourceKind::CcdTemperature: kind = QStringLiteral("ccdTemperature"); break;
        case HeatMapSourceKind::CorePower: kind = QStringLiteral("corePower"); break;
        case HeatMapSourceKind::EffectiveClock: kind = QStringLiteral("effectiveClock"); break;
        case HeatMapSourceKind::BusyClock: kind = QStringLiteral("busyClock"); break;
        case HeatMapSourceKind::L3Clock: kind = QStringLiteral("l3Clock"); break;
        case HeatMapSourceKind::CpuGroup:
            if (!isCpuGroupFavorite(id) || source.sensor != id || source.metric.isEmpty()) {
                return std::nullopt;
            }
            kind = QStringLiteral("cpuGroup");
            entry.insert(QStringLiteral("metric"), source.metric);
            break;
        case HeatMapSourceKind::Sensor:
            if (!validUserSensorId(source.sensor)) {
                return std::nullopt;
            }
            kind = QStringLiteral("sensor");
            entry.insert(QStringLiteral("sensor"), favoriteIdEntry(source.sensor));
            break;
        }
        if (kind.isEmpty()) {
            return std::nullopt;
        }
        entry.insert(QStringLiteral("kind"), kind);
        heatMaps.append(entry);
    }
    QJsonArray animations;
    auto animationIds = layout.smoothAnimations.keys();
    std::ranges::sort(animationIds, {}, [](const SensorId& id) {
        return std::tie(id.source, id.component, id.channel, id.quantity);
    });
    for (const auto& id : animationIds) {
        if (!validUserSensorId(id)) {
            return std::nullopt;
        }
        auto entry = favoriteIdEntry(id);
        entry.insert(QStringLiteral("enabled"), layout.smoothAnimations.value(id));
        animations.append(entry);
    }
    QJsonArray colorModes;
    QJsonArray thickLines;
    for (const auto& id : sortedIds(layout.colorModes.keys())) {
        const auto mode = layout.colorModes.value(id);
        if (!validUserSensorId(id) || (mode != FavoriteColorMode::Classic && mode != FavoriteColorMode::Manual)) {
            return std::nullopt;
        }
        if (mode == FavoriteColorMode::Manual) {
            auto entry = favoriteIdEntry(id);
            entry.insert(QStringLiteral("mode"), QStringLiteral("manual"));
            colorModes.append(entry);
        }
    }
    QJsonArray manualSamples;
    for (const auto& id : sortedIds(layout.manualSamples.keys())) {
        const auto& samples = layout.manualSamples.value(id);
        if (!validUserSensorId(id) || std::ranges::any_of(samples.keys(), [](auto component) {
                return std::ranges::find(manualColorComponents, component) == manualColorComponents.end();
            })) {
            return std::nullopt;
        }
        for (const auto component : manualColorComponents) {
            const auto sample = samples.constFind(component);
            if (sample == samples.cend()) {
                continue;
            }
            if (*sample < 0 || *sample >= favoriteAccentCount) {
                return std::nullopt;
            }
            auto entry = favoriteIdEntry(id);
            entry.insert(QStringLiteral("visualization"), visualizationName(component));
            entry.insert(QStringLiteral("sample"), *sample);
            manualSamples.append(entry);
        }
    }
    for (const auto& id : sortedIds(layout.thickChartLines.values())) {
        if (!validUserSensorId(id)) {
            return std::nullopt;
        }
        thickLines.append(favoriteIdEntry(id));
    }
    QJsonArray history;
    for (const auto& id : sortedIds(layout.cardHistoryMinutes.keys())) {
        const int minutes = layout.cardHistoryMinutes.value(id);
        if (!validUserSensorId(id) || !FavoriteChartSettings::validHistoryMinutes(minutes)) {
            return std::nullopt;
        }
        auto entry = favoriteIdEntry(id);
        entry.insert(QStringLiteral("minutes"), minutes);
        history.append(entry);
    }
    const auto manualScales = manualScaleValues(layout.manualScales);
    if (!manualScales) {
        return std::nullopt;
    }
    QJsonArray chartRanges;
    for (const auto& id : sortedIds(layout.chartSensorRanges.values())) {
        if (!validUserSensorId(id)) {
            return std::nullopt;
        }
        chartRanges.append(favoriteIdEntry(id));
    }
    const auto prefix = favoritesPrefix(detachedData);
    return QVariantMap{
        {prefix + QStringLiteral("cardManualSamples"), QJsonDocument(manualSamples).toJson(QJsonDocument::Compact)},
        {prefix + QStringLiteral("cardColorModes"), QJsonDocument(colorModes).toJson(QJsonDocument::Compact)},
        {prefix + QStringLiteral("thickChartLines"), QJsonDocument(thickLines).toJson(QJsonDocument::Compact)},
        {prefix + cardHistoryMinutesKey, QJsonDocument(history).toJson(QJsonDocument::Compact)},
        {prefix + manualScalesKey, *manualScales},
        {prefix + chartSensorRangesKey, QJsonDocument(chartRanges).toJson(QJsonDocument::Compact)},
        {prefix + QStringLiteral("smoothAnimations"), QJsonDocument(animations).toJson(QJsonDocument::Compact)},
        {prefix + QStringLiteral("layoutMode"), layout.mode == FavoriteLayoutMode::Tiles
             ? QStringLiteral("tiles") : QStringLiteral("grid")},
        {prefix + QStringLiteral("tileSizes"), QJsonDocument(entries).toJson(QJsonDocument::Compact)},
        {prefix + QStringLiteral("visualizationMode"), visualization},
        {prefix + QStringLiteral("cardVisualizationModes"), QJsonDocument(cardModes).toJson(QJsonDocument::Compact)},
        {prefix + barOrientationsKey, QJsonDocument(orientations).toJson(QJsonDocument::Compact)},
        {prefix + QStringLiteral("heatMapSources"), QJsonDocument(heatMaps).toJson(QJsonDocument::Compact)},
        {prefix + QStringLiteral("tileAutoLayout"), layout.tileAutoLayout}
    };
}
}

LocalizedText SettingsStore::saveFavoriteLayout(const FavoriteLayoutSettings& layout, bool detachedData)
{
    auto values = favoriteLayoutValues(layout, detachedData);
    if (!values) {
        return {"SettingsStore", QT_TRANSLATE_NOOP("SettingsStore", "Invalid settings values.")};
    }
    if (!detachedData)
        values->insert(defaultMonitoringStateKey.toString(), QStringLiteral("complete"));
    return saveValues(std::move(*values));
}

DefaultMonitoringSaveResult SettingsStore::initializeDefaultMonitoring(
    const FavoriteSensors& favorites, const FavoriteLayoutSettings& layout,
    const FavoriteColorSettings& colors, bool detachedData)
{
    if (defaultMonitoringState(detachedData) != DefaultMonitoringState::Pending)
        return {};
    auto values = favoriteValues(&favorites, &colors, false);
    auto layoutValues = favoriteLayoutValues(layout, false);
    if (favorites.size() > defaultFavoriteSensorLimit || !values || !layoutValues) {
        return {false, {"SettingsStore", QT_TRANSLATE_NOOP("SettingsStore", "Invalid settings values.")}};
    }
    values->insert(std::move(*layoutValues));
    values->insert(defaultMonitoringStateKey.toString(), QStringLiteral("complete"));
    if (defaultMonitoringState() != DefaultMonitoringState::Pending)
        return {};
    const auto error = saveValues(std::move(*values));
    return {error.isEmpty(), error};
}

LocalizedText SettingsStore::saveValues(QVariantMap values, const UserSensorThresholds* userThresholds,
                                        bool replaceProfile) const
{
    auto ini = userIni();
    ini.setFallbacksEnabled(false);
    const auto error = LocalizedText{"SettingsStore", QT_TRANSLATE_NOOP("SettingsStore", "Could not save settings to %1."), ini.fileName()};
    if (m_malformedIni) {
        return LocalizedText{"SettingsStore", QT_TRANSLATE_NOOP("SettingsStore", "The settings file is damaged. Saving is disabled until the next launch.")};
    }
    ini.sync();
    (void)ini.allKeys();
    if (ini.status() != QSettings::NoError || !ini.isWritable()) {
        return error;
    }
    if (!supportedSchema(ini)) {
        return LocalizedText{"SettingsStore", QT_TRANSLATE_NOOP("SettingsStore", "The settings file uses an unsupported schema version.")};
    }
    // Leave the stored payload (including malformed rules) alone when the
    // draft has the same usable rules. Other settings can still be saved.
    if (userThresholds && (replaceProfile || readUserThresholds(ini).rules != *userThresholds)) {
        values.insert(userThresholdsKey.toString(), encodeUserThresholds(*userThresholds));
    }
    values.insert(versionKey.toString(), schemaVersion);
    QMap<QString, std::optional<QVariant>> previous;
    if (replaceProfile) {
        for (const auto& key : ini.allKeys())
            previous.insert(key, ini.value(key));
        ini.clear();
    }
    for (auto it = values.cbegin(); it != values.cend(); ++it) {
        const auto& key = it.key();
        if (!previous.contains(key)) {
            previous.insert(key, ini.contains(key) ? std::optional<QVariant>{ini.value(key)} : std::nullopt);
        }
        ini.setValue(key, it.value());
    }
    ini.sync();
    if (ini.status() == QSettings::NoError) {
        return {};
    }
    // QSettings retries pending writes. Replace the failed draft before any retry.
    for (auto it = previous.cbegin(); it != previous.cend(); ++it) {
        if (it.value()) {
            ini.setValue(it.key(), *it.value());
        } else {
            ini.remove(it.key());
        }
    }
    return error;
}

namespace {
QVariantMap applicationSettingsValues(const ApplicationSettings& settings)
{
    const auto& startup = settings.startup;
    const auto& ui = settings.interface;
    QStringList hiddenColumns;
    for (std::size_t i = 0; i < InterfaceSettings::tableColumnIds.size(); ++i) {
        if (ui.hiddenTableColumns[i]) {
            hiddenColumns.append(InterfaceSettings::tableColumnIds[i].toString());
        }
    }
    return {
        {QStringLiteral("startup/autostart"), startup.autostart},
        {QStringLiteral("startup/startMinimized"), startup.startMinimized},
        {QStringLiteral("startup/restoreWindowPosition"), startup.restoreWindowPosition},
        {QStringLiteral("startup/showSplashScreen"), startup.showSplashScreen},
        {QStringLiteral("monitoring/mainIntervalMs"), static_cast<int>(settings.monitoring.mainInterval.count())},
        {QStringLiteral("monitoring/slowIntervalSeconds"), static_cast<int>(settings.monitoring.slowInterval.count())},
        {experimentalSensorsKey.toString(), settings.experimentalSensorsEnabled},
        {diagnosticDebugModeKey.toString(), settings.diagnostics.debugMode},
        {diagnosticOutputDirectoryKey.toString(), settings.diagnostics.outputDirectory},
        {QStringLiteral("interface/panelCount"), ui.panelCount},
        {QStringLiteral("interface/language"), TranslationManager::code(settings.language).toString()},
        {QStringLiteral("interface/theme"), static_cast<int>(ui.theme)},
        {QStringLiteral("interface/density"), static_cast<int>(ui.density)},
        {QStringLiteral("interface/fontPointSize"), ui.fontPointSize},
        {QStringLiteral("interface/memoryVolumeUnit"), static_cast<int>(ui.memoryVolumeUnit)},
        {QStringLiteral("interface/alternatingRows"), ui.alternatingRows},
        {QStringLiteral("interface/rowHover"), ui.rowHover},
        {QStringLiteral("interface/sensorIcons"), ui.sensorIcons},
        {QStringLiteral("interface/sensorIconSet"), static_cast<int>(ui.sensorIconSet)},
        {hiddenTableColumnsKey.toString(), hiddenColumns},
        {QStringLiteral("appearance/hiddenGroups"), groupKeys(ui.groups.hiddenGroups)},
        {QStringLiteral("appearance/groupOrder"), groupKeys(ui.groups.order)},
    };
}
}

LocalizedText SettingsStore::saveSettings(const ApplicationSettings& settings, bool saveThresholds,
                                          const FavoriteSensors* favorites, bool detachedData,
                                          const FavoriteColorSettings* colors,
                                          const QHash<SensorId, SensorScaleCandidate>* scales)
{
    if (!settings.isValid()) {
        return LocalizedText{"SettingsStore", QT_TRANSLATE_NOOP("SettingsStore", "Invalid settings values.")};
    }
    auto values = applicationSettingsValues(settings);
    auto favoriteEntries = favoriteValues(favorites, colors, detachedData);
    if (!favoriteEntries) {
        return {"SettingsStore", QT_TRANSLATE_NOOP("SettingsStore", "Invalid settings values.")};
    }
    values.insert(std::move(*favoriteEntries));
    if (scales) {
        const auto entries = manualScaleValues(*scales);
        if (!entries) {
            return {"SettingsStore", QT_TRANSLATE_NOOP("SettingsStore", "Invalid settings values.")};
        }
        values.insert(favoritesPrefix(detachedData) + manualScalesKey, *entries);
    }
    if (!detachedData && (favorites || scales || colors))
        values.insert(defaultMonitoringStateKey.toString(), QStringLiteral("complete"));
    return saveValues(std::move(values), saveThresholds ? &settings.userThresholds : nullptr);
}

LocalizedText SettingsStore::restoreDefaults(const ApplicationSettings& settings,
    const FavoriteSensors& favorites, const FavoriteLayoutSettings& layout,
    const FavoriteColorSettings& colors, bool detachedData, bool pendingMonitoring)
{
    const auto favoriteEntries = favoriteValues(&favorites, &colors, detachedData);
    const auto layoutEntries = favoriteLayoutValues(layout, detachedData);
    if (!settings.isValid() || !favoriteEntries || !layoutEntries
        || (pendingMonitoring && (detachedData || !favorites.isEmpty())))
        return {"SettingsStore", QT_TRANSLATE_NOOP("SettingsStore", "Invalid settings values.")};
    auto values = applicationSettingsValues(settings);
    values.insert(*favoriteEntries);
    values.insert(*layoutEntries);
    if (!detachedData)
        values.insert(defaultMonitoringStateKey.toString(), pendingMonitoring
            ? QStringLiteral("factory-pending") : QStringLiteral("complete"));
    const auto prefix = layoutPrefix(detachedData);
    values.insert(prefix + QStringLiteral("mainWindowMode"), QStringLiteral("sensors"));
    values.insert(prefix + QStringLiteral("normalGeometry"), QRect(0, 0, 980, 600));
    // Replace the preferences atomically. Verification records and exported
    // diagnostics are separate files and are deliberately never touched here.
    return saveValues(std::move(values), &settings.userThresholds, true);
}

bool SettingsStore::takeDefaultAutostart(LocalizedText& error)
{
    error = {};
    if (!m_newProfile || m_malformedIni)
        return false;
    auto ini = userIni();
    ini.setFallbacksEnabled(false);
    ini.sync();
    (void)ini.allKeys();
    if (ini.status() != QSettings::NoError || !supportedSchema(ini)
        || ini.contains(QStringLiteral("startup/autostart")))
        return false;
    auto settings = loadSettings();
    // Claim this first-run action before touching the desktop entry. An explicit
    // false also prevents retries after setup fails or the user later disables it.
    settings.startup.autostart = false;
    error = saveSettings(settings, false);
    return error.isEmpty();
}

LocalizedText SettingsStore::saveAutostart(bool enabled)
{
    return saveValues({{QStringLiteral("startup/autostart"), enabled}});
}

bool SettingsStore::raplSetupOffered() const
{
    return boolean(userIni(), QStringLiteral("monitoring/raplSetupOffered"), false);
}

void SettingsStore::rememberRaplSetupOffer()
{
    (void)saveValues({{QStringLiteral("monitoring/raplSetupOffered"), true}});
}

LocalizedText SettingsStore::savePanelCount(int count)
{
    return saveValues({{QStringLiteral("interface/panelCount"), count}});
}

LocalizedText SettingsStore::saveMainWindowMode(MainWindowMode mode, bool detachedData)
{
    return saveValues({{layoutPrefix(detachedData) + QStringLiteral("mainWindowMode"),
                        mode == MainWindowMode::Favorites ? QStringLiteral("favorites") : QStringLiteral("sensors")}});
}

LocalizedText SettingsStore::saveLayout(const WindowLayout& layout, bool detachedData)
{
    QVariantMap values;
    const auto prefix = layoutPrefix(detachedData);
    if (layout.normalGeometry.isValid()) {
        values.insert(prefix + QStringLiteral("normalGeometry"), layout.normalGeometry);
    }
    values.insert(prefix + QStringLiteral("maximized"), layout.maximized);
    for (std::size_t mode = 0; mode < layout.panels.splitterWeights.size(); ++mode) {
        storeList(values, prefix + QStringLiteral("splitter%1").arg(mode + 2), layout.panels.splitterWeights[mode]);
    }
    for (std::size_t pane = 0; pane < layout.panels.columnWidths.size(); ++pane) {
        storeList(values, prefix + QStringLiteral("columns%1").arg(pane + 1), layout.panels.columnWidths[pane]);
    }
    values.insert(prefix + QStringLiteral("collapsedGroups"), layout.panels.collapsedGroups);
    return saveValues(values);
}
}
