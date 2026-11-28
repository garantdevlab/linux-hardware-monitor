#include "ui/UiTheme.h"

#include <QGuiApplication>
#include <QPainter>
#include <QStyleHints>
#include <cmath>

namespace {
constexpr int contextMenuRadius = 8;

QColor mix(const QColor& base, const QColor& tint, float amount)
{
    return QColor::fromRgbF(std::lerp(base.redF(), tint.redF(), amount),
                            std::lerp(base.greenF(), tint.greenF(), amount),
                            std::lerp(base.blueF(), tint.blueF(), amount));
}
}

namespace lhm {
const std::array<QColor, favoriteAccentCount>& UiTheme::manualSolidAccents()
{
    static const std::array<QColor, favoriteAccentCount> colors{
        QColor("#23ABF5"), QColor("#557FEA"), QColor("#19A8B4"), QColor("#42C844"), QColor("#0BA67A"),
        QColor("#F38727"), QColor("#8055E8"), QColor("#AE58CA"), QColor("#E84470"), QColor("#758B9F"),
    };
    return colors;
}

double relativeLuminance(const QColor& color)
{
    const auto linear = [](double channel) {
        return channel <= 0.04045 ? channel / 12.92 : std::pow((channel + 0.055) / 1.055, 2.4);
    };
    return 0.2126 * linear(color.redF()) + 0.7152 * linear(color.greenF()) + 0.0722 * linear(color.blueF());
}

void paintContextMenuShadow(QPainter& painter, const QRect& popup)
{
    const auto shadow = QRectF(popup.marginsRemoved(contextMenuShadowMargins)).translated(1, 3);
    painter.save();
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Qt::NoPen);
    for (int spread = 6; spread >= 0; --spread) {
        painter.setBrush(QColor(16, 29, 46, 3 + (6 - spread) * 2));
        const int radius = contextMenuRadius + spread;
        painter.drawRoundedRect(shadow.adjusted(-spread, -spread, spread, spread), radius, radius);
    }
    painter.restore();
}

const UiTheme& UiTheme::resolve(InterfaceTheme mode)
{
    static const UiTheme dark{
        .window = QColor("#202328"), .panel = QColor("#202328"),
        .component = QColor("#244366"),
        .row = QColor("#25282D"), .alternateRow = QColor("#292D33"),
        .hoveredRow = QColor("#2D3F54"), .selection = QColor("#345477"),
        .text = QColor("#E8EDF3"), .mutedText = QColor("#A8B5C5"),
        .header = QColor("#303944"), .border = QColor("#39414B"),
        .control = QColor("#30353D"), .link = QColor("#9BC9F7"),
        .favorites = {
            .page = QColor("#151E26"), .card = QColor("#19242D"), .border = QColor("#528DBB"),
            .header = QColor("#203B53"), .iconBackground = {},
            .accents = {QColor("#82C9EB"), QColor("#8BA7E3"), QColor("#68C6CE"), QColor("#A8C28E"),
                        QColor("#82C8AE"), QColor("#D5BC85"), QColor("#B5ACE4"), QColor("#BB9ACB"),
                        QColor("#DA9FBD"), QColor("#9FB8CF")},
            .warning = QColor("#FFA95D"), .critical = QColor("#FF858B")
        }
    };
    static const QColor lightPage("#F8F8F6");
    static const QColor lightSurface(Qt::white);
    static const QColor lightSection("#E4EDF4");
    static const QColor lightStripe("#F0F4F7");
    static const QColor lightBorder("#D5DFE6");
    static const QColor lightAccent("#5B91B8");
    static const UiTheme light{
        .window = lightPage, .panel = lightSurface,
        .component = QColor("#CADCEB"),
        .row = lightSurface, .alternateRow = lightStripe,
        .hoveredRow = lightSection, .selection = QColor("#B8D1E5"),
        .text = QColor("#202D3C"), .mutedText = QColor("#506477"),
        .header = lightSection, .border = lightBorder,
        .control = lightStripe, .link = lightAccent.darker(140),
        .favorites = {
            .page = lightPage, .card = lightSurface, .cardMenuBackground = lightPage,
            .border = lightBorder,
            .header = lightSection, .iconBackground = lightSection,
            .accents = {QColor("#266893"), QColor("#3F5F9E"), QColor("#1B6B73"), QColor("#526A3A"),
                        QColor("#246D58"), QColor("#785B29"), QColor("#63528F"), QColor("#775187"),
                        QColor("#925373"), QColor("#4B627A")},
            .warning = QColor("#9D4A09"), .critical = QColor("#A32838")
        },
        .visualizationAccent = lightAccent
    };
    if (mode == InterfaceTheme::System) {
        return QGuiApplication::styleHints()->colorScheme() == Qt::ColorScheme::Light ? light : dark;
    }
    return mode == InterfaceTheme::SoftBlueLight ? light : dark;
}

UiTheme UiTheme::fromSystem(const QPalette& palette, Qt::ColorScheme scheme, QColor accent, bool adwaitaFrame)
{
    const auto qtWindow = palette.color(QPalette::Window);
    const bool dark = scheme == Qt::ColorScheme::Dark
        || (scheme == Qt::ColorScheme::Unknown && qtWindow.lightness() < 128);
    auto theme = resolve(dark ? InterfaceTheme::SoftBlueDark : InterfaceTheme::SoftBlueLight);
    if (!accent.isValid()) {
        accent = palette.color(QPalette::Accent);
    }
    if (!accent.isValid() || accent.alpha() != 255) {
        accent = theme.link;
    }

    const int gray = qGray(qtWindow.rgb());
    theme.window = (gray < 128) == dark ? QColor(gray, gray, gray) : QColor(dark ? "#262626" : "#f6f6f6");
    if (adwaitaFrame) {
        // A Wayland move grab can drop QWidget keyboard focus while the
        // decoration stays active. Use the same surface color for both groups.
        theme.window = QColor(dark ? "#2e2e32" : "#ffffff");
    }
    theme.panel = theme.window;
    theme.sensorPage = theme.window;
    theme.row = QColor(dark ? "#242424" : "#ffffff");
    theme.alternateRow = QColor(dark ? "#2b2b2b" : "#f2f2f2");
    theme.text = QColor(dark ? "#f5f5f5" : "#202020");
    theme.mutedText = QColor(dark ? "#c1c1c1" : "#565656");
    theme.header = QColor(dark ? "#383838" : "#ececec");
    theme.sensorHeader = theme.header;
    theme.border = QColor(dark ? "#515151" : "#cecece");
    theme.control = QColor(dark ? "#414141" : "#ededed");

    theme.component = mix(theme.alternateRow, accent, dark ? 0.20F : 0.15F);
    theme.hoveredRow = mix(theme.alternateRow, accent, 0.10F);
    theme.selection = mix(theme.row, accent, dark ? 0.48F : 0.36F);
    theme.favorites.page = theme.window;
    theme.favorites.card = QColor(dark ? "#252525" : "#f7f7f7");
    theme.favorites.cardMenuBackground = QColor{};
    theme.favorites.header = mix(theme.favorites.card, accent, dark ? 0.15F : 0.10F);
    theme.favorites.border = mix(theme.border, accent, 0.46F);
    theme.favorites.iconBackground = mix(theme.favorites.card, accent, 0.13F);

    const double background = relativeLuminance(theme.favorites.card);
    theme.link = accent;
    // Keep the accent recognizable while making small marks and text legible.
    for (int step = 1; step <= 10; ++step) {
        const double ink = relativeLuminance(theme.link);
        if ((std::max(background, ink) + 0.05) / (std::min(background, ink) + 0.05) >= 4.5) {
            break;
        }
        theme.link = mix(accent, theme.text, static_cast<float>(step) / 10.0F);
    }
    theme.systemAccent = theme.link;
    theme.visualizationAccent = theme.link;
    return theme;
}

QPalette UiTheme::widgetPalette() const
{
    QPalette palette;
    palette.setColor(QPalette::Window, window);
    palette.setColor(QPalette::Base, row);
    palette.setColor(QPalette::AlternateBase, alternateRow);
    palette.setColor(QPalette::Button, control);
    palette.setColor(QPalette::Highlight, selection);
    palette.setColor(QPalette::Accent, systemAccent.isValid() ? systemAccent : selection);
    palette.setColor(QPalette::WindowText, text);
    palette.setColor(QPalette::Text, text);
    palette.setColor(QPalette::ButtonText, text);
    palette.setColor(QPalette::HighlightedText, text);
    palette.setColor(QPalette::BrightText, text);
    palette.setColor(QPalette::PlaceholderText, mutedText);
    palette.setColor(QPalette::ToolTipBase, control);
    palette.setColor(QPalette::ToolTipText, text);
    palette.setColor(QPalette::Link, link);
    palette.setColor(QPalette::LinkVisited, link);
    palette.setColor(QPalette::Light, header);
    palette.setColor(QPalette::Midlight, control);
    palette.setColor(QPalette::Mid, border);
    palette.setColor(QPalette::Dark, border);
    palette.setColor(QPalette::Shadow, border);
    palette.setColor(QPalette::Disabled, QPalette::WindowText, mutedText);
    palette.setColor(QPalette::Disabled, QPalette::Text, mutedText);
    palette.setColor(QPalette::Disabled, QPalette::ButtonText, mutedText);
    return palette;
}

QPalette UiTheme::headerPalette() const
{
    QPalette palette = systemAccent.isValid() ? widgetPalette() : QPalette{};
    palette.setColor(QPalette::Button, sensorHeader);
    palette.setColor(QPalette::Window, sensorHeader);
    return palette;
}

QString UiTheme::contextMenuFrameStyle(QStringView selector, const QColor& background) const
{
    const auto& fill = background.isValid() ? background : favorites.card;
    return QStringLiteral("%1 { background: %2; border: 1px solid %3; border-radius: %4px;"
                          " margin: %5px %6px %7px %8px; }")
        .arg(selector, fill.name(), border.name(), QString::number(contextMenuRadius),
             QString::number(contextMenuShadowMargins.top()), QString::number(contextMenuShadowMargins.right()),
             QString::number(contextMenuShadowMargins.bottom()), QString::number(contextMenuShadowMargins.left()));
}

QColor UiTheme::contextMenuHoverColor(const QColor& background) const
{
    return mix(background.isValid() ? background : favorites.card, link, 0.23F);
}
}
