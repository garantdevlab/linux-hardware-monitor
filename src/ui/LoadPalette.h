#pragma once

#include <QColor>
#include <QGradient>

namespace lhm {
// The normalized load runs from 0 to 1, with stops at each quarter.
[[nodiscard]] QColor loadColor(qreal fraction, bool dark);
[[nodiscard]] QColor interpolateColor(const QColor& from, const QColor& to, float progress);
[[nodiscard]] QColor accentScaleColor(qreal fraction, const QColor& accent, bool dark);
[[nodiscard]] QColor indicatorTrackColor(const QColor& card, const QColor& accent, const QColor& text);
[[nodiscard]] QGradientStops manualScaleStops(const QColor& start, bool dark, int variant);
[[nodiscard]] QColor gradientColor(const QGradientStops& stops, qreal fraction);
}
