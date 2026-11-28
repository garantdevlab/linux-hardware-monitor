#include "ui/FavoriteCardLayout.h"
#include "core/FavoriteSensors.h"

#include <cmath>
#include <limits>

namespace {
using lhm::FavoriteCardLayoutMetrics;

int preferredRows(int count, QSize available)
{
    switch (count) {
    case 1:
    case 3:
        return 1;
    case 2:
        return available.width() >= available.height() ? 1 : 2;
    case 4:
    case 5:
        return 2;
    default:
        return 0;
    }
}

qint64 withoutSpacing(int extent, int cells, int spacing)
{
    return static_cast<qint64>(extent) - static_cast<qint64>(cells - 1) * spacing;
}

bool fits(int count, int rows, QSize available, const FavoriteCardLayoutMetrics& metrics)
{
    const int columns = (count + rows - 1) / rows;
    const auto minimumWidth = withoutSpacing(available.width(), columns, metrics.spacing) / columns;
    if (minimumWidth < metrics.narrowMinimum.width()) {
        return false;
    }
    const bool wide = !metrics.wideMinimum.isEmpty() && minimumWidth >= metrics.wideMinimum.width();
    const auto minimumHeight = withoutSpacing(available.height(), rows, metrics.spacing) / rows;
    return minimumHeight >= (wide ? metrics.wideMinimum : metrics.narrowMinimum).height();
}

double aspectScore(int count, int rows, QSize available, const FavoriteCardLayoutMetrics& metrics)
{
    const auto height = static_cast<double>(withoutSpacing(available.height(), rows, metrics.spacing)) / rows;
    const auto target = std::log(height) + std::log(metrics.preferredAspectRatio);
    const auto rowScore = [&](int columns) {
        const auto width = static_cast<double>(withoutSpacing(available.width(), columns, metrics.spacing)) / columns;
        const auto deviation = std::log(width) - target;
        return columns * deviation * deviation;
    };
    const int shortRowColumns = count / rows;
    const int longRows = count % rows;
    return (rows - longRows) * rowScore(shortRowColumns)
        + (longRows > 0 ? longRows * rowScore(shortRowColumns + 1) : 0.0);
}

QList<QRect> rectangles(int count, int rows, QSize available, int spacing)
{
    QList<QRect> cards;
    cards.reserve(count);
    const auto heightWithoutSpacing = static_cast<int>(withoutSpacing(available.height(), rows, spacing));
    const int rowHeight = heightWithoutSpacing / rows;
    const int extraHeight = heightWithoutSpacing % rows;
    const int extraColumns = count % rows;

    int y = 0;
    for (int row = 0; row < rows; ++row) {
        const int height = rowHeight + (row < extraHeight ? 1 : 0);
        const int columns = count / rows + (row < extraColumns ? 1 : 0);
        const auto widthWithoutSpacing = static_cast<int>(withoutSpacing(available.width(), columns, spacing));
        const int cellWidth = widthWithoutSpacing / columns;
        const int extraWidth = widthWithoutSpacing % columns;

        int x = 0;
        for (int column = 0; column < columns; ++column) {
            const int width = cellWidth + (column < extraWidth ? 1 : 0);
            cards.append(QRect(x, y, width, height));
            x += width + (column + 1 < columns ? spacing : 0);
        }
        y += height + (row + 1 < rows ? spacing : 0);
    }
    return cards;
}
}

namespace lhm {
std::optional<QList<QRect>> layoutFavoriteCards(int count, QSize available, const FavoriteCardLayoutMetrics& metrics)
{
    if (count == 0) {
        return QList<QRect>{};
    }
    if (count < 0 || count > favoriteSensorLimit || available.isEmpty() || metrics.narrowMinimum.isEmpty()
        || metrics.spacing < 0 || !std::isfinite(metrics.preferredAspectRatio) || metrics.preferredAspectRatio <= 0.0) {
        return std::nullopt;
    }

    const int preferred = preferredRows(count, available);
    if (preferred != 0 && fits(count, preferred, available, metrics)) {
        return rectangles(count, preferred, available, metrics.spacing);
    }

    // Evaluate each balanced row count in order. An exact tie keeps the earlier layout.
    int bestRows = 0;
    double bestScore = std::numeric_limits<double>::infinity();
    for (int rows = 1; rows <= count; ++rows) {
        if (fits(count, rows, available, metrics)) {
            const auto score = aspectScore(count, rows, available, metrics);
            if (score < bestScore) {
                bestRows = rows;
                bestScore = score;
            }
        }
    }
    if (bestRows == 0) {
        return std::nullopt;
    }
    return rectangles(count, bestRows, available, metrics.spacing);
}
}
