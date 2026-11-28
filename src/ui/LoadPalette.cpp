#include "ui/LoadPalette.h"
#include "ui/UiTheme.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace lhm {
QColor interpolateColor(const QColor& from, const QColor& to, float progress)
{
    return QColor::fromRgbF(std::lerp(from.redF(), to.redF(), progress),
                            std::lerp(from.greenF(), to.greenF(), progress),
                            std::lerp(from.blueF(), to.blueF(), progress));
}

QColor loadColor(qreal fraction, bool dark)
{
    static constexpr std::array light{0x2575bcU, 0x168348U, 0xa47c00U, 0xc6560aU, 0xb82640U};
    static constexpr std::array night{0x43a8ffU, 0x4cce81U, 0xeccc54U, 0xff9c45U, 0xff606dU};
    const auto& colors = dark ? night : light;
    const auto position = fraction * static_cast<qreal>(colors.size() - 1);
    const auto left = std::min(static_cast<std::size_t>(position), colors.size() - 2);
    return interpolateColor(QColor::fromRgb(colors[left]), QColor::fromRgb(colors[left + 1]),
                            static_cast<float>(position - static_cast<qreal>(left)));
}

QColor accentScaleColor(qreal fraction, const QColor& accent, bool dark)
{
    const qreal hue = accent.hsvHueF();
    const bool green = hue >= 0.18 && hue <= 0.47;
    const bool red = hue >= 0.89 || (hue >= 0 && hue < 0.06);
    const auto& surface = UiTheme::resolve(dark ? InterfaceTheme::SoftBlueDark : InterfaceTheme::SoftBlueLight).favorites.card;
    const auto low = interpolateColor(accent, surface, 0.32F);
    const auto middle = QColor(dark ? "#ECCC54" : "#B68412");
    const auto warm = QColor(dark ? "#FF9C45" : "#C6560A");
    const auto high = QColor(dark ? "#FF4D59" : "#BF1633");
    const auto tone = [&](const QColor& color) {
        return interpolateColor(color, surface, 0.24F);
    };
    const std::array stops{low,
        green ? tone(QColor(dark ? "#A6C957" : "#799630"))
              : red ? interpolateColor(low, tone(warm), 0.30F) : interpolateColor(low, tone(middle), 0.30F),
        red ? interpolateColor(low, tone(warm), 0.65F) : tone(middle),
        tone(warm), tone(high)};
    const auto position = std::clamp(fraction, 0.0, 1.0) * 4;
    const auto left = std::min(static_cast<std::size_t>(position), stops.size() - 2);
    return interpolateColor(stops[left], stops[left + 1],
                            static_cast<float>(position - static_cast<qreal>(left)));
}
QColor indicatorTrackColor(const QColor& card, const QColor& accent, const QColor& text)
{
    return accent.isValid() ? interpolateColor(card, accent, 0.24F) : interpolateColor(card, text, 0.15F);
}

QGradientStops manualScaleStops(const QColor& start, bool dark, int variant)
{
    struct Transition {
        qreal hold, middle, warm;
        unsigned middleColor, warmColor;
    };
    static constexpr std::array variants{
        Transition{0.31, 0.58, 0.83, 0xc5da43, 0xffa137},
        Transition{0.13, 0.37, 0.76, 0xe9eb48, 0xffa82d},
        Transition{0.14, 0.38, 0.60, 0xf7ce3f, 0xff8a28},
        Transition{0.39, 0.64, 0.86, 0x8bcf53, 0xffbd40},
        Transition{0.18, 0.49, 0.74, 0x41dac5, 0xf5bc4c},
        Transition{0.21, 0.47, 0.70, 0xffbd58, 0xff7440},
        Transition{0.18, 0.48, 0.82, 0xb89bff, 0xff7c62},
        Transition{0.24, 0.51, 0.78, 0xdc83e7, 0xff9a57},
        Transition{0.28, 0.56, 0.86, 0xff83a3, 0xff754b},
        Transition{0.12, 0.44, 0.80, 0x85bfff, 0xffad5b},
    };
    const auto& stops = variants.at(static_cast<std::size_t>(std::clamp(variant, 0, 9)));
    const auto tone = [dark](unsigned rgb) {
        const auto color = QColor::fromRgb(rgb);
        return dark ? color : color.darker(118);
    };
    return {{0, start}, {stops.hold, start}, {stops.middle, tone(stops.middleColor)},
            {stops.warm, tone(stops.warmColor)}, {1, QColor(dark ? "#FF384D" : "#C51030")}};
}

QColor gradientColor(const QGradientStops& stops, qreal fraction)
{
    const auto next = std::ranges::lower_bound(stops, fraction, {}, &QGradientStop::first);
    if (next == stops.cbegin()) {
        return next->second;
    }
    if (next == stops.cend()) {
        return stops.back().second;
    }
    const auto previous = next - 1;
    return interpolateColor(previous->second, next->second,
        static_cast<float>((fraction - previous->first) / (next->first - previous->first)));
}

}
