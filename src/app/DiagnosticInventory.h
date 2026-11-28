#pragma once

#include "app/DiagnosticReport.h"
#include "core/SensorTypes.h"

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QRegularExpression>

namespace lhm { struct CpuPlatformSnapshot; }

namespace lhm::diagnostics {
// These bindings are used only during collection. Only the assigned report IDs
// cross the JSON boundary.
struct RowBinding {
    QString reportId;
    SensorId sensor;
    QString component;
    QString attribute;
    QString pciAddress;
};

class ReportText {
public:
    ReportText();
    void exclude(const QString& value);
    [[nodiscard]] QString clean(const QString& value) const;

private:
    QList<QRegularExpression> m_private;
};

struct Inventory {
    QJsonObject platform;
    QJsonArray devices;
    QJsonArray channels;
    QJsonObject sections;
    QHash<QString, QString> devicesByRow;
    QHash<QString, QString> storageDevicesByComponent;
    QList<DiagnosticIssue> issues;
};

[[nodiscard]] QJsonValue unsignedValue(quint64 value);
[[nodiscard]] QJsonObject collectDiagnosticPlatformIdentity(const DiagnosticRoots& roots = {});
[[nodiscard]] Inventory collectInventory(const DiagnosticRoots& roots, const QList<RowBinding>& rows,
                                         const CpuPlatformSnapshot& snapshot, ReportText& text,
                                         const std::function<bool()>& cancelled);
}
