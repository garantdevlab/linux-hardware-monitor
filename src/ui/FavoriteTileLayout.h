#pragma once

#include <QList>
#include <QRect>
#include <QSize>
#include <optional>

namespace lhm {
struct FavoriteTileResize {
    int index;
    QSize size;
};

struct FavoriteTileGrid {
    QSize available;
    QSize cells;
    int spacing = 0;

    [[nodiscard]] QRect pixels(const QRect& tile) const;
};

[[nodiscard]] FavoriteTileGrid favoriteTileGrid(QSize available, QSize minimum, int spacing);

[[nodiscard]] std::optional<QList<QRect>> layoutAutomaticFavoriteTiles(int count, QSize cells);

// Input and result rectangles are in cell coordinates, indexed by favorites order.
[[nodiscard]] std::optional<QList<QRect>> layoutFavoriteTiles(
    QSize cells, const QList<QSize>& preferred, const QList<QRect>& previous = {},
    std::optional<FavoriteTileResize> resize = std::nullopt);
}
