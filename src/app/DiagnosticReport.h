#pragma once

#include <QByteArray>
#include <QJsonArray>
#include <QJsonDocument>
#include <QList>
#include <QString>
#include <QStringList>
#include <functional>
#include <memory>

namespace lhm {
class MonitoringStatus;
class SensorPanelLayout;
class SensorTreeModel;
class SensorSourceManager;
struct SensorReading;

struct DiagnosticRoots {
    QString sys = QStringLiteral("/sys");
    QString proc = QStringLiteral("/proc");
    QString udev = QStringLiteral("/run/udev/data");
    QString pmFrame = {}; // Explicit fixture publication. Real runs use the service path.
};

enum class DiagnosticSection { Platform, Pci, Storage, Hwmon, Graphics, Network, Battery, Cpu, CpuTime, Powercap, RaplPerf, Sources };
enum class DiagnosticIssueReason { AccessDenied, ReadError, UnrecognizedFormat, DiscoveryError, Unknown };

struct DiagnosticIssue {
    DiagnosticSection section;
    DiagnosticIssueReason reason;
    QString source;

    friend bool operator==(const DiagnosticIssue&, const DiagnosticIssue&) = default;
};

struct DiagnosticReport {
    QByteArray json;
    qsizetype rowCount = 0;
    qsizetype sensorCount = 0;
    qsizetype deviceCount = 0;
    QList<DiagnosticIssue> issues;
    QString hardwarePrefix{};
    QJsonArray sensorVerificationDetails{};

    [[nodiscard]] bool isPartial() const { return !issues.isEmpty(); }
    [[nodiscard]] bool save(const QString& path, QString* error = nullptr) const;
    [[nodiscard]] QByteArray jsonWithVerificationDetails(bool includeComments, bool includeLogs) const;
};

struct DiagnosticSnapshot;

struct PinnacleMemoryProjection {
    bool snapshotMatched = false;
    bool timingRow = false;
    bool multiplierRow = false;
};

[[nodiscard]] PinnacleMemoryProjection verifyMemoryProjection(const DiagnosticSnapshot& snapshot, QStringView expectedDigest = {});
[[nodiscard]] PinnacleMemoryProjection verifyPinnacleMemoryProjection(const DiagnosticSnapshot& snapshot,
                                                                      QStringView expectedDigest);

// Capture model values and display text on the owning thread. The snapshot
// holds no model indexes, borrowed readings, or QObject pointers.
[[nodiscard]] std::shared_ptr<const DiagnosticSnapshot> captureDiagnosticSnapshot(const SensorTreeModel& model,
    const SensorPanelLayout& table, const MonitoringStatus& status, bool experimentalEnabled = false,
    const SensorSourceManager* sourceManager = nullptr, QJsonArray sensorVerifications = {});
[[nodiscard]] QJsonValue diagnosticReadingValue(const SensorReading& reading, const QString& display);
[[nodiscard]] DiagnosticReport buildDiagnosticReport(const DiagnosticSnapshot& snapshot, const DiagnosticRoots& roots = {},
                                                      const std::function<bool()>& cancelled = {});

// Synchronous collector for callers already prepared to wait for inventory.
[[nodiscard]] QJsonDocument collectDiagnosticReport(const SensorTreeModel& model, const SensorPanelLayout& table,
    const MonitoringStatus& status, const DiagnosticRoots& roots = {});
}
