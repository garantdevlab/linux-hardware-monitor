#pragma once

#include "core/SensorTypes.h"

namespace lhm {
enum class GroupSummaryStrategy { None, PrimarySensor, Average, Maximum, Minimum, Sum };
enum class GroupSummaryWeight { Equal, CpuActivity };

struct GroupSummaryRule {
    GroupSummaryStrategy strategy = GroupSummaryStrategy::None;
    QString quantity;
    QString unit;
    LocalizedText description = {};
    std::optional<SensorId> primary = std::nullopt;
    GroupSummaryWeight weight = GroupSummaryWeight::Equal;
    qsizetype requiredFreshInputs = 0; // When set, require this many contributors from one fresh window.

    friend bool operator==(const GroupSummaryRule&, const GroupSummaryRule&) = default;
};

struct GroupSummaryInput {
    SensorId id;
    SensorReading reading = {};
    quint64 window = 0; // A publication window, retained when a reading expires.
};

struct GroupSummary {
    std::optional<double> value;
    SensorStatus status = SensorStatus::Unavailable;
    qsizetype used = 0;
    qsizetype expected = 0;
    bool inputFault = false;
    quint64 statisticsWindow = 0; // Nonzero only for a complete fresh aggregate from one window.

    [[nodiscard]] bool partial() const { return value && used < expected; }
};

[[nodiscard]] GroupSummary summarizeGroup(const GroupSummaryRule& rule, const QList<GroupSummaryInput>& inputs);
}
