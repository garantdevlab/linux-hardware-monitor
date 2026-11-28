#include "app/DiagnosticLoadPhases.h"

#include <QJsonArray>
#include <QMap>
#include <algorithm>
#include <cmath>
#include <limits>

namespace lhm::diagnostics {
namespace {
using namespace Qt::StringLiterals;
constexpr qsizetype minimumSamples = 3;
constexpr double highBackground = 70;
constexpr double minimumGrowth = 15;

struct Series {
    QList<double> values;
    qsizetype unavailable = 0;
    qsizetype outside = 0;

    void add(const QJsonObject& reading, bool inWindow, double scale = 1, double limit = std::numeric_limits<double>::max(),
             const QString& field = u"value"_s)
    {
        const auto value = reading.value(field).toDouble(-1);
        if (reading.value(u"status"_s) != u"read"_s || !std::isfinite(value) || value < 0 || value > limit) {
            ++unavailable;
        } else if (!inWindow) {
            ++outside;
        } else {
            values.append(value * scale);
        }
    }

    QJsonObject summary() const
    {
        QJsonArray observations;
        for (const double value : values) {
            observations.append(value);
        }
        QJsonObject result{{u"values"_s, observations}, {u"valid_count"_s, values.size()},
            {u"unavailable_count"_s, unavailable}, {u"outside_window_count"_s, outside}};
        if (!values.isEmpty()) {
            auto sorted = values;
            std::ranges::sort(sorted);
            result.insert(u"minimum"_s, sorted.front());
            result.insert(u"maximum"_s, sorted.back());
            result.insert(u"median"_s, (sorted[(sorted.size() - 1) / 2] + sorted[sorted.size() / 2]) / 2);
        }
        return result;
    }
};

struct Readings {
    Series busy, clock, metricsClock, apu;
    QMap<int, Series> raplPackage;
};

Readings readings(const QJsonObject& phase)
{
    Readings result;
    for (const auto& entry : phase.value(u"samples"_s).toArray()) {
        const auto sample = entry.toObject();
        const auto inWindow = [&](const QJsonObject& channel) {
            return channel.value(u"during_work"_s).toBool(sample.value(u"during_work"_s).toBool());
        };
        const auto busy = sample.value(u"gpu_busy_percent"_s).toObject();
        const auto clock = sample.value(u"gpu_core_frequency"_s).toObject();
        const auto metrics = sample.value(u"gpu_metrics"_s).toObject();
        const auto apu = sample.value(u"apu_power"_s).toObject();
        result.busy.add(busy, inWindow(busy), 1, 100);
        result.clock.add(clock, inWindow(clock), 1e-6);
        result.metricsClock.add(metrics.value(u"fields"_s).toObject().value(u"current_gfxclk"_s).toObject(),
                                inWindow(metrics), 1, 65534, u"raw"_s);
        result.apu.add(apu, inWindow(apu), 1e-6);
        for (const auto& item : sample.value(u"rapl"_s).toObject().value(u"domains"_s).toArray()) {
            const auto record = item.toObject();
            const auto domain = record.value(u"domain"_s).toObject();
            const auto package = domain.value(u"package"_s).toInt(-1);
            if (domain.value(u"scope"_s) == u"package"_s && package >= 0) {
                result.raplPackage[package].add(record, record.value(u"during_work"_s).toBool(), 1,
                    std::numeric_limits<double>::max(), u"average_watts"_s);
            }
        }
    }
    return result;
}

QJsonObject summarize(const Series& background, const Series& loaded, const QString& unit, const QString& source)
{
    auto result = QJsonObject{{u"background"_s, background.summary()}, {u"sustained_load"_s, loaded.summary()},
                              {u"unit"_s, unit}, {u"source"_s, source}};
    if (!background.values.isEmpty() && !loaded.values.isEmpty()) {
        result.insert(u"median_delta"_s, result.value(u"sustained_load"_s).toObject().value(u"median"_s).toDouble()
            - result.value(u"background"_s).toObject().value(u"median"_s).toDouble());
    }
    return result;
}

QString insufficientSamples(const Series& background, const Series& loaded)
{
    return background.values.size() < minimumSamples ? u"insufficient_background_samples"_s
        : loaded.values.size() < minimumSamples ? u"insufficient_load_samples"_s : QString{};
}

QJsonObject response(const Series& background, const Series& loaded, const QString& unit, const QString& source,
                     double absoluteThreshold, bool completed)
{
    auto result = summarize(background, loaded, unit, source);
    const auto baseline = result.value(u"background"_s).toObject().value(u"median"_s).toDouble();
    const auto threshold = std::max(absoluteThreshold, baseline * 0.05);
    result.insert(u"minimum_samples_per_phase"_s, minimumSamples);
    result.insert(u"noticeable_median_delta"_s, threshold);
    const auto reason = completed ? insufficientSamples(background, loaded) : u"sustained_work_incomplete"_s;
    if (!reason.isEmpty()) {
        result.insert(u"status"_s, u"inconclusive"_s);
        result.insert(u"reason"_s, reason);
    } else {
        const auto delta = result.value(u"median_delta"_s).toDouble();
        result.insert(u"status"_s, delta >= threshold ? u"increased"_s
                      : delta <= -threshold ? u"decreased"_s : u"no_notable_change"_s);
    }
    return result;
}
}

QJsonObject compareRadeonPhases(const QJsonObject& background, const QJsonObject& loaded, bool completed)
{
    const auto idle = readings(background);
    const auto steady = readings(loaded);
    auto activity = summarize(idle.busy, steady.busy, u"%"_s, u"amdgpu_gpu_busy_percent"_s);
    const auto idleMedian = activity.value(u"background"_s).toObject().value(u"median"_s).toDouble();
    const auto votes = std::ranges::count_if(steady.busy.values, [&](double value) { return value >= idleMedian + minimumGrowth; });
    const auto required = std::max(minimumSamples, steady.busy.values.size() / 2 + 1);
    activity.insert(u"criteria"_s, QJsonObject{{u"minimum_samples_per_phase"_s, minimumSamples},
        {u"maximum_background_median_exclusive_percent"_s, highBackground},
        {u"minimum_median_increase_percentage_points"_s, minimumGrowth},
        {u"samples_above_background_threshold"_s, votes}, {u"required_samples_above_threshold"_s, required}});
    auto reason = completed ? insufficientSamples(idle.busy, steady.busy) : u"sustained_work_incomplete"_s;
    if (reason.isEmpty() && idleMedian >= highBackground) {
        reason = u"high_background_activity"_s;
    }
    if (!reason.isEmpty()) {
        activity.insert(u"status"_s, u"inconclusive"_s);
        activity.insert(u"reason"_s, reason);
    } else if (activity.value(u"median_delta"_s).toDouble() >= minimumGrowth && votes >= required) {
        activity.insert(u"status"_s, u"confirmed"_s);
    } else {
        activity.insert(u"status"_s, u"not_detected"_s);
        activity.insert(u"reason"_s, u"no_sustained_busy_increase"_s);
    }

    const bool useMetrics = !insufficientSamples(idle.clock, steady.clock).isEmpty()
        && insufficientSamples(idle.metricsClock, steady.metricsClock).isEmpty();
    auto frequency = useMetrics
        ? response(idle.metricsClock, steady.metricsClock, u"MHz"_s, u"amdgpu_gpu_metrics_current_gfxclk"_s, 25, completed)
        : response(idle.clock, steady.clock, u"MHz"_s, u"amdgpu_hwmon_freq1_input"_s, 25, completed);
    auto apu = response(idle.apu, steady.apu, u"W"_s, u"amdgpu_hwmon_power1_input"_s, 1, completed);
    apu.insert(u"scope"_s, u"apu_package"_s);
    QMap<int, std::pair<Series, Series>> packages;
    for (auto it = idle.raplPackage.cbegin(); it != idle.raplPackage.cend(); ++it) {
        packages[it.key()].first = it.value();
    }
    for (auto it = steady.raplPackage.cbegin(); it != steady.raplPackage.cend(); ++it) {
        packages[it.key()].second = it.value();
    }
    QJsonArray rapl;
    for (auto it = packages.cbegin(); it != packages.cend(); ++it) {
        auto package = response(it->first, it->second, u"W"_s, u"rapl_helper_ipc"_s, 1, completed);
        package.insert(u"package"_s, it.key());
        rapl.append(package);
    }
    return {{u"activity_growth"_s, activity}, {u"sensor_response"_s, QJsonObject{
        {u"gpu_core_frequency"_s, frequency}, {u"apu_package_power"_s, apu},
        {u"rapl_cpu_package_power"_s, QJsonObject{{u"status"_s, rapl.isEmpty() ? u"unavailable"_s : u"recorded"_s},
                                                  {u"packages"_s, rapl}}}}}};
}
}
