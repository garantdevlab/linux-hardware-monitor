#pragma once

class QApplication;
class QString;

namespace lhm {
struct RenoirReplayArchive;

// Runs the archive in a separate model and event loop. A report path enables
// automatic export and exit after the last frame.
int runRenoirReplay(QApplication& application, const RenoirReplayArchive& archive, const QString& reportPath);
}
