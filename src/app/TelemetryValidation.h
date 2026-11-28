#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QStringList>
#include <functional>

namespace lhm {
enum class HardwareDiagnosticAction;

struct ValidationGpu {
    QString pciAddress;
    QString vendor;
    QString name;
    QString busyPath;
};
struct ValidationInventory {
    QList<ValidationGpu> gpus;
    QStringList nvmeControllers;
    bool cpuFrequencyReference = false;
    bool wayland = false;
    bool graphicalSession = false;
};
struct ValidationOptions {
    ValidationInventory inventory;
    QString gpu;
    bool sleep = false;
};
enum class ValidationUtilityState { NotRequired, Missing, Unavailable, Ready };
struct ValidationUtility {
    QString name;
    QString executable;
    ValidationUtilityState state;
    QString reason;
    QString package;
    QString detail = {};
    bool blocksAction = false;
};
struct HardwareUtilityOptions {
    bool applicable = false;
    bool protectedReads = false;
    bool kernelModules = false;
    bool qualifiedBoardInputs = false;
};
struct ValidationPreflight {
    QList<ValidationUtility> utilities;
    QString installCommand;
    bool aptSupported = false;
    QStringList turbostatTransport;
    QJsonArray nvmeReads;

    [[nodiscard]] QString executable(const QString& name, bool includeUnavailable = false) const;
};
struct ValidationCommand {
    QJsonObject evidence;
    QByteArray output;
    bool success = false;
};
[[nodiscard]] ValidationInventory discoverValidationInventory();
[[nodiscard]] ValidationPreflight validateUtilities(const ValidationOptions& options);
[[nodiscard]] ValidationPreflight validateArchiveUtilities();
[[nodiscard]] ValidationPreflight validateHardwareUtilities(HardwareDiagnosticAction action, const HardwareUtilityOptions& options);
[[nodiscard]] ValidationCommand runValidationCommand(const QString& program, const QStringList& arguments,
    int timeoutMs, const std::function<bool()>& cancelled = {});
[[nodiscard]] ValidationCommand readValidationCpuReference(const QString& path, const QString& transport,
    const std::function<bool()>& cancelled = {});
[[nodiscard]] QJsonArray readValidationSmartReferences(const QString& path, const QStringList& devices,
    const std::function<bool()>& cancelled = {});
[[nodiscard]] QStringList validationSmartProtectedDevices(const QJsonArray& reads);
[[nodiscard]] QJsonArray mergeValidationSmartReads(QJsonArray ordinary, const QJsonArray& privileged,
    const QString& authorizationError);
void updateValidationSmartUtility(ValidationUtility& utility, const QJsonArray& reads);
[[nodiscard]] QString validationInstallCommand(const QList<ValidationUtility>& utilities, bool aptSupported);
[[nodiscard]] QString validationGraphicsTool(const ValidationInventory& inventory);
}
