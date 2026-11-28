#include "sensors/AmdGpuMetrics.h"

#include <QtEndian>
#include <algorithm>
#include <limits>

namespace lhm::amdGpuMetrics {
namespace {
constexpr FieldInfo word(Field field, QStringView name, int offset, QStringView rawUnit, QStringView unit,
                         int count = 1, double divisor = 1, bool published = true)
{
    return {field, name, count, rawUnit, unit, published, std::numeric_limits<quint16>::max(), offset, 2, divisor};
}

using enum Field;

// kgd_pp_interface.h: gpu_metrics_v2_2 on x86-64. Only fields filled by
// smu12/renoir_ppt.c and scaled in smu12_driver_if.h produce measurements.
constexpr std::array layout{
    word(TemperatureGfx, u"temperature_gfx", 4, u"0.01 °C", u"°C", 1, 100),
    word(TemperatureSoc, u"temperature_soc", 6, u"0.01 °C", u"°C", 1, 100),
    word(TemperatureCore, u"temperature_core", 8, u"0.01 °C", u"°C", 8, 100),
    word(TemperatureL3, u"temperature_l3", 24, u"0.01 °C", u"°C", 2, 100),
    word(AverageGfxActivity, u"average_gfx_activity", 28, u"0.01 %", u"%", 1, 100),
    word(AverageMmActivity, u"average_mm_activity", 30, u"0.01 %", u"%", 1, 100),
    FieldInfo{SystemClockCounter, u"system_clock_counter", 1, u"ns (CLOCK_BOOTTIME)", {}, true,
              std::numeric_limits<quint64>::max(), 32, 8, 1},
    // This export copies firmware-dependent CurrentSocketPower without the
    // firmware-aware normalization already provided by Renoir's hwmon path.
    word(AverageSocketPower, u"average_socket_power", 40, u"firmware_raw", {}),
    word(AverageCpuPower, u"average_cpu_power", 42, u"mW", u"W", 1, 1000),
    word(AverageSocPower, u"average_soc_power", 44, u"mW", u"W", 1, 1000),
    word(AverageGfxPower, u"average_gfx_power", 46, u"mW", {}, 1, 1, false),
    word(AverageCorePower, u"average_core_power", 48, u"mW", u"W", 8, 1000),
    word(AverageGfxclk, u"average_gfxclk_frequency", 64, u"MHz", u"MHz"),
    word(AverageSocclk, u"average_socclk_frequency", 66, u"MHz", u"MHz"),
    word(AverageUclk, u"average_uclk_frequency", 68, u"MHz", {}, 1, 1, false),
    word(AverageFclk, u"average_fclk_frequency", 70, u"MHz", u"MHz"),
    word(AverageVclk, u"average_vclk_frequency", 72, u"MHz", u"MHz"),
    word(AverageDclk, u"average_dclk_frequency", 74, u"MHz", {}, 1, 1, false),
    word(CurrentGfxclk, u"current_gfxclk", 76, u"MHz", u"MHz"),
    word(CurrentSocclk, u"current_socclk", 78, u"MHz", u"MHz"),
    word(CurrentUclk, u"current_uclk", 80, u"MHz", u"MHz"),
    word(CurrentFclk, u"current_fclk", 82, u"MHz", u"MHz"),
    word(CurrentVclk, u"current_vclk", 84, u"MHz", u"MHz"),
    word(CurrentDclk, u"current_dclk", 86, u"MHz", u"MHz"),
    word(CurrentCoreclk, u"current_coreclk", 88, u"MHz", u"MHz", 8),
    word(CurrentL3clk, u"current_l3clk", 104, u"MHz", u"MHz", 2),
    FieldInfo{ThrottleStatus, u"throttle_status", 1, {}, {}, true, std::numeric_limits<quint32>::max(), 108, 4, 1},
    word(FanPwm, u"fan_pwm", 112, u"0.001", {}),
    FieldInfo{IndependentThrottleStatus, u"indep_throttle_status", 1, {}, {}, true,
              std::numeric_limits<quint64>::max(), 120, 8, 1},
};

constexpr int size = 128;
static_assert([] {
    int index = 0;
    int end = 4;
    for (const auto& field : layout) {
        if (static_cast<int>(field.field) != index || field.offset < end || field.offset % field.width != 0) {
            return false;
        }
        ++index;
        end = field.offset + field.count * field.width;
    }
    return end == size;
}());

const FieldInfo* describe(Field field)
{
    const auto index = static_cast<std::size_t>(field);
    return index < layout.size() ? &layout[index] : nullptr;
}
}

std::span<const FieldInfo> fields()
{
    return layout;
}

Frame decode(QByteArrayView bytes)
{
    Frame result;
    if (bytes.size() < 4) {
        return result;
    }
    const Header header{qFromLittleEndian<quint16>(bytes.constData()),
        static_cast<quint8>(bytes[2]), static_cast<quint8>(bytes[3])};
    result.header = header;
    if (bytes.size() < header.size) {
        return result;
    }
    if (header.size < 4 || bytes.size() != header.size) {
        result.status = Status::SizeMismatch;
        return result;
    }
    if (header.format != 2 || header.content != 2) {
        result.status = Status::UnsupportedFormat;
        return result;
    }
    if (header.size != size) {
        result.status = Status::SizeMismatch;
        return result;
    }
    std::copy_n(bytes.constData(), size, result.m_bytes.begin());
    result.status = Status::Valid;
    return result;
}

std::optional<quint64> Frame::raw(Field field, int index) const
{
    const auto* info = describe(field);
    if (status != Status::Valid || !info || index < 0 || index >= info->count) {
        return std::nullopt;
    }
    const auto* bytes = m_bytes.data() + info->offset + index * info->width;
    switch (info->width) {
    case 2: return qFromLittleEndian<quint16>(bytes);
    case 4: return qFromLittleEndian<quint32>(bytes);
    case 8: return qFromLittleEndian<quint64>(bytes);
    }
    return std::nullopt;
}

std::optional<double> Frame::value(Field field, int index) const
{
    const auto* info = describe(field);
    const auto input = raw(field, index);
    if (!input || !info->publishedByRenoir || info->unit.isEmpty() || *input == info->unavailableMarker) {
        return std::nullopt;
    }
    const auto value = static_cast<double>(*input) / info->divisor;
    if (info->unit == u"%" && value > 100) {
        return std::nullopt;
    }
    return value;
}

std::optional<quint64> Frame::boottimeNs() const
{
    const auto time = raw(SystemClockCounter);
    if (!time || *time == 0 || *time == std::numeric_limits<quint64>::max()) {
        return std::nullopt;
    }
    return time;
}

std::optional<double> Frame::slotMean(Field field) const
{
    const auto* info = describe(field);
    if (!info || info->count < 2)
        return std::nullopt;
    double sum = 0;
    for (int slot = 0; slot < info->count; ++slot) {
        const auto reading = value(field, slot);
        if (!reading)
            return std::nullopt;
        sum += *reading;
    }
    return sum / info->count;
}

std::optional<bool> Frame::throttleActive(ThrottleReason reason) const
{
    const auto mask = raw(ThrottleStatus);
    // Renoir widens the 16-bit firmware word to 32 bits in gpu_metrics.
    if (!mask || *mask >= std::numeric_limits<quint16>::max())
        return std::nullopt;
    return (*mask & (quint64{1} << static_cast<int>(reason))) != 0;
}

std::optional<QStringList> Frame::activeThrottlers() const
{
    const auto mask = raw(IndependentThrottleStatus);
    if (!mask || *mask == std::numeric_limits<quint64>::max()) {
        return std::nullopt;
    }
    struct Throttler { int bit; QStringView name; };
    // Independent SMU_THROTTLER_* bits present in renoir_throttler_map.
    constexpr Throttler throttlers[]{
        {4, u"spl"}, {5, u"fppt"}, {6, u"sppt"}, {7, u"sppt_apu"},
        {17, u"tdc_soc"}, {19, u"tdc_vdd"}, {21, u"edc_cpu"}, {22, u"edc_gfx"},
        {32, u"temp_gpu"}, {33, u"temp_core"}, {37, u"temp_soc"}, {46, u"prochot_cpu"}, {47, u"prochot_gfx"},
    };
    QStringList active;
    for (const auto& [bit, name] : throttlers) {
        if (*mask & (quint64{1} << bit)) {
            active.append(name.toString());
        }
    }
    return active;
}
}
