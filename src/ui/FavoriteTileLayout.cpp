#include "ui/FavoriteTileLayout.h"
#include "core/FavoriteSensors.h"
#include "ui/FavoriteCardLayout.h"

#include <algorithm>
#include <numeric>
#include <utility>

namespace {
constexpr QSize singleCell(1, 1);

qint64 area(QSize size)
{
    return static_cast<qint64>(size.width()) * size.height();
}

int cellCount(int extent, int minimum, int spacing)
{
    return static_cast<int>((static_cast<qint64>(extent) + spacing) / (static_cast<qint64>(minimum) + spacing));
}

qint64 cellOffset(int cell, int count, int extent, int spacing)
{
    const int content = extent - (count - 1) * spacing;
    const auto step = static_cast<qint64>(content / count) + spacing;
    return cell * step + std::min(cell, content % count);
}

class Placement {
public:
    Placement(QSize bounds, int count)
        : tiles(count), m_bounds(bounds), m_available(area(bounds)), m_pending(count)
    {}

    [[nodiscard]] qint64 budget() const { return m_available - (m_pending - 1); }

    [[nodiscard]] bool canPlace(const QRect& rect) const
    {
        return rect.isValid() && QRect(QPoint{}, m_bounds).contains(rect) && area(rect.size()) <= budget()
            && std::ranges::none_of(tiles, [&rect](const auto& used) { return used.intersects(rect); });
    }

    void place(int index, const QRect& rect)
    {
        tiles[index] = rect;
        m_available -= area(rect.size());
        --m_pending;
    }

    void keepPrevious(int index, QSize size, const QRect& previous)
    {
        if (!tiles.at(index).isValid() && previous.size() == size && canPlace(previous)) {
            place(index, previous);
        }
    }

    [[nodiscard]] QRect firstFit(QSize size, QPoint origin) const
    {
        if (area(size) > budget()) {
            return {};
        }
        if (origin.x() >= 0 && origin.y() >= 0 && origin.x() <= m_bounds.width() - size.width()
            && origin.y() <= m_bounds.height() - size.height()) {
            const QRect prior(origin, size);
            if (canPlace(prior)) {
                return prior;
            }
        }

        // A first fit can slide toward the top and left until it reaches a
        // boundary or an occupied edge. Only those origins need to be tested.
        QList<int> rows{0};
        QList<int> columns{0};
        for (const auto& used : tiles) {
            if (!used.isValid()) {
                continue;
            }
            if (used.bottom() + 1 <= m_bounds.height() - size.height()) {
                rows.append(used.bottom() + 1);
            }
            if (used.right() + 1 <= m_bounds.width() - size.width()) {
                columns.append(used.right() + 1);
            }
        }
        std::ranges::sort(rows);
        rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
        std::ranges::sort(columns);
        columns.erase(std::unique(columns.begin(), columns.end()), columns.end());
        for (const int y : rows) {
            for (const int x : columns) {
                const QRect rect(QPoint(x, y), size);
                if (canPlace(rect)) {
                    return rect;
                }
            }
        }
        return {};
    }

    [[nodiscard]] QRect largestFit(QSize size, QPoint origin) const
    {
        if (const auto exact = firstFit(size, origin); exact.isValid()) {
            return exact;
        }

        QRect best;
        qint64 bestArea = 0;
        // Prefer the greatest area within the saved dimensions. Wider
        // candidates win ties, and firstFit tries the former origin first.
        const int maximumWidth = static_cast<int>(std::min<qint64>(size.width(), budget()));
        for (int width = maximumWidth; width > 0; --width) {
            const int maximumHeight = static_cast<int>(std::min<qint64>(size.height(), budget() / width));
            for (int height = maximumHeight; height > 0 && static_cast<qint64>(width) * height > bestArea; --height) {
                const auto rect = firstFit(QSize(width, height), origin);
                if (rect.isValid()) {
                    best = rect;
                    bestArea = area(rect.size());
                    break;
                }
            }
        }
        return best;
    }

    void fillGaps(std::optional<int> fixedIndex)
    {
        // Each move goes to an earlier cell in row-major order. Repeat so a
        // moved tile can open up space for a neighbor visited on the last pass.
        bool moved;
        do {
            moved = false;
            for (int index = 0; index < tiles.size(); ++index) {
                if (fixedIndex == index) {
                    continue;
                }
                const auto prior = tiles.at(index);
                tiles[index] = {};
                m_available += area(prior.size());
                ++m_pending;
                const auto earlier = firstFit(prior.size(), QPoint{});
                const auto next = earlier.isValid() ? earlier : prior;
                place(index, next);
                moved = moved || next != prior;
            }
        } while (moved);
    }

    QList<QRect> tiles;

private:
    QSize m_bounds;
    qint64 m_available;
    int m_pending;
};

std::optional<Placement> placeExact(Placement placement, const QList<QSize>& sizes, const QList<QRect>& previous)
{
    for (int i = 0; i < sizes.size(); ++i) {
        placement.keepPrevious(i, sizes.at(i), previous.value(i));
    }
    for (int i = 0; i < sizes.size(); ++i) {
        if (placement.tiles.at(i).isValid()) {
            continue;
        }
        const auto rect = placement.firstFit(sizes.at(i), previous.value(i).topLeft());
        if (!rect.isValid()) {
            return std::nullopt;
        }
        placement.place(i, rect);
    }
    return placement;
}
}

namespace lhm {
FavoriteTileGrid favoriteTileGrid(QSize available, QSize minimum, int spacing)
{
    if (available.isEmpty() || minimum.isEmpty() || spacing < 0) {
        return {available, QSize(0, 0), spacing};
    }
    return {available,
            QSize(cellCount(available.width(), minimum.width(), spacing),
                  cellCount(available.height(), minimum.height(), spacing)),
            spacing};
}

QRect FavoriteTileGrid::pixels(const QRect& tile) const
{
    if (!tile.isValid() || !QRect(QPoint{}, cells).contains(tile)) {
        return {};
    }
    const auto x = static_cast<int>(cellOffset(tile.x(), cells.width(), available.width(), spacing));
    const auto y = static_cast<int>(cellOffset(tile.y(), cells.height(), available.height(), spacing));
    const auto right = static_cast<int>(cellOffset(tile.right() + 1, cells.width(), available.width(), spacing) - spacing);
    const auto bottom = static_cast<int>(cellOffset(tile.bottom() + 1, cells.height(), available.height(), spacing) - spacing);
    return {x, y, right - x, bottom - y};
}

std::optional<QList<QRect>> layoutAutomaticFavoriteTiles(int count, QSize cells)
{
    return layoutFavoriteCards(count, cells, {singleCell, singleCell});
}

std::optional<QList<QRect>> layoutFavoriteTiles(QSize cells, const QList<QSize>& preferred,
                                              const QList<QRect>& previous, std::optional<FavoriteTileResize> resize)
{
    if (preferred.size() > favoriteSensorLimit || (resize && (resize->index < 0 || resize->index >= preferred.size()))) {
        return std::nullopt;
    }
    if (preferred.isEmpty()) {
        return QList<QRect>{};
    }
    if (cells.isEmpty() || area(cells) < preferred.size()) {
        return std::nullopt;
    }
    const auto count = static_cast<int>(preferred.size());
    Placement placement(cells, count);
    if (resize) {
        const auto size = resize->size;
        if (size.isEmpty() || size.boundedTo(cells) != size || area(size) > placement.budget()) {
            return std::nullopt;
        }
        const auto prior = previous.value(resize->index);
        const QPoint origin(std::clamp(prior.x(), 0, cells.width() - size.width()),
                            std::clamp(prior.y(), 0, cells.height() - size.height()));
        placement.place(resize->index, QRect(origin, size));
    }

    QList<QSize> sizes;
    sizes.reserve(count);
    bool reducing = false;
    for (int index = 0; index < count; ++index) {
        const bool active = resize && resize->index == index;
        const auto size = active ? resize->size : preferred.at(index).expandedTo(singleCell);
        sizes.append(size.boundedTo(cells));
        const auto prior = previous.value(index).size();
        reducing |= (!resize || active) && size != prior && size.boundedTo(prior) == size;
    }
    const auto finish = [resize, reducing](Placement result) {
        if (resize || reducing) {
            result.fillGaps(resize ? std::optional{resize->index} : std::nullopt);
        }
        return std::move(result.tiles);
    };
    // A reduction can open space before tiles displaced by an earlier expansion.
    // Try filling those cells in favorites order while keeping the active tile anchored.
    if (reducing) {
        if (auto exact = placeExact(placement, sizes, {})) {
            return finish(std::move(*exact));
        }
    }
    if (auto exact = placeExact(placement, sizes, previous)) {
        return finish(std::move(*exact));
    }

    const auto neighborPositions = reducing ? QList<QRect>{} : previous;
    QList<int> priority(count);
    std::iota(priority.begin(), priority.end(), 0);
    const auto desiredArea = [&preferred](int index) {
        return area(preferred.at(index).expandedTo(singleCell));
    };
    std::stable_sort(priority.begin(), priority.end(), [&desiredArea](int first, int second) {
        return desiredArea(first) > desiredArea(second);
    });

    // Place larger preferences before smaller ones. Within an equal-area
    // group, keep compatible positions before moving blocked neighbors.
    for (int first = 0; first < count;) {
        int end = first + 1;
        const auto groupArea = desiredArea(priority.at(first));
        while (end < count && desiredArea(priority.at(end)) == groupArea) {
            ++end;
        }
        for (int pos = first; pos < end; ++pos) {
            const int index = priority.at(pos);
            placement.keepPrevious(index, sizes.at(index), neighborPositions.value(index));
        }
        for (int pos = first; pos < end; ++pos) {
            const int index = priority.at(pos);
            if (!placement.tiles.at(index).isValid()) {
                // Reserve one free cell per remaining tile, ensuring that an
                // accepted active size can always fall back to 1×1 neighbors.
                placement.place(index, placement.largestFit(sizes.at(index), neighborPositions.value(index).topLeft()));
            }
        }
        first = end;
    }
    return finish(std::move(placement));
}
}
