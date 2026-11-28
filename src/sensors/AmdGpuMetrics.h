#pragma once

#include <QByteArrayView>
#include <QStringList>
#include <QStringView>
#include <array>
#include <optional>
#include <span>

namespace lhm::amdGpuMetrics {
enum class Status { Valid, ShortRead, SizeMismatch, UnsupportedFormat };
enum class ThrottleReason { CoreTemperature = 4, CpuProchot = 9 };

enum class Field {
    TemperatureGfx, TemperatureSoc, TemperatureCore, TemperatureL3,
    AverageGfxActivity, AverageMmActivity, SystemClockCounter,
    AverageSocketPower, AverageCpuPower, AverageSocPower, AverageGfxPower, AverageCorePower,
    AverageGfxclk, AverageSocclk, AverageUclk, AverageFclk, AverageVclk, AverageDclk,
    CurrentGfxclk, CurrentSocclk, CurrentUclk, CurrentFclk, CurrentVclk, CurrentDclk,
    CurrentCoreclk, CurrentL3clk, ThrottleStatus, FanPwm, IndependentThrottleStatus,
};

struct FieldInfo {
    Field field;
    QStringView name;
    int count;
    QStringView rawUnit;
    QStringView unit;
    bool publishedByRenoir;
    quint64 unavailableMarker;
    int offset;
    int width;
    double divisor;
};

struct Header {
    quint16 size;
    quint8 format;
    quint8 content;
};

class Frame {
public:
    Status status = Status::ShortRead;
    std::optional<Header> header;

    // Includes the all-ones marker for diagnostics. A missing optional means
    // the frame, field, or field index cannot be decoded.
    [[nodiscard]] std::optional<quint64> raw(Field field, int index = 0) const;
    // A numeric measurement is returned only for populated Renoir fields
    // whose Linux driver scale can be applied without more platform data.
    [[nodiscard]] std::optional<double> value(Field field, int index = 0) const;
    [[nodiscard]] std::optional<double> slotMean(Field field) const;
    [[nodiscard]] std::optional<bool> throttleActive(ThrottleReason reason) const;
    [[nodiscard]] std::optional<quint64> boottimeNs() const;
    [[nodiscard]] std::optional<QStringList> activeThrottlers() const;

private:
    friend Frame decode(QByteArrayView bytes);
    std::array<char, 128> m_bytes{};
};

[[nodiscard]] std::span<const FieldInfo> fields();
[[nodiscard]] Frame decode(QByteArrayView bytes);
}
