#pragma once

#include "core/ApplicationSettings.h"

#include <QFont>
#include <QFontMetrics>

namespace lhm {
// Logical pixels, derived from the actual font. Qt applies device scaling.
struct SensorTableMetrics {
    int rowHeight;
    int headerHeight;
    int iconExtent;
    int indentation;

    static SensorTableMetrics fromFont(const QFont& font, TableDensity density)
    {
        const int height = QFontMetrics(font).height();
        QFont bold = font;
        bold.setBold(true);
        const int extra = density == TableDensity::Spacious ? 8 : density == TableDensity::Standard ? 4 : 0;
        return {qMax(18, qMax(height, QFontMetrics(bold).height()) + 4) + extra,
                qMax(23, height + 8) + extra / 2, qMax(12, height - 2), qMax(12, height)};
    }
};
}
