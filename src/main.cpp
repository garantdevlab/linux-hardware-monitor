#include "app/Application.h"
#include "app/StartupPresentation.h"
#include "app/DiagnosticReport.h"
#include "app/DiagnosticRenoirQ0.h"
#include "app/RenoirReplayArchive.h"
#include "app/RenoirReplayWindow.h"
#include "app/SettingsStore.h"
#include "app/TranslationManager.h"
#include "models/SensorModelCoordinator.h"
#include "sensors/DeclarativeHardwareProfiles.h"
#include "sensors/LibSensorsSource.h"
#include "sensors/SensorSourceManager.h"
#include "ui/MonitoringStatus.h"
#include "ui/SensorPanelLayout.h"

#include <QApplication>
#include <QCommandLineParser>
#include <QDebug>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMessageBox>
#include <QProcess>
#include <QTextStream>
#include <QTimer>
#include <cstdlib>
#include <exception>

#ifdef LHM_QT_ADWAITA_BACKPORT
#include <QCryptographicHash>
#include <QLibraryInfo>

namespace {
bool matchesSha256(const QString& path, const QByteArray& expected)
{
    QFile file(path);
    QCryptographicHash hash(QCryptographicHash::Sha256);
    return expected.size() == 64 && file.open(QIODevice::ReadOnly)
        && hash.addData(&file) && hash.result().toHex() == expected;
}

void addAdwaitaBackport()
{
    using namespace Qt::StringLiterals;
    if (!QGuiApplication::platformName().startsWith(u"wayland")
        || qstrcmp(qVersion(), QT_VERSION_STR) != 0
        || !qEnvironmentVariableIsEmpty("QT_WAYLAND_DECORATION")
        || !qEnvironmentVariableIsEmpty("QT_PLUGIN_PATH")
        || !qEnvironmentVariable("XDG_CURRENT_DESKTOP").split(u':').contains(u"GNOME"_s, Qt::CaseInsensitive)) {
        return;
    }

    // This plugin uses Qt's private Wayland ABI. Match the libraries used to build the backport.
    const auto directory = QCoreApplication::applicationDirPath() + u"/qt-adwaita-backport"_s;
    const auto plugin = u"/wayland-decoration-client/libadwaita.so"_s;
    QFile fingerprints(directory + u"/runtime.sha256"_s);
    if (QFile::exists(directory + plugin) && fingerprints.open(QIODevice::ReadOnly)
        && matchesSha256(QLibraryInfo::path(QLibraryInfo::PluginsPath) + plugin, fingerprints.readLine().trimmed())
        && matchesSha256(QLibraryInfo::path(QLibraryInfo::LibrariesPath) + u"/libQt6WaylandClient.so.6"_s,
                         fingerprints.readLine().trimmed())) {
        // Keep the original plugin keys and let Qt negotiate and select the decoration.
        QCoreApplication::addLibraryPath(directory);
    }
}
}
#endif

namespace {
using namespace Qt::StringLiterals;

int validateHardwareProfiles(int argc, char* argv[])
{
    QCoreApplication app(argc, argv);
    const auto arguments = app.arguments();
    if (arguments.size() != 3) {
        qCritical("Usage: linux-hw-monitor --validate-hardware-profiles PATH");
        return 2;
    }
    using namespace lhm::telemetry;
    const auto path = arguments.at(2);
    const auto catalog = QFileInfo(path).isDir() ? loadProfileCatalog(path, CatalogTrust::ValidationOnly)
                                                : validateProfileFile(path);
    QTextStream out(stdout);
    for (const auto& issue : catalog.issues)
        out << issue.relativePath << ": " << issue.message << Qt::endl;
    for (const auto& conflict : catalog.conflicts)
        out << conflict.relativePath << ": " << conflict.message << Qt::endl;
    out << "Found " << catalog.found << ", accepted " << catalog.accepted.size()
        << ", rejected " << catalog.found - catalog.accepted.size() << Qt::endl;
    return catalog.available && catalog.found > 0 && catalog.issues.isEmpty() && catalog.conflicts.isEmpty() ? 0 : 1;
}

int replayRenoirQ0Capture(int argc, char* argv[])
{
    QCoreApplication app(argc, argv);
    const auto arguments = app.arguments();
    if (arguments.size() != 3 && arguments.size() != 4) {
        qCritical("Usage: linux-hw-monitor --replay-renoir-q0 CAPTURE_DIR [ASUS_REPORT.json]");
        return 2;
    }
    QJsonObject report{{u"schema_version"_s, 1}};
    if (arguments.size() == 4) {
        QFile base(arguments.at(3));
        constexpr qint64 reportLimit = 32 * 1024 * 1024;
        if (!QFileInfo(base).isFile() || !base.open(QIODevice::ReadOnly) || base.size() > reportLimit) {
            qCritical("Could not read the ASUS diagnostic report.");
            return 1;
        }
        report = QJsonDocument::fromJson(base.read(reportLimit)).object();
        if (!lhm::diagnostics::matchesRenoirQ0Report(report)) {
            qCritical("The base report does not match the ASUS Renoir profile.");
            return 1;
        }
    }
    QString failure;
    const auto q0 = lhm::diagnostics::replayRenoirQ0(arguments.at(2), failure);
    if (q0.isEmpty()) {
        qCritical().noquote() << "Renoir q0 replay:" << failure;
        return 1;
    }
    report.insert(u"amd_renoir_q0"_s, q0);
    const auto bytes = QJsonDocument(report).toJson();
    QFile output;
    return output.open(stdout, QIODevice::WriteOnly, QFileDevice::DontCloseHandle)
        && output.write(bytes) == bytes.size() && output.flush() ? 0 : 1;
}

int exportHwmonSnapshot(const lhm::DiagnosticRoots& roots, const lhm::ApplicationSettings& settings, bool reportMode)
{
    using namespace lhm;
    SensorTreeModel model;
    SensorPanelLayout layout(&model);
    MonitoringStatus status;
    SensorSourceManager manager;
    SensorModelCoordinator coordinator(manager, model);
    QEventLoop loop;
    QObject::connect(&manager, &SensorSourceManager::sourceStateChanged, &loop,
                     [&](const SensorSourceStateChange& state) { status.applyState(state); });
    QObject::connect(&manager, &SensorSourceManager::sensorsDiscovered, &loop,
                     [&](const SensorDiscovery& discovery) { status.discover(discovery); });
    QObject::connect(&manager, &SensorSourceManager::readingsReady, &loop, [&](const SensorReadingBatch& batch) {
        status.applyBatch(batch);
        loop.quit();
    });
    if (!manager.applySettings(settings) || !manager.registerSource(std::make_unique<LibSensorsSource>()))
        return 2;
    QTimer::singleShot(2000, &loop, &QEventLoop::quit);
    manager.start();
    loop.exec();
    const auto snapshot = captureDiagnosticSnapshot(model, layout, status, settings.experimentalSensorsEnabled, &manager);
    manager.stop();
    auto report = buildDiagnosticReport(*snapshot, roots);
    if (report.json.isEmpty())
        return 1;
    if (reportMode) {
        auto document = QJsonDocument::fromJson(report.json).object();
        document.insert(u"experimental_sensors_enabled"_s, settings.experimentalSensorsEnabled);
        report.json = QJsonDocument(document).toJson(QJsonDocument::Compact);
    }
    QFile output;
    return output.open(stdout, QIODevice::WriteOnly, QFileDevice::DontCloseHandle)
        && output.write(report.json) == report.json.size() && output.flush() ? 0 : 1;
}

}

int main(int argc, char* argv[])
{
    if (argc == 2 && (QByteArrayView(argv[1]) == "--version" || QByteArrayView(argv[1]) == "-v")) {
        QCoreApplication application(argc, argv);
        lhm::setApplicationIdentity();
        QCommandLineParser parser;
        parser.addVersionOption();
        parser.process(application);
        return 0;
    }
    if (argc > 1 && QByteArrayView(argv[1]) == "--replay-renoir-q0")
        return replayRenoirQ0Capture(argc, argv);
    if (argc > 1 && QByteArrayView(argv[1]) == "--validate-hardware-profiles")
        return validateHardwareProfiles(argc, argv);
    if (argc > 1 && QByteArrayView(argv[1]) == "--diagnostic-hwmon-snapshot") {
        if (argc != 3 || (QByteArrayView(argv[2]) != "off" && QByteArrayView(argv[2]) != "on"))
            return 2;
        lhm::ApplicationSettings settings;
        settings.experimentalSensorsEnabled = QByteArrayView(argv[2]) == "on";
        qputenv("QT_QPA_PLATFORM", "offscreen");
        qunsetenv("SENSORS_SYSFS_ROOT");
        QApplication application(argc, argv);
        lhm::setApplicationIdentity();
        try {
            return exportHwmonSnapshot({}, settings, true);
        } catch (const std::exception& error) {
            qCritical().noquote() << QString::fromLocal8Bit(error.what());
            return EXIT_FAILURE;
        }
    }
    // Qt can contact the desktop portal during QApplication construction.
    QApplication::setDesktopFileName(QString::fromLatin1(lhm::desktopApplicationId));
    QApplication application(argc, argv);
    lhm::setApplicationIdentity();
    lhm::initializeApplicationIcon();
#ifdef LHM_QT_ADWAITA_BACKPORT
    addAdwaitaBackport();
#endif
    lhm::TranslationManager translations;
    lhm::SettingsStore store;
    try {
        translations.setLanguage(store.loadLanguage());
        QCommandLineParser parser;
        parser.setApplicationDescription(QStringLiteral("Garant DevLab — Linux Hardware Monitor"));
        // Qt 6.10's Russian catalog lacks this built-in option description.
        (void)QT_TRANSLATE_NOOP("QCommandLineParser", "Displays help, including generic Qt options.");
        parser.addHelpOption();
        parser.addVersionOption();
        const QCommandLineOption startMinimized(QStringLiteral("start-minimized"),
                                                QCoreApplication::translate("CommandLine", "Start the application minimized."));
        parser.addOption(startMinimized);
        const QCommandLineOption snapshotDirectory(u"diagnostic-snapshot-dir"_s,
            u"Save a passive diagnostic snapshot with Ctrl+Shift+F12."_s, u"directory"_s);
        parser.addOption(snapshotDirectory);
        const QCommandLineOption renoirPmReplay(u"replay-renoir-pm"_s, u"Replay an ASUS Renoir PM Table archive."_s,
                                               u"directory"_s);
        const QCommandLineOption replayReport(u"replay-report"_s, u"Save the completed archive replay report and exit."_s,
                                              u"file"_s);
        parser.addOption(renoirPmReplay);
        parser.addOption(replayReport);
        parser.process(application);
        if (parser.isSet(renoirPmReplay)) {
            if (parser.isSet(replayReport) && parser.value(replayReport).isEmpty()) {
                qCritical("--replay-report requires a file path.");
                return 2;
            }
            if (parser.isSet(snapshotDirectory) || parser.isSet(startMinimized)) {
                qCritical("Use --replay-renoir-pm in a separate archive session.");
                return 2;
            }
            QString error;
            const auto archive = lhm::loadRenoirReplayArchive(parser.value(renoirPmReplay), error);
            if (!archive) {
                qCritical().noquote() << error;
                return 1;
            }
            return lhm::runRenoirReplay(application, *archive, parser.value(replayReport));
        }
        if (parser.isSet(replayReport)) {
            qCritical("--replay-report requires --replay-renoir-pm.");
            return 2;
        }
        (void)lhm::telemetry::applicationProfileCatalog();
        const auto snapshotPath = QFileInfo(parser.value(snapshotDirectory)).canonicalFilePath();
        if (parser.isSet(snapshotDirectory) && (snapshotPath.isEmpty() || !QFileInfo(snapshotPath).isDir())) {
            qCritical("The diagnostic snapshot directory must exist.");
            return 2;
        }
        bool restart = false;
        const auto result = lhm::runApplication(application, false, parser.isSet(startMinimized), 0,
                                               &translations, &store, !parser.isSet(snapshotDirectory),
                                               parser.isSet(snapshotDirectory) ? snapshotPath : QString{}, &restart);
        if (restart && !QProcess::startDetached(QCoreApplication::applicationFilePath(), {})) {
            const auto error = store.disarmDiagnosticSession();
            if (!error.isEmpty())
                qWarning().noquote() << error.translated();
            QMessageBox::warning(nullptr, QCoreApplication::applicationName(),
                QCoreApplication::translate("Application", "Could not restart Linux Hardware Monitor."));
            return EXIT_FAILURE;
        }
        return result;
    } catch (const std::exception& error) {
        qCritical().noquote() << QCoreApplication::translate("CommandLine", "Application startup failed: %1").arg(QString::fromLocal8Bit(error.what()));
        return EXIT_FAILURE;
    }
}
