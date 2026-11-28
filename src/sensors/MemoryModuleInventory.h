#pragma once

#include <QByteArray>
#include <QString>
#include <optional>

namespace lhm {
struct MemoryModuleInventory {
    QString summary;
    std::optional<quint32> configuredSpeedMTs = std::nullopt;
};

[[nodiscard]] MemoryModuleInventory parseMemoryModuleInventory(const QByteArray& properties);
[[nodiscard]] MemoryModuleInventory readMemoryModuleInventory();
}
