#include "core/GroupSummary.h"

#include <QSet>
#include <algorithm>

namespace lhm {
GroupSummary summarizeGroup(const GroupSummaryRule& rule, const QList<GroupSummaryInput>& inputs)
{
    using Strategy = GroupSummaryStrategy;
    GroupSummary result;
    if (rule.strategy == Strategy::None) {
        return result;
    }

    const bool weighted = rule.strategy == Strategy::Average && rule.weight == GroupSummaryWeight::CpuActivity;
    const bool completeWindow = rule.requiredFreshInputs > 0;
    const bool sameWindow = completeWindow || weighted || rule.strategy == Strategy::Sum;
    QSet<SensorId> seen;
    QList<const GroupSummaryInput*> fresh;
    QList<const GroupSummaryInput*> stale;
    bool hadError = false;
    for (const auto& input : inputs) {
        if ((rule.strategy == Strategy::PrimarySensor && input.id != rule.primary) || seen.contains(input.id)) {
            continue;
        }
        seen.insert(input.id);
        ++result.expected;
        if (input.id.quantity != rule.quantity) {
            continue;
        }
        const auto& reading = input.reading;
        if (reading.status == SensorStatus::Error) {
            // Source-wide errors may have no unit or numeric value.
            hadError |= reading.unit.isEmpty() || reading.unit == rule.unit;
            continue;
        }
        if ((reading.status != SensorStatus::Fresh && (completeWindow || reading.status != SensorStatus::Stale))
            || reading.unit != rule.unit || !reading.value || !std::isfinite(*reading.value)) {
            continue;
        }
        const auto& delta = reading.activity;
        if (weighted && (input.window == 0 || !delta || !std::isfinite(delta->busy) || !std::isfinite(delta->total)
                         || delta->busy < 0 || delta->total <= 0 || delta->busy > delta->total)) {
            continue;
        }
        auto& available = reading.status == SensorStatus::Fresh ? fresh : stale;
        available.append(&input);
    }

    const auto& available = fresh.isEmpty() ? stale : fresh;
    if (available.isEmpty()) {
        result.status = hadError ? SensorStatus::Error : SensorStatus::Unavailable;
        return result;
    }

    // Combine synchronized readings only from the most recent compatible window.
    // Expiry changes freshness while retaining the original window.
    const auto window = sameWindow ? (*std::ranges::max_element(available, {}, [](const auto* input) {
        return input->window;
    }))->window : 0;
    auto statisticsWindow = available.first()->window;
    long double value = *available.first()->reading.value;
    long double sum = 0;
    long double total = 0;
    for (const auto* input : available) {
        if (sameWindow && input->window != window) {
            continue;
        }
        ++result.used;
        if (input->window != statisticsWindow) {
            statisticsWindow = 0;
        }
        const auto& reading = input->reading;
        result.inputFault |= reading.inputFault;
        switch (rule.strategy) {
        case Strategy::Average:
            sum += weighted ? reading.activity->busy : *reading.value;
            total += weighted ? reading.activity->total : 1.0L;
            break;
        case Strategy::Sum:
            sum += *reading.value;
            break;
        case Strategy::Maximum: value = std::max(value, static_cast<long double>(*reading.value)); break;
        case Strategy::Minimum: value = std::min(value, static_cast<long double>(*reading.value)); break;
        case Strategy::None:
        case Strategy::PrimarySensor: break;
        }
    }
    if (completeWindow
        && (result.expected != rule.requiredFreshInputs || result.used != rule.requiredFreshInputs || window == 0)) {
        result.status = hadError ? SensorStatus::Error : SensorStatus::Unavailable;
        return result;
    }
    if (rule.strategy == Strategy::Average) {
        value = sum / total * (weighted ? 100.0L : 1.0L);
    }
    if (rule.strategy == Strategy::Sum) {
        value = sum;
    }
    const double displayed = static_cast<double>(value);
    if (!std::isfinite(displayed)) {
        result.status = SensorStatus::Error;
        return result;
    }
    result.value = displayed;
    result.status = fresh.isEmpty() ? SensorStatus::Stale : SensorStatus::Fresh;
    if (rule.strategy != Strategy::PrimarySensor && result.status == SensorStatus::Fresh && !result.partial()) {
        result.statisticsWindow = statisticsWindow;
    }
    return result;
}
}
