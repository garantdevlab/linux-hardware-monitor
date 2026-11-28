#pragma once

#include <QList>
#include <QRect>
#include <QSize>
#include <optional>

namespace lhm {
struct FavoriteCardLayoutMetrics {
    QSize narrowMinimum;
    QSize wideMinimum;
    int spacing = 0;
    double preferredAspectRatio = 1.8;
};

// Coordinates are relative to the available area. A null result means no readable layout fits.
[[nodiscard]] std::optional<QList<QRect>> layoutFavoriteCards(int count, QSize available,
                                                             const FavoriteCardLayoutMetrics& metrics);
}
