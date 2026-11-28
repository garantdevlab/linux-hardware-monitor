#pragma once

#include <QJsonArray>
#include <QString>

namespace lhm::diagnostics {
[[nodiscard]] QJsonArray intelInterfaceMetadata(const QString& sysRoot);
}
