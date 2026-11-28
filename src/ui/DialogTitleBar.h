#pragma once

class QAbstractButton;
class QDialog;

namespace lhm {
void installDialogTitleBar(QDialog& dialog, bool windowControls = false, QAbstractButton* closeGate = nullptr);
void installSettingsModalTitleBar(QDialog& dialog);
}
