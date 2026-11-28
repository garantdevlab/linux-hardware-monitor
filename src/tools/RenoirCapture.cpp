// Passive companion for the Renoir v2.2 audit. Uses the application's decoder
// and persistent RAPL source. One gpu_metrics read supplies an entire sample.
#include "sensors/HardwareComponentDiscovery.h"
#include "sensors/RaplIpcClient.h"
#include "sensors/RaplPowerSource.h"
#include "sensors/RenoirGpuMetricsSource.h"
#include "sensors/SysfsInput.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSysInfo>
#include <QThread>
#include <QVersionNumber>
#include <array>
#include <cstdio>
#include <ctime>
#include <unistd.h>

namespace {
using namespace lhm;
using namespace Qt::StringLiterals;
namespace metrics = amdGpuMetrics;
constexpr int samplesPerRun = 12;

qint64 now(clockid_t clock)
{
    timespec t{};
    if (::clock_gettime(clock, &t) != 0)
        qFatal("Required Linux clock unavailable");
    return t.tv_sec * 1'000'000'000LL + t.tv_nsec;
}

QString text(const QString& path)
{
    return QString::fromUtf8(sysfsInput::readFile(path, 4096).data.trimmed());
}

QJsonObject attribute(const QString& path)
{
    const auto begin = now(CLOCK_MONOTONIC);
    const auto input = sysfsInput::readFile(path, 4096);
    QJsonObject result{{"start_mono_ns", begin}, {"end_mono_ns", now(CLOCK_MONOTONIC)}};
    if (input.status == SensorStatus::Fresh)
        result["text"] = QString::fromUtf8(input.data.trimmed());
    else
        result["errno"] = input.errorNumber;
    return result;
}

bool guiRunning()
{
    for (const auto& process : QDir(u"/proc"_s).entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        bool numeric;
        (void)process.toInt(&numeric);
        if (numeric && text(u"/proc/"_s + process + u"/comm") == u"linux-hw-monito") {
            // comm is truncated to 15 bytes and also matches auxiliary tools.
            const auto exe = QFileInfo(u"/proc/"_s + process + u"/exe").symLinkTarget();
            if (exe.isEmpty() || QFileInfo(exe).fileName().section(u' ', 0, 0) == u"linux-hw-monitor")
                return true;
        }
    }
    return false;
}

constexpr std::array selected{
    metrics::Field::AverageSocketPower, metrics::Field::AverageCpuPower, metrics::Field::AverageSocPower,
    metrics::Field::AverageCorePower, metrics::Field::AverageUclk, metrics::Field::AverageFclk,
    metrics::Field::CurrentUclk, metrics::Field::CurrentFclk
};

QJsonObject fieldMap()
{
    QJsonObject result;
    for (auto field : selected) {
        const auto& info = metrics::fields()[static_cast<size_t>(field)];
        result[info.name.toString()] = QJsonObject{{"offset", info.offset}, {"width", info.width},
            {"count", info.count}, {"raw_unit", info.rawUnit.toString()}, {"unit", info.unit.toString()},
            {"divisor", info.divisor}, {"populated_by_driver", info.publishedByRenoir}};
    }
    result["system_clock_counter"] = QJsonObject{{"offset", 32}, {"width", 8}, {"unit", "ns CLOCK_BOOTTIME"}};
    return result;
}

QJsonObject decodeRead(const sysfsInput::Input& input, qint64 before, qint64 after,
    std::optional<quint64>& lastFresh)
{
    QJsonObject result{{"start_boot_ns", before}, {"end_boot_ns", after}};
    if (input.status != SensorStatus::Fresh) {
        result["status"] = "read_error";
        result["errno"] = input.errorNumber;
        return result;
    }
    result["raw_hex"] = QString::fromLatin1(input.data.toHex());
    const auto frame = metrics::decode(input.data);
    if (frame.header) {
        result["size"] = frame.header->size;
        result["format_revision"] = frame.header->format;
        result["content_revision"] = frame.header->content;
    }
    if (frame.status != metrics::Status::Valid) {
        result["status"] = "invalid_size_or_revision";
        return result;
    }
    const auto stamp = frame.boottimeNs();
    if (stamp)
        result["stamp_boot_ns"] = QString::number(*stamp);
    const bool fresh = stamp && *stamp >= quint64(before) && *stamp <= quint64(after)
        && quint64(after) - *stamp <= 2'000'000'000ULL && (!lastFresh || *stamp > *lastFresh);
    if (fresh)
        lastFresh = stamp;
    result["status"] = fresh ? "fresh" : "stale_or_invalid_timestamp";
    QJsonObject raw, decoded;
    for (auto field : selected) {
        const auto& info = metrics::fields()[static_cast<size_t>(field)];
        QJsonArray integers, values;
        for (int slot = 0; slot < info.count; ++slot) {
            integers.append(static_cast<int>(*frame.raw(field, slot)));
            const auto value = frame.value(field, slot);
            values.append(value ? QJsonValue(*value) : QJsonValue(QJsonValue::Null));
        }
        raw[info.name.toString()] = info.count == 1 ? integers.first() : QJsonValue(integers);
        decoded[info.name.toString()] = info.count == 1 ? values.first() : QJsonValue(values);
    }
    result["raw"] = raw;
    result["decoded"] = decoded;
    return result;
}

QJsonObject readMetrics(const QString& device, std::optional<quint64>& lastFresh)
{
    const auto mono = now(CLOCK_MONOTONIC);
    const auto before = now(CLOCK_BOOTTIME);
    const auto input = sysfsInput::readFile(device + u"/gpu_metrics", 4096);
    const auto after = now(CLOCK_BOOTTIME);
    const auto end = now(CLOCK_MONOTONIC);
    auto result = decodeRead(input, before, after, lastFresh);
    result["start_mono_ns"] = mono;
    result["end_mono_ns"] = end;
    return result;
}

QJsonArray readHwmon(const QString& sys, const QString& gpu, bool active)
{
    QJsonArray result;
    const QDir chips(sys + u"/class/hwmon");
    for (const auto& entry : chips.entryInfoList({u"hwmon*"_s}, QDir::Dirs)) {
        const auto path = entry.canonicalFilePath();
        const auto chip = text(path + u"/name");
        const auto device = hwmonDevicePath(path);
        const bool k10 = chip == u"k10temp";
        if (!k10 && !(active && chip == u"amdgpu" && device == gpu))
            continue;
        QJsonObject values;
        const QDir dir(path);
        const QStringList filters = k10 ? QStringList{u"temp*_input"_s}
            : QStringList{u"temp*_input"_s, u"freq*_input"_s, u"power*_input"_s, u"in*_input"_s};
        for (const auto& name : dir.entryList(filters, QDir::Files)) {
            auto value = attribute(dir.filePath(name));
            const auto feature = name.section(u'_', 0, 0);
            value["label"] = text(dir.filePath(feature + u"_label"));
            if (k10) {
                const auto location = stableHwmonTopology(device, chip);
                if (!location.isEmpty())
                    value["sensor_id"] = QJsonArray{"libsensors", chip + u'@' + location, feature, "temperature"};
            }
            values[name] = value;
        }
        result.append(QJsonObject{{"chip", chip}, {"path", path}, {"values", values}});
    }
    return result;
}

QJsonObject readRapl(RaplPowerSource& source)
{
    const auto begin = now(CLOCK_MONOTONIC);
    const auto samples = source.read();
    const auto end = now(CLOCK_MONOTONIC);
    const auto observation = source.telemetryObservation();
    QJsonObject domains;
    for (const auto& sample : samples) {
        if (sample.id.channel != u"rapl-energy-window")
            continue;
        const auto& scalar = sample.reading.value;
        QJsonObject row{{"watts", scalar ? QJsonValue(*scalar) : QJsonValue(QJsonValue::Null)}};
        if (observation) {
            for (const auto& domain : observation->domains) {
                if (domain.metric.domain.device != sample.id.component
                    || domain.metric.quantity != telemetry::Quantity::AverageEnergyPower)
                    continue;
                if (domain.actual == telemetry::Transport::RaplIpc) row["transport"] = "rapl_ipc_v1";
                if (domain.actual == telemetry::Transport::Powercap) row["transport"] = "powercap";
                if (domain.actual == telemetry::Transport::Perf) row["transport"] = "perf";
                const auto& m = domain.measurement;
                if (m.measuredAtNs) row["end_mono_ns"] = *m.measuredAtNs;
                if (m.windowNs) row["window_ns"] = *m.windowNs;
            }
        }
        domains[sample.id.component] = row;
    }
    return {{"start_mono_ns", begin}, {"end_mono_ns", end}, {"domains", domains},
        {"diagnostic", source.diagnostic().translated()}};
}

QJsonObject ipcCounters(const rapl::ipc::Batch& batch)
{
    QJsonArray records;
    for (const auto& record : batch.records) {
        const auto& counter = record.counter;
        records.append(QJsonObject{{"component", RaplPowerSource::sensorIdFor(record.domain).component},
            {"access", int(counter.access)}, {"count", QString::number(counter.value)},
            {"joules_per_count", record.joulesPerCount}, {"mono_ns", QString::number(record.monotonicNs)},
            {"enabled_ns", QString::number(counter.enabledNs)}, {"running_ns", QString::number(counter.runningNs)}});
    }
    return {{"status", int(batch.status)}, {"sequence", QString::number(batch.sequence)},
        {"session", batch.session.toString(QUuid::WithoutBraces)}, {"records", records}};
}

QJsonObject sample(const QString& sys, const QString& gpu, RaplPowerSource& rapl, std::optional<quint64>& previous)
{
    const auto runtime = text(gpu + u"/power/runtime_status");
    const bool bound = QFileInfo(gpu + u"/driver").canonicalFilePath() == sys + u"/bus/pci/drivers/amdgpu";
    const bool guarded = QVersionNumber::fromString(QSysInfo::kernelVersion()) >= QVersionNumber(6, 18)
        || text(gpu + u"/power/control") == u"on";
    const bool active = bound && guarded && runtime == u"active";
    QJsonObject result{{"utc", QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs)},
        {"runtime_status", runtime}, {"amdgpu_bound", bound}};
    QJsonObject frame{{"status", "inactive_unbound_or_unguarded"}};
    if (active) {
        frame = readMetrics(gpu, previous);
        QJsonObject dpm;
        for (const auto& name : {u"pp_dpm_mclk"_s, u"pp_dpm_fclk"_s})
            dpm[name] = attribute(gpu + u'/' + name);
        result["dpm"] = dpm;
    }
    result["gpu_metrics"] = frame;
    result["hwmon"] = readHwmon(sys, gpu, active);
    result["rapl"] = readRapl(rapl);
    return result;
}

int fail(const char* message)
{
    std::fprintf(stderr, "%s\n", message);
    return 1;
}
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    const auto args = app.arguments();
    const auto usage = "Usage: lhm-renoir-capture idle|activity NEW-FILE.json (12 reads, at least 2 s apart)";
    if (args.size() == 2 && args[1] == u"--help") {
        std::puts(usage);
        return 0;
    }
    if (args.size() != 3 || (args[1] != u"idle" && args[1] != u"activity"))
        return fail(usage);
    if (::getuid() == 0 || ::geteuid() != ::getuid())
        return fail("Run as an ordinary user.");
    if (QFileInfo::exists(args[2]))
        return fail("Choose a new output filename.");
    if (guiRunning())
        return fail("Close the Linux Hardware Monitor GUI and start the capture again.");
    const auto sys = u"/sys"_s;
    RenoirGpuMetricsSource source;
    const auto catalog = source.discover();
    if (catalog.isEmpty())
        return fail("No unique AMD Renoir CPU + amdgpu 1002:1636 gpu_metrics source.");
    const auto pci = catalog.first().pciAddress;
    const auto gpu = QFileInfo(sys + u"/bus/pci/devices/" + pci).canonicalFilePath();
    QJsonObject report{{"schema", "lhm-renoir-passive-v1"}, {"mode", args[1]}, {"pci", pci},
        {"kernel", QSysInfo::kernelVersion()}, {"ubuntu_kernel", text(u"/proc/version_signature"_s)},
        {"os", QSysInfo::prettyProductName()}, {"pci_vendor", text(gpu + u"/vendor")},
        {"pci_device", text(gpu + u"/device")}, {"pci_revision", text(gpu + u"/revision")},
        {"product", text(sys + u"/class/dmi/id/product_name")}, {"bios", text(sys + u"/class/dmi/id/bios_version")},
        {"smc_fw_version", attribute(gpu + u"/fw_version/smc_fw_version")}, {"fields_le", fieldMap()}};
    const auto cpus = readProcessorInfo(u"/proc"_s);
    if (!cpus.isEmpty())
        report["cpu_model"] = cpus.first().model;
    // Observe the existing provider's single poll, including its raw counter times.
    rapl::ipc::Batch ipc{};
    RaplPowerSource rapl(sys, u"/proc"_s, {.ipc = [&ipc] { return ipc = rapl::ipc::pollConfigured(); }});
    std::optional<quint64> previous;
    QJsonArray frames;
    QJsonArray zeros;
    int fresh = 0;
    for (int i = 0; i < samplesPerRun; ++i) {
        if (i) QThread::sleep(2);
        if (guiRunning()) {
            report["stop_reason"] = "gui_started";
            break;
        }
        auto frame = sample(sys, gpu, rapl, previous);
        frame["rapl_ipc_v1"] = ipcCounters(ipc);
        frames.append(frame);
        const auto metrics = frame["gpu_metrics"].toObject();
        if (metrics["status"] == "fresh") {
            ++fresh;
            if (metrics["raw"].toObject()["average_cpu_power"].toInt(-1) == 0)
                zeros.append(i);
        }
    }
    report["frames"] = frames;
    report["fresh_count"] = fresh;
    report["fresh_zero_cpu_power_indices"] = zeros;
    const auto bytes = QJsonDocument(report).toJson(QJsonDocument::Compact) + '\n';
    QFile output(args[2]);
    if (!output.open(QIODevice::WriteOnly | QIODevice::NewOnly))
        return fail("Cannot create a new JSON file.");
    if (output.write(bytes) != bytes.size() || !output.flush()) {
        output.remove();
        return fail("Failed to write capture.");
    }
    std::fprintf(stderr, "Saved %lld attempts, %d fresh v2.2 frames.\n", static_cast<long long>(frames.size()), fresh);
    return fresh == samplesPerRun ? 0 : 2;
}
