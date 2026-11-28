#pragma once

#include <QJsonObject>

namespace lhm::smu {
struct PmTable;
namespace pm {
struct Format;
}
}

namespace lhm::diagnostics {
// Uses the catalog format matched to the decoded Vermeer table.
// Keeps the fixture's one-based CCD names and zero-based physical SMU core slots.
[[nodiscard]] QJsonObject serializePmDecoded(const smu::PmTable& table, const smu::pm::Format& format);
}
