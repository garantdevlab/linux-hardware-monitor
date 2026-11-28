#include "app/Application.h"
#include "BuildVersion.h"
#include "app/SettingsStore.h"
#include "app/StartupPresentation.h"
#include "app/SmuSamplingIntervalControl.h"
#include "app/TranslationManager.h"
#include "sensors/AtaSmartPolling.h"
#include "sensors/AtaVolumeSource.h"
#include "sensors/CpuVidSource.h"
#include "sensors/PinnaclePowerSource.h"
#include "sensors/HardwareProfileRegistry.h"
#include "sensors/LibSensorsSource.h"
#include "sensors/NetworkIoSource.h"
#include "sensors/NvidiaNvmlSource.h"
#include "sensors/RaplPowerSource.h"
#include "sensors/RenoirGpuMetricsSource.h"
#include "sensors/SensorSourceManager.h"
#include "sensors/SmuCoreTemperatureSource.h"
#include "sensors/StorageIoSource.h"
#include "sensors/StorageSmartSource.h"
#include "sensors/SystemTelemetrySource.h"
#include "ui/MainWindow.h"

#include <QApplication>
#include <QDBusConnection>
#include <QDBusError>
#include <QDBusMessage>
#include <QDBusReply>
#include <QDBusUnixFileDescriptor>
#include <QDir>
#include <QLoggingCategory>
#include <QShortcut>
#include <QTimer>
#include <QVariantMap>
#include <QWindow>
#include <cstdlib>
#include <exception>
#include <optional>

Q_LOGGING_CATEGORY(appLog, "garant.hwmonitor.app")

namespace {
const auto applicationId = QString::fromLatin1(lhm::desktopApplicationId);
const auto activationPath = QStringLiteral("/io/garantdevlab/LinuxHardwareMonitor");
const auto activationInterface = QStringLiteral("org.freedesktop.Application");
constexpr char activationVariable[] = "XDG_ACTIVATION_TOKEN";

class RenoirSleepObserver final : public QObject {
    Q_OBJECT
public:
    explicit RenoirSleepObserver(lhm::MainWindow& window) : m_window(window), m_sources(window.sensorSources())
    {
        if (QDBusConnection::systemBus().connect(service, path, iface, QStringLiteral("PrepareForSleep"),
                                                  this, SLOT(prepareForSleep(bool)))) {
            acquireDelay();
        }
    }

private slots:
    void prepareForSleep(bool sleeping)
    {
        m_window.recordDiagnosticSleep(sleeping);
        const auto id = lhm::RenoirGpuMetricsSource::id.toString();
        if (sleeping) {
            m_sources.setSourcePaused(id, true);
            if (m_delay.isValid())
                (void)m_sources.waitForSuspended(id, std::chrono::milliseconds{500});
            m_delay = {};
        } else {
            acquireDelay();
            m_sources.setSourcePaused(id, false);
        }
    }

private:
    void acquireDelay()
    {
        auto call = QDBusMessage::createMethodCall(service, path, iface, QStringLiteral("Inhibit"));
        call << QStringLiteral("sleep") << applicationId << QStringLiteral("Pause the Renoir telemetry reader")
             << QStringLiteral("delay");
        const QDBusReply<QDBusUnixFileDescriptor> reply = QDBusConnection::systemBus().call(call, QDBus::Block, 1000);
        if (reply.isValid())
            m_delay = reply.value();
    }

    const QString service = QStringLiteral("org.freedesktop.login1");
    const QString path = QStringLiteral("/org/freedesktop/login1");
    const QString iface = QStringLiteral("org.freedesktop.login1.Manager");
    lhm::MainWindow& m_window;
    lhm::SensorSourceManager& m_sources;
    QDBusUnixFileDescriptor m_delay;
};

class WindowActivation final : public QObject {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.Application")

public:
    ~WindowActivation() override
    {
        if (m_registered)
            QDBusConnection::sessionBus().unregisterService(applicationId);
    }

    std::optional<int> forwardOrRegister()
    {
        auto bus = QDBusConnection::sessionBus();
        if (!bus.isConnected()) {
            return std::nullopt;
        }
        if (!bus.registerObject(activationPath, this, QDBusConnection::ExportScriptableSlots)) {
            return activationError(bus.lastError().message());
        }
        m_registered = bus.registerService(applicationId);
        if (m_registered) {
            return std::nullopt;
        }

        QVariantMap platformData;
        if (const auto token = qEnvironmentVariable(activationVariable); !token.isEmpty()) {
            platformData.insert(QStringLiteral("activation-token"), token);
        }
        auto message = QDBusMessage::createMethodCall(applicationId, activationPath, activationInterface,
                                                      QStringLiteral("Activate"));
        message.setAutoStartService(false);
        message << platformData;
        const auto reply = bus.call(message, QDBus::Block, 3000);
        if (reply.type() == QDBusMessage::ReplyMessage) {
            return EXIT_SUCCESS;
        }
        const QDBusError error(reply);
        if ((error.type() == QDBusError::ServiceUnknown || error.name() == u"org.freedesktop.DBus.Error.NameHasNoOwner")
            && (m_registered = bus.registerService(applicationId))) {
            return std::nullopt;
        }
        return activationError(error.message());
    }

    void setWindow(lhm::MainWindow& window)
    {
        m_window = &window;
        m_restoreTimer.setSingleShot(true);
        m_restoreTimer.callOnTimeout(&window, [&window] {
            if (suspended(window)) {
                showWindow(window, true);
                window.activateWindow();
            }
        });
    }

public slots:
    Q_SCRIPTABLE void Activate(const QVariantMap& platformData)
    {
        if (!m_window) {
            return;
        }
        const bool wayland = QGuiApplication::platformName().startsWith(u"wayland");
        const auto token = platformData.value(QStringLiteral("activation-token")).toByteArray();
        const bool waylandSuspended = wayland && suspended(*m_window);
        m_restoreTimer.stop();
        if (waylandSuspended && !token.isEmpty()) {
            // Give the compositor time to act on the launcher token. If the
            // surface stays suspended, show the same widget on a new surface.
            m_restoreTimer.start(250);
        }
        showWindow(*m_window, waylandSuspended && token.isEmpty());
        auto* target = QApplication::activeModalWidget();
        if (!target) {
            target = m_window;
        }
        if (!wayland) {
            target->raise();
        } else if (!token.isEmpty()) {
            // Qt's Wayland platform consumes the token during requestActivate.
            qputenv(activationVariable, token);
        }
        target->activateWindow();
        if (wayland && !token.isEmpty()) {
            qunsetenv(activationVariable);
        }
    }

private:
    bool m_registered = false;
    static bool suspended(const QWidget& window)
    {
        const auto* surface = window.windowHandle();
        return window.isMinimized() || (surface && !surface->isExposed());
    }

    static void showWindow(QWidget& window, bool remap)
    {
        if (remap) {
            window.hide();
        }
        if (window.isMinimized()) {
            window.setWindowState(window.windowState() & ~Qt::WindowMinimized);
        }
        window.show();
    }

    static int activationError(const QString& detail)
    {
        qCWarning(appLog).noquote() << QCoreApplication::translate("Application",
            "Could not activate the running window: %1").arg(detail);
        return EXIT_FAILURE;
    }

    lhm::MainWindow* m_window = nullptr;
    QTimer m_restoreTimer;
};
}

namespace lhm {
QString applicationBuildVersion()
{
    return QStringLiteral(LHM_BUILD_VERSION);
}

void setApplicationIdentity()
{
    QCoreApplication::setApplicationName(QStringLiteral("Linux Hardware Monitor"));
    QCoreApplication::setOrganizationName(QStringLiteral("Garant DevLab"));
    QCoreApplication::setApplicationVersion(applicationBuildVersion());
}

int runApplication(QApplication& application, bool detachedData, bool startMinimized, int dataRows,
                   TranslationManager* translations, SettingsStore* store, bool reuseRunningWindow,
                   const QString& snapshotDirectory, bool* restartRequested)
{
    qSetMessagePattern(QStringLiteral("[%{time yyyy-MM-dd hh:mm:ss.zzz}] [%{type}] [%{category}] %{message}"));
    setApplicationIdentity();
    QApplication::setQuitOnLastWindowClosed(true);

    WindowActivation activation;
    if (reuseRunningWindow && !detachedData) {
        if (const auto result = activation.forwardOrRegister()) {
            return *result;
        }
    }

    const bool bulkData = detachedData && dataRows > 0;
    SettingsStore ownedStore;
    if (!store) {
        store = &ownedStore;
    }
    std::optional<TranslationManager> ownedTranslations;
    if (!translations) {
        translations = &ownedTranslations.emplace();
        if (bulkData) {
            translations->setLanguage(store->loadLanguage());
        }
    }
    const auto startup = bulkData ? StartupSettings{} : store->loadSettings().startup;
    const bool minimized = startMinimized || startup.startMinimized;
    const bool splashEnabled = StartupPresentation::allowed(startup.showSplashScreen, detachedData,
        minimized, !snapshotDirectory.isEmpty() || store->hasPendingDiagnosticSession(),
        QGuiApplication::platformName());
    StartupPresentation presentation(splashEnabled);
    std::unique_ptr<MainWindow> ownedWindow;
    SmuSamplingIntervalControl smuControl;
    QTimer smuControlTimer;
    std::optional<RenoirSleepObserver> renoirSleep;
    std::exception_ptr startupError;
    const auto initialize = [&] {
        ownedWindow = std::make_unique<MainWindow>(nullptr, detachedData, bulkData ? nullptr : store,
                                                  dataRows, translations);
        auto& window = *ownedWindow;
        bool recordSession = false;
        if (!detachedData && reuseRunningWindow && snapshotDirectory.isEmpty()) {
            LocalizedText error;
            QString outputDirectory;
            if (const auto mode = store->takeDiagnosticSession(error, &outputDirectory))
                recordSession = window.startDiagnosticSession(*mode, outputDirectory);
            if (!error.isEmpty())
                window.setMonitoringError(error);
        }
        if (restartRequested) {
            QObject::connect(&window, &MainWindow::diagnosticRestartRequested, &window, [&window, restartRequested] {
                *restartRequested = true;
                window.close();
            });
        }
        if (!snapshotDirectory.isEmpty()) {
            auto* snapshot = new QShortcut(QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_F12), &window);
            snapshot->setAutoRepeat(false);
            QObject::connect(snapshot, &QShortcut::activated, &window, [&window, snapshotDirectory] {
                const auto stamp = QDateTime::currentDateTimeUtc().toString(QStringLiteral("yyyyMMdd-HHmmss-zzz"));
                const auto path = QDir(snapshotDirectory).filePath(QStringLiteral("snapshot-%1.json").arg(stamp));
                try {
                    if (window.exportDiagnosticReport(path)) {
                        qCInfo(appLog).noquote() << "Saved diagnostic snapshot" << path;
                        return;
                    }
                } catch (const std::exception& error) {
                    qCWarning(appLog).noquote() << "Diagnostic snapshot:" << error.what();
                }
                qCWarning(appLog).noquote() << "Could not save diagnostic snapshot" << path;
            });
        }
        if (!detachedData) {
            auto& sources = window.sensorSources();
            QObject::connect(&sources, &SensorSourceManager::sourceError, &window,
                             [](const SensorSourceError& error) {
                const auto detail = QCoreApplication::translate("SensorDiagnostics", error.message.toUtf8().constData());
                qCWarning(appLog).noquote() << QCoreApplication::translate("Application", "Sensor source %1: %2")
                                                  .arg(error.source.id, detail);
            });
            if (!sources.registerSource(std::make_unique<LibSensorsSource>(), PollIntervalPolicy::Main)) {
                const LocalizedText error{"lhm::MainWindow", QT_TRANSLATE_NOOP("lhm::MainWindow", "Could not connect libsensors")};
                qCWarning(appLog).noquote() << error.translated();
                window.setMonitoringError(error);
            }
            // Match the hwmon fixture convention so a simulated machine never
            // combines fixture temperatures with the host's CPU telemetry.
            const auto sysRoot = QDir::cleanPath(qEnvironmentVariable("SENSORS_SYSFS_ROOT", QStringLiteral("/sys")));
            if (sysRoot.isEmpty() || sysRoot == QLatin1StringView("/sys")) {
                if (!sources.registerSource(std::make_unique<NvidiaNvmlSource>(), PollIntervalPolicy::Main)) {
                    qCWarning(appLog) << "Could not register the NVIDIA NVML source.";
                }
                auto ataSmart = std::make_shared<AtaSmartPolling>();
                if (!sources.registerSource(std::make_unique<StorageSmartSource>(QStringLiteral("/sys"),
                        QStringLiteral("/run/udev/data"), StorageSmartSource::Call{}, ataSmart))) {
                    qCWarning(appLog) << "Could not register the UDisks2 SMART source.";
                }
                if (!sources.registerSource(std::make_unique<AtaVolumeSource>(std::move(ataSmart)))) {
                    qCWarning(appLog) << "Could not register the ATA SMART volume source.";
                }
                if (!sources.registerSource(std::make_unique<StorageIoSource>(), PollIntervalPolicy::Main)) {
                    qCWarning(appLog) << "Could not register the block I/O source.";
                }
                if (!sources.registerSource(std::make_unique<NetworkIoSource>(), PollIntervalPolicy::Main)) {
                    qCWarning(appLog) << "Could not register the physical network I/O source.";
                }
                if (!sources.registerSource(std::make_unique<CpuVidSource>())) {
                    qCWarning(appLog) << "Could not register the CPU VID source.";
                }
                if (!sources.registerSource(std::make_unique<PinnaclePowerSource>(), PollIntervalPolicy::Source,
                                            PinnaclePowerSource::eligibility)) {
                    qCWarning(appLog) << "Could not register the experimental Pinnacle Ridge power source.";
                }
                if (!sources.registerSource(std::make_unique<RenoirBusClockSource>())) {
                    qCWarning(appLog) << "Could not register the Renoir bus clock source.";
                }
                const bool diagnosticSession = qgetenv("LHM_RSMU_SESSION") == QByteArrayLiteral("1");
                const auto discovery = diagnosticSession ? SmuCoreTemperatureSource::DiscoveryMode::Immediate
                                                          : SmuCoreTemperatureSource::DiscoveryMode::OnFirstFrame;
                const auto policy = diagnosticSession ? PollIntervalPolicy::Source : PollIntervalPolicy::Main;
                auto smu = std::make_unique<SmuCoreTemperatureSource>(discovery);
                auto* rawSource = smu.get();
                rawSource->retainDiagnosticPayload(recordSession);
                if (!sources.registerSource(std::move(smu), policy)) {
                    qCWarning(appLog) << "Could not register the SMU core temperature source.";
                } else {
                    if (recordSession) {
                        QObject::connect(&window, &MainWindow::diagnosticSessionFinished, &window, [rawSource] {
                            rawSource->retainDiagnosticPayload(false);
                        });
                    }
                    QObject::connect(&window, &MainWindow::monitoringIntervalApplied, &smuControlTimer,
                                     [&smuControl](auto interval) { smuControl.synchronize(interval, true); });
                    const auto synchronizeSmuInterval = [&smuControl, &window] {
                        smuControl.synchronize(window.settings().monitoring.mainInterval);
                    };
                    smuControlTimer.callOnTimeout(&window, synchronizeSmuInterval);
                    synchronizeSmuInterval();
                    smuControlTimer.start(std::chrono::seconds{1});
                }
            }
            auto telemetry = sysRoot.isEmpty() || sysRoot == QLatin1StringView("/sys")
                ? std::make_unique<SystemTelemetrySource>()
                : std::make_unique<SystemTelemetrySource>(QDir(sysRoot).filePath(QStringLiteral("proc")), sysRoot);
            if (!sources.registerSource(std::move(telemetry), PollIntervalPolicy::Main)) {
                const LocalizedText error{"Application", QT_TRANSLATE_NOOP("Application", "Could not connect system telemetry")};
                qCWarning(appLog).noquote() << error.translated();
                window.setMonitoringError(error);
            }
            const auto procRoot = sysRoot.isEmpty() || sysRoot == u"/sys" ? QStringLiteral("/proc")
                : QDir(sysRoot).filePath(QStringLiteral("proc"));
            if (RenoirGpuMetricsSource::recognizesCpu(procRoot)) {
                auto metrics = std::make_unique<RenoirGpuMetricsSource>(sysRoot.isEmpty() ? QStringLiteral("/sys") : sysRoot,
                                                                      procRoot);
                if (!sources.registerSource(std::move(metrics), PollIntervalPolicy::Source)) {
                    qCWarning(appLog) << "Could not register AMD Renoir metrics.";
                } else if (sysRoot.isEmpty() || sysRoot == u"/sys") {
                    const auto endpoint = QStringLiteral("/sys/bus/pci/devices/%1/%2")
                        .arg(telemetry::renoirQ0Profile().bdf, telemetry::renoirTdcSnapshotAttribute);
                    if (QFileInfo::exists(endpoint))
                        renoirSleep.emplace(window);
                }
            }
            auto rapl = sysRoot.isEmpty() || sysRoot == QLatin1StringView("/sys")
                ? std::make_unique<RaplPowerSource>()
                : std::make_unique<RaplPowerSource>(sysRoot, QDir(sysRoot).filePath(QStringLiteral("proc")));
            if (!sources.registerSource(std::move(rapl))) {
                const LocalizedText error{"RaplPowerSource", QT_TRANSLATE_NOOP("RaplPowerSource",
                    "RAPL energy counters could not be read.")};
                qCWarning(appLog).noquote() << error.translated();
            }
        }
        const auto afterShow = [&] {
            activation.setWindow(window);
            if (!detachedData)
                window.checkRaplSetupOnStartup();
        };
        if (!recordSession && minimized) {
            window.showMinimized();
            afterShow();
        } else {
            presentation.present(window, afterShow);
        }
        qCInfo(appLog).noquote() << QCoreApplication::translate("Application", "Application started on %1.").arg(QGuiApplication::platformName());
    };
    presentation.initialize([&] {
        try {
            initialize();
        } catch (...) {
            startupError = std::current_exception();
            QTimer::singleShot(0, &application, [&application] { application.exit(EXIT_FAILURE); });
        }
    });
    const int result = application.exec();
    if (!detachedData && ownedWindow) {
        auto& sources = ownedWindow->sensorSources();
        sources.stop();
        if (!sources.waitForSuspended(NvidiaNvmlSource::Id.toString(), std::chrono::seconds(5))) {
            qCWarning(appLog) << "The NVIDIA NVML worker did not finish shutdown before the exit deadline.";
        }
    }
    if (startupError)
        std::rethrow_exception(startupError);
    qCInfo(appLog).noquote() << QCoreApplication::translate("Application", "Application stopped with exit code %1.").arg(result);
    return result;
}
}

#include "Application.moc"
