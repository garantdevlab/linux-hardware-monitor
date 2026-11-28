#pragma once

#include <QList>
#include <QRect>
#include <QStringList>
#include <array>

namespace lhm {
inline constexpr int maximumSensorPanels = 5;

enum class MainWindowMode { Sensors, Favorites };

struct PanelLayoutState {
    std::array<QList<int>, maximumSensorPanels - 1> splitterWeights;
    std::array<QList<int>, maximumSensorPanels> columnWidths;
    QStringList collapsedGroups;
};

struct WindowLayout {
    QRect normalGeometry;
    bool maximized = false;
    PanelLayoutState panels;
};
}
