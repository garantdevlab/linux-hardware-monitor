#include "ui/SensorPanelLayout.h"
#include "ui/SensorTreeView.h"
#include "models/SensorPanelModel.h"
#include "models/SensorTreeModel.h"

#include <QEvent>
#include <QHeaderView>
#include <QMouseEvent>
#include <QResizeEvent>
#include <QScopedValueRollback>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QStyle>

#include <algorithm>
#include <functional>
#include <numeric>
#include <utility>

namespace {
constexpr int pageMargin = 5;
constexpr int panelGap = 6;

class SensorPanelHandle final : public QSplitterHandle {
public:
    SensorPanelHandle(QSplitter* splitter, std::function<void(bool)> dragChanged)
        : QSplitterHandle(Qt::Horizontal, splitter), m_dragChanged(std::move(dragChanged))
    {}

    QSize sizeHint() const override
    {
        return {splitter()->handleWidth(), QSplitterHandle::sizeHint().height()};
    }

protected:
    bool event(QEvent* event) override
    {
        const auto type = event->type();
        const bool leftPress = type == QEvent::MouseButtonPress
            && static_cast<QMouseEvent*>(event)->button() == Qt::LeftButton;
        const bool leftRelease = type == QEvent::MouseButtonRelease
            && static_cast<QMouseEvent*>(event)->button() == Qt::LeftButton;
        if (leftPress && !std::exchange(m_dragging, true)) {
            m_dragChanged(true);
        }
        const bool handled = QSplitterHandle::event(event);
        if ((leftRelease || type == QEvent::UngrabMouse || type == QEvent::Hide) && std::exchange(m_dragging, false)) {
            m_dragChanged(false);
        }
        return handled;
    }

    void paintEvent(QPaintEvent*) override {}

private:
    std::function<void(bool)> m_dragChanged;
    bool m_dragging = false;
};

QList<int> relativeWeights(QList<int> sizes, int panelCount)
{
    if (sizes.size() < panelCount) {
        return {};
    }
    sizes.resize(panelCount);
    if (std::ranges::any_of(sizes, [](int size) { return size <= 0; })) {
        return {};
    }
    const auto total = std::accumulate(sizes.cbegin(), sizes.cend(), 0.0);
    for (int& size : sizes) {
        size = qMax(1, qRound(10000.0 * size / total));
    }
    return sizes;
}
}

namespace lhm {
SensorPanelLayout::SensorPanelLayout(QAbstractItemModel* model, QWidget* parent)
    : QSplitter(Qt::Horizontal, parent), m_source(model)
{
    setChildrenCollapsible(false);
    setContentsMargins(pageMargin, pageMargin, pageMargin, pageMargin);
    setHandleWidth(panelGap);
    setAutoFillBackground(true);
    for (int i = 0; i < maximumSensorPanels; ++i) {
        auto* panel = new SensorPanelModel(model, this);
        m_models[static_cast<std::size_t>(i)] = panel;
        auto* view = new SensorTreeView(panel);
        addWidget(view);
        setCollapsible(i, false);
        view->installEventFilter(this);
        connect(view, &QTreeView::expanded, this, [this, panel](const QModelIndex& index) {
            setGroupExpanded(panel, index, true);
        });
        connect(view, &QTreeView::collapsed, this, [this, panel](const QModelIndex& index) {
            setGroupExpanded(panel, index, false);
        });
        connect(view->selectionModel(), &QItemSelectionModel::currentChanged, this, [this, i] {
            if (!m_restoringFlow) {
                m_hiddenPositions[static_cast<std::size_t>(i)] = {};
            }
        });
        connect(view->verticalScrollBar(), &QScrollBar::actionTriggered, this, [this, i] {
            if (!m_restoringFlow) {
                m_hiddenPositions[static_cast<std::size_t>(i)].top = QPersistentModelIndex{};
            }
        });
    }
    connect(this, &QSplitter::splitterMoved, this, [this] {
        m_modeSizes[static_cast<std::size_t>(m_panelCount)] = relativeWeights(sizes(), m_panelCount);
    });
    connect(model, &QAbstractItemModel::rowsInserted, this, &SensorPanelLayout::invalidateFlow);
    connect(model, &QAbstractItemModel::rowsRemoved, this, &SensorPanelLayout::invalidateFlow);
    connect(model, &QAbstractItemModel::rowsMoved, this, &SensorPanelLayout::invalidateFlow);
    connect(model, &QAbstractItemModel::layoutChanged, this, &SensorPanelLayout::invalidateFlow);
    connect(model, &QAbstractItemModel::dataChanged, this,
            [this](const QModelIndex&, const QModelIndex&, const QList<int>& roles) {
        if (roles.contains(SensorTreeModel::GroupIdRole)
            || (roles.isEmpty() && (!m_collapsedGroupIds.isEmpty() || !m_hiddenGroupIds.isEmpty()
                                    || !m_groupRanks.isEmpty()))) {
            invalidateFlow();
        }
    });
    connect(model, &QAbstractItemModel::modelReset, this, [this] {
        m_collapsed.clear();
        invalidateFlow();
    });
    setPanelCount(1);
    reflow();
}

QSplitterHandle* SensorPanelLayout::createHandle()
{
    return new SensorPanelHandle(this, [this](bool dragging) {
        // Keep the scrollbar band stable while the handle moves and the model reflows.
        for (int i = 0; i < count(); ++i) {
            auto* view = tree(i);
            const auto policy = dragging ? (view->horizontalScrollBar()->isVisible() ? Qt::ScrollBarAlwaysOn
                                                                                     : Qt::ScrollBarAlwaysOff)
                                         : Qt::ScrollBarAsNeeded;
            view->setHorizontalScrollBarPolicy(policy);
        }
    });
}

void SensorPanelLayout::setPanelCount(int count)
{
    if (count < 1 || count > maximumSensorPanels || count == m_panelCount) {
        return;
    }

    if (m_panelCount > 0) {
        if (m_focusBeforeSwitch < 0) {
            m_focusBeforeSwitch = panelWithRememberedFocus();
        }
        m_modeSizes[static_cast<std::size_t>(m_panelCount)] = preferredWeights(m_panelCount);
    }

    m_panelCount = count;
    int minimumWidth = 2 * pageMargin + (count - 1) * panelGap;
    for (int i = 0; i < count; ++i) {
        minimumWidth += widget(i)->minimumWidth();
    }
    setMinimumWidth(minimumWidth);
    for (int i = 0; i < maximumSensorPanels; ++i) {
        tree(i)->setOverlayScrollBarEnabled(i == count - 1);
        widget(i)->setVisible(i < count);
    }

    restorePanelSizes();
    emit panelCountChanged(count);
    scheduleFlow();
}

void SensorPanelLayout::restorePanelSizes()
{
    auto requested = m_modeSizes[static_cast<std::size_t>(m_panelCount)];
    if (requested.isEmpty()) {
        // Equal weights on first use; QSplitter scales these to its geometry.
        requested = QList<int>(m_panelCount, 1000);
    }
    requested.resize(maximumSensorPanels);
    for (int i = m_panelCount; i < maximumSensorPanels; ++i) {
        requested[i] = 0;
    }
    setSizes(requested);
}

PanelLayoutState SensorPanelLayout::layoutState() const
{
    PanelLayoutState result;
    for (int mode = 2; mode <= maximumSensorPanels; ++mode) {
        result.splitterWeights[static_cast<std::size_t>(mode - 2)] = preferredWeights(mode);
    }
    for (int panel = 0; panel < count(); ++panel) {
        result.columnWidths[static_cast<std::size_t>(panel)] = tree(panel)->customizedColumnWidths();
    }
    result.collapsedGroups = m_collapsedGroupIds.values();
    result.collapsedGroups.sort();
    return result;
}

QList<int> SensorPanelLayout::preferredWeights(int mode) const
{
    const auto& preferred = m_modeSizes[static_cast<std::size_t>(mode)];
    if (mode != m_panelCount) {
        return preferred;
    }
    const auto actual = sizes();
    auto weights = relativeWeights(actual, mode);
    if (weights.isEmpty()) {
        return preferred;
    }
    if (preferred.size() == mode) {
        const auto available = std::accumulate(actual.cbegin(), actual.cend(), 0.0);
        const auto totalWeight = std::accumulate(preferred.cbegin(), preferred.cend(), 0.0);
        // A narrower window can clamp visible sizes without changing the desired split.
        for (int panel = 0; panel < mode; ++panel) {
            if (qRound(available * preferred[panel] / totalWeight) < widget(panel)->minimumWidth()) {
                return preferred;
            }
        }
    }
    return weights;
}

void SensorPanelLayout::restoreLayout(const PanelLayoutState& layout)
{
    for (std::size_t mode = 0; mode < layout.splitterWeights.size(); ++mode) {
        m_modeSizes[mode + 2] = layout.splitterWeights[mode];
    }
    restorePanelSizes();
    for (int panel = 0; panel < count(); ++panel) {
        tree(panel)->restoreColumnWidths(layout.columnWidths[static_cast<std::size_t>(panel)]);
    }
    m_collapsedGroupIds = {layout.collapsedGroups.cbegin(), layout.collapsedGroups.cend()};
    m_flowDirty = true;
    reflow();
}

void SensorPanelLayout::resetLayout()
{
    m_collapsed.clear();
    m_hiddenPositions = {};
    m_focusBeforeSwitch = m_rememberedFocusPane = -1;
    restoreLayout({});
    for (int panel = 0; panel < count(); ++panel) {
        auto* view = tree(panel);
        view->resetColumnWidths();
        view->clearSelection();
        view->setCurrentIndex({});
        view->scrollToTop();
    }
}
void SensorPanelLayout::applyInterfaceSettings(const InterfaceSettings& settings)
{
    bool metricsChanged = false;
    for (int i = 0; i < count(); ++i) {
        if (tree(i)->applyInterfaceSettings(settings)) {
            metricsChanged = true;
        }
    }
    setPanelCount(settings.panelCount);
    if (m_groupAppearance != settings.groups) {
        m_groupAppearance = settings.groups;
        const auto& hidden = m_groupAppearance.hiddenGroups;
        m_hiddenGroupIds = {hidden.cbegin(), hidden.cend()};
        m_groupRanks.clear();
        const auto& order = m_groupAppearance.order;
        for (const auto& key : order) {
            if (!key.isEmpty() && !m_groupRanks.contains(key)) {
                m_groupRanks.insert(key, m_groupRanks.size());
            }
        }
        invalidateFlow();
    }
    if (metricsChanged) {
        scheduleFlow();
    }
}

SensorTreeView* SensorPanelLayout::tree(int panel) const
{
    return static_cast<SensorTreeView*>(widget(panel));
}

void SensorPanelLayout::rememberFocus(const QWidget* focused)
{
    if (focused) {
        for (int i = 0; i < m_panelCount; ++i) {
            if (tree(i) == focused || tree(i)->isAncestorOf(focused)) {
                m_rememberedFocusPane = i;
                return;
            }
        }
    }
}

void SensorPanelLayout::restoreFocus()
{
    if (m_rememberedFocusPane >= 0 && m_rememberedFocusPane < m_panelCount) {
        tree(m_rememberedFocusPane)->setFocus(Qt::OtherFocusReason);
    }
}

int SensorPanelLayout::panelWithRememberedFocus() const
{
    // The main window remembers its focused child while a modal dialog is active.
    const auto* focused = window()->focusWidget();
    if (focused) {
        for (int i = 0; i < m_panelCount; ++i) {
            const auto* pane = tree(i);
            if (pane == focused || pane->isAncestorOf(focused)) {
                return i;
            }
        }
    }
    return !isVisible() && m_rememberedFocusPane < m_panelCount ? m_rememberedFocusPane : -1;
}

bool SensorPanelLayout::eventFilter(QObject* watched, QEvent* event)
{
    switch (event->type()) {
    case QEvent::Resize: {
        const auto* resize = static_cast<QResizeEvent*>(event);
        if (!m_resizingHeight && resize->oldSize().height() != resize->size().height()) {
            scheduleFlow();
        }
        break;
    }
    case QEvent::Show:
    case QEvent::FontChange:
    case QEvent::StyleChange:
        scheduleFlow();
        break;
    default:
        break;
    }
    return QSplitter::eventFilter(watched, event);
}

void SensorPanelLayout::resizeEvent(QResizeEvent* event)
{
    if (!isVisible() || m_restoringFlow || m_resizingHeight
        || event->oldSize().height() == event->size().height()) {
        QSplitter::resizeEvent(event);
        return;
    }

    // The splitter must settle all pane sizes before projecting their rows.
    // Finish the projection before Qt can paint the resized viewports.
    const QScopedValueRollback resizing(m_resizingHeight, true);
    QSplitter::resizeEvent(event);
    reflow();
    for (int i = 0; i < m_panelCount; ++i) {
        tree(i)->finishProjectionLayout();
    }
}

void SensorPanelLayout::scheduleFlow()
{
    if (m_flowPending) {
        return;
    }
    m_flowPending = true;
    QMetaObject::invokeMethod(this, [this] {
        m_flowPending = false;
        reflow();
    }, Qt::QueuedConnection);
}

void SensorPanelLayout::invalidateFlow()
{
    m_flowDirty = true;
    scheduleFlow();
}

void SensorPanelLayout::setGroupExpanded(SensorPanelModel* panel, const QModelIndex& index, bool expanded)
{
    const QPersistentModelIndex source(panel->mapToSource(index));
    if (!source.isValid() || !m_source->hasChildren(source)) {
        return;
    }
    const auto key = source.data(SensorTreeModel::GroupIdRole).toString();
    if (!key.isEmpty()) {
        if (expanded) {
            m_collapsedGroupIds.remove(key);
        } else {
            m_collapsedGroupIds.insert(key);
        }
    } else if (expanded) {
        m_collapsed.remove(source);
    } else {
        m_collapsed.insert(source);
    }
    invalidateFlow();
}

bool SensorPanelLayout::isHidden(const QModelIndex& index) const
{
    if (m_hiddenGroupIds.isEmpty()) {
        return false;
    }
    for (auto ancestor = index.siblingAtColumn(0); ancestor.isValid(); ancestor = ancestor.parent()) {
        if (m_hiddenGroupIds.contains(ancestor.data(SensorTreeModel::GroupIdRole).toString())) {
            return true;
        }
    }
    return false;
}

QModelIndexList SensorPanelLayout::tableChildren(const QModelIndex& parent) const
{
    QModelIndexList children;
    if (!m_source) {
        return children;
    }
    struct Child {
        QModelIndex index;
        qsizetype rank;
    };
    QList<Child> rankedChildren;
    const int count = m_source->rowCount(parent);
    rankedChildren.reserve(count);
    bool ranked = false;
    for (int row = 0; row < count; ++row) {
        const auto index = m_source->index(row, 0, parent);
        const auto key = index.data(SensorTreeModel::GroupIdRole).toString();
        if (m_hiddenGroupIds.contains(key) || index.data(SensorTreeModel::SummaryOnlyRole).toBool()) {
            continue;
        }
        const auto rankKey = key.isEmpty() ? index.data(SensorTreeModel::BeforeGroupRole).toString() : key;
        const auto rank = m_groupRanks.value(rankKey, m_groupRanks.size());
        rankedChildren.append({index, rank});
        ranked |= rank < m_groupRanks.size();
    }
    if (ranked) {
        std::stable_sort(rankedChildren.begin(), rankedChildren.end(), [](const Child& a, const Child& b) {
            return a.rank < b.rank;
        });
    }
    children.reserve(rankedChildren.size());
    for (const auto& child : rankedChildren) {
        children.append(child.index);
    }
    return children;
}

void SensorPanelLayout::reflow()
{
    if (!m_source) {
        return;
    }
    std::array<int, maximumSensorPanels - 1> capacity{};
    // The last pane takes the remainder regardless of its height.
    for (int i = 0; i < m_panelCount - 1; ++i) {
        const auto* view = tree(i);
        // Reserve a horizontal scrollbar band so changes to scrollbars caused
        // by this projection cannot feed back into its own height budget.
        const int barHeight = view->style()->pixelMetric(QStyle::PM_ScrollBarExtent, nullptr, view);
        const int height = view->contentsRect().height() - view->header()->height() - barHeight;
        capacity[static_cast<std::size_t>(i)] = qMax(1, height / view->flowRowHeight());
    }
    if (!m_flowDirty && m_projectedPanelCount == m_panelCount && m_projectedCapacity == capacity) {
        m_focusBeforeSwitch = -1;
        return;
    }
    m_flowDirty = false;
    m_projectedPanelCount = m_panelCount;
    m_projectedCapacity = capacity;
    m_collapsed.removeIf([](const auto& index) { return !index.isValid(); });

    struct VisibleRow {
        QModelIndex source;
        int depth;
        bool expandable;
        bool expanded;
    };
    QList<VisibleRow> visible;
    const auto visit = [&](auto&& self, const QModelIndexList& children, int depth) -> void {
        bool previousComponent = false;
        for (const auto& index : children) {
            const auto key = index.data(SensorTreeModel::GroupIdRole).toString();
            const bool component = depth == 0 && index.data(SensorTreeModel::ComponentRole).toBool();
            if (component && previousComponent) {
                visible.append({{}, 0, false, false});
            }
            previousComponent = component;
            const auto descendants = tableChildren(index);
            const bool expandable = !descendants.isEmpty();
            const bool collapsed = expandable && (key.isEmpty() ? m_collapsed.contains(index)
                                                                : m_collapsedGroupIds.contains(key));
            const bool expanded = expandable && !collapsed;
            visible.append({index, depth, expandable, expanded});
            if (expanded) {
                self(self, descendants, depth + 1);
            }
        }
    };
    visit(visit, tableChildren({}), 0);

    const auto safeBoundary = [&](qsizetype first, qsizetype limit) {
        if (limit < visible.size()) {
            // Leave neither a heading chain nor a separator at the bottom of a pane.
            while (limit > first && (visible[limit - 1].expanded || !visible[limit - 1].source.isValid())) {
                --limit;
            }
        }
        return limit;
    };
    const auto skipSeparator = [&](qsizetype offset) {
        return offset < visible.size() && !visible[offset].source.isValid() ? offset + 1 : offset;
    };
    std::array<QList<SensorPanelModel::Row>, maximumSensorPanels> pages;
    qsizetype first = 0;
    for (int pane = 0; pane < m_panelCount && first < visible.size(); ++pane) {
        const auto i = static_cast<std::size_t>(pane);
        qsizetype end = visible.size();
        if (pane + 1 < m_panelCount && visible.size() - first > capacity[i]) {
            const qsizetype limit = first + capacity[i];
            const auto boundary = safeBoundary(first, limit);
            end = boundary > first ? boundary : limit;
            if (pane + 2 < m_panelCount) {
                // An earlier break can leave the next pane a complete
                // row before a heading chain too tall for that pane.
                for (auto candidate = end; candidate > first; candidate = safeBoundary(first, candidate - 1)) {
                    const auto next = skipSeparator(candidate);
                    const auto nextLimit = qMin(visible.size(), next + capacity[i + 1]);
                    if (safeBoundary(next, nextLimit) > next) {
                        end = candidate;
                        break;
                    }
                }
            }
        }
        auto& rows = pages[i];
        rows.reserve(end - first);
        QList<int> ancestors(visible[first].depth, -1);
        for (; first < end; ++first) {
            const auto& row = visible[first];
            ancestors.resize(row.depth);
            const int parent = ancestors.isEmpty() ? -1 : ancestors.last();
            const int extraIndent = parent < 0 ? row.depth : rows[parent].extraIndent;
            ancestors.append(static_cast<int>(rows.size()));
            rows.append({QPersistentModelIndex(row.source), parent, extraIndent, row.expandable, row.expanded,
                         !row.source.isValid()});
        }
        first = skipSeparator(first);
    }

    const QScopedValueRollback restoring(m_restoringFlow, true);
    std::array<Position, maximumSensorPanels> positions;
    std::array<int, maximumSensorPanels> horizontal{};
    std::array<bool, maximumSensorPanels> changed{};
    std::array<bool, maximumSensorPanels> restoreCurrent{};
    std::array<bool, maximumSensorPanels> restoreTop{};
    int focusedPanel = std::exchange(m_focusBeforeSwitch, -1);
    if (focusedPanel < 0) {
        focusedPanel = panelWithRememberedFocus();
    }
    auto expandProjectedGroups = [](auto&& self, QTreeView* view, const QModelIndex& parent) -> void {
        const auto* model = view->model();
        for (int row = 0; row < model->rowCount(parent); ++row) {
            const auto index = model->index(row, 0, parent);
            if (index.data(SensorTreeModel::SmartSnapshotAgeRole).isValid()) {
                // SMART section headings have no readings in the value columns.
                view->setFirstColumnSpanned(row, parent, true);
            }
            if (index.data(SensorPanelModel::ExpandedRole).toBool()) {
                view->setExpanded(index, true);
                self(self, view, index);
            }
        }
    };

    for (std::size_t i = 0; i < pages.size(); ++i) {
        auto* view = tree(static_cast<int>(i));
        auto* model = m_models[i];
        auto& position = positions[i];
        auto& hidden = m_hiddenPositions[i];
        position.current = model->mapToSource(view->currentIndex());
        horizontal[i] = view->horizontalScrollBar()->value();
        if (static_cast<int>(i) == focusedPanel || view->verticalScrollBar()->value() > 0) {
            auto top = view->indexAt({0, 0});
            if (top.data(SensorPanelModel::SpacerRole).toBool()) {
                top = view->indexBelow(top);
            }
            position.top = model->mapToSource(top);
        }
        const auto rememberHidden = [&](QPersistentModelIndex& index, QPersistentModelIndex& remembered) {
            if (remembered.isValid() && !isHidden(remembered)) {
                index = std::exchange(remembered, {});
                return true;
            }
            if (!remembered.isValid() && isHidden(index)) {
                remembered = index;
            }
            return false;
        };
        restoreCurrent[i] = rememberHidden(position.current, hidden.current);
        restoreTop[i] = rememberHidden(position.top, hidden.top);
        const QSignalBlocker blocker(view);
        changed[i] = model->replaceRows(pages[i]);
        if (changed[i]) {
            expandProjectedGroups(expandProjectedGroups, view, {});
        }
    }

    auto locate = [&](QModelIndex source, std::size_t preferred) -> QModelIndex {
        while (source.isValid()) {
            if (preferred < static_cast<std::size_t>(m_panelCount)) {
                const auto index = m_models[preferred]->mapFromSource(source);
                if (index.isValid()) {
                    return index;
                }
            }
            for (int i = 0; i < m_panelCount; ++i) {
                const auto index = m_models[static_cast<std::size_t>(i)]->mapFromSource(source);
                if (index.isValid()) {
                    return index;
                }
            }
            source = source.parent();
        }
        return {};
    };
    auto panelFor = [&](const QModelIndex& index) {
        const auto found = std::find(m_models.cbegin(), m_models.cend(), index.model());
        return static_cast<std::size_t>(found - m_models.cbegin());
    };

    // Several old panes can map to one new pane. Keep its existing position
    // where possible and let the pane with keyboard focus take precedence.
    std::array<std::size_t, maximumSensorPanels> restoreOrder;
    std::iota(restoreOrder.begin(), restoreOrder.end(), std::size_t{0});
    if (focusedPanel >= 0) {
        std::rotate(restoreOrder.begin(), restoreOrder.begin() + focusedPanel,
                    restoreOrder.begin() + focusedPanel + 1);
    }
    enum class Priority { Unclaimed, Passive, Restored, Focused };
    std::array<Priority, maximumSensorPanels> currentClaimed{};
    std::array<Priority, maximumSensorPanels> scrollClaimed{};
    for (std::size_t i = 0; i < changed.size(); ++i) {
        if (!changed[i]) {
            const bool active = static_cast<int>(i) == focusedPanel;
            currentClaimed[i] = active && !restoreCurrent[i] ? Priority::Focused : Priority::Passive;
            scrollClaimed[i] = active && !restoreTop[i] ? Priority::Focused : Priority::Passive;
        }
    }
    const auto priorityFor = [&](std::size_t pane, bool restored) {
        if (static_cast<int>(pane) == focusedPanel) {
            return Priority::Focused;
        }
        return restored ? Priority::Restored : Priority::Passive;
    };
    for (const auto i : restoreOrder) {
        if (!changed[i] && !restoreCurrent[i]) {
            continue;
        }
        const bool active = static_cast<int>(i) == focusedPanel;
        const auto current = locate(positions[i].current, i);
        if (current.isValid()) {
            const auto target = panelFor(current);
            const auto priority = priorityFor(i, restoreCurrent[i]);
            if (priority > currentClaimed[target]) {
                auto* view = tree(static_cast<int>(target));
                const int vertical = view->verticalScrollBar()->value();
                view->setCurrentIndex(current);
                if (!changed[target]) {
                    view->verticalScrollBar()->setValue(vertical);
                    view->horizontalScrollBar()->setValue(horizontal[target]);
                }
                currentClaimed[target] = priority;
                if (active) {
                    m_rememberedFocusPane = static_cast<int>(target);
                    if (isVisible()) {
                        view->setFocus(Qt::OtherFocusReason);
                    }
                }
            }
        }
    }
    for (const auto i : restoreOrder) {
        if (!changed[i] && !restoreTop[i]) {
            continue;
        }
        const auto anchor = locate(positions[i].top, i);
        if (anchor.isValid()) {
            const auto target = panelFor(anchor);
            const auto priority = priorityFor(i, restoreTop[i]);
            if (priority > scrollClaimed[target]) {
                tree(static_cast<int>(target))->scrollTo(anchor, QAbstractItemView::PositionAtTop);
                scrollClaimed[target] = priority;
            }
        }
    }
    for (std::size_t i = 0; i < changed.size(); ++i) {
        if (changed[i]) {
            tree(static_cast<int>(i))->horizontalScrollBar()->setValue(horizontal[i]);
        }
    }
}
}
