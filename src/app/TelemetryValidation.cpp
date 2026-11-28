#include "app/TelemetryValidation.h"
#include "core/DiagnosticSessionMode.h"
#include "sensors/SysfsInput.h"

#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QSysInfo>
#include <algorithm>
#include <chrono>

namespace lhm {
namespace {
using namespace Qt::StringLiterals;

QByteArray read(const QString& path)
{
    return sysfsInput::readFile(path, 1024 * 1024).data.trimmed();
}

qint64 monotonicNs()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

QString aptCandidate(const QString& package)
{
    if (package.isEmpty())
        return {};
    const auto result = runValidationCommand(u"/usr/bin/apt-cache"_s, {u"policy"_s, package}, 1200);
    const QRegularExpression candidate(u"(?:^|\\n)\\s*Candidate:\\s+(\\S+)"_s);
    const auto version = candidate.match(QString::fromUtf8(result.output)).captured(1);
    return version == u"(none)" ? QString{} : version;
}

enum class AptDistribution { Unsupported, Ubuntu, Debian };

AptDistribution aptDistribution()
{
    // /etc/os-release may link to the distribution file under /usr/lib.
    const auto os = read(QFileInfo(u"/etc/os-release"_s).canonicalFilePath()).split('\n');
    if (!QFileInfo(u"/usr/bin/apt-cache"_s).isExecutable() || !QFileInfo(u"/usr/bin/apt"_s).isExecutable())
        return AptDistribution::Unsupported;
    if (os.contains("ID=ubuntu") || os.contains("ID=\"ubuntu\""))
        return AptDistribution::Ubuntu;
    if (os.contains("ID=debian") || os.contains("ID=\"debian\""))
        return AptDistribution::Debian;
    return AptDistribution::Unsupported;
}

ValidationUtility locateUtility(const QString& name, bool required, QString package,
                               const QString& fixedPath = {}, bool blocksAction = false)
{
    ValidationUtility tool{name, {}, ValidationUtilityState::NotRequired, {}, {}, {}, blocksAction};
    if (!required)
        return tool;
    tool.executable = QStandardPaths::findExecutable(fixedPath.isEmpty() ? name : fixedPath);
    if (!tool.executable.isEmpty()) {
        tool.state = ValidationUtilityState::Ready;
        return tool;
    }
    const auto directories = QFile::decodeName(qgetenv("PATH")).split(QDir::listSeparator());
    const bool fileExists = fixedPath.isEmpty()
        ? std::ranges::any_of(directories, [&name](const QString& directory) {
            return QFileInfo(QDir(directory).filePath(name)).isFile();
        }) : QFileInfo(fixedPath).isFile();
    tool.state = fileExists ? ValidationUtilityState::Unavailable : ValidationUtilityState::Missing;
    if (fileExists)
        tool.reason = u"execute_permission"_s;
    else
        tool.package = std::move(package);
    return tool;
}

void verifyPackages(ValidationPreflight& check)
{
    QHash<QString, bool> candidates;
    for (auto& tool : check.utilities) {
        if (tool.state != ValidationUtilityState::Missing)
            continue;
        if (check.aptSupported && !tool.package.isEmpty()) {
            if (!candidates.contains(tool.package))
                candidates.insert(tool.package, !aptCandidate(tool.package).isEmpty());
            if (candidates.value(tool.package))
                continue;
            tool.reason = u"package_unavailable"_s;
        }
        tool.package.clear();
    }
    check.installCommand = validationInstallCommand(check.utilities, check.aptSupported);
    if (!check.installCommand.isEmpty() && !QFileInfo(u"/usr/bin/sudo"_s).isExecutable()
        && QFileInfo(u"/usr/bin/su"_s).isExecutable()) {
        check.installCommand = u"su -c '"_s + check.installCommand.sliced(5) + u'\'';
    }
}

void addArchiveUtilities(ValidationPreflight& check)
{
    check.utilities.append(locateUtility(u"tar"_s, true, u"tar"_s));
    check.utilities.append(locateUtility(u"gzip"_s, true, u"gzip"_s));
}

QString nvidiaPackage()
{
    const auto version = QString::fromLatin1(read(u"/sys/module/nvidia/version"_s));
    const QRegularExpression pattern(u"^(\\d+)\\.\\d+(?:\\.\\d+)?$"_s);
    const auto branch = pattern.match(version).captured(1);
    if (branch.isEmpty())
        return {};
    // Distinguish desktop and server packages using the installed driver.
    QStringList candidates;
    for (const auto& suffix : {QString{}, u"-server"_s}) {
        for (const auto& flavor : {QString{}, u"-open"_s}) {
            const auto driver = u"nvidia-driver-"_s + branch + suffix + flavor;
            const auto result = runValidationCommand(u"/usr/bin/dpkg-query"_s,
                {u"-W"_s, u"-f=${Status} ${Version}"_s, driver}, 700);
            if (result.success && result.output.startsWith("install ok installed ")
                && result.output.contains(version.toLatin1())) {
                const auto name = u"nvidia-utils-"_s + branch + suffix;
                if (!candidates.contains(name))
                    candidates.append(name);
            }
        }
    }
    if (candidates.size() != 1)
        return {};
    auto packageVersion = aptCandidate(candidates.front());
    if (const auto epoch = packageVersion.indexOf(u':'); epoch >= 0)
        packageVersion = packageVersion.sliced(epoch + 1);
    const auto revision = packageVersion.indexOf(u'-');
    const auto upstream = revision >= 0 ? packageVersion.first(revision) : packageVersion;
    return upstream == version ? candidates.front() : QString{};
}
}

ValidationInventory discoverValidationInventory()
{
    ValidationInventory inventory;
    inventory.wayland = !qEnvironmentVariableIsEmpty("WAYLAND_DISPLAY");
    inventory.graphicalSession = inventory.wayland || !qEnvironmentVariableIsEmpty("DISPLAY");
    const QDir pci(u"/sys/bus/pci/devices"_s);
    for (const auto& name : pci.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name)) {
        const auto path = pci.filePath(name);
        if (!read(path + u"/class"_s).startsWith("0x03") ||
            QFileInfo(path + u"/driver"_s).canonicalFilePath().isEmpty())
            continue;
        const auto vendor = QString::fromLatin1(read(path + u"/vendor"_s));
        inventory.gpus.append({name, vendor, name + u" · "_s
            + QString::fromLatin1(read(path + u"/device"_s)), path + u"/gpu_busy_percent"_s});
    }
    const QDir nvme(u"/sys/class/nvme"_s);
    const QRegularExpression controller(u"^nvme[0-9]+$"_s);
    for (const auto& name : nvme.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name)) {
        if (controller.match(name).hasMatch())
            inventory.nvmeControllers.append(u"/dev/"_s + name);
    }
    inventory.cpuFrequencyReference = QFileInfo::exists(u"/sys/bus/event_source/devices/msr/events/aperf"_s)
        || read(u"/proc/cpuinfo"_s).contains(" aperfmperf ");
    return inventory;
}

QString validationGraphicsTool(const ValidationInventory& inventory)
{
    return inventory.wayland ? u"glmark2-wayland"_s : u"glmark2"_s;
}

ValidationCommand runValidationCommand(const QString& program, const QStringList& arguments, int timeoutMs,
                                      const std::function<bool()>& cancelled)
{
    QProcess process;
    auto environment = QProcessEnvironment::systemEnvironment();
    environment.insert(u"LC_ALL"_s, u"C"_s);
    process.setProcessEnvironment(environment);
    const auto start = monotonicNs();
    const auto utc = QDateTime::currentDateTimeUtc();
    QElapsedTimer elapsed;
    elapsed.start();
    if (!program.isEmpty())
        process.start(program, arguments, QIODevice::ReadOnly);
    while (process.state() != QProcess::NotRunning && elapsed.elapsed() < timeoutMs
           && !(cancelled && cancelled()))
        process.waitForFinished(50);
    const bool interrupted = process.state() != QProcess::NotRunning;
    if (interrupted) {
        process.terminate();
        if (!process.waitForFinished(250)) {
            process.kill();
            process.waitForFinished(500);
        }
    }
    constexpr qsizetype limit = 256 * 1024;
    const auto output = process.readAllStandardOutput().left(limit);
    const auto error = process.readAllStandardError().left(limit);
    const bool ran = !program.isEmpty() && process.error() != QProcess::FailedToStart;
    const bool success = ran && !interrupted && process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0;
    return {{{u"program"_s, program}, {u"arguments"_s, QJsonArray::fromStringList(arguments)},
        {u"started_utc"_s, utc.toString(Qt::ISODateWithMs)}, {u"start_monotonic_ns"_s, QString::number(start)},
        {u"end_monotonic_ns"_s, QString::number(monotonicNs())},
        {u"status"_s, program.isEmpty() ? u"missing"_s : !ran ? u"start_failed"_s
                      : interrupted ? u"interrupted"_s : success ? u"read"_s : u"unavailable"_s},
        {u"exit_code"_s, ran ? QJsonValue(process.exitCode()) : QJsonValue(QJsonValue::Null)},
        {u"stdout"_s, QString::fromUtf8(output)}, {u"stderr"_s, QString::fromUtf8(error)}}, output, success};
}

namespace {
QString smartJsonError(const QByteArray& output)
{
    return QJsonDocument::fromJson(output).object().value(u"error"_s).toString().trimmed();
}

QString failureDetail(const QJsonObject& result)
{
    auto error = result.value(u"stderr"_s).toString();
    static const QRegularExpression color(u"\\x1b\\[[0-?]*[ -/]*[@-~]"_s);
    error.remove(color);
    const auto lines = error.split(u'\n', Qt::SkipEmptyParts);
    for (const auto& line : lines) {
        if (line.contains(u"denied", Qt::CaseInsensitive)
            || line.contains(u"failed", Qt::CaseInsensitive) || line.contains(u"No such", Qt::CaseInsensitive))
            return line.trimmed().left(240);
    }
    if (!lines.isEmpty())
        return lines.front().trimmed().left(240);
    return result.value(u"status"_s).toString() + u" (exit "_s
        + QString::number(result.value(u"exit_code"_s).toInt(-1)) + u')';
}
}

ValidationCommand readValidationCpuReference(const QString& path, const QString& transport,
    const std::function<bool()>& cancelled)
{
    return runValidationCommand(path, {u"--quiet"_s, u"--interval"_s, u"1"_s, u"--num_iterations"_s, u"1"_s,
        u"--enable"_s, u"Time_Of_Day_Seconds,usec"_s,
        u"--show"_s, u"CPU,Avg_MHz,Bzy_MHz,Busy%,Time_Of_Day_Seconds,usec"_s, transport}, 3000, cancelled);
}

QJsonArray readValidationSmartReferences(const QString& path, const QStringList& devices,
    const std::function<bool()>& cancelled)
{
    QJsonArray reads;
    for (const auto& device : devices) {
        if (cancelled && cancelled())
            break;
        auto result = runValidationCommand(path, {u"smart-log"_s, device, u"--output-format=json"_s}, 2000, cancelled);
        auto& evidence = result.evidence;
        evidence.insert(u"authorization"_s, u"unprivileged"_s);
        evidence.insert(u"device"_s, device);
        const auto name = QFileInfo(device).fileName();
        evidence.insert(u"pci_address"_s, QFileInfo(QFileInfo(u"/sys/class/nvme/"_s + name
            + u"/device"_s).canonicalFilePath()).fileName());
        if (result.success && QJsonDocument::fromJson(result.output).object().isEmpty()) {
            evidence.insert(u"status"_s, u"invalid_output"_s);
        } else if (evidence.value(u"status"_s).toString() == u"unavailable") {
            // nvme-cli in JSON mode can write the device error to stdout and usage to stderr.
            const auto error = smartJsonError(result.output) + u'\n' + evidence.value(u"stderr"_s).toString();
            if (error.contains(u"permission denied", Qt::CaseInsensitive)
                || error.contains(u"operation not permitted", Qt::CaseInsensitive)
                || error.contains(u"access denied", Qt::CaseInsensitive))
                evidence.insert(u"status"_s, u"permission_denied"_s);
        }
        reads.append(evidence);
    }
    return reads;
}

QStringList validationSmartProtectedDevices(const QJsonArray& reads)
{
    QStringList devices;
    for (const auto& item : reads) {
        const auto row = item.toObject();
        if (row.value(u"status"_s).toString() == u"permission_denied")
            devices.append(row.value(u"device"_s).toString());
    }
    return devices;
}

QJsonArray mergeValidationSmartReads(QJsonArray ordinary, const QJsonArray& privileged, const QString& authorizationError)
{
    for (auto item : ordinary) {
        auto row = item.toObject();
        if (row.value(u"status"_s).toString() != u"permission_denied")
            continue;
        const auto device = row.value(u"device"_s);
        const auto match = std::ranges::find_if(privileged, [&device](const auto& attempt) {
            return attempt.toObject().value(u"device"_s) == device;
        });
        if (match != privileged.end()) {
            auto approved = match->toObject();
            approved.insert(u"unprivileged_attempt"_s, row);
            item = approved;
        } else if (!authorizationError.isEmpty()) {
            row.insert(u"polkit_detail"_s, authorizationError);
            item = row;
        }
    }
    return ordinary;
}

void updateValidationSmartUtility(ValidationUtility& utility, const QJsonArray& reads)
{
    QStringList failures;
    bool available = false;
    bool incompatible = false;
    bool accessLimited = false;
    for (const auto& item : reads) {
        const auto row = item.toObject();
        const auto status = row.value(u"status"_s).toString();
        if (status == u"read") {
            available = true;
            continue;
        }
        incompatible |= status == u"invalid_output";
        accessLimited |= status == u"permission_denied";
        const auto device = row.value(u"device"_s).toString();
        const auto authorization = row.value(u"polkit_detail"_s).toString();
        auto detail = smartJsonError(row.value(u"stdout"_s).toString().toUtf8());
        if (detail.startsWith(device + u':'))
            detail = detail.sliced(device.size() + 1).trimmed();
        if (detail.isEmpty())
            detail = status == u"invalid_output" ? u"nvme did not return SMART JSON"_s : failureDetail(row);
        detail = detail.left(240);
        if (!authorization.isEmpty())
            detail += u" · "_s + authorization;
        failures.append(device + u" · "_s + detail);
    }
    utility.state = available ? ValidationUtilityState::Ready : ValidationUtilityState::Unavailable;
    utility.reason = available ? QString{} : incompatible && !accessLimited ? u"incompatible_output"_s : u"device_access"_s;
    utility.detail = failures.join(u'\n');
}

QString validationInstallCommand(const QList<ValidationUtility>& utilities, bool aptSupported)
{
    if (!aptSupported)
        return {};
    static const QRegularExpression packageName(u"^[a-z0-9][a-z0-9+.-]+$"_s);
    QStringList packages;
    for (const auto& tool : utilities) {
        if (tool.state == ValidationUtilityState::Missing && packageName.match(tool.package).hasMatch()
            && !packages.contains(tool.package))
            packages.append(tool.package);
    }
    return packages.isEmpty() ? QString{} : u"sudo apt install "_s + packages.join(u' ');
}

QString ValidationPreflight::executable(const QString& name, bool includeUnavailable) const
{
    for (const auto& tool : utilities) {
        if (tool.name == name && (tool.state == ValidationUtilityState::Ready
            || (includeUnavailable && tool.state == ValidationUtilityState::Unavailable)))
            return tool.executable;
    }
    return {};
}

ValidationPreflight validateUtilities(const ValidationOptions& options)
{
    ValidationPreflight check;
    const auto distribution = aptDistribution();
    check.aptSupported = distribution != AptDistribution::Unsupported;
    const auto gpu = std::ranges::find_if(options.inventory.gpus, [&](const auto& adapter) {
        return adapter.pciAddress == options.gpu;
    });
    const bool nvidia = gpu != options.inventory.gpus.cend() && gpu->vendor == u"0x10de";
    const bool amd = gpu != options.inventory.gpus.cend() && gpu->vendor == u"0x1002";
    const auto nvidiaCount = std::ranges::count_if(options.inventory.gpus, [](const auto& adapter) {
        return adapter.vendor == u"0x10de";
    });
    const auto turboPackage = distribution == AptDistribution::Debian ? u"linux-cpupower"_s
        : u"linux-tools-"_s + QSysInfo::kernelVersion();
    auto turbo = locateUtility(u"turbostat"_s, options.inventory.cpuFrequencyReference, turboPackage);
    if (turbo.state == ValidationUtilityState::Missing && distribution == AptDistribution::Debian)
        turbo = locateUtility(u"turbostat"_s, true, turboPackage, u"/usr/sbin/turbostat"_s);
    auto nvme = locateUtility(u"nvme"_s, !options.inventory.nvmeControllers.isEmpty(), u"nvme-cli"_s);
    const auto glmarkName = validationGraphicsTool(options.inventory);
    const bool graphicsRoute = options.inventory.graphicalSession && gpu != options.inventory.gpus.cend()
        && (options.inventory.gpus.size() == 1 || amd || (nvidia && nvidiaCount == 1));
    const auto glmarkPackage = options.inventory.wayland ? glmarkName : u"glmark2-x11"_s;
    auto glmark = locateUtility(glmarkName, graphicsRoute, glmarkPackage);
    if (!graphicsRoute && gpu != options.inventory.gpus.cend()) {
        glmark.state = ValidationUtilityState::Unavailable;
        glmark.reason = options.inventory.graphicalSession ? u"graphics_adapter_unselectable"_s : u"graphics_session_required"_s;
    }
    auto smi = locateUtility(u"nvidia-smi"_s, nvidia, {});
    if (smi.state == ValidationUtilityState::Missing && distribution == AptDistribution::Ubuntu)
        smi.package = nvidiaPackage();

    if (!turbo.executable.isEmpty()) {
        bool wrongKernel = false;
        bool incompatible = false;
        bool metadataOnly = false;
        turbo.state = ValidationUtilityState::Unavailable;
        QStringList failures;
        for (const auto& transport : {u"--no-perf"_s, u"--no-msr"_s}) {
            const auto result = readValidationCpuReference(turbo.executable, transport);
            wrongKernel |= result.evidence.value(u"stdout"_s).toString().contains(u"not found for kernel")
                || result.evidence.value(u"stderr"_s).toString().contains(u"not found for kernel");
            if (result.success && result.output.contains("Bzy_MHz")) {
                turbo.state = ValidationUtilityState::Ready;
                check.turbostatTransport = {transport};
                break;
            }
            // Without counter access, turbostat can succeed while returning only timing and CPU IDs.
            const auto columns = result.output.left(result.output.indexOf('\n')).simplified().split(' ');
            metadataOnly |= result.success && columns.contains("CPU")
                && columns.contains("Time_Of_Day_Seconds") && columns.contains("usec");
            incompatible |= result.success;
            const auto detail = result.success ? u"turbostat did not return Bzy_MHz"_s : failureDetail(result.evidence);
            if (!failures.contains(detail))
                failures.append(detail);
        }
        if (turbo.state == ValidationUtilityState::Unavailable) {
            turbo.reason = incompatible && !metadataOnly ? u"incompatible_output"_s : u"counter_access"_s;
            turbo.detail = failures.join(u" / "_s);
            if (wrongKernel) {
                turbo.state = ValidationUtilityState::Missing;
                turbo.reason = u"kernel_payload_missing"_s;
                turbo.package = turboPackage;
            }
        }
    }
    if (!nvme.executable.isEmpty()) {
        check.nvmeReads = readValidationSmartReferences(nvme.executable, options.inventory.nvmeControllers);
        updateValidationSmartUtility(nvme, check.nvmeReads);
    }
    if (!glmark.executable.isEmpty()) {
        const auto result = runValidationCommand(glmark.executable, {u"--help"_s}, 800);
        if (!result.success) {
            glmark.state = ValidationUtilityState::Unavailable;
            glmark.reason = u"incompatible_output"_s;
            glmark.detail = failureDetail(result.evidence);
        }
    }
    if (!smi.executable.isEmpty()) {
        const auto result = runValidationCommand(smi.executable, {u"-i"_s, options.gpu,
            u"--query-gpu=uuid"_s, u"--format=csv,noheader"_s}, 1000);
        if (!result.success || !result.output.trimmed().startsWith("GPU-")) {
            smi.state = ValidationUtilityState::Unavailable;
            smi.reason = u"driver_access"_s;
            smi.detail = failureDetail(result.evidence);
        }
    }

    check.utilities = {turbo, nvme, glmark, smi};
    const bool protectedCpu = turbo.reason == u"counter_access"
        && (turbo.executable == u"/usr/bin/turbostat" || turbo.executable == u"/usr/sbin/turbostat");
    if (protectedCpu || !validationSmartProtectedDevices(check.nvmeReads).isEmpty())
        check.utilities.append(locateUtility(u"pkexec"_s, true, u"pkexec"_s, u"/usr/bin/pkexec"_s));
    if (protectedCpu)
        check.utilities.append(locateUtility(u"setpriv"_s, true, u"util-linux"_s, u"/usr/bin/setpriv"_s));
    addArchiveUtilities(check);
    verifyPackages(check);
    return check;
}

ValidationPreflight validateArchiveUtilities()
{
    ValidationPreflight check;
    check.aptSupported = aptDistribution() != AptDistribution::Unsupported;
    addArchiveUtilities(check);
    verifyPackages(check);
    return check;
}

ValidationPreflight validateHardwareUtilities(HardwareDiagnosticAction action, const HardwareUtilityOptions& options)
{
    ValidationPreflight check;
    check.aptSupported = aptDistribution() != AptDistribution::Unsupported;
    auto python = locateUtility(u"python3"_s, true, u"python3"_s, u"/usr/bin/python3"_s, true);
    if (!options.applicable && python.state == ValidationUtilityState::Ready)
        return check;
    check.utilities.append(std::move(python));
    if (!options.applicable) {
        verifyPackages(check);
        return check;
    }

    using enum HardwareDiagnosticAction;
    const bool service = action == StartPinnaclePower || action == StopPinnaclePower;
    const auto add = [&check](const QString& name, const QString& package, const QString& path, bool blocksAction = false) {
        check.utilities.append(locateUtility(name, true, package, path, blocksAction));
    };
    if (!service)
        addArchiveUtilities(check);
    if (service || options.protectedReads)
        add(u"pkexec"_s, u"pkexec"_s, u"/usr/bin/pkexec"_s, service);
    if (service) {
        add(u"systemctl"_s, u"systemd"_s, u"/usr/bin/systemctl"_s, true);
        if (!QFileInfo(u"/run/systemd/system"_s).isDir()) {
            auto& systemctl = check.utilities.last();
            systemctl.state = ValidationUtilityState::Unavailable;
            systemctl.reason = u"system_manager_required"_s;
        }
    }
    if (options.kernelModules) {
        for (const auto& name : {u"insmod"_s, u"rmmod"_s})
            add(name, u"kmod"_s, u"/usr/sbin/"_s + name);
        if (action != MemoryTimings)
            add(u"modprobe"_s, u"kmod"_s, u"/usr/sbin/modprobe"_s);
    }
    if (action == BoardSensors) {
        add(u"sensors"_s, u"lm-sensors"_s, u"/usr/bin/sensors"_s);
        add(u"modinfo"_s, u"kmod"_s, u"/usr/sbin/modinfo"_s);
        if (options.protectedReads)
            add(u"dmidecode"_s, u"dmidecode"_s, u"/usr/sbin/dmidecode"_s);
        if (options.qualifiedBoardInputs) {
            add(u"stress-ng"_s, u"stress-ng"_s, u"/usr/bin/stress-ng"_s);
            add(u"timeout"_s, u"coreutils"_s, u"/usr/bin/timeout"_s);
        }
    }
    if (options.protectedReads && (action == BoardSensors || (options.kernelModules && !service)))
        add(u"journalctl"_s, u"systemd"_s, u"/usr/bin/journalctl"_s);
    verifyPackages(check);
    return check;
}
}
