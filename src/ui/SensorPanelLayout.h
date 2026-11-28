#pragma once

#include "core/ApplicationSettings.h"
#include "core/WindowLayout.h"

#include <QHash>
#include <QList>
#include <QPersistentModelIndex>
#include <QPointer>
#include <QSet>
#include <QSplitter>
#include <array>

class QAbstractItemModel;

namespace lhm {
class SensorPanelModel;
class SensorTreeView;
class SensorPanelLayout final : public QSplitter {
    Q_OBJECT

public:
    explicit SensorPanelLayout(QAbstractItemModel* model, QWidget* parent = nullptr);

    [[nodiscard]] int panelCount() const { return m_panelCount; }
    void setPanelCount(int count);
    void applyInterfaceSettings(const InterfaceSettings& settings);
    [[nodiscard]] PanelLayoutState layoutState() const;
    void restoreLayout(const PanelLayoutState& layout);
    void resetLayout();
    // Logical table projection before folding groups or distributing rows across panels.
    [[nodiscard]] QModelIndexList tableChildren(const QModelIndex& parent = {}) const;
    void rememberFocus(const QWidget* focused);
    void restoreFocus();

signals:
    void panelCountChanged(int count);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
    QSplitterHandle* createHandle() override;
    void resizeEvent(QResizeEvent* event) override;

private:
    void scheduleFlow();
    void invalidateFlow();
    void reflow();
    void restorePanelSizes();
    [[nodiscard]] QList<int> preferredWeights(int mode) const;
    void setGroupExpanded(SensorPanelModel* panel, const QModelIndex& index, bool expanded);
    [[nodiscard]] SensorTreeView* tree(int panel) const;
    [[nodiscard]] int panelWithRememberedFocus() const;
    [[nodiscard]] bool isHidden(const QModelIndex& index) const;

    struct Position {
        QPersistentModelIndex current;
        QPersistentModelIndex top;
    };

    QPointer<QAbstractItemModel> m_source;
    std::array<SensorPanelModel*, maximumSensorPanels> m_models{};
    GroupAppearance m_groupAppearance;
    QSet<QString> m_hiddenGroupIds;
    QHash<QString, qsizetype> m_groupRanks;
    QSet<QPersistentModelIndex> m_collapsed;
    QSet<QString> m_collapsedGroupIds;
    std::array<Position, maximumSensorPanels> m_hiddenPositions;
    bool m_restoringFlow = false;
    bool m_resizingHeight = false;
    bool m_flowPending = false;
    bool m_flowDirty = true;
    int m_panelCount = 0;
    int m_projectedPanelCount = 0;
    std::array<int, maximumSensorPanels - 1> m_projectedCapacity{};
    int m_focusBeforeSwitch = -1;
    int m_rememberedFocusPane = -1;
    std::array<QList<int>, maximumSensorPanels + 1> m_modeSizes;
};
}
