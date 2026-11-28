#include "app/DiagnosticAmdTelemetry.h"

#include "app/DiagnosticCpuEnergy.h"
#include "app/DiagnosticInventory.h"
#include "sensors/AmdGpuMetrics.h"
#include "sensors/RaplIpcClient.h"
#include "sensors/SysfsInput.h"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusVariant>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QSet>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSysInfo>
#include <QVersionNumber>
#include <algorithm>
#include <array>
#include <chrono>
#include <limits>
#include <thread>
#include <sys/sysmacros.h>

namespace lhm {
namespace {
using namespace Qt::StringLiterals;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using sysfsInput::Input;
using sysfsInput::readFile;
using sysfsInput::unsignedNumber;
using diagnostics::unsignedValue;

QString utcNow()
{
    return QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
}

QJsonValue monotonicNow()
{
    return unsignedValue(static_cast<quint64>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count()));
}

QJsonObject state(const QString& status, const QString& reason = {})
{
    QJsonObject object{{u"status"_s, status}};
    if (!reason.isEmpty()) {
        object.insert(u"reason"_s, reason);
    }
    return object;
}

QJsonObject readFailure(int error)
{
    QString status = u"read_error"_s;
    if (error == ENOENT || error == ENOTDIR)
        status = u"missing"_s;
    else if (error == EACCES || error == EPERM)
        status = u"access_denied"_s;
    else if (error == EOPNOTSUPP)
        status = u"unsupported_request"_s;
    else if (error == EAGAIN || error == EBUSY || error == ENODATA)
        status = u"temporarily_unavailable"_s;
    return {{u"status"_s, status}, {u"errno"_s, error}};
}

QJsonObject readValue(const QJsonValue& value, const QString& source = {}, const QString& unit = {})
{
    auto result = state(u"read"_s);
    result.insert(u"value"_s, value);
    if (!source.isEmpty()) {
        result.insert(u"source"_s, source);
    }
    if (!unit.isEmpty()) {
        result.insert(u"unit"_s, unit);
    }
    return result;
}

QJsonObject allowedText(const QString& path, std::initializer_list<QByteArrayView> allowed)
{
    const auto input = readFile(path, 64);
    if (input.status != SensorStatus::Fresh) {
        return readFailure(input.errorNumber);
    }
    const auto value = QByteArrayView(input.data).trimmed();
    return std::ranges::find(allowed, value) != allowed.end()
        ? readValue(QString::fromLatin1(value)) : state(u"unrecognized_format"_s);
}

QJsonObject integerReading(const QString& path, const QString& source, const QString& unit,
                           quint64 maximum = std::numeric_limits<quint64>::max())
{
    const auto input = readFile(path, 64);
    if (input.status != SensorStatus::Fresh) {
        return readFailure(input.errorNumber);
    }
    const auto value = unsignedNumber<quint64>(input.data);
    return value && *value <= maximum ? readValue(unsignedValue(*value), source, unit) : state(u"unrecognized_format"_s);
}

QJsonObject cpuid(const DiagnosticRoots& roots)
{
    const auto input = readFile(roots.proc + u"/cpuinfo", 1024 * 1024);
    if (input.status != SensorStatus::Fresh) {
        return readFailure(input.errorNumber);
    }
    QJsonObject result{{u"source"_s, u"linux_proc_cpuinfo"_s}};
    const auto separatorBetweenCpus = input.data.indexOf("\n\n");
    const auto firstCpu = separatorBetweenCpus < 0 ? input.data : input.data.left(separatorBetweenCpus);
    for (const auto& line : firstCpu.split('\n')) {
        const auto separator = line.indexOf(':');
        if (separator < 0) {
            continue;
        }
        const auto key = QByteArrayView(line).first(separator).trimmed();
        const auto value = QByteArrayView(line).sliced(separator + 1).trimmed();
        if (key == "vendor_id" && (value == "AuthenticAMD" || value == "GenuineIntel")) {
            result.insert(u"vendor"_s, QString::fromLatin1(value));
        } else if (key == "cpu family" || key == "model" || key == "stepping") {
            if (const auto number = unsignedNumber<int>(value); number && *number <= 255) {
                result.insert(key == "cpu family" ? u"family"_s : QString::fromLatin1(key), *number);
            }
        }
    }
    result.insert(u"status"_s, result.contains(u"family"_s) && result.contains(u"model"_s)
        && result.contains(u"stepping"_s) ? u"read"_s : u"unrecognized_format"_s);
    return result;
}

QString pciId(const QString& path)
{
    const auto bytes = readFile(path, 16).data.trimmed();
    bool ok = false;
    const auto number = bytes.toUInt(&ok, 16);
    return ok && bytes.size() == 6 && bytes.startsWith("0x") && number <= 0xffff
        ? u"0x%1"_s.arg(number, 4, 16, u'0') : QString{};
}

struct Gpu {
    QString path;
    QJsonObject identity;
};

bool isRenoir(const QString& vendor, const QString& device)
{
    return vendor == u"0x1002" && device == u"0x1636";
}

Gpu findRenoir(const DiagnosticRoots& roots, const QJsonArray& devices)
{
    static const QRegularExpression pciAddress(u"\\A[0-9a-f]{4}:[0-9a-f]{2}:[0-9a-f]{2}\\.[0-7]\\z"_s);
    const QDir pci(roots.sys + u"/bus/pci/devices");
    Gpu result{{}, state(u"missing"_s, u"renoir_pci_device_not_found"_s)};
    for (const auto& entry : pci.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        const auto path = entry.canonicalFilePath();
        if (path.isEmpty() || !isRenoir(pciId(path + u"/vendor"), pciId(path + u"/device"))) {
            continue;
        }
        if (!result.path.isEmpty()) {
            return {{}, state(u"unavailable"_s, u"ambiguous_renoir_device"_s)};
        }
        result = {path, {{u"vendor"_s, u"0x1002"_s}, {u"device"_s, u"0x1636"_s}}};
        const auto address = entry.fileName();
        if (pciAddress.match(address).hasMatch()) {
            result.identity.insert(u"pci_bdf"_s, address);
        }
        for (const auto& key : {u"subsystem_vendor"_s, u"subsystem_device"_s}) {
            const auto id = pciId(path + u'/' + key);
            if (!id.isEmpty()) {
                result.identity.insert(key, id);
            }
        }
    }
    if (result.path.isEmpty()) {
        return result;
    }
    const auto driver = QFileInfo(result.path + u"/driver").canonicalFilePath();
    if (driver.isEmpty() || driver != QFileInfo(roots.sys + u"/bus/pci/drivers/amdgpu").canonicalFilePath()) {
        result.identity.insert(u"status"_s, u"unavailable"_s);
        result.identity.insert(u"reason"_s, u"amdgpu_driver_unbound"_s);
        result.path.clear();
        return result;
    }
    result.identity.insert(u"driver"_s, u"amdgpu"_s);
    result.identity.insert(u"status"_s, u"read"_s);
    QStringList matches;
    for (const auto& item : devices) {
        const auto device = item.toObject();
        if (device.value(u"kind"_s) != u"gpu"_s) {
            continue;
        }
        const auto matchesIdentity = [&](const QString& key) {
            const auto value = result.identity.value(key).toString();
            return !value.isEmpty() && device.value(key).toObject().value(u"value"_s).toString() == value;
        };
        const auto id = device.value(u"id"_s).toString();
        if (!id.isEmpty() && matchesIdentity(u"vendor"_s) && matchesIdentity(u"device"_s)
            && matchesIdentity(u"subsystem_vendor"_s) && matchesIdentity(u"subsystem_device"_s)
            && matchesIdentity(u"driver"_s)) {
            matches.append(id);
        }
    }
    if (matches.size() == 1) {
        result.identity.insert(u"device_id"_s, matches.front());
    }
    return result;
}

QJsonObject runtimeStatus(const QString& gpu)
{
    return allowedText(gpu + u"/power/runtime_status", {"active", "suspended", "suspending", "resuming", "unsupported", "error"});
}

QJsonObject inactiveRuntime(const QJsonObject& runtime)
{
    const auto value = runtime.value(u"value"_s).toString();
    const auto reason = value == u"suspended" ? u"runtime_suspended"_s
        : value == u"suspending" ? u"runtime_suspending"_s : u"runtime_pm_not_active_or_unverified"_s;
    return state(u"skipped"_s, reason);
}

template<class Read>
QJsonObject whileActive(const QString& gpu, Read read)
{
    if (gpu.isEmpty()) {
        return state(u"missing"_s, u"renoir_amdgpu_unavailable"_s);
    }
    const auto runtime = runtimeStatus(gpu);
    if (runtime.value(u"value"_s) != u"active"_s) {
        return inactiveRuntime(runtime);
    }
    auto result = read();
    // Kernel AMDGPU reads may refuse access if the device suspends after
    // runtime_status was read. Preserve the distinction from file permissions.
    if (result.value(u"status"_s) == u"access_denied"_s) {
        const auto after = runtimeStatus(gpu);
        if (after.value(u"value"_s) == u"suspended"_s || after.value(u"value"_s) == u"suspending"_s) {
            return inactiveRuntime(after);
        }
    }
    return result;
}

QJsonObject powerSupply(const QString& sys)
{
    if (sys.isEmpty()) {
        return state(u"missing"_s);
    }
    const QDir dir(sys + u"/class/power_supply");
    bool batteryDischarging = false;
    bool externalOffline = false;
    bool externalUnknown = false;
    bool battery = false;
    for (const auto& entry : dir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        const auto path = entry.absoluteFilePath();
        if (readFile(path + u"/scope", 32).data.trimmed() == "Device") {
            continue;
        }
        const auto type = readFile(path + u"/type", 32).data.trimmed();
        if (type == "Battery") {
            battery = true;
            batteryDischarging |= readFile(path + u"/status", 32).data.trimmed() == "Discharging";
        } else if (type == "Mains" || type == "USB" || type.startsWith("USB_") || type == "Wireless" || type == "UPS") {
            const auto online = readFile(path + u"/online", 8).data.trimmed();
            if (online == "1") {
                return readValue(u"external"_s, u"linux_power_supply"_s);
            }
            externalOffline |= online == "0";
            externalUnknown |= online != "0";
        }
    }
    return battery && !externalUnknown && (externalOffline || batteryDischarging)
        ? readValue(u"battery"_s, u"linux_power_supply"_s) : state(u"unavailable"_s, u"power_source_unverified"_s);
}

QJsonObject powerProfile(const QString& sys)
{
    if (sys.isEmpty()) {
        return state(u"missing"_s);
    }
    if (sys == u"/sys") {
        // Current and compatibility interfaces offered by power-profiles-daemon.
        for (const auto& [service, path] : {std::pair{u"org.freedesktop.UPower.PowerProfiles"_s, u"/org/freedesktop/UPower/PowerProfiles"_s},
                                           {u"net.hadess.PowerProfiles"_s, u"/net/hadess/PowerProfiles"_s}}) {
            auto call = QDBusMessage::createMethodCall(service, path, u"org.freedesktop.DBus.Properties"_s, u"Get"_s);
            call.setAutoStartService(false);
            call << service << u"ActiveProfile"_s;
            const auto reply = QDBusConnection::systemBus().call(call, QDBus::Block, 300);
            const auto profile = reply.arguments().value(0).value<QDBusVariant>().variant().toString();
            if (profile == u"power-saver" || profile == u"balanced" || profile == u"performance") {
                return readValue(profile, u"power_profiles_daemon"_s);
            }
        }
    }
    auto result = allowedText(sys + u"/firmware/acpi/platform_profile",
        {"low-power", "cool", "quiet", "balanced", "balanced-performance", "performance", "custom"});
    result.insert(u"source"_s, u"linux_platform_profile"_s);
    return result;
}

QJsonObject vbios(const QString& gpu)
{
    if (gpu.isEmpty()) {
        return state(u"missing"_s, u"renoir_amdgpu_unavailable"_s);
    }
    const auto input = readFile(gpu + u"/vbios_version", 128);
    if (input.status != SensorStatus::Fresh) {
        return readFailure(input.errorNumber);
    }
    const auto value = QString::fromLatin1(input.data.trimmed());
    static const QRegularExpression version(u"^[A-Za-z0-9_.-]{1,64}$"_s);
    if (!version.match(value).hasMatch()) {
        return state(u"unrecognized_format"_s);
    }
    return readValue(diagnostics::ReportText{}.clean(value), u"amdgpu_vbios_version"_s);
}

QJsonObject smcFirmware(const QString& gpu, const QString& sys)
{
    // This debugfs entry publishes cached driver metadata. Opening a render
    // device to run the equivalent DRM query could resume a runtime-suspended GPU.
    const QDir nodes(gpu + u"/drm");
    for (const auto& name : nodes.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        const auto card = sysfsInput::numbered(QFile::encodeName(name), "card");
        if (!card) {
            continue;
        }
        const auto input = readFile(sys + u"/kernel/debug/dri/"_s + QString::number(*card) + u"/amdgpu_firmware_info", 16 * 1024);
        if (input.status != SensorStatus::Fresh) {
            auto result = readFailure(input.errorNumber);
            result.insert(u"source"_s, u"amdgpu_firmware_info"_s);
            return result;
        }
        static const QRegularExpression smc(u"^SMC feature version: [0-9]+, (?:program: [0-9]+, )?firmware version: 0x([0-9a-fA-F]{8})(?: |$)"_s);
        for (const auto& line : input.data.split('\n')) {
            const auto match = smc.match(QString::fromLatin1(line));
            if (match.hasMatch()) {
                return readValue(unsignedValue(match.capturedView(1).toUInt(nullptr, 16)), u"amdgpu_firmware_info"_s);
            }
        }
        return state(u"missing"_s, u"smc_version_not_in_firmware_info"_s);
    }
    return state(u"missing"_s, u"no_drm_card"_s);
}

QJsonObject gpuMetrics(const Gpu& gpu)
{
    const auto input = readFile(gpu.path + u"/gpu_metrics", 4096);
    auto result = input.status == SensorStatus::Fresh ? state(u"read"_s) : readFailure(input.errorNumber);
    result.insert(u"sampled_at"_s, utcNow());
    result.insert(u"monotonic_ns"_s, monotonicNow());
    if (input.status != SensorStatus::Fresh) {
        return result;
    }

    result.insert(u"source"_s, u"amdgpu_gpu_metrics"_s);
    result.insert(u"pci_bdf"_s, gpu.identity.value(u"pci_bdf"_s));
    result.insert(u"bytes_read"_s, input.data.size());
    // The same bounded read feeds both the export and the ABI decoder.
    result.insert(u"raw_base64"_s, QString::fromLatin1(input.data.toBase64()));
    const auto frame = amdGpuMetrics::decode(input.data);
    if (frame.header) {
        result.insert(u"declared_size"_s, frame.header->size);
        result.insert(u"format_revision"_s, frame.header->format);
        result.insert(u"content_revision"_s, frame.header->content);
    }
    using enum amdGpuMetrics::Status;
    switch (frame.status) {
    case ShortRead: result.insert(u"status"_s, u"short_read"_s); return result;
    case SizeMismatch: result.insert(u"status"_s, u"size_mismatch"_s); return result;
    case UnsupportedFormat: result.insert(u"status"_s, u"unsupported_format"_s); return result;
    case Valid: break;
    }

    QJsonObject fields;
    for (const auto& field : amdGpuMetrics::fields()) {
        const auto raw = [&](int index) {
            const auto value = frame.raw(field.field, index);
            const bool available = value && value != field.unavailableMarker;
            auto item = state(available ? u"read"_s : u"unavailable_marker"_s);
            if (value) {
                item.insert(u"raw"_s, unsignedValue(*value));
            }
            if (!field.rawUnit.isEmpty()) {
                item.insert(u"unit"_s, field.rawUnit.toString());
            }
            return item;
        };
        if (field.count == 1) {
            fields.insert(field.name.toString(), raw(0));
        } else {
            QJsonArray values;
            for (int index = 0; index < field.count; ++index) {
                values.append(raw(index));
            }
            fields.insert(field.name.toString(), values);
        }
    }
    result.insert(u"fields"_s, std::move(fields));
    const auto throttlers = frame.activeThrottlers();
    result.insert(u"active_throttlers"_s, throttlers ? QJsonValue(QJsonArray::fromStringList(*throttlers))
                                                      : QJsonValue(QJsonValue::Null));
    return result;
}

QString amdgpuHwmon(const QString& gpu)
{
    const QDir hwmon(gpu + u"/hwmon");
    for (const auto& entry : hwmon.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        const auto path = entry.absoluteFilePath();
        if (readFile(path + u"/name", 32).data.trimmed() == "amdgpu") {
            return path;
        }
    }
    return {};
}

QJsonObject pmTable(const Gpu& gpu, const QJsonObject& cpu, const DiagnosticRoots& roots)
{
    const bool renoir = cpu.value(u"vendor"_s) == u"AuthenticAMD"_s
        && cpu.value(u"family"_s).toInt() == 0x17 && cpu.value(u"model"_s).toInt() == 0x60;
    return {
        {u"status"_s, renoir ? u"transport_unavailable"_s : u"unsupported_or_unverified_cpu_profile"_s},
        {u"reason"_s, u"no_qualified_renoir_pm_table_transport"_s},
        {u"pm_id"_s, QJsonValue::Null},
        {u"pm_id_check"_s, state(u"not_probed"_s, u"no_qualified_pm_table_version_query"_s)},
        {u"buffer_bounds"_s, state(u"not_probed"_s, u"no_verified_firmware_buffer_size_or_ownership"_s)},
        {u"fresh_frame"_s, state(u"not_probed"_s, u"no_qualified_synchronized_renoir_refresh"_s)},
        {u"checked_paths"_s, QJsonObject{
            {u"amdgpu_gpu_metrics"_s, u"metrics_abi_has_no_pm_table_id_or_ppt_fast_fields"_s},
            {u"amdgpu_pp_table"_s, QJsonObject{
                {u"present"_s, !gpu.path.isEmpty() && QFileInfo::exists(gpu.path + u"/pp_table")},
                {u"reason"_s, u"powerplay_policy_interface_not_live_pm_telemetry"_s}}},
            {u"project_rsmu_helper"_s, u"qualified_only_for_vermeer_b550_f18_pm_0x00380805"_s},
            {u"ryzen_smu_sysfs"_s, QJsonObject{
                {u"present"_s, !roots.sys.isEmpty() && QDir(roots.sys + u"/kernel/ryzen_smu_drv").exists()},
                {u"reason"_s, u"renoir_mailbox_buffer_and_refresh_not_qualified"_s}}}}},
        {u"ppt_fast"_s, QJsonObject{
            {u"status"_s, renoir ? u"candidate_only"_s : u"not_applicable"_s},
            {u"source"_s, u"ryzenadj_renoir_pm_layout"_s},
            {u"candidate_pm_ids"_s, u"0x00370000..0x00370005"_s},
            {u"encoding"_s, u"little_endian_float32"_s}, {u"unit"_s, u"W"_s},
            {u"current_offset"_s, 0x0c}, {u"limit_offset"_s, 0x08}}}
    };
}

QString phaseKey(AmdTelemetryPhase phase)
{
    switch (phase) {
    case AmdTelemetryPhase::Idle: return u"idle"_s;
    case AmdTelemetryPhase::CpuLoad: return u"cpu_load"_s;
    case AmdTelemetryPhase::IgpuLoad: return u"igpu_load"_s;
    case AmdTelemetryPhase::Current: return u"current"_s;
    }
    return {};
}

bool waitUntil(Clock::time_point time, const std::function<bool()>& cancelled)
{
    while (!cancelled() && Clock::now() < time) {
        std::this_thread::sleep_until(std::min(time, Clock::now() + 25ms));
    }
    return !cancelled();
}

QJsonObject gpuSample(const Gpu& gpu, bool kernelGuardsRuntimePm, const QHash<QString, QJsonObject>& bindings)
{
    if (gpu.path.isEmpty()) {
        return {{u"monotonic_ns"_s, monotonicNow()}, {u"sampled_at"_s, utcNow()},
                {u"sample_end_monotonic_ns"_s, monotonicNow()},
                {u"runtime_pm"_s, state(u"missing"_s, u"renoir_amdgpu_unavailable"_s)},
                {u"gpu_busy_percent"_s, state(u"missing"_s)}, {u"apu_power"_s, state(u"missing"_s)},
                {u"gpu_core_frequency"_s, state(u"missing"_s)},
                {u"gpu_metrics"_s, state(u"missing"_s)}};
    }
    auto sample = QJsonObject{{u"monotonic_ns"_s, monotonicNow()}, {u"sampled_at"_s, utcNow()},
                              {u"runtime_pm"_s, runtimeStatus(gpu.path)}};
    const auto readChannel = [&](auto read) {
        const auto start = monotonicNow();
        auto channel = whileActive(gpu.path, [&] {
            // Older AMDGPU drivers can resume the device when these sysfs
            // files are read. Only sample if autosuspend is already forbidden.
            if (!kernelGuardsRuntimePm && readFile(gpu.path + u"/power/control", 16).data.trimmed() != "on") {
                return state(u"skipped"_s, u"amdgpu_kernel_read_may_resume_device"_s);
            }
            return read();
        });
        const auto status = channel.value(u"status"_s).toString();
        channel.insert(u"request_attempted"_s, status != u"skipped"
            && channel.value(u"reason"_s) != u"amdgpu_hwmon_not_found"_s);
        channel.insert(u"read_start_monotonic_ns"_s, start);
        channel.insert(u"read_end_monotonic_ns"_s, monotonicNow());
        return channel;
    };
    sample.insert(u"gpu_busy_percent"_s, readChannel([&] {
        return integerReading(gpu.path + u"/gpu_busy_percent", u"amdgpu_gpu_busy_percent"_s, u"%"_s, 100);
    }));
    QJsonObject memory;
    for (const auto& field : {u"mem_info_vram_total"_s, u"mem_info_vram_used"_s,
                              u"mem_info_gtt_total"_s, u"mem_info_gtt_used"_s}) {
        const auto source = u"amdgpu_"_s + field;
        auto channel = readChannel([&] { return integerReading(gpu.path + u'/' + field, source, u"B"_s); });
        channel.insert(u"source"_s, source);
        channel.insert(u"attribute"_s, field);
        channel.insert(u"device_id"_s, gpu.identity.value(u"device_id"_s));
        memory.insert(field, channel);
    }
    sample.insert(u"memory"_s, memory);
    const auto hwmon = amdgpuHwmon(gpu.path);
    const auto hwmonChannel = [&](QStringView attribute, const QString& source, const QString& unit) {
        auto channel = readChannel([&] {
            return hwmon.isEmpty() ? state(u"missing"_s, u"amdgpu_hwmon_not_found"_s)
                                  : integerReading(hwmon + u'/' + attribute, source, unit);
        });
        channel.insert(u"source"_s, source);
        channel.insert(u"attribute"_s, attribute.toString());
        const auto binding = bindings.value(attribute.toString());
        const auto rows = binding.value(u"row_ids"_s).toArray();
        channel.insert(u"row_ids"_s, rows);
        channel.insert(u"sensor_ids"_s, binding.value(u"sensor_ids"_s).toArray());
        channel.insert(u"publication_reason"_s, !rows.isEmpty() ? u"linked_by_hwmon_device_and_attribute"_s
            : channel.value(u"status"_s) == u"read"_s ? u"read_without_model_row"_s : channel.value(u"status"_s));
        return channel;
    };
    const auto watts = [&](QStringView attribute, QString averaging) {
        auto power = hwmonChannel(attribute, u"amdgpu_hwmon_"_s + attribute, u"µW"_s);
        power.insert(u"scope"_s, u"apu_package"_s);
        power.insert(u"averaging"_s, averaging);
        return power;
    };
    sample.insert(u"apu_power"_s, watts(u"power1_input", u"instantaneous"_s));
    sample.insert(u"apu_power_average"_s, watts(u"power1_average", u"driver_average_window_unspecified"_s));
    sample.insert(u"gpu_core_voltage"_s, hwmonChannel(u"in0_input", u"amdgpu_hwmon_in0_input"_s, u"mV"_s));
    sample.insert(u"soc_voltage"_s, hwmonChannel(u"in1_input", u"amdgpu_hwmon_in1_input"_s, u"mV"_s));
    QJsonArray temperatures;
    bool hotspot = false;
    for (int i = 1; i <= 3; ++i) {
        const auto prefix = u"temp%1"_s.arg(i);
        auto channel = hwmonChannel(prefix + u"_input", u"amdgpu_hwmon_"_s + prefix + u"_input", u"m°C"_s);
        if (!hwmon.isEmpty()) {
            const auto label = allowedText(hwmon + u'/' + prefix + u"_label", {"edge", "junction", "mem", "soc"});
            channel.insert(u"label"_s, label);
            if (label.value(u"value"_s) == u"junction"_s) {
                sample.insert(u"gpu_hotspot"_s, channel);
                hotspot = true;
            }
        }
        temperatures.append(channel);
    }
    sample.insert(u"temperatures"_s, temperatures);
    if (!hotspot)
        sample.insert(u"gpu_hotspot"_s, state(u"interface_absent"_s, u"no_confirmed_junction_hwmon_channel"_s));
    sample.insert(u"power_rails"_s, state(u"interface_absent"_s, u"no_qualified_per_rail_gpu_power_endpoint"_s));
    sample.insert(u"pstate"_s, state(u"interface_absent"_s, u"no_qualified_global_gpu_pstate_endpoint"_s));
    sample.insert(u"gpu_core_frequency"_s, hwmonChannel(u"freq1_input", u"amdgpu_hwmon_freq1_input"_s, u"Hz"_s));
    sample.insert(u"gpu_metrics"_s, readChannel([&] { return gpuMetrics(gpu); }));
    sample.insert(u"sample_end_monotonic_ns"_s, monotonicNow());
    return sample;
}
}

std::optional<bool> diagnosticAmdApplicability(const QJsonObject& baseline)
{
    for (const auto& entry : baseline.value(u"devices"_s).toArray()) {
        const auto device = entry.toObject();
        if (isRenoir(device.value(u"vendor"_s).toObject().value(u"value"_s).toString(),
                     device.value(u"device"_s).toObject().value(u"value"_s).toString())) {
            return true;
        }
    }
    const auto pci = baseline.value(u"sections"_s).toObject().value(u"pci"_s).toObject();
    const auto availability = pci.value(u"availability"_s).toString();
    if (availability == u"missing"
        || (availability == u"available" && pci.value(u"identity_complete"_s).toBool(true))) {
        return false;
    }
    return std::nullopt;
}

DiagnosticRadeonTarget diagnosticRadeonTarget(const QByteArray& baseline, const DiagnosticRoots& roots)
{
    DiagnosticRadeonTarget target;
    if (roots.sys != u"/sys") {
        target.reason = u"live_radeon_not_available_for_this_root"_s;
        return target;
    }
    const auto report = QJsonDocument::fromJson(baseline).object();
    const auto gpu = findRenoir(roots, report.value(u"devices"_s).toArray());
    target.deviceId = gpu.identity.value(u"device_id"_s).toString();
    if (gpu.path.isEmpty()) {
        target.reason = gpu.identity.value(u"reason"_s).toString(u"renoir_amdgpu_unavailable"_s);
        return target;
    }

    const QDir drm(gpu.path + u"/drm");
    target.reason = u"render_node_missing"_s;
    for (const auto& entry : drm.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        const auto name = entry.fileName();
        if (!sysfsInput::numbered(name.toLatin1(), "renderD")) {
            continue;
        }
        const auto number = readFile(entry.absoluteFilePath() + u"/dev", 32).data.trimmed().split(':');
        const auto deviceMajor = number.size() == 2 ? unsignedNumber<unsigned>(number[0]) : std::nullopt;
        const auto deviceMinor = number.size() == 2 ? unsignedNumber<unsigned>(number[1]) : std::nullopt;
        const auto node = QFile::encodeName(u"/dev/dri/"_s + name);
        struct stat info{};
        if (::stat(node.constData(), &info) != 0) {
            target.reason = errno == EACCES || errno == EPERM ? u"render_node_access_denied"_s : u"render_node_missing"_s;
        } else if (!deviceMajor || !deviceMinor || !S_ISCHR(info.st_mode)
                   || major(info.st_rdev) != *deviceMajor || minor(info.st_rdev) != *deviceMinor) {
            target.reason = u"render_node_identity_mismatch"_s;
        } else if (::access(node.constData(), R_OK | W_OK) != 0) {
            target.reason = u"render_node_access_denied"_s;
        } else {
            target.renderMajor = *deviceMajor;
            target.renderMinor = *deviceMinor;
            target.reason.clear();
            break;
        }
    }
    return target;
}

std::optional<DiagnosticAmdTelemetry> collectDiagnosticAmdTelemetry(const QByteArray& baseline,
    AmdTelemetryPhase phase, const DiagnosticRoots& roots, const std::function<bool()>& cancelled,
    DiagnosticAmdSampling sampling)
{
    if (cancelled()) {
        return std::nullopt;
    }
    auto report = QJsonDocument::fromJson(baseline).object();
    const auto gpu = roots.sys.isEmpty() || !sampling.radeon ? Gpu{{}, state(u"missing"_s, u"sysfs_root_unavailable"_s)}
        : findRenoir(roots, report.value(u"devices"_s).toArray());
    const auto cpu = roots.proc.isEmpty() ? state(u"missing"_s) : cpuid(roots);
    const auto bios = roots.sys.isEmpty() ? Input{SensorStatus::Unavailable, {}, ENOENT}
                                         : readFile(roots.sys + u"/class/dmi/id/bios_version", 256);

    auto extension = report.value(u"amd_telemetry"_s).toObject();
    extension.insert(u"schema_version"_s, 1);
    extension.insert(u"cpuid"_s, cpu);
    extension.insert(u"bios"_s, bios.status == SensorStatus::Fresh
        ? readValue(diagnostics::ReportText{}.clean(QString::fromUtf8(bios.data.trimmed())), u"dmi_bios_version"_s)
        : readFailure(bios.errorNumber));
    extension.insert(u"kernel"_s, report.value(u"kernel"_s));
    extension.insert(u"gpu"_s, gpu.identity);
    extension.insert(u"pm_table"_s, pmTable(gpu, cpu, roots));
    QJsonObject captured{{u"started_at"_s, utcNow()}, {u"power_source"_s, powerSupply(roots.sys)},
        {u"power_profile"_s, powerProfile(roots.sys)}, {u"vbios"_s, vbios(gpu.path)},
        {u"smc_firmware"_s, whileActive(gpu.path, [&] { return smcFirmware(gpu.path, roots.sys); })}};
    // The installed Ubuntu 7.0 driver and upstream Linux 6.18 use
    // get-if-active in both GPU metrics and the sensor sysfs path.
    const bool kernelGuardsRuntimePm = roots.sys != u"/sys"
        || QVersionNumber::fromString(QSysInfo::kernelVersion()) >= QVersionNumber(6, 18);
    QSet<QString> hwmonIds;
    const auto gpuId = gpu.identity.value(u"device_id"_s).toString();
    for (const auto& item : report.value(u"devices"_s).toArray()) {
        const auto device = item.toObject();
        if (!gpuId.isEmpty() && device.value(u"parent_id"_s) == gpuId
            && device.value(u"chip"_s).toObject().value(u"value"_s) == u"amdgpu"_s)
            hwmonIds.insert(device.value(u"id"_s).toString());
    }
    QHash<QString, QJsonObject> bindings;
    if (hwmonIds.size() == 1) {
        for (const auto& item : report.value(u"channels"_s).toArray()) {
            const auto channel = item.toObject();
            if (hwmonIds.contains(channel.value(u"device_id"_s).toString()))
                bindings.insert(channel.value(u"field"_s).toString(), channel);
        }
    }
    const auto phaseEnded = [&] { return sampling.deadline && Clock::now() >= *sampling.deadline; };
    const auto stopPair = [&] { return cancelled() || phaseEnded(); };
    const int sampleCount = std::clamp(sampling.samples, 1, 6);
    QJsonArray samples;
    for (int index = 0; index < sampleCount; ++index) {
        if (cancelled()) {
            return std::nullopt;
        }
        if (phaseEnded()) {
            break;
        }
        const auto started = Clock::now();
        auto sample = gpuSample(gpu, kernelGuardsRuntimePm, bindings);
        const bool automatic = phase == AmdTelemetryPhase::Current;
        QJsonObject energy = state(u"not_probed"_s, automatic ? u"separate_cpu_energy_stage"_s
                                                               : u"live_rapl_unavailable_for_this_root"_s);
        if (!sampling.rapl) {
            energy = state(u"not_probed"_s, u"phase_rapl_unavailable"_s);
        }
        if (!automatic && sampling.rapl && roots.sys == u"/sys") {
            const auto pair = rapl::ipc::pollConfiguredPair(stopPair);
            if (cancelled()) {
                return std::nullopt;
            }
            if (pair) {
                const auto result = addDiagnosticCpuEnergy(baseline, *pair, QDateTime::currentDateTimeUtc());
                energy = QJsonDocument::fromJson(result.json).object().value(u"cpu_energy_ipc"_s).toObject();
            } else {
                energy = state(u"not_probed"_s, u"measurement_window_ended"_s);
            }
        }
        sample.insert(u"rapl"_s, energy);
        samples.append(sample);
        const auto next = started + sampling.cadence;
        if (index + 1 < sampleCount && !waitUntil(sampling.deadline ? std::min(next, *sampling.deadline) : next, cancelled)) {
            return std::nullopt;
        }
    }
    if (cancelled()) {
        return std::nullopt;
    }
    captured.insert(u"samples"_s, samples);
    auto phases = extension.value(u"phases"_s).toObject();
    phases.insert(phaseKey(phase), captured);
    extension.insert(u"phases"_s, phases);
    report.insert(u"amd_telemetry"_s, extension);
    return DiagnosticAmdTelemetry{QJsonDocument(report).toJson(), phases.size() - (phases.contains(u"current"_s) ? 1 : 0), !gpu.path.isEmpty()};
}
}
