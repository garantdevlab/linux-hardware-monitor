#pragma once

#include "core/ApplicationSettings.h"
#include "core/FavoriteSensors.h"

#include <QColor>
#include <QMargins>
#include <QPalette>
#include <QStringView>
#include <array>

class QPainter;
class QRect;

namespace lhm {
[[nodiscard]] double relativeLuminance(const QColor& color);
// QMenu uses one style inset for all four sides.
inline constexpr QMargins contextMenuShadowMargins{10, 10, 10, 10};
inline constexpr int popupContentPadding = 8;
void paintContextMenuShadow(QPainter& painter, const QRect& popup);

struct FavoritesCardTheme {
    QColor page;
    QColor card;
    QColor cardMenuBackground{};
    QColor border;
    QColor header;
    QColor iconBackground;
    std::array<QColor, favoriteAccentCount> accents;
    QColor warning;
    QColor critical;
    bool operator==(const FavoritesCardTheme&) const = default;
};

struct UiTheme {
    QColor window;
    QColor panel;
    QColor sensorPage = window;
    QColor component;
    QColor row;
    QColor alternateRow;
    QColor hoveredRow;
    QColor selection;
    QColor text;
    QColor mutedText;
    QColor header;
    QColor sensorHeader = header;
    QColor border;
    QColor control;
    QColor link;
    FavoritesCardTheme favorites;
    QColor systemAccent{};
    QColor visualizationAccent = link;

    bool operator==(const UiTheme&) const = default;
    [[nodiscard]] QPalette widgetPalette() const;
    [[nodiscard]] QPalette headerPalette() const;
    [[nodiscard]] QString contextMenuFrameStyle(QStringView selector, const QColor& background = {}) const;
    [[nodiscard]] QColor contextMenuHoverColor(const QColor& background = {}) const;
    [[nodiscard]] static const UiTheme& resolve(InterfaceTheme mode);
    [[nodiscard]] static const std::array<QColor, favoriteAccentCount>& manualSolidAccents();
    [[nodiscard]] static UiTheme fromSystem(const QPalette& palette, Qt::ColorScheme scheme,
                                            QColor accent, bool adwaitaFrame);
};
}
