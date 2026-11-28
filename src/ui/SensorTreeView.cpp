#include "ui/SensorTreeView.h"
#include "ui/SensorItemDelegate.h"
#include "ui/SensorOverlayScrollBar.h"
#include "ui/SensorTableStyle.h"
#include "ui/UiTheme.h"
#include "models/SensorPanelModel.h"
#include "models/SensorTreeModel.h"

#include <QAccessible>
#include <QEvent>
#include <QFontDatabase>
#include <QHeaderView>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QRegion>
#include <QScopedValueRollback>
#include <QScrollBar>
#include <QStyleOptionViewItem>
#include <algorithm>

namespace {
constexpr int panelBorderWidth = 1;
constexpr qreal panelRadius = 8;
constexpr int flashStrength = 42;
constexpr int flashHoldMs = 1000;
constexpr int flashFadeMs = 4000;
constexpr int flashDurationMs = flashHoldMs + flashFadeMs;
constexpr int flashFrameMs = 40;
constexpr std::array optionalColumns{lhm::SensorTreeModel::Minimum,
                                     lhm::SensorTreeModel::Maximum, lhm::SensorTreeModel::Average};
static_assert(optionalColumns.size() == lhm::InterfaceSettings::tableColumnIds.size());

int flashAmount(qint64 elapsed)
{
    const auto remaining = std::clamp<qint64>(flashDurationMs - elapsed, 0, flashFadeMs);
    return static_cast<int>((remaining * flashStrength + flashFadeMs - 1) / flashFadeMs);
}

int flashDelay(qint64 elapsed)
{
    return elapsed < flashHoldMs ? flashHoldMs - static_cast<int>(elapsed) : flashFrameMs;
}
}

namespace lhm {
class SensorPanelFrame final : public QWidget {
public:
    explicit SensorPanelFrame(QHeaderView& header, QWidget* parent)
        : QWidget(parent), m_headerView(header)
    {
        setAttribute(Qt::WA_TransparentForMouseEvents);
        setTheme(UiTheme::resolve(InterfaceTheme::System));
    }

    void setTheme(const UiTheme& theme)
    {
        m_surround = theme.sensorPage;
        m_border = theme.border;
        m_header = theme.sensorHeader;
        update();
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter painter(this);
        const auto header = m_headerView.geometry();
        // Extend the column header through the gutter at the right edge.
        painter.fillRect(QRect(header.right() + 1, header.top(),
                               width() - header.right() - 1, header.height()), m_header);
        painter.setRenderHint(QPainter::Antialiasing);
        QPainterPath corners;
        corners.addRect(QRectF(rect()));
        corners.addRoundedRect(QRectF(rect()), panelRadius, panelRadius);
        painter.fillPath(corners, m_surround);
        painter.setPen(QPen(m_border, panelBorderWidth));
        const qreal inset = panelBorderWidth / 2.0;
        painter.drawRoundedRect(QRectF(rect()).adjusted(inset, inset, -inset, -inset),
                                panelRadius - inset, panelRadius - inset);
    }

private:
    QHeaderView& m_headerView;
    QColor m_surround;
    QColor m_border;
    QColor m_header;
};

SensorTreeView::SensorTreeView(QAbstractItemModel* model, QWidget* parent)
    : QTreeView(parent)
{
    setModel(model);
    m_delegate = new SensorItemDelegate(this);
    setItemDelegate(m_delegate);
    setMinimumWidth(96);
    setUniformRowHeights(true);
    setAlternatingRowColors(true);
    setSelectionBehavior(QAbstractItemView::SelectRows);
    setSelectionMode(QAbstractItemView::SingleSelection);
    setEditTriggers(QAbstractItemView::NoEditTriggers);
    setAllColumnsShowFocus(true);
    setMouseTracking(true);
    setTextElideMode(Qt::ElideRight);
    header()->setSectionResizeMode(QHeaderView::Interactive);
    header()->setStretchLastSection(false);
    header()->setTextElideMode(Qt::ElideRight);
    setObjectName(QStringLiteral("sensorTablePanel"));
    setAutoFillBackground(true);
    m_panelFrame = new SensorPanelFrame(*header(), this);
    m_overlayScrollBar = new SensorOverlayScrollBar(*this);
    updatePanelInsets();

    QFont compact = QFontDatabase::systemFont(QFontDatabase::GeneralFont);
    compact.setPointSizeF(9.0);
    compact.setFeature("tnum", 1); // Harmless when this font has no tabular-number feature.
    setFont(compact);
    updateAppearance();
    m_valueClock.start();
    m_valueTimer.setSingleShot(true);
    connect(&m_valueTimer, &QTimer::timeout, this, &SensorTreeView::repaintValueFlashes);
    const auto clearVisualState = [this] {
        updateHoveredRow({});
        clearValueFlashes();
    };
    connect(this, &QTreeView::expanded, this, clearVisualState);
    connect(this, &QTreeView::collapsed, this, clearVisualState);
    connect(model, &QAbstractItemModel::layoutChanged, this, [this] { updateHoveredRow({}); });
    connect(model, &QAbstractItemModel::layoutAboutToBeChanged, this, &SensorTreeView::clearValueFlashes);
    connect(model, &QAbstractItemModel::modelAboutToBeReset, this, &SensorTreeView::clearValueFlashes);
    connect(model, &QAbstractItemModel::rowsAboutToBeInserted, this, &SensorTreeView::clearValueFlashes);
    connect(model, &QAbstractItemModel::rowsAboutToBeRemoved, this, &SensorTreeView::clearValueFlashes);
    connect(model, &QAbstractItemModel::rowsAboutToBeMoved, this, &SensorTreeView::clearValueFlashes);
    connect(header(), &QHeaderView::sectionResized, this, [this](int column, int, int width) {
        if (!m_adjustingColumns) {
            m_columnsCustomized = true;
            if (column == SensorTreeModel::Sensor) {
                m_nameColumnWidth = width;
            }
            fitNameColumn();
        }
    });
}

int SensorTreeView::flowRowHeight() const
{
    return SensorTableMetrics::fromFont(font(), m_density).rowHeight;
}

QList<int> SensorTreeView::customizedColumnWidths() const
{
    QList<int> widths;
    if (m_columnsCustomized) {
        widths.append(m_nameColumnWidth);
        widths.append(columnWidth(SensorTreeModel::Current));
        for (std::size_t i = 0; i < optionalColumns.size(); ++i) {
            const int column = optionalColumns[i];
            widths.append(isColumnHidden(column) ? m_hiddenColumnWidths[i] : columnWidth(column));
        }
    }
    return widths;
}

void SensorTreeView::restoreColumnWidths(const QList<int>& widths)
{
    if (widths.size() != SensorTreeModel::ColumnCount) {
        return;
    }
    const QScopedValueRollback adjusting(m_adjustingColumns, true);
    m_columnsCustomized = true;
    m_nameColumnWidth = widths[SensorTreeModel::Sensor];
    setColumnWidth(SensorTreeModel::Current, widths[SensorTreeModel::Current]);
    for (std::size_t i = 0; i < optionalColumns.size(); ++i) {
        const int column = optionalColumns[i];
        m_hiddenColumnWidths[i] = widths[column];
        setColumnWidth(column, widths[column]);
    }
    fitNameColumn();
}

void SensorTreeView::resetColumnWidths()
{
    m_columnsCustomized = false;
    updateInitialColumns();
}

QRect SensorTreeView::visualRect(const QModelIndex& index) const
{
    auto rect = QTreeView::visualRect(index);
    if (m_delegate && rect.isValid() && index.column() == SensorTreeModel::Sensor) {
        const int inset = qMin(rect.width(), m_delegate->extraNameInset(index));
        if (isRightToLeft()) {
            rect.adjust(0, 0, -inset, 0);
        } else {
            rect.adjust(inset, 0, 0, 0);
        }
    }
    return rect;
}

void SensorTreeView::drawRow(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const
{
    if (index.data(SensorPanelModel::SpacerRole).toBool()) {
        painter->fillRect(option.rect, m_theme ? m_theme->panel : option.palette.color(QPalette::Base));
        return;
    }
    if (!m_theme) {
        QTreeView::drawRow(painter, option, index);
        return;
    }

    // Color the disclosure and indentation area as well as the cells.
    const auto background = m_delegate->rowBackground(option, index);
    auto adjusted = option;
    if (background.isValid()) {
        adjusted.palette.setColor(QPalette::AlternateBase, background);
    }
    painter->fillRect(option.rect, option.state.testFlag(QStyle::State_Selected) ? m_theme->selection
                                  : background.isValid() ? background : m_theme->row);
    QTreeView::drawRow(painter, adjusted, index);
}

void SensorTreeView::drawBranches(QPainter* painter, const QRect& rect, const QModelIndex& index) const
{
    const int inset = qMin(qMax(0, columnWidth(0) - rect.width()),
                           indentation() * index.data(SensorPanelModel::ExtraIndentRole).toInt());
    const auto branches = isRightToLeft() ? rect.adjusted(-inset, 0, 0, 0) : rect.adjusted(0, 0, inset, 0);
    QTreeView::drawBranches(painter, branches, index);
}

void SensorTreeView::setTheme(const UiTheme& theme)
{
    m_theme = &theme;
    m_delegate->setTheme(theme);
    auto panel = theme.widgetPalette();
    setPalette(panel);
    const bool softLight = theme.window.lightnessF() > 0.5 && !theme.systemAccent.isValid();
    horizontalScrollBar()->setStyleSheet(softLight ? QStringLiteral(
        "QScrollBar:horizontal { background: %1; border: 1px solid %2; }"
        "QScrollBar::handle:horizontal { background: %2; border-radius: 4px; min-width: 20px; }"
        "QScrollBar::handle:horizontal:hover { background: %3; }"
        "QScrollBar::add-page:horizontal, QScrollBar::sub-page:horizontal { background: transparent; }"
        "QScrollBar::add-line:horizontal, QScrollBar::sub-line:horizontal { background: %1; border: 0; }")
        .arg(theme.control.name(), theme.border.name(), theme.selection.name()) : QString{});
    header()->setPalette(theme.headerPalette());
    header()->setStyleSheet(QStringLiteral(
        "QHeaderView, QHeaderView::section { background: %1; }"
        "QHeaderView::section { color: %2; border: 0; padding: 0 5px; }")
        .arg(theme.sensorHeader.name(), theme.text.name()));
    m_panelFrame->setTheme(theme);
    m_overlayScrollBar->setTheme(theme);

    panel.setColor(QPalette::Window, theme.panel);
    viewport()->setPalette(panel);
    viewport()->setBackgroundRole(QPalette::Window);
    viewport()->update();
}

void SensorTreeView::setOverlayScrollBarEnabled(bool enabled)
{
    if (m_overlayScrollBarEnabled == enabled) {
        return;
    }
    const QScopedValueRollback adjusting(m_adjustingColumns, true);
    m_overlayScrollBarEnabled = enabled;
    setVerticalScrollBarPolicy(enabled ? Qt::ScrollBarAlwaysOff : Qt::ScrollBarAsNeeded);
    updatePanelInsets();
    if (m_theme) {
        setTheme(*m_theme);
    }
    updateGeometries();
    updateInitialColumns();
}

void SensorTreeView::updatePanelInsets()
{
    // Qt uses the style's frame insets when it lays out the header and viewport.
    setStyleSheet(QStringLiteral("QTreeView#sensorTablePanel { border: %1px solid transparent; padding-right: %2px; }")
        .arg(panelBorderWidth).arg(m_overlayScrollBarEnabled ? SensorOverlayScrollBar::zoneWidth : 0));
}

bool SensorTreeView::applyInterfaceSettings(const InterfaceSettings& settings)
{
    bool visibilityChanged = false;
    {
        const QScopedValueRollback adjusting(m_adjustingColumns, true);
        for (std::size_t i = 0; i < optionalColumns.size(); ++i) {
            const int column = optionalColumns[i];
            const bool hide = settings.hiddenTableColumns[i];
            if (hide == isColumnHidden(column)) {
                continue;
            }
            visibilityChanged = true;
            if (hide) {
                m_hiddenColumnWidths[i] = columnWidth(column);
            }
            setColumnHidden(column, hide);
            if (!hide) {
                setColumnWidth(column, m_hiddenColumnWidths[i]);
            }
        }
    }
    if (m_memoryVolumeUnit != settings.memoryVolumeUnit) {
        m_memoryVolumeUnit = settings.memoryVolumeUnit;
        clearValueFlashes();
    }
    const bool densityChanged = settings.density != m_density;
    const bool fontChanged = settings.fontPointSize != font().pointSizeF();
    m_density = settings.density;
    if (alternatingRowColors() != settings.alternatingRows) {
        setAlternatingRowColors(settings.alternatingRows);
    }
    setMouseTracking(settings.rowHover);
    viewport()->setMouseTracking(settings.rowHover);
    const bool decorationsChanged = m_delegate->setVisualOptions(
        settings.rowHover, settings.sensorIcons, settings.sensorIconSet);
    if (!settings.rowHover) {
        updateHoveredRow({});
    }

    if (fontChanged) {
        auto adjusted = font();
        adjusted.setPointSize(settings.fontPointSize);
        setFont(adjusted); // FontChange refreshes the metrics.
    } else if (densityChanged) {
        updateAppearance();
    } else {
        if (visibilityChanged) {
            updateInitialColumns();
        }
        if (decorationsChanged) {
            viewport()->update();
        }
    }
    return densityChanged || fontChanged;
}

void SensorTreeView::updateAppearance()
{
    const auto metrics = SensorTableMetrics::fromFont(font(), m_density);
    m_delegate->setAppearance(metrics, palette());
    setIconSize(QSize(metrics.iconExtent, metrics.iconExtent));
    setIndentation(metrics.indentation);
    header()->setFont(font());
    header()->setFixedHeight(metrics.headerHeight);
    header()->setMinimumSectionSize(qMax(28, fontMetrics().horizontalAdvance(QStringLiteral("00")) + 8));
    updateInitialColumns();
    doItemsLayout();
    viewport()->update();
}

void SensorTreeView::updateInitialColumns()
{
    if (!model()) {
        return;
    }
    if (m_columnsCustomized) {
        fitNameColumn();
        return;
    }
    const QScopedValueRollback adjusting(m_adjustingColumns, true);
    int numberWidth = qMax(76, fontMetrics().horizontalAdvance(QStringLiteral("9999,99 MHz")) + 12);
    for (int column = 1; column < SensorTreeModel::ColumnCount; ++column) {
        numberWidth = qMax(numberWidth, fontMetrics().horizontalAdvance(
            model()->headerData(column, Qt::Horizontal).toString()) + 12);
    }
    header()->resizeSection(SensorTreeModel::Current, numberWidth);
    for (std::size_t i = 0; i < optionalColumns.size(); ++i) {
        const int column = optionalColumns[i];
        if (isColumnHidden(column)) {
            m_hiddenColumnWidths[i] = numberWidth;
        } else {
            header()->resizeSection(column, numberWidth);
        }
    }
    m_nameColumnWidth = fontMetrics().horizontalAdvance(QStringLiteral("Длинное название датчика")) + 26;
    fitNameColumn();
}

void SensorTreeView::fitNameColumn()
{
    const QScopedValueRollback adjusting(m_adjustingColumns, true);
    m_fittedViewportWidth = viewport()->width();
    const int valuesWidth = header()->length() - columnWidth(SensorTreeModel::Sensor);
    // A saved name width can be wider than the entire pane after splitting.
    // Reserve room for the visible values before giving the name column the remainder.
    const int minimum = header()->minimumSectionSize();
    const int available = m_fittedViewportWidth - valuesWidth;
    const int nameWidth = available >= minimum ? available
        : std::clamp(m_nameColumnWidth, minimum, qMax(minimum, m_fittedViewportWidth - columnWidth(SensorTreeModel::Current)));
    setColumnWidth(SensorTreeModel::Sensor, nameWidth);
}

int SensorTreeView::valueFlashAmount(const QModelIndex& index, const QString& text, bool selected)
{
    auto cell = m_valueFlashes.find(index);
    if (cell == m_valueFlashes.end() || cell->text != text) {
        const bool reading = !text.isEmpty() && text != u"—"
            && index.data(SensorTreeModel::StatusRole).toInt() == static_cast<int>(SensorStatus::Fresh);
        if (!reading) {
            if (cell != m_valueFlashes.end()) {
                m_valueFlashes.erase(cell);
            }
            return 0;
        }
        if (cell == m_valueFlashes.end()) {
            m_valueFlashes.insert(index, {text});
            return 0; // The first visible reading establishes the baseline.
        }
        cell->text = text;
        cell->changedAt = m_valueClock.elapsed();
    }
    if (cell->changedAt < 0 || selected) {
        cell->paintedAmount = 0;
        return 0;
    }
    const auto elapsed = m_valueClock.elapsed() - cell->changedAt;
    cell->paintedAmount = flashAmount(elapsed);
    if (cell->paintedAmount > 0 && !m_valueTimer.isActive()) {
        m_valueTimer.start(flashDelay(elapsed));
    }
    return cell->paintedAmount;
}

void SensorTreeView::repaintValueFlashes()
{
    if (!viewport()->isVisible() || isColumnHidden(SensorTreeModel::Current)) {
        return;
    }

    const auto now = m_valueClock.elapsed();
    bool active = false;
    int nextFrameMs = flashHoldMs;
    QRegion dirty;
    for (auto cell = m_valueFlashes.begin(); cell != m_valueFlashes.end(); ++cell) {
        if (cell->changedAt < 0 || cell->paintedAmount == 0) {
            continue;
        }
        const auto rect = visualRect(cell.key()).intersected(viewport()->rect());
        if (rect.isEmpty()) {
            continue;
        }

        const auto elapsed = now - cell->changedAt;
        const auto amount = flashAmount(elapsed);
        if (amount != cell->paintedAmount) {
            dirty += rect;
        }
        if (amount > 0) {
            active = true;
            nextFrameMs = std::min(nextFrameMs, flashDelay(elapsed));
        } else {
            cell->changedAt = -1;
        }
    }
    if (!dirty.isEmpty()) {
        viewport()->update(dirty);
    }
    if (active) {
        m_valueTimer.start(nextFrameMs);
    }
}

void SensorTreeView::pruneValueFlashes()
{
    m_valueFlashes.removeIf([this](const auto& cell) {
        return !visualRect(cell.key()).intersects(viewport()->rect());
    });
    if (m_valueTimer.isActive()
        && std::ranges::none_of(m_valueFlashes, [](const ValueFlash& cell) { return cell.paintedAmount > 0; })) {
        m_valueTimer.stop();
    }
}

void SensorTreeView::clearValueFlashes()
{
    QRegion dirty;
    if (viewport()->isVisible() && !isColumnHidden(SensorTreeModel::Current)) {
        for (auto cell = m_valueFlashes.cbegin(); cell != m_valueFlashes.cend(); ++cell) {
            if (cell->paintedAmount > 0) {
                dirty += visualRect(cell.key()).intersected(viewport()->rect());
            }
        }
    }
    m_valueTimer.stop();
    m_valueFlashes.clear();
    if (!dirty.isEmpty()) {
        viewport()->update(dirty);
    }
}

void SensorTreeView::dataChanged(const QModelIndex& first, const QModelIndex& last, const QList<int>& roles)
{
    // Language changes refresh labels and values together.
    if (first.column() == SensorTreeModel::Sensor && last.column() >= SensorTreeModel::Current
        && roles.contains(Qt::DisplayRole)) {
        clearValueFlashes();
    }
    const bool valueRoles = !roles.isEmpty() && std::ranges::all_of(roles, [](int role) {
        return role == Qt::DisplayRole || role == Qt::EditRole || role == SensorTreeModel::StatusRole
            || role == SensorTreeModel::WarningLevelRole || role == SensorTreeModel::WarningLimitRole
            || role == SensorTreeModel::UserWarningLimitRole
            || role == Qt::ToolTipRole;
    });
    // The read-only numeric cells use a fixed-height delegate and interactive widths.
    // Updating their visible band avoids Qt's full-viewport fallback for large ranges.
    if (first.isValid() && last.isValid() && first.row() < last.row() && first.parent() == last.parent()
        && first.column() == last.column() && first.column() > SensorTreeModel::Sensor && valueRoles
        && uniformRowHeights() && !wordWrap() && itemDelegateForIndex(first) == m_delegate
        && itemDelegateForIndex(last) == m_delegate
        && header()->sectionResizeMode(first.column()) == QHeaderView::Interactive
        && !QAccessible::isActive()) {
        if (isColumnHidden(first.column()) || !viewport()->isVisible()) {
            return;
        }
        const auto top = visualRect(first);
        const auto bottom = visualRect(last);
        if (top.isValid() && bottom.isValid()) {
            const auto visible = top.united(bottom).intersected(viewport()->rect());
            if (!visible.isEmpty()) {
                viewport()->update(visible);
            }
            return;
        }
    }
    QTreeView::dataChanged(first, last, roles);
}

void SensorTreeView::changeEvent(QEvent* event)
{
    QTreeView::changeEvent(event);
    if (!m_delegate) {
        return;
    }
    if (event->type() == QEvent::FontChange || event->type() == QEvent::StyleChange) {
        updateAppearance();
    } else if (event->type() == QEvent::PaletteChange) {
        // Recolor cached icons without recalculating columns or laying out items.
        m_delegate->setAppearance(SensorTableMetrics::fromFont(font(), m_density), palette());
        viewport()->update();
    }
}

void SensorTreeView::resizeEvent(QResizeEvent* event)
{
    QTreeView::resizeEvent(event);
    updateInitialColumns();
    pruneValueFlashes();
}

void SensorTreeView::finishProjectionLayout()
{
    executeDelayedItemsLayout();
}

void SensorTreeView::updateGeometries()
{
    QTreeView::updateGeometries();
    if (m_panelFrame && m_overlayScrollBar) {
        // The native vertical scrollbar can change the viewport without resizing the pane.
        if (!m_adjustingColumns && viewport()->width() != m_fittedViewportWidth) {
            fitNameColumn();
        }
        m_panelFrame->setGeometry(rect());
        m_panelFrame->raise();
        m_overlayScrollBar->placeBeside(viewport()->geometry(), m_overlayScrollBarEnabled);
        m_overlayScrollBar->raise();
    }
}

void SensorTreeView::scrollContentsBy(int dx, int dy)
{
    // A stationary pointer must not leave the highlight on a moving model row.
    updateHoveredRow({});
    QTreeView::scrollContentsBy(dx, dy);
    pruneValueFlashes();
}

void SensorTreeView::repaintRow(const QModelIndex& index)
{
    if (!index.isValid()) {
        return;
    }
    QRect band = visualRect(index);
    band.setLeft(0);
    band.setRight(viewport()->width() - 1);
    viewport()->update(band);
}

void SensorTreeView::updateHoveredRow(const QModelIndex& index)
{
    const QModelIndex row = index.isValid() && !index.data(SensorPanelModel::SpacerRole).toBool()
        ? index.siblingAtColumn(0) : QModelIndex();
    if (m_hovered == row) {
        return;
    }
    const QPersistentModelIndex previous = m_hovered;
    m_hovered = row;
    m_delegate->setHoveredIndex(row);
    repaintRow(previous);
    repaintRow(row);
}

bool SensorTreeView::viewportEvent(QEvent* event)
{
    if (event->type() == QEvent::Hide) {
        clearValueFlashes();
    }
    if (m_delegate && hasMouseTracking() && event->type() == QEvent::MouseMove) {
        updateHoveredRow(indexAt(static_cast<QMouseEvent*>(event)->position().toPoint()));
    } else if (m_delegate && event->type() == QEvent::Leave) {
        updateHoveredRow({});
    }
    if (event->type() == QEvent::MouseButtonPress || event->type() == QEvent::MouseButtonRelease
        || event->type() == QEvent::MouseButtonDblClick) {
        const auto* mouse = static_cast<QMouseEvent*>(event);
        const auto index = indexAt(mouse->position().toPoint());
        if (index.isValid() && index.column() == SensorTreeModel::Sensor
            && index.data(SensorPanelModel::ExtraIndentRole).toInt() > 0 && model()->hasChildren(index)) {
            // Qt computes its disclosure hit box from the local tree depth.
            // Translate the click when the visible arrow has a depth offset.
            const auto native = QTreeView::visualRect(index);
            const auto drawn = visualRect(index);
            const bool rtl = isRightToLeft();
            const int base = rtl ? native.right() + 1 : native.left() - indentation();
            const int visible = rtl ? drawn.right() + 1 : drawn.left() - indentation();
            const int x = mouse->position().toPoint().x();
            int translated = x;
            if (x >= visible && x < visible + indentation()) {
                translated += base - visible;
            } else if (x >= base && x < base + indentation()) {
                translated = rtl ? native.right() : native.left();
            }
            if (translated != x) {
                const auto pos = mouse->position() + QPointF(translated - x, 0);
                QMouseEvent forwarded(mouse->type(), pos, mouse->scenePosition(), mouse->globalPosition(),
                                      mouse->button(), mouse->buttons(), mouse->modifiers(), mouse->pointingDevice());
                const bool handled = QTreeView::viewportEvent(&forwarded);
                event->setAccepted(forwarded.isAccepted());
                return handled;
            }
        }
    }
    return QTreeView::viewportEvent(event);
}
}
