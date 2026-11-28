#pragma once

#include "core/DiagnosticSessionMode.h"

#include <QHash>
#include <QString>
#include <functional>
#include <memory>

class QWidget;

namespace lhm {
struct DiagnosticSnapshot;
class SensorModelCoordinator;

struct HardwareDiagnosticCapability {
    bool canRun = false;
    QString detail;
    bool protectedReads = false;
    bool kernelModules = false;
    bool qualifiedBoardInputs = false;
};

[[nodiscard]] QHash<HardwareDiagnosticAction, HardwareDiagnosticCapability> inspectHardwareDiagnosticCapabilities(
    const QString& applicationDirectory);

void startHardwareDiagnostics(QWidget& owner, SensorModelCoordinator& coordinator, HardwareDiagnosticAction mode,
                              std::function<std::shared_ptr<const DiagnosticSnapshot>()> snapshot,
                              std::function<void(const QString&, const QString&)> result = {},
                              QString outputDirectory = {});
}
