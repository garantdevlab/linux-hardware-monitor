#pragma once

#include "app/DiagnosticCpuEnergy.h"

class QString;
class QWidget;

namespace lhm {
class SettingsStore;

[[nodiscard]] QString connectRaplCaption();
[[nodiscard]] QString cpuEnergyPendingText();
[[nodiscard]] QString cpuEnergyResultText(const DiagnosticCpuEnergy& result);
void offerRaplSetup(QWidget& owner, SettingsStore& store, std::function<void()> connectHelper);
// The baseline is collected on a worker, and completion is called on the GUI thread.
void startRaplSetup(QWidget& owner, std::function<QByteArray()> baseline,
                    std::function<void(DiagnosticCpuEnergy)> completion = {});
}
