#include "ui/FavoritesMonitorPage.h"
#include "ui/TextDirection.h"
#include "models/SensorTreeModel.h"
#include "sensors/CpuVidSource.h"
#include "sensors/NvidiaNvmlSource.h"
#include "ui/ElidedLabel.h"
#include "ui/FavoriteCardLayout.h"
#include "ui/FavoriteChart.h"
#include "ui/FavoriteCircularIndicator.h"
#include "ui/FavoriteIndicatorBar.h"
#include "ui/FavoriteSpeedometer.h"
#include "ui/HeatMapWidget.h"
#include "ui/LoadPalette.h"
#include "ui/SensorIcons.h"
#include "ui/StatusIcons.h"
#include "ui/UiTheme.h"

#include <QAbstractButton>
#include <QAction>
#include <QActionGroup>
#include <QButtonGroup>
#include <QCheckBox>
#include <QContextMenuEvent>
#include <QEvent>
#include <QFontInfo>
#include <QFrame>
#include <QGridLayout>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QMenu>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QStyleOption>
#include <QPixmap>
#include <QPushButton>
#include <QRegularExpression>
#include <QResizeEvent>
#include <QScreen>
#include <QSet>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QSlider>
#include <QStackedWidget>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWindow>
#include <QtWidgets/qdrawutil.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <numeric>
#include <optional>
#include <utility>

namespace {
QList<lhm::CpuGroupHeatMapMetric>::const_iterator selectedGroupMetric(
    const QList<lhm::CpuGroupHeatMapMetric>& metrics, const lhm::HeatMapSource& source)
{
    if (source.metric.isEmpty()) {
        return metrics.cbegin();
    }
    const auto exact = std::ranges::find(metrics, source.metric, &lhm::CpuGroupHeatMapMetric::key);
    if (exact != metrics.cend() || !source.sensor.component.endsWith(u"/core-temperature")
        || source.metric != u"model/readings|°C") {
        return exact;
    }
    // The old mean-only selection followed a row that now belongs to CPU temperature.
    return std::ranges::find_if(metrics, [](const auto& metric) {
        return metric.layout == lhm::CpuGroupHeatMapMetric::Layout::FirmwareSlots && metric.unit == u"°C";
    });
}

QColor favoriteAccent(const lhm::FavoritesCardTheme& theme, int index)
{
    if (index < 0 || index >= lhm::favoriteAccentCount) {
        return {};
    }
    return theme.accents[static_cast<std::size_t>(index)];
}

constexpr int cardWidthFloor = 184;
constexpr int iconExtent = 26;
constexpr int iconTile = 38;
constexpr int cardRadius = 12;
constexpr int gridSpacing = 10;
constexpr int cardPadding = 14;
constexpr int headerPadding = 8;
constexpr int headerLabelGap = 2;
constexpr int bodyTop = 2;
constexpr int bodyBottom = 10;
constexpr int bodyGap = 2;
constexpr int statisticsInset = 10;
constexpr int statisticsBottom = 8;
constexpr int statisticsPadding = 8;
constexpr int statisticsTop = 5;
constexpr int statisticsInnerBottom = 4;
constexpr int statisticsGap = 8;
constexpr int inlineBarGap = 20;
constexpr int verticalBarGap = 12;
constexpr int wideVerticalBarBottomGap = 16;
constexpr int verticalBarStatisticsGap = 8;
constexpr int fieldGap = 5;
constexpr int compactHeaderPadding = 5;
constexpr int resizeHandleExtent = 18;
constexpr auto chartWindowInterval = std::chrono::seconds(1);
constexpr auto chartFrameInterval = std::chrono::milliseconds(67);
constexpr auto chartResizePause = std::chrono::milliseconds(120);

int readingHeight(const QFontMetrics& metrics, bool prominent)
{
    return prominent ? 3 * metrics.height() + 4 : metrics.height() + 6;
}

QLabel* cardLabel(QWidget* parent, const QString& name)
{
    auto* label = new lhm::ElidedLabel(parent);
    label->setObjectName(name);
    label->setTextFormat(Qt::PlainText);
    label->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    return label;
}

void emphasize(QLabel& label, qreal scale = 1.0)
{
    auto font = label.font();
    font.setBold(true);
    if (font.pointSizeF() > 0) {
        font.setPointSizeF(font.pointSizeF() * scale);
    } else if (font.pixelSize() > 0) {
        font.setPixelSize(qRound(font.pixelSize() * scale));
    }
    label.setFont(font);
}

QModelIndex hardwareComponent(QModelIndex row)
{
    for (auto parent = row.parent(); parent.isValid(); parent = parent.parent()) {
        row = parent;
        if (row.data(lhm::SensorTreeModel::ComponentAbbreviationRole).isValid()) {
            return row;
        }
    }
    return row.data(lhm::SensorTreeModel::ComponentRole).toBool() ? row : QModelIndex{};
}

QString cardAbbreviation(const lhm::SensorId& id)
{
    if (id.source == u"nvidia-nvml") return QStringLiteral("GPU");
    if (id.component == u"ram") return QStringLiteral("RAM");
    if (id.component == u"swap") return QStringLiteral("SWAP");
    if (id.component == u"cpu" || id.component.startsWith(u"cpu/") || id.component.startsWith(u"cpu-")) {
        return QStringLiteral("CPU");
    }
    return QStringLiteral("DEV");
}

void setLabelText(QLabel& label, const QString& text, const QString& tooltip = {})
{
    if (label.text() != text) {
        label.setText(text);
    }
    const auto& help = tooltip.isEmpty() ? text : tooltip;
    if (label.toolTip() != help) {
        label.setToolTip(help);
    }
}

void setLabelColor(QLabel& label, const QColor& color)
{
    auto palette = label.palette();
    palette.setColor(QPalette::WindowText, color);
    label.setPalette(palette);
}

bool includesRow(const QModelIndex& first, const QModelIndex& last, const QModelIndex& candidate)
{
    return candidate.isValid() && candidate.parent() == first.parent()
        && candidate.row() >= first.row() && candidate.row() <= last.row();
}

using Model = lhm::SensorTreeModel;

bool isNvmeEndurance(const lhm::SensorId& id)
{
    // StorageSmartSource only publishes percent_remaining for NVMe and assigns each drive a stable key.
    return id.source == u"storage-smart" && !id.component.isEmpty()
        && id.channel == u"percent_remaining" && id.quantity == u"storage-smart";
}

bool supportsCircularIndicator(const lhm::SensorId& id)
{
    if (id.source == lhm::NvidiaNvmlSource::Id && id.component.startsWith(u"gpu/GPU-")) {
        return (id.channel == u"gpu" && id.quantity == u"gpu-utilization")
            || (id.channel == u"allocated-percent" && id.quantity == u"gpu-memory");
    }
    if (id.source == u"system-telemetry") {
        return (id.component == u"ram" && id.channel == u"utilization" && id.quantity == u"memory-usage")
            || (id.component == u"cpu" && id.channel == u"cpu" && id.quantity == u"utilization");
    }
    return isNvmeEndurance(id);
}

bool isSmartWarning(const lhm::SensorId& id)
{
    return id.source == u"storage-smart" && id.channel == u"SmartCriticalWarning";
}

bool isSnapshot(const QModelIndex& row, const QModelIndex& current)
{
    return row.data(Model::ReadingStatisticsRole).toInt() == static_cast<int>(Model::ReadingStatistics::Snapshot)
        || current.data(Model::SnapshotColumnEndRole).isValid()
        || row.siblingAtColumn(Model::Minimum).data(Model::SnapshotColumnEndRole).isValid()
        || row.siblingAtColumn(Model::Maximum).data(Model::SnapshotColumnEndRole).isValid();
}

class CardMenu final : public QFrame {
public:
    CardMenu(QWidget* parent, const lhm::UiTheme& theme)
        : QFrame(parent, Qt::Popup | Qt::NoDropShadowWindowHint)
    {
        setObjectName(QStringLiteral("favoriteCardMenu"));
        setAttribute(Qt::WA_TranslucentBackground);
        setAttribute(Qt::WA_WindowPropagation);
        setStyleSheet(QStringLiteral(
            "%1"
            "QFrame#favoriteCardMenu QLabel { color: %3; }"
            "QFrame#favoriteCardMenu QToolButton { background: %4; border: 1px solid %2; border-radius: 6px; color: %3; }"
            "QFrame#favoriteCardMenu QPushButton { background: transparent; border: 1px solid transparent;"
            " border-radius: 5px; padding: 5px 8px; text-align: left; color: %3; }"
            "QFrame#favoriteCardMenu QCheckBox { color: %3; padding: 5px 8px; spacing: 7px; outline: none; }"
            "QFrame#favoriteCardMenu QCheckBox::indicator { width: 16px; height: 16px;"
            " border: 1px solid %2; border-radius: 4px; background: %4; }"
            "QFrame#favoriteCardMenu QCheckBox::indicator:focus { border-color: %7; }"
            "QFrame#favoriteCardMenu QCheckBox::indicator:checked { background: %9;"
            " image: url(:/status-icons/settings_check.svg); }"
            "QFrame#favoriteCardMenu QAbstractButton:enabled:hover { background: %5; }"
            "QFrame#favoriteCardMenu QToolButton:checked { background: %6; border: 1px solid %7; }"
            "QFrame#favoriteCardMenu QToolButton:checked:hover { background: %11; }"
            "QFrame#favoriteCardMenu QPushButton:focus, QFrame#favoriteCardMenu QToolButton:focus { border: 1px dashed %7; }"
            "QFrame#favoriteCardMenu QToolButton:checked:focus { border: 2px solid %7; }"
            "QFrame#favoriteCardMenu QPushButton#favoriteColorMode:checked { background: %10; }"
            "QFrame#favoriteCardMenu QPushButton#favoriteColorMode:checked:hover { background: %11; }"
            "QFrame#favoriteCardMenu QPushButton#favoriteColorMode:focus { border: 1px dashed %2; }"
            "QFrame#favoriteCardMenu QAbstractButton:disabled { color: %8; background: transparent; }"
            "QFrame#favoriteCardMenu QSlider::groove:horizontal { height: 4px; border-radius: 2px; background: %2; }"
            "QFrame#favoriteCardMenu QSlider::handle:horizontal { width: 12px; margin: -4px 0;"
            " background: %4; border: 1px solid %2; border-radius: 6px; }"
            "QFrame#favoriteCardMenu QSlider::handle:horizontal:hover, "
            "QFrame#favoriteCardMenu QSlider::handle:horizontal:focus { border-color: %7; }"
            "QFrame#favoriteCardMenu QFrame#cardMenuSeparator { background: %2; border: 0; }")
            .arg(theme.contextMenuFrameStyle(u"QFrame#favoriteCardMenu", theme.favorites.cardMenuBackground),
                 theme.border.name(), theme.text.name(), theme.control.name(),
                 theme.contextMenuHoverColor(theme.favorites.cardMenuBackground).name(),
                 theme.selection.name(), theme.link.name(), theme.mutedText.name(),
                 (lhm::relativeLuminance(theme.selection) > 0.18 ? theme.link : theme.selection).name(),
                 lhm::interpolateColor(theme.favorites.card, theme.selection, 0.33F).name(),
                 lhm::interpolateColor(theme.selection, theme.link, 0.20F).name()));
    }

    void addRow(const QList<QWidget*>& controls)
    {
        m_rows.append(controls);
        for (auto* control : controls) {
            control->installEventFilter(this);
            control->setFocusPolicy(Qt::StrongFocus);
        }
    }

    void popup(QPoint position, QAbstractButton* initial)
    {
        adjustSize();
        const auto* owner = parentWidget()->window();
        auto bounds = QRect(owner->mapToGlobal(QPoint{}), owner->size());
        const auto screenBounds = owner->screen()->availableGeometry();
        if (const auto visible = bounds.intersected(screenBounds);
            visible.width() >= width() && visible.height() >= height()) {
            bounds = visible;
        } else {
            bounds = screenBounds;
        }
        if (position.x() + width() > bounds.right() + 1) {
            position.rx() -= width();
        }
        if (position.y() + height() > bounds.bottom() + 1) {
            position.ry() -= height();
        }
        position.setX(std::clamp(position.x(), bounds.left(), std::max(bounds.left(), bounds.right() + 1 - width())));
        position.setY(std::clamp(position.y(), bounds.top(), std::max(bounds.top(), bounds.bottom() + 1 - height())));
        move(position);
        show();
        if (initial) {
            initial->setFocus(Qt::PopupFocusReason);
        } else if (!m_rows.isEmpty() && !m_rows.front().isEmpty()) {
            m_rows.front().front()->setFocus(Qt::PopupFocusReason);
        }
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QStyleOption option;
        option.initFrom(this);
        QPainter painter(this);
        lhm::paintContextMenuShadow(painter, rect());
        style()->drawPrimitive(QStyle::PE_Widget, &option, &painter, this);
    }

    bool eventFilter(QObject* watched, QEvent* event) override
    {
        if (event->type() != QEvent::KeyPress) {
            return QFrame::eventFilter(watched, event);
        }
        auto* control = static_cast<QWidget*>(watched);
        const auto key = static_cast<QKeyEvent*>(event)->key();
        if ((key == Qt::Key_Left || key == Qt::Key_Right) && qobject_cast<QSlider*>(control)) {
            return false;
        }
        switch (key) {
        case Qt::Key_Escape: close(); return true;
        case Qt::Key_Enter:
        case Qt::Key_Return:
            if (auto* button = qobject_cast<QAbstractButton*>(control)) {
                button->click();
                return true;
            }
            return false;
        case Qt::Key_Left:
        case Qt::Key_Right:
        case Qt::Key_Up:
        case Qt::Key_Down: {
            const auto row = std::ranges::find_if(std::as_const(m_rows), [control](const auto& controls) {
                return controls.contains(control);
            });
            const auto column = row->indexOf(control);
            const bool back = key == Qt::Key_Left || key == Qt::Key_Up;
            const int step = back ? -1 : 1;
            const auto reason = back ? Qt::BacktabFocusReason : Qt::TabFocusReason;
            if (key == Qt::Key_Left || key == Qt::Key_Right) {
                (*row)[(column + step + row->size()) % row->size()]->setFocus(reason);
            } else {
                const auto next = std::clamp(std::distance(m_rows.cbegin(), row) + step, qsizetype(0), m_rows.size() - 1);
                const auto& buttons = m_rows[next];
                buttons[std::min(column, buttons.size() - 1)]->setFocus(reason);
            }
            return true;
        }
        default: return QFrame::eventFilter(watched, event);
        }
    }

    void hideEvent(QHideEvent* event) override
    {
        QFrame::hideEvent(event);
        deleteLater();
    }

private:
    QList<QList<QWidget*>> m_rows;
};
}

namespace lhm {
class FavoritesMonitorPage::CardFrame final : public QFrame {
public:
    explicit CardFrame(QWidget* parent) : QFrame(parent) {}

    void setHeader(QWidget* header) { m_header = header; }
    void setResizeHandle(QWidget* handle) { m_resizeHandle = handle; }

    void disableToolTipsFor(QWidget& widget)
    {
        widget.installEventFilter(this);
        for (auto* child : widget.findChildren<QWidget*>()) {
            child->installEventFilter(this);
        }
    }

    void setSelected(bool selected)
    {
        if (m_selected != selected) {
            m_selected = selected;
            update();
        }
    }

    void setColors(QColor background, QColor header, QColor border, bool accented)
    {
        if (m_background == background && m_headerColor == header && m_border == border && m_accented == accented) {
            return;
        }
        m_background = background;
        m_headerColor = header;
        m_border = border;
        m_accented = accented;
        m_frameLayer = {};
        update();
    }

protected:
    bool eventFilter(QObject*, QEvent* event) override
    {
        return event->type() == QEvent::ToolTip;
    }

    void focusInEvent(QFocusEvent* event) override
    {
        QFrame::focusInEvent(event);
        update();
    }

    void focusOutEvent(QFocusEvent* event) override
    {
        QFrame::focusOutEvent(event);
        update();
    }

    void resizeEvent(QResizeEvent* event) override
    {
        QFrame::resizeEvent(event);
        if (m_resizeHandle) {
            m_resizeHandle->move(width() - m_resizeHandle->width() - 1, height() - m_resizeHandle->height() - 1);
        }
    }

    void paintEvent(QPaintEvent*) override
    {
        if (!m_background.isValid()) {
            return;
        }
        QPainter painter(this);
        const bool outlined = hasFocus() || m_selected;
        const auto border = hasFocus() ? palette().color(QPalette::Link)
            : m_selected && !m_accented ? palette().color(QPalette::Highlight) : m_border;
        const auto header = m_headerColor.isValid() && m_header ? m_header->geometry() : QRect{};
        constexpr int edge = cardRadius + 2;
        const int top = std::max(edge, header.height());
        // Stretching a raster was more expensive than drawing large cards at 2×.
        if (devicePixelRatioF() != 1.0 || width() <= 2 * edge || height() <= top + edge
            || (!header.isEmpty() && header != QRect(0, 0, width(), top))) {
            paintFrame(painter, rect(), header, border, outlined);
            return;
        }

        // Keep the corners and header at their original size. Only the uniform strips and center stretch.
        const QMargins margins(edge, top, edge, edge);
        const QSize sampleSize(2 * edge + 1, top + edge + 1);
        if (m_frameLayer.size() != sampleSize
            || m_cachedHeaderHeight != header.height() || m_cachedBorder != border || m_cachedOutlined != outlined) {
            m_frameLayer = QPixmap(sampleSize);
            m_frameLayer.fill(Qt::transparent);
            QPainter layer(&m_frameLayer);
            paintFrame(layer, QRect(QPoint(), sampleSize), QRect(0, 0, sampleSize.width(), header.height()), border, outlined);
            m_cachedHeaderHeight = header.height();
            m_cachedBorder = border;
            m_cachedOutlined = outlined;
        }
        qDrawBorderPixmap(&painter, rect(), margins, m_frameLayer);
    }

private:
    void paintFrame(QPainter& painter, QRect bounds, QRect header, const QColor& border, bool outlined) const
    {
        painter.setRenderHint(QPainter::Antialiasing);
        QPainterPath outline;
        outline.addRoundedRect(QRectF(bounds).adjusted(0.5, 0.5, -0.5, -0.5), cardRadius, cardRadius);
        painter.fillPath(outline, m_background);
        if (!header.isEmpty()) {
            painter.save();
            painter.setClipPath(outline);
            painter.fillRect(header, m_headerColor);
            painter.restore();
        }
        painter.strokePath(outline, QPen(border, outlined ? 2 : 1));
    }

    QPixmap m_frameLayer;
    QColor m_cachedBorder;
    int m_cachedHeaderHeight = 0;
    bool m_cachedOutlined = false;
    QColor m_background;
    QColor m_headerColor;
    QColor m_border;
    bool m_accented = false;
    QWidget* m_header = nullptr;
    QWidget* m_resizeHandle = nullptr;
    bool m_selected = false;
};

class FavoritesMonitorPage::TileResizeHandle final : public QToolButton {
public:
    explicit TileResizeHandle(QWidget* parent) : QToolButton(parent)
    {
        setObjectName(QStringLiteral("favoriteTileResizeHandle"));
        setFixedSize(resizeHandleExtent, resizeHandleExtent);
        setCursor(Qt::SizeFDiagCursor);
        setFocusPolicy(Qt::NoFocus);
        hide();
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(QPen(palette().color(QPalette::WindowText), 1.25, Qt::SolidLine, Qt::RoundCap));
        for (int length : {3, 6, 9}) {
            painter.drawLine(13 - length, 13, 13, 13 - length);
        }
    }
};

class FavoritesMonitorPage::CardIcon final : public QWidget {
public:
    explicit CardIcon(QWidget* parent) : QWidget(parent)
    {
        setObjectName(QStringLiteral("favoriteCardIcon"));
        setFixedSize(iconTile, iconTile);
        hide();
    }

    void setIcon(QIcon icon)
    {
        m_icon = std::move(icon);
        setVisible(!m_icon.isNull());
        update();
    }

    void setBackground(const QColor& color)
    {
        m_background = color;
        update();
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter painter(this);
        if (m_background.isValid()) {
            painter.setRenderHint(QPainter::Antialiasing);
            painter.setPen(Qt::NoPen);
            painter.setBrush(m_background);
            painter.drawRoundedRect(rect(), 9, 9);
        }
        constexpr int inset = (iconTile - iconExtent) / 2;
        m_icon.paint(&painter, rect().adjusted(inset, inset, -inset, -inset));
    }

private:
    QIcon m_icon;
    QColor m_background;
};

class FavoritesMonitorPage::ReadingLabel final : public QWidget {
public:
    ReadingLabel(bool prominent, QWidget* parent)
        : QWidget(parent), m_prominent(prominent)
    {
        setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    }

    QSize sizeHint() const override
    {
        if (m_singleLine) {
            return singleLineSize(m_singleLineScale);
        }
        if (m_compactStack) {
            const auto heights = compactLineHeights();
            const bool twoLines = stackedText().contains(u'\n');
            return {0, heights.first + (twoLines ? heights.second : 0)};
        }
        const auto metrics = fontMetrics();
        const int height = m_stacked ? (m_prominent ? 5 : 3) * metrics.height() + 4
                                     : readingHeight(metrics, m_prominent);
        return {0, height};
    }

    QSize minimumSizeHint() const override { return sizeHint(); }

    void setCompactStack(bool enabled)
    {
        if (m_compactStack != enabled) {
            m_compactStack = enabled;
            updateGeometry();
            update();
        }
    }

    QSize singleLineSize(qreal scale = 1.0) const
    {
        auto lineFont = font();
        if (scale != 1.0) {
            lineFont.setPixelSize(qRound(QFontInfo(lineFont).pixelSize() * scale));
        }
        const QFontMetrics metrics(lineFont, this);
        const auto text = displayText();
        return {std::max(metrics.horizontalAdvance(text), metrics.boundingRect(text).width()) + 2,
                readingHeight(metrics, false)};
    }

    int preferredReadingWidth(int containerWidth) const
    {
        auto readingFont = font();
        readingFont.setBold(m_prominent);
        readingFont.setPixelSize(readingPixelSize(containerWidth));
        return QFontMetrics(readingFont, this).horizontalAdvance(displayText()) + 2;
    }

    void setSingleLine(bool enabled, qreal scale = 1.0)
    {
        if (m_singleLine != enabled || m_singleLineScale != scale) {
            m_singleLine = enabled;
            m_singleLineScale = scale;
            setSizePolicy(enabled && scale == 1.0 ? QSizePolicy::Fixed : QSizePolicy::Ignored, QSizePolicy::Fixed);
            updateGeometry();
            update();
        }
    }

    void setStacked(bool stacked)
    {
        if (m_stacked != stacked) {
            m_stacked = stacked;
            updateGeometry();
            update();
        }
    }

    void setCentered(bool centered)
    {
        if (m_centered != centered) {
            m_centered = centered;
            update();
        }
    }

    void setPrefix(const QString& prefix)
    {
        m_prefix = prefix;
        setAccessibleName(displayText());
        if (m_singleLine) {
            updateGeometry();
        }
        update();
    }

    bool setReading(const QString& text, const QString& tooltip)
    {
        const bool changed = property("text").toString() != text;
        if (changed) {
            setProperty("text", text);
            setAccessibleName(displayText());
            if (m_singleLine || m_compactStack) {
                updateGeometry();
            }
            update();
        }
        const auto& help = tooltip.isEmpty() ? text : tooltip;
        if (toolTip() != help) {
            setToolTip(help);
        }
        return changed;
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter painter(this);
        painter.setPen(palette().color(QPalette::WindowText));
        if (m_singleLine) {
            if (m_singleLineScale != 1.0) {
                drawLine(painter, font(), paintingText(displayText()), rect().adjusted(1, 0, -1, 0),
                         qRound(QFontInfo(font()).pixelSize() * m_singleLineScale), Qt::AlignLeft);
                return;
            }
            painter.drawText(rect().adjusted(1, 0, -1, 0), Qt::AlignLeft | Qt::AlignVCenter | Qt::TextSingleLine,
                             paintingText(displayText()));
            return;
        }
        auto readingFont = font();
        readingFont.setBold(m_prominent);
        const int normal = std::max(9, QFontInfo(font()).pixelSize());
        const int desired = m_compactStack && m_prominent ? 3 * normal : readingPixelSize(parentWidget()->width());
        const int minimum = m_prominent ? normal : std::max(8, 2 * normal / 3);
        const auto text = paintingText(m_stacked || m_compactStack ? stackedText() : displayText());
        const auto split = text.indexOf(u'\n');
        if (split >= 0) {
            const auto compact = compactLineHeights();
            const int firstHeight = m_compactStack ? std::min(height(), compact.first)
                                                  : height() * (m_prominent ? 3 : 2) / 5;
            const int secondHeight = m_compactStack ? std::min(height() - firstHeight, compact.second)
                                                   : height() - firstHeight;
            const int top = (height() - firstHeight - secondHeight) / 2;
            drawLine(painter, readingFont, text.left(split), QRect(0, top, width(), firstHeight),
                     m_prominent ? normal * 4 : normal + 2);
            drawLine(painter, readingFont, text.mid(split + 1),
                     QRect(0, top + firstHeight, width(), secondHeight), normal * 2);
            return;
        }
        if (m_centered && !m_prominent) {
            drawLine(painter, readingFont, text, rect(), normal);
            return;
        }
        const auto horizontal = m_centered || m_stacked ? Qt::AlignHCenter
                                                         : (m_prominent ? Qt::AlignLeft : Qt::AlignRight);
        const int alignment = static_cast<int>(horizontal | Qt::AlignVCenter);
        for (int size = desired; size >= minimum; --size) {
            readingFont.setPixelSize(size);
            const QFontMetrics metrics(readingFont, this);
            if (metrics.height() <= height() && metrics.horizontalAdvance(text) <= width()) {
                painter.setFont(readingFont);
                painter.drawText(rect(), alignment | Qt::TextSingleLine, text);
                return;
            }
        }
        const int wrapSize = std::min(desired, normal + 4);
        const int wordWrap = alignment | Qt::TextWordWrap;
        for (int size = wrapSize; size >= minimum; --size) {
            readingFont.setPixelSize(size);
            const QFontMetrics metrics(readingFont, this);
            const auto bounds = metrics.boundingRect(rect(), wordWrap, text);
            if (bounds.height() <= height() && bounds.width() <= width()) {
                painter.setFont(readingFont);
                painter.drawText(rect(), wordWrap, text);
                return;
            }
        }
        const int wrapped = alignment | Qt::TextWrapAnywhere;
        for (int size = wrapSize; size >= 6; --size) {
            readingFont.setPixelSize(size);
            const QFontMetrics metrics(readingFont, this);
            if (metrics.boundingRect(rect(), wrapped, text).height() <= height()) {
                painter.setFont(readingFont);
                painter.drawText(rect(), wrapped, text);
                return;
            }
        }
        painter.setFont(readingFont);
        painter.drawText(rect(), wrapped, text);
    }

private:
    std::pair<int, int> compactLineHeights() const
    {
        const int normal = std::max(9, QFontInfo(font()).pixelSize());
        auto lineFont = font();
        lineFont.setBold(m_prominent);
        lineFont.setPixelSize(m_prominent ? 3 * normal : normal);
        const int first = QFontMetrics(lineFont, this).height();
        lineFont.setPixelSize(m_prominent ? 2 * normal : qRound(1.35 * normal));
        return {first, QFontMetrics(lineFont, this).height()};
    }

    int readingPixelSize(int containerWidth) const
    {
        const int normal = std::max(9, QFontInfo(font()).pixelSize());
        return m_prominent ? std::clamp(containerWidth / 9, normal * 2, normal * 4) : normal;
    }

    void drawLine(QPainter& painter, QFont font, const QString& text, const QRect& area, int desired,
                  Qt::Alignment horizontal = Qt::AlignHCenter) const
    {
        const int alignment = static_cast<int>(horizontal | Qt::AlignVCenter) | Qt::TextSingleLine;
        for (int size = desired; size >= 6; --size) {
            font.setPixelSize(size);
            const QFontMetrics metrics(font, this);
            if (metrics.height() <= area.height() && metrics.horizontalAdvance(text) <= area.width()) {
                painter.setFont(font);
                painter.drawText(area, alignment, text);
                return;
            }
        }
        painter.setFont(font);
        painter.drawText(area, alignment, QFontMetrics(font, this).elidedText(text, Qt::ElideRight, area.width()));
    }

    QString stackedText() const
    {
        const auto text = property("text").toString();
        if (!m_prefix.isEmpty()) {
            return m_prefix + u'\n' + text;
        }
        if (m_compactStack && text.endsWith(u'%')) {
            return text;
        }
        // Split the already formatted value and unit, preserving locale grouping and precision.
        static const QRegularExpression withUnit(QStringLiteral(
            R"(^(?:\[~\] )?[+\-−]?\p{Nd}(?:[\p{Nd}\p{Zs},.'’٬٫]*\p{Nd})?(?:[eE][+\-−]?\p{Nd}+)?\K\s+(?=[\p{L}°%‰×]))"));
        auto stacked = text;
        return stacked.replace(withUnit, QStringLiteral("\n"));
    }

    QString displayText() const
    {
        const auto text = property("text").toString();
        return m_prefix.isEmpty() ? text : m_prefix + u' ' + text;
    }

    QString paintingText(const QString& text) const
    {
        if (!isRightToLeft()) return text;
        // Isolate the complete value/unit (including minus, degrees and micro),
        // while the translated statistic prefix keeps its natural RTL order.
        if (!m_prefix.isEmpty() && text.startsWith(m_prefix)) {
            const auto offset = m_prefix.size();
            return m_prefix + text.sliced(offset, 1)
                + directionSafeText(text.sliced(offset + 1), layoutDirection(), true);
        }
        return directionSafeText(text, layoutDirection(), true);
    }

    bool m_prominent;
    bool m_stacked = false;
    bool m_compactStack = false;
    bool m_centered = false;
    bool m_singleLine = false;
    qreal m_singleLineScale = 1.0;
    QString m_prefix;
};

class FavoritesMonitorPage::CardStatistics final : public QWidget {
public:
    explicit CardStatistics(QWidget* parent) : QWidget(parent)
    {
        setObjectName(QStringLiteral("favoriteCardStatistics"));
        hide();
    }

    void setFields(ReadingLabel* minimum, ReadingLabel* maximum)
    {
        m_minimum = minimum;
        m_maximum = maximum;
        auto* layout = new QVBoxLayout(this);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(0);
        layout->addWidget(minimum);
        layout->addWidget(maximum);
    }

    bool showFields(bool minimum, bool maximum)
    {
        if (minimum == !m_minimum->isHidden() && maximum == !m_maximum->isHidden()) {
            return false;
        }
        m_minimum->setVisible(minimum);
        m_maximum->setVisible(maximum);
        updateVisibility();
        return true;
    }

    void setCompact(bool compact)
    {
        m_compact = compact;
        updateVisibility();
    }

    QSize ringSize(bool inlineFields, qreal scale = 1.0) const
    {
        QSize size(0, 0);
        for (const auto* field : {m_minimum, m_maximum}) {
            if (field->isHidden()) {
                continue;
            }
            const auto line = field->singleLineSize(scale);
            if (inlineFields) {
                size.rwidth() += (size.width() > 0 ? statisticsGap : 0) + line.width();
                size.setHeight(std::max(size.height(), line.height()));
            } else {
                size.setWidth(std::max(size.width(), line.width()));
                size.rheight() += line.height();
            }
        }
        return size;
    }

    void setRingLayout(bool active, bool inlineFields = false, qreal scale = 1.0, bool splitFields = false)
    {
        auto* fields = static_cast<QBoxLayout*>(layout());
        fields->setSizeConstraint(active ? QLayout::SetNoConstraint : QLayout::SetDefaultConstraint);
        fields->setDirection(inlineFields ? QBoxLayout::LeftToRight : QBoxLayout::TopToBottom);
        fields->setSpacing(inlineFields ? statisticsGap : 0);
        m_minimum->setCompactStack(splitFields);
        m_maximum->setCompactStack(splitFields);
        m_minimum->setSingleLine(active && !splitFields, scale);
        m_maximum->setSingleLine(active && !splitFields, scale);
    }

private:
    void updateVisibility()
    {
        setVisible(!m_compact && (!m_minimum->isHidden() || !m_maximum->isHidden()));
    }

    ReadingLabel* m_minimum = nullptr;
    ReadingLabel* m_maximum = nullptr;
    bool m_compact = false;
};

class FavoritesMonitorPage::CircularIndicatorPanel final : public QWidget {
public:
    explicit CircularIndicatorPanel(QWidget* parent) : QWidget(parent)
    {
        setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
        m_reading.setObjectName(QStringLiteral("favoriteCircularValue"));
        m_reading.setCentered(true);
        m_reading.setStacked(true);
        m_reading.setCompactStack(true);
        m_reading.hide();
    }

    FavoriteCircularIndicator indicator{this};

    void setStatistics(CardStatistics* statistics, QSize span)
    {
        if (m_statistics != statistics || m_span != span) {
            m_statistics = statistics;
            m_span = span;
            relayout();
        }
    }

    void relayout()
    {
        auto ring = rect();
        const auto cardSize = parentWidget()->parentWidget()->size();
        const auto stacked = m_statistics ? m_statistics->ringSize(false) : QSize{};
        constexpr int gap = statisticsGap;
        constexpr qreal baseStatsScale = 1.30;
        const int basePanelHeight = 12 * fontMetrics().height();
        const bool largeLandscape = cardSize.width() > cardSize.height() && height() >= basePanelHeight;
        const qreal statsScale = largeLandscape ? baseStatsScale * height() / basePanelHeight : baseStatsScale;
        const int extent = qRound(std::min(width(), height()) * 0.8);
        const int availableSide = (width() - extent) / 2;
        const int sideNeeded = std::max(m_reading.fontMetrics().height() * 3, stacked.width());
        const bool wide = 2 * cardSize.width() >= 5 * cardSize.height()
            && availableSide >= sideNeeded + gap && stacked.height() <= height();
        const bool narrowPortrait = 2 * cardSize.height() >= 5 * cardSize.width()
            && width() > 4 * gap && width() < basePanelHeight
            && height() - width() >= 2 * stacked.height() + 4 * gap;
        const bool largePortrait = 4 * cardSize.height() >= 5 * cardSize.width()
            && width() >= basePanelHeight && height() >= basePanelHeight;
        m_reading.setVisible(wide || narrowPortrait);
        indicator.setCenterLabelVisible(!wide && !narrowPortrait);
        if (narrowPortrait) {
            const int diameter = width() - 2 * gap;
            const int top = (height() - diameter) / 2;
            m_reading.setReading(indicator.accessibleName(), {});
            m_reading.setGeometry(0, 0, width(), top - gap);
            indicator.setGeometry(gap, top, diameter, diameter);
            if (m_statistics) {
                const auto stackedSize = m_statistics->ringSize(false, baseStatsScale);
                const bool splitFields = stackedSize.width() > width() - 2 * gap;
                m_statistics->setRingLayout(true, false, splitFields ? 1.0 : baseStatsScale, splitFields);
                const auto statsSize = splitFields ? QSize(width() - 2 * gap, m_statistics->layout()->sizeHint().height())
                                                  : stackedSize;
                placeBottomStatistics(top + diameter, statsSize);
            }
            return;
        }
        if (wide) {
            const auto value = indicator.accessibleName();
            m_reading.setReading(value, {});
            m_reading.setGeometry(gap, 0, availableSide - 2 * gap, height());
            indicator.setGeometry(availableSide, (height() - extent) / 2, extent, extent);
            if (m_statistics) {
                const auto statsSize = m_statistics->ringSize(false, statsScale);
                const int statsHeight = std::min(height(), statsSize.height());
                m_statistics->setRingLayout(true, false, statsScale);
                placeRightStatistics(availableSide + extent, {statsSize.width(), statsHeight});
                m_statistics->setCompact(false);
                m_statistics->layout()->activate();
            }
            return;
        }
        if (!m_statistics) {
            indicator.setGeometry(ring);
            return;
        }
        if (largePortrait) {
            const int split = height() / 2;
            const int verticalGap = std::max(gap, split / 10);
            const int diameter = std::min(width() - 2 * gap, split - 2 * verticalGap);
            indicator.setGeometry((width() - diameter) / 2, (split - diameter) / 2, diameter, diameter);
            const qreal scale = baseStatsScale * width() / basePanelHeight;
            m_statistics->setRingLayout(true, false, scale);
            placeBottomStatistics(split, m_statistics->ringSize(false, scale));
            return;
        }

        const auto shape = cardSize;
        const bool canPlaceBelow = shape.height() >= shape.width();
        const auto inlineSize = m_statistics->ringSize(true);
        const auto enlargedInline = m_statistics->ringSize(true, statsScale);
        const bool inlineRight = !largeLandscape && shape.width() > shape.height() && enlargedInline.height() <= height()
            && width() - 2 * gap - enlargedInline.width() >= height();
        const auto rightSize = inlineRight ? enlargedInline : m_statistics->ringSize(false, statsScale);
        const bool inlineFields = canPlaceBelow && inlineSize.width() <= width();
        const auto bottomSize = inlineFields ? inlineSize : stacked;
        const int rightExtent = std::min(largeLandscape ? extent : height(), width() - 2 * gap - rightSize.width());
        const int bottomHeight = height() - gap - bottomSize.height();
        const int bottomExtent = std::min(width(), bottomHeight);
        const bool rightFits = shape.width() >= shape.height() && !stacked.isEmpty()
            && rightSize.height() <= height() && indicator.centerTextFits(rightExtent);
        const bool bottomFits = canPlaceBelow && !bottomSize.isEmpty()
            && bottomSize.width() <= width() && indicator.centerTextFits(bottomExtent);

        const bool right = rightFits && (!bottomFits || rightExtent > bottomExtent);
        m_statistics->setRingLayout(true, right ? inlineRight : bottomFits && inlineFields, right ? statsScale : 1.0);
        if (right) {
            const int split = largeLandscape
                ? std::clamp(width() / 2, rightExtent, width() - 2 * gap - rightSize.width())
                : rightExtent;
            ring = QRect((split - rightExtent) / 2, (height() - rightExtent) / 2, rightExtent, rightExtent);
            placeRightStatistics(split, rightSize);
        } else if (bottomFits) {
            const int top = (bottomHeight - bottomExtent) / 2;
            ring = QRect(0, top, width(), bottomExtent);
            m_statistics->setGeometry((width() - bottomSize.width()) / 2, ring.bottom() + 1 + gap,
                                      bottomSize.width(), bottomSize.height());
        }
        indicator.setGeometry(ring);
        m_statistics->setCompact(!right && !bottomFits);
        m_statistics->layout()->activate();
    }

protected:
    void resizeEvent(QResizeEvent* event) override
    {
        QWidget::resizeEvent(event);
        relayout();
    }

private:
    void placeBottomStatistics(int top, QSize size)
    {
        const int blockWidth = std::min(size.width(), width() - 2 * statisticsGap);
        const int blockHeight = std::min(size.height(), height() - top);
        m_statistics->setGeometry((width() - blockWidth) / 2, top + (height() - top - blockHeight) / 2,
                                  blockWidth, blockHeight);
        m_statistics->setCompact(false);
        m_statistics->layout()->activate();
    }

    void placeRightStatistics(int left, QSize size)
    {
        const int space = width() - left;
        const int blockWidth = std::min(size.width(), space - 2 * statisticsGap);
        m_statistics->setGeometry(left + (space - blockWidth) / 2, (height() - size.height()) / 2,
                                  blockWidth, size.height());
    }

    CardStatistics* m_statistics = nullptr;
    QSize m_span;
    ReadingLabel m_reading{true, this};
};

FavoritesMonitorPage::FavoritesMonitorPage(SensorTreeModel& model, QWidget* parent)
    : QWidget(parent), m_model(model), m_chartTimer(this), m_heatMapFrames(new HeatMapFrameScheduler(this)),
      m_chartResizeTimer(this)
{
    setObjectName(QStringLiteral("favoritesMonitorPage"));
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(14, 12, 14, 12);
    m_body = new QStackedWidget(this);
    layout->addWidget(m_body, 1);
    const auto addNotice = [this](QLabel*& title, QLabel*& text, QPushButton*& button, const QString& buttonName) {
        auto* notice = new QWidget(m_body);
        auto* column = new QVBoxLayout(notice);
        column->addStretch();
        title = new QLabel(notice);
        text = new QLabel(notice);
        for (auto* label : {title, text}) {
            label->setAlignment(Qt::AlignCenter);
            label->setWordWrap(true);
            column->addWidget(label);
        }
        emphasize(*title, 1.3);
        button = new QPushButton(notice);
        button->setObjectName(buttonName);
        column->addWidget(button, 0, Qt::AlignHCenter);
        column->addStretch();
        m_body->addWidget(notice);
        connect(button, &QPushButton::clicked, this, &FavoritesMonitorPage::chooseFavoritesRequested);
        return notice;
    };
    m_empty = addNotice(m_emptyHeading, m_emptyText, m_choose, QStringLiteral("chooseFavorites"));
    m_insufficientSpace = addNotice(m_spaceHeading, m_spaceText, m_editFavorites, QStringLiteral("editFavoritesForSpace"));
    m_insufficientSpace->setObjectName(QStringLiteral("favoritesInsufficientSpace"));
    m_cardContainer = new QWidget(m_body);
    m_cardContainer->setObjectName(QStringLiteral("favoritesCardContainer"));
    m_body->addWidget(m_cardContainer);
    m_cardContainer->installEventFilter(this);
    m_body->installEventFilter(this);
    installEventFilter(this);
    m_chartTimer.setObjectName(QStringLiteral("favoritesChartTimer"));
    m_chartTimer.setSingleShot(true);
    m_chartTimer.setTimerType(Qt::PreciseTimer);
    connect(&m_chartTimer, &QTimer::timeout, this, [this] {
        if (!m_hasAnimatedCharts) {
            refreshCharts();
        } else if (!chartsActive()) {
            suspendCharts();
        } else if (auto* surface = window()->windowHandle()) {
            // Qt can wait for the compositor's frame callback before delivering an update.
            m_chartFrameRequested = true;
            surface->requestUpdate();
        } else {
            advanceChartFrame();
        }
    });
    m_chartResizeTimer.setObjectName(QStringLiteral("favoritesChartResizeTimer"));
    m_chartResizeTimer.setSingleShot(true);
    m_chartResizeTimer.setTimerType(Qt::PreciseTimer);
    connect(&m_chartResizeTimer, &QTimer::timeout, this, [this] {
        if (!chartsActive()) {
            return;
        }
        for (const auto& card : std::as_const(m_cards)) {
            if (card.chart->isVisible()) {
                card.chart->finishResizePreview();
            }
        }
    });

    connect(&model, &QAbstractItemModel::dataChanged, this, &FavoritesMonitorPage::refreshChangedRows);
    connect(&model, &QAbstractItemModel::rowsInserted, this, &FavoritesMonitorPage::heatMapCatalogRowsChanged);
    connect(&model, &QAbstractItemModel::rowsAboutToBeRemoved, this, &FavoritesMonitorPage::heatMapCatalogRowsChanged);
    connect(&model, &QAbstractItemModel::modelReset, this, [this] {
        m_heatMapSessionExtrema.clear();
        invalidateHeatMaps();
    });
    connect(&model, &QAbstractItemModel::rowsMoved, this,
            [this](const QModelIndex& previous, int first, int last, const QModelIndex& parent, int destination) {
        if (previous != parent) {
            heatMapCatalogRowsChanged(parent, destination, destination + last - first);
        }
    });
    connect(&model, &QAbstractItemModel::rowsRemoved, this, &FavoritesMonitorPage::refreshMissingRows);
    connect(&model, &QAbstractItemModel::modelReset, this, &FavoritesMonitorPage::refreshMissingRows);
    retranslateUi();
}

void FavoritesMonitorPage::setFavorites(const FavoriteSensors& favorites,
                                       const QHash<SensorId, QPersistentModelIndex>& sourceRows)
{
    m_sourceRows = sourceRows;
    QList<SensorId> order;
    QSet<SensorId> retained;
    order.reserve(favorites.size());
    for (const auto& favorite : favorites) {
        order.append(favorite.id);
        retained.insert(favorite.id);
    }
    if (order != m_order) {
        cancelTileResize();
        m_tilePositions.clear();
        if (!retained.contains(m_selectedTile)) {
            m_selectedTile = {};
        }
        m_order = std::move(order);
        scheduleRelayout();
    }
    for (const auto& favorite : favorites) {
        auto existing = m_cards.find(favorite.id);
        if (existing == m_cards.end()) {
            existing = m_cards.insert(favorite.id, createCard(favorite));
        } else {
            existing->favorite = favorite;
        }
        const auto row = sourceRows.value(favorite.id);
        const auto bound = (row.data(Model::SensorIdRole).value<SensorId>() == favorite.id
                            || row.data(Model::GroupSummaryIdRole).value<SensorId>() == favorite.id)
            ? row : QPersistentModelIndex{};
        existing->row = bound;
        existing->speedometerKind = speedometerKind(favorite.id, bound);
        refreshIdentity(*existing);
        refreshValue(*existing);
        refreshStatistics(*existing);
        refreshSpeedometer(*existing, m_model.currentReading(bound));
    }
    for (auto card = m_cards.begin(); card != m_cards.end();) {
        if (retained.contains(card.key())) {
            ++card;
        } else {
            delete card->frame;
            card = m_cards.erase(card);
        }
    }
    scheduleHeatMapRefresh();
    scheduleChartRefresh();
}

std::optional<CircularIndicatorData> FavoritesMonitorPage::circularIndicatorData(const SensorId& id) const
{
    const auto card = m_cards.constFind(id);
    bool adaptive = false;
    return card == m_cards.cend() ? std::nullopt : circularIndicatorData(*card, adaptive);
}

std::optional<CircularIndicatorData> FavoritesMonitorPage::circularIndicatorData(const Card& card, bool& adaptive) const
{
    const auto* reading = m_model.currentReading(card.row);
    if (!reading) {
        return std::nullopt;
    }
    const auto fill = indicatorFill(card, adaptive);
    if (!fill) {
        return std::nullopt;
    }
    if (isNvmeEndurance(card.favorite.id)) {
        auto data = makeEnduranceIndicatorData(*reading);
        if (data) {
            data->fill = *fill;
        }
        return data;
    }
    if (reading->unit == u"%" && reading->value) {
        return CircularIndicatorData{*reading->value, *fill};
    }
    const auto label = QModelIndex(card.row).siblingAtColumn(Model::Current).data().toString();
    return label.isEmpty() ? std::nullopt : std::optional{CircularIndicatorData{0.0, *fill, label}};
}

void FavoritesMonitorPage::setFavoriteLayout(const FavoriteLayoutSettings& settings)
{
    if (m_layout == settings) {
        return;
    }
    const bool geometryChanged = m_layout.mode != settings.mode || m_layout.tileSizes != settings.tileSizes
        || m_layout.tileAutoLayout != settings.tileAutoLayout;
    const bool sourcesChanged = m_layout.heatMapSources != settings.heatMapSources;
    if (geometryChanged) {
        cancelTileResize();
    }
    const auto previous = std::exchange(m_layout, settings);
    if (previous.manualScales != m_layout.manualScales) {
        m_model.setManualSensorScales(m_layout.manualScales);
    }
    if (geometryChanged && !m_applyingTilePositions) {
        scheduleRelayout();
    }
    bool visualizationChanged = false;
    bool chartWindowChanged = false;
    for (auto& card : m_cards) {
        const auto id = card.favorite.id;
        const int minutes = chartHistoryMinutes(id);
        if (previous.cardHistoryMinutes.value(id, m_chartSettings.historyMinutes) != minutes) {
            card.chart->setWindowDuration(std::chrono::minutes(minutes));
            card.chartRevision = 0;
            chartWindowChanged = true;
        }
        if (previous.smoothAnimations.value(id, m_chartSettings.smoothScrolling) != smoothAnimation(id)) {
            applyAnimation(card);
        }
        card.chart->setThickLine(m_layout.thickChartLines.contains(id));
        if (previous.colorModes.value(id) != m_layout.colorModes.value(id)
            || previous.manualSamples.value(id) != m_layout.manualSamples.value(id)) {
            applyCardTheme(card);
        }
        const auto mode = m_layout.visualizationFor(id);
        if (previous.visualizationFor(id) == mode) {
            if (mode == FavoriteVisualizationMode::IndicatorBar
                && previous.indicatorBarOrientations.value(id) != settings.indicatorBarOrientations.value(id)) {
                updateVisualizationFit(card, card.frame->size());
            }
            continue;
        }
        visualizationChanged = true;
        if (previous.visualizationFor(id) == FavoriteVisualizationMode::IndicatorBar) {
            placeInlineIndicatorBar(card, false, card.frame->width());
            placeIndicatorBarStatistics(card, false, card.frame->width());
        }
        if (mode != FavoriteVisualizationMode::HeatMap) {
            hideHeatMap(card);
        }
        refreshValue(card);
        refreshSpeedometer(card, m_model.currentReading(card.row));
        updateVisualizationFit(card, card.frame->size());
    }
    if (visualizationChanged || sourcesChanged) {
        scheduleHeatMapRefresh();
    }
    if (chartWindowChanged && chartsActive()) {
        refreshCharts();
    } else {
        scheduleChartRefresh();
    }
}

void FavoritesMonitorPage::requestTileAutoLayout(bool enabled)
{
    if (m_layout.mode != FavoriteLayoutMode::Tiles || m_layout.tileAutoLayout == enabled) {
        return;
    }
    auto layout = enabled ? m_layout : manualTileLayout(m_tilePositions);
    layout.tileAutoLayout = enabled;
    Q_EMIT favoriteTileLayoutRequested(layout);
}

void FavoritesMonitorPage::setFavoriteColors(const FavoriteColorSettings& colors)
{
    if (m_colors == colors) {
        return;
    }
    m_colors = colors;
    for (auto& card : m_cards) {
        applyCardTheme(card);
    }
}

void FavoritesMonitorPage::setThresholdRules(const UserSensorThresholds& rules)
{
    m_thresholdRules = rules;
}

bool FavoritesMonitorPage::smoothAnimation(const SensorId& id) const
{
    return m_layout.smoothAnimations.value(id, m_chartSettings.smoothScrolling);
}

int FavoritesMonitorPage::chartHistoryMinutes(const SensorId& id) const
{
    return m_layout.cardHistoryMinutes.value(id, m_chartSettings.historyMinutes);
}

void FavoritesMonitorPage::applyAnimation(Card& card) const
{
    const bool enabled = smoothAnimation(card.favorite.id);
    card.chart->setSmoothScrolling(enabled);
    if (card.speedometer) {
        card.speedometer->setSmoothScrolling(enabled);
    }
    if (card.circularPanel) {
        card.circularPanel->indicator.setSmoothScrolling(enabled);
    }
    if (card.indicatorBar) {
        card.indicatorBar->setSmoothScrolling(enabled);
    }
    if (card.heatMap) {
        card.heatMap->setSmoothScrolling(enabled);
    }
}

void FavoritesMonitorPage::setFavoriteChartSettings(const FavoriteChartSettings& settings)
{
    auto next = settings;
    if (!next.isValid()) {
        next.historyMinutes = FavoriteChartSettings{}.historyMinutes;
    }
    if (next == m_chartSettings) {
        return;
    }
    const bool durationChanged = next.historyMinutes != m_chartSettings.historyMinutes;
    m_chartSettings = next;
    m_chartTimer.stop();
    m_chartFrameRequested = false;
    for (auto& card : m_cards) {
        applyAnimation(card);
        if (durationChanged && !m_layout.cardHistoryMinutes.contains(card.favorite.id)) {
            card.chart->setWindowDuration(std::chrono::minutes(next.historyMinutes));
            card.chartRevision = 0;
        }
    }
    if (chartsActive()) {
        refreshCharts(true);
    }
}

void FavoritesMonitorPage::setChartHistory(const FavoriteSampleHistory* history)
{
    if (m_chartHistory != history) {
        suspendCharts();
        m_chartHistory = history;
        scheduleChartRefresh();
    }
}

void FavoritesMonitorPage::historyChanged(const QList<AcceptedSensorReading>& readings)
{
    bool chartChanged = false;
    for (const auto& event : readings) {
        if (!m_heatMapSnapshots.isEmpty()) {
            invalidateHeatMapSensor(event.id, event.kind == AcceptedReadingKind::Removed);
        }
        const auto card = m_cards.find(event.id);
        if (card == m_cards.end()) {
            continue;
        }
        chartChanged |= card->chartFits;
        refreshSpeedometer(*card, event.kind == AcceptedReadingKind::Live ? &event.reading : nullptr);
        if (m_layout.visualizationFor(event.id) == FavoriteVisualizationMode::IndicatorBar) {
            refreshIndicatorBar(*card);
        }
        if (refreshRingData(*card)) {
            refreshCircularIndicator(*card);
        }
    }
    if (chartChanged) {
        scheduleChartRefresh();
    }
}

void FavoritesMonitorPage::historyReset()
{
    m_heatMapSessionExtrema.clear();
    for (auto& card : m_cards) {
        refreshSpeedometer(card, m_model.currentReading(card.row));
        refreshIndicatorBar(card);
        refreshRingData(card);
        refreshCircularIndicator(card);
    }
    for (auto& snapshot : m_heatMapSnapshots) {
        if (snapshot.data && snapshot.data->adaptiveScale) {
            snapshot.dirty = true;
        }
    }
    scheduleHeatMapRefresh();
    scheduleChartRefresh();
}

std::optional<FavoritesMonitorPage::SpeedometerKind> FavoritesMonitorPage::speedometerKind(
    const SensorId& id, const QModelIndex& row)
{
    const auto unit = row.data(Model::SensorUnitRole).toString();
    if (row.data(Model::ReadingStatisticsRole).toInt() != static_cast<int>(Model::ReadingStatistics::Session)) {
        return std::nullopt;
    }
    if (id.source == NvidiaNvmlSource::Id) {
        if (id.quantity == u"gpu-utilization" && id.channel == u"gpu" && unit == u"%") {
            return SpeedometerKind::Utilization;
        }
        if (id.quantity == u"frequency" && id.channel == u"graphics" && unit == u"MHz") {
            return SpeedometerKind::Frequency;
        }
        if (id.quantity == u"power" && id.channel == u"gpu-average-1s" && unit == u"W") {
            return SpeedometerKind::BoardPower;
        }
    }
    if (id.source == u"system-telemetry" && unit == u"MHz"
        && ((id.quantity == u"core-frequency" && id.channel == u"core")
            || (id.quantity == u"frequency" && id.channel == u"scaling_cur_freq")
            || (id.quantity == u"effective-frequency" && id.channel == u"aperf-window")
            || (id.quantity == u"busy-frequency" && id.channel == u"aperf-mperf-window"))) {
        return SpeedometerKind::Frequency;
    }
    if (id.source == CpuVidSource::Id && id.quantity == u"voltage" && id.channel.startsWith(u"core/") && unit == u"V") {
        return SpeedometerKind::Vid;
    }
    if (id.quantity == u"fan" && unit == u"RPM"
        && (id.source == u"libsensors" || (id.source == NvidiaNvmlSource::Id && id.channel.endsWith(u"/rpm")))) {
        return SpeedometerKind::Fan;
    }
    return std::nullopt;
}

void FavoritesMonitorPage::refreshSpeedometer(Card& card, const SensorReading* reading)
{
    if (m_layout.visualizationFor(card.favorite.id) != FavoriteVisualizationMode::Speedometer) {
        return;
    }
    const auto range = m_model.sensorScale(card.row);
    const auto unit = range ? range->unit : card.row.data(Model::SensorUnitRole).toString();
    const auto displayScale = range && unit == u"B/s" && card.favorite.id.source == u"network-activity"
        ? dataRateScale(std::max(std::abs(range->minimum), std::abs(range->maximum)), m_chartUnit)
        : DataRateScale{scaleDisplayDivisor(unit, m_chartUnit), {}};
    const auto divisor = displayScale.divisor;
    const auto current = range && reading && reading->isFresh() && reading->unit == unit
        ? sensorScaleValue(*reading) : std::nullopt;
    std::optional<SpeedometerScale> scale;
    if (range && (current || card.speedometerKind == SpeedometerKind::Utilization)) {
        const auto tick = [&](long double fraction) {
            return std::lerp(range->minimum, range->maximum, fraction) / divisor;
        };
        scale = SpeedometerScale{tick(0), tick(1),
            {tick(0), tick(0.25L), tick(0.5L), tick(0.75L), tick(1)},
            current ? std::optional{static_cast<double>(*current / divisor)} : std::nullopt,
            current ? range->normalize(*current) : std::nullopt};
    }
    if (!card.speedometer) {
        if (!scale && !card.speedometerKind) {
            return;
        }
        card.speedometer = new FavoriteSpeedometer(card.body->parentWidget());
        card.speedometer->hide();
        card.speedometer->setWindowSuspended(m_visualizationWindowSuspended);
        card.speedometer->setSmoothScrolling(smoothAnimation(card.favorite.id));
        card.body->insertWidget(2, card.speedometer, 1);
        applyCardTheme(card);
    }
    const auto displayUnit = displayScale.unit.isEmpty() ? scaleDisplayUnit(unit, m_chartUnit) : displayScale.unit.toString();
    if (card.speedometer->setScale(std::move(scale), displayUnit)) {
        updateVisualizationFit(card, card.frame->size());
    }
}

bool FavoritesMonitorPage::usesCircularIndicator(const Card& card) const
{
    return card.circularPanel && m_layout.visualizationFor(card.favorite.id) == FavoriteVisualizationMode::CircularIndicator;
}

std::optional<double> FavoritesMonitorPage::indicatorFill(const Card& card, bool& adaptive) const
{
    const auto* reading = m_model.currentReading(card.row);
    if (!reading || !reading->isFresh()) {
        return std::nullopt;
    }
    const auto scale = m_model.sensorScale(card.row);
    const auto value = sensorScaleValue(*reading);
    if (!scale || !value || reading->unit != scale->unit) {
        return std::nullopt;
    }
    adaptive = scale->source == SensorScaleSource::Adaptive;
    return scale->normalize(*value);
}

void FavoritesMonitorPage::refreshIndicatorBar(Card& card)
{
    if (m_layout.visualizationFor(card.favorite.id) != FavoriteVisualizationMode::IndicatorBar) {
        return;
    }
    if (!card.indicatorBar) {
        card.indicatorBar = new FavoriteIndicatorBar(card.body->parentWidget());
        card.frame->disableToolTipsFor(*card.indicatorBar);
        card.indicatorBar->hide();
        card.indicatorBar->setSmoothScrolling(smoothAnimation(card.favorite.id));
        card.indicatorBar->setWindowSuspended(m_visualizationWindowSuspended);
        card.indicatorBar->setAccessibleName(tr("Indicator bar"));
        applyCardTheme(card);
        card.body->insertWidget(card.body->count() - 1, card.indicatorBar, 1);
    }
    bool adaptive = false;
    const auto fill = indicatorFill(card, adaptive);
    const auto scaleDescription = adaptive
        ? QCoreApplication::translate("lhm::HeatMapWidget", "Adaptive scale based on this session’s readings.") : QString{};
    if (card.indicatorBar->toolTip() != scaleDescription) {
        card.indicatorBar->setToolTip(scaleDescription);
        card.indicatorBar->setAccessibleDescription(scaleDescription);
    }
    const bool availabilityChanged = card.indicatorBar->hasData() != fill.has_value();
    card.indicatorBar->setFill(fill);
    if (availabilityChanged || (fill && card.tileSpan.height() == 1 && card.tileSpan.width() >= 2)) {
        updateVisualizationFit(card, card.frame->size());
    }
}

bool FavoritesMonitorPage::refreshRingData(Card& card)
{
    if (m_layout.visualizationFor(card.favorite.id) != FavoriteVisualizationMode::CircularIndicator || !isVisible()) {
        return false;
    }
    bool adaptive = false;
    const auto data = circularIndicatorData(card, adaptive);
    if (!card.circularPanel) {
        if (!data) {
            return false;
        }
        card.circularPanel = new CircularIndicatorPanel(card.body->parentWidget());
        card.frame->disableToolTipsFor(card.circularPanel->indicator);
        card.circularPanel->hide();
        card.circularPanel->indicator.setSmoothScrolling(smoothAnimation(card.favorite.id));
        card.circularPanel->indicator.setWindowSuspended(m_visualizationWindowSuspended);
        card.body->insertWidget(card.body->count() - 1, card.circularPanel, 1);
        applyCardTheme(card);
    }
    auto& ring = card.circularPanel->indicator;
    const auto previousLabel = ring.accessibleName();
    const bool availabilityChanged = ring.setData(data);
    const auto description = adaptive
        ? QCoreApplication::translate("lhm::HeatMapWidget", "Adaptive scale based on this session’s readings.") : QString{};
    if (ring.toolTip() != description) {
        ring.setToolTip(description);
        ring.setAccessibleDescription(description);
    }
    if (ring.isVisible() && ring.accessibleName() != previousLabel) {
        card.circularPanel->relayout();
    }
    return availabilityChanged;
}

void FavoritesMonitorPage::refreshCircularIndicator(Card& card)
{
    if (usesHeatMap(card)) {
        const bool showStatus = card.statusEssential && usesFavoriteStatus(card);
        card.status->setVisible(showStatus);
        card.value->parentWidget()->setVisible(showStatus);
        return;
    }
    if (!card.circularPanel) {
        return;
    }
    const bool showRing = usesCircularIndicator(card) && card.circularPanel->indicator.hasData();
    const bool visibilityChanged = showRing == card.circularPanel->isHidden();
    const bool ringHasStatistics = showRing && card.tileSpan != QSize(1, 1)
        && (!card.minimum->isHidden() || !card.maximum->isHidden());
    auto* readingBlock = card.value->parentWidget();
    if (ringHasStatistics && card.statistics->parentWidget() != card.circularPanel) {
        card.readings->removeWidget(card.statistics);
        card.statistics->setMinimumWidth(0);
        card.statistics->setMaximumWidth(QWIDGETSIZE_MAX);
        card.statistics->setParent(card.circularPanel);
    } else if (!ringHasStatistics && card.statistics->parentWidget() == card.circularPanel) {
        card.circularPanel->setStatistics(nullptr, {});
        card.statistics->setParent(readingBlock);
        card.statistics->setRingLayout(false);
        const bool onRight = card.tileSpan.isEmpty()
            ? card.frame->width() >= cardLayoutMetrics().wideMinimum.width() : card.tileSpan.width() >= 2;
        const bool vertical = card.tileSpan.width() == 1 && card.tileSpan.height() > 1;
        placeReadingStatistics(card, card.frame->width(), onRight, vertical);
        card.statistics->setCompact(card.tileSpan == QSize(1, 1));
    }
    card.circularPanel->setVisible(showRing);
    card.value->setVisible(!showRing);
    card.status->setVisible(card.statusEssential);
    readingBlock->setVisible(!showRing || card.statusEssential);
    card.circularPanel->setStatistics(ringHasStatistics ? card.statistics : nullptr, card.tileSpan);
    if (visibilityChanged) {
        updateVisualizationFit(card, card.frame->size());
        // After restoring the ring, use its new allocation before checking the text fit.
        card.body->activate();
        if (showRing) {
            card.circularPanel->relayout();
        }
    }
}

void FavoritesMonitorPage::applyInterfaceSettings(const InterfaceSettings& settings)
{
    if (m_chartUnit != settings.memoryVolumeUnit) {
        m_chartUnit = settings.memoryVolumeUnit;
        for (auto& card : m_cards) {
            refreshValue(card);
            refreshSpeedometer(card, m_model.currentReading(card.row));
        }
        scheduleChartRefresh();
    }
    if (m_iconSet == settings.sensorIconSet && m_sensorIcons == settings.sensorIcons) {
        return;
    }
    m_iconSet = settings.sensorIconSet;
    m_sensorIcons = settings.sensorIcons;
    for (auto& card : m_cards) {
        refreshIcon(card);
    }
    scheduleRelayout();
}

void FavoritesMonitorPage::setTheme(const UiTheme& theme)
{
    m_theme = &theme;
    auto pagePalette = theme.widgetPalette();
    if (theme.favorites.page != theme.window) {
        pagePalette.setColor(QPalette::Window, theme.favorites.page);
    }
    setPalette(pagePalette);
    setAutoFillBackground(true);
    setLabelColor(*m_emptyText, theme.mutedText);
    setLabelColor(*m_spaceText, theme.mutedText);
    for (auto& card : m_cards) {
        applyCardTheme(card);
        refreshIcon(card);
    }
}

HeatMapSource FavoritesMonitorPage::heatMapSource(const SensorId& cardId) const
{
    if (isCpuGroupFavorite(cardId)) {
        const auto source = m_layout.heatMapSources.value(cardId);
        return source.kind == HeatMapSourceKind::CpuGroup ? source : HeatMapSource{HeatMapSourceKind::CpuGroup, cardId};
    }
    return m_layout.heatMapSources.value(cardId, HeatMapSource{HeatMapSourceKind::Sensor, cardId});
}

bool FavoritesMonitorPage::usesHeatMap(const Card& card) const
{
    return card.heatMap && !card.heatMap->isHidden()
        && m_layout.visualizationFor(card.favorite.id) == FavoriteVisualizationMode::HeatMap;
}

bool FavoritesMonitorPage::usesFavoriteStatus(const Card& card) const
{
    const auto source = heatMapSource(card.favorite.id);
    return source.kind == HeatMapSourceKind::Sensor && source.sensor == card.favorite.id;
}

bool FavoritesMonitorPage::heatMapsVisible() const
{
    const auto* surface = window()->windowHandle();
    return isVisible() && m_cardContainer->isVisible() && !window()->isMinimized()
        && (!surface || surface->isExposed());
}

void FavoritesMonitorPage::scheduleHeatMapRefresh()
{
    if (!std::ranges::any_of(m_cards, [this](const Card& card) {
            return m_layout.visualizationFor(card.favorite.id) == FavoriteVisualizationMode::HeatMap;
        })) {
        m_heatMapSnapshots.clear();
        return;
    }
    if (m_heatMapRefreshPending || !heatMapsVisible()) {
        return;
    }
    m_heatMapRefreshPending = true;
    QMetaObject::invokeMethod(this, [this] {
        m_heatMapRefreshPending = false;
        refreshHeatMaps();
    }, Qt::QueuedConnection);
}

void FavoritesMonitorPage::invalidateHeatMaps()
{
    for (auto& snapshot : m_heatMapSnapshots) {
        snapshot.dirty = true;
        snapshot.catalogDirty = true;
    }
    scheduleHeatMapRefresh();
}

void FavoritesMonitorPage::invalidateHeatMapSensor(const SensorId& id, bool catalogChange)
{
    const auto invalidate = [&](const HeatMapSource& source) {
        const auto snapshot = m_heatMapSnapshots.find(source);
        if (snapshot != m_heatMapSnapshots.end() && (catalogChange || snapshot->members.contains(id))) {
            snapshot->catalogDirty |= catalogChange;
            snapshot->dirty = true;
            return true;
        }
        return false;
    };
    bool affected = false;
    affected = invalidate({HeatMapSourceKind::Sensor, id});
    if (const auto kind = heatMapGroupForSensor(id)) {
        affected |= invalidate({*kind, {}});
    }
    for (auto it = m_heatMapSnapshots.begin(); it != m_heatMapSnapshots.end(); ++it) {
        if (it.key().kind == HeatMapSourceKind::CpuGroup && (catalogChange || it->members.contains(id))) {
            it->catalogDirty |= catalogChange;
            it->dirty = true;
            affected = true;
        }
    }
    if (affected) {
        scheduleHeatMapRefresh();
    }
}

void FavoritesMonitorPage::heatMapCatalogRowsChanged(const QModelIndex& parent, int first, int last)
{
    if (m_heatMapSnapshots.isEmpty()) {
        return;
    }
    const auto visit = [&](auto&& self, const QModelIndex& row) -> void {
        const auto id = row.data(Model::SensorIdRole).value<SensorId>();
        invalidateHeatMapSensor(id, true);
        const auto summary = row.data(Model::GroupSummaryIdRole).value<SensorId>();
        if (validUserSensorId(summary))
            invalidateHeatMapSensor(summary, true);
        for (int i = 0; i < m_model.rowCount(row); ++i) {
            self(self, m_model.index(i, Model::Sensor, row));
        }
    };
    for (int i = first; i <= last; ++i) {
        const auto row = m_model.index(i, Model::Sensor, parent);
        if (row.isValid()) {
            visit(visit, row);
        }
    }
}

std::optional<HeatMapData> FavoritesMonitorPage::buildHeatMap(const HeatMapSource& source)
{
    const auto cpuMap = [this](CpuHeatMapGroup kind) {
        return cpuHeatMapData(m_model, kind, &m_heatMapSessionExtrema[kind]);
    };
    switch (source.kind) {
    case HeatMapSourceKind::PhysicalCores: return cpuHeatMapData(m_model, CpuHeatMapGroup::PhysicalCores);
    case HeatMapSourceKind::LogicalThreads: return cpuHeatMapData(m_model, CpuHeatMapGroup::LogicalThreads);
    case HeatMapSourceKind::CoreFrequency: return cpuHeatMapData(m_model, CpuHeatMapGroup::CoreFrequency);
    case HeatMapSourceKind::CoreTemperature: return cpuMap(CpuHeatMapGroup::CoreTemperature);
    case HeatMapSourceKind::CcdTemperature: return cpuMap(CpuHeatMapGroup::CcdTemperature);
    case HeatMapSourceKind::CorePower: return cpuMap(CpuHeatMapGroup::CorePower);
    case HeatMapSourceKind::EffectiveClock: return cpuMap(CpuHeatMapGroup::EffectiveClock);
    case HeatMapSourceKind::BusyClock: return cpuMap(CpuHeatMapGroup::BusyClock);
    case HeatMapSourceKind::L3Clock: return cpuMap(CpuHeatMapGroup::L3Clock);
    case HeatMapSourceKind::GpuUtilization: return deviceHeatMapData(m_model, DeviceHeatMapGroup::GpuUtilization);
    case HeatMapSourceKind::StorageBusy: return deviceHeatMapData(m_model, DeviceHeatMapGroup::StorageBusy);
    case HeatMapSourceKind::Sensor: return sensorHeatMapData(m_model, source.sensor);
    case HeatMapSourceKind::CpuGroup: {
        const auto metrics = cpuGroupHeatMapMetrics(m_model, m_sourceRows.value(source.sensor));
        const auto metric = selectedGroupMetric(metrics, source);
        if (metric != metrics.end())
            return cpuGroupHeatMapData(m_model, *metric);
        return std::nullopt;
    }
    }
    return std::nullopt;
}

void FavoritesMonitorPage::hideHeatMap(Card& card)
{
    if (!card.heatMap || card.heatMap->isHidden()) {
        return;
    }
    card.heatMap->hide();
    card.heatMapTitle.clear();
    card.heatMapRow = QPersistentModelIndex{};
    card.heatMapComponents.clear();
    card.heatMapIconRow = QPersistentModelIndex{};
    refreshIdentity(card);
    card.value->show();
    card.value->parentWidget()->show();
    card.status->setVisible(card.statusEssential);
    card.statistics->setCompact(card.tileSpan == QSize(1, 1));
    applyCardTheme(card);
}

void FavoritesMonitorPage::refreshHeatMaps()
{
    if (!heatMapsVisible()) {
        return;
    }
    const bool sync = std::exchange(m_heatMapsNeedSync, false);
    QSet<HeatMapSource> active;
    for (auto& card : m_cards) {
        if (!card.frame->isVisible() || m_layout.visualizationFor(card.favorite.id) != FavoriteVisualizationMode::HeatMap) {
            continue;
        }
        const auto source = heatMapSource(card.favorite.id);
        active.insert(source);
        auto& snapshot = m_heatMapSnapshots[source];
        const auto selectedRow = source.kind == HeatMapSourceKind::Sensor
            ? m_sourceRows.value(source.sensor) : QPersistentModelIndex{};
        if (!snapshot.dirty && card.heatMapRevision == snapshot.revision && card.heatMap
            && !card.heatMap->isHidden() && !card.heatMapTextDirty
            && (!snapshot.data || card.heatMapRow == selectedRow)) {
            continue;
        }
        if (snapshot.dirty) {
            auto data = buildHeatMap(source);
            if (snapshot.revision == 0 || snapshot.data != data || snapshot.catalogDirty) {
                snapshot.data = std::move(data);
                if (snapshot.catalogDirty) {
                    snapshot.members.clear();
                    snapshot.components.clear();
                    snapshot.iconRow = QPersistentModelIndex{};
                    if (snapshot.data) {
                        for (const auto& cell : snapshot.data->cells) {
                            snapshot.members.insert(cell.id);
                            if (source.kind == HeatMapSourceKind::Sensor) {
                                continue;
                            }
                            const auto row = m_sourceRows.value(cell.id);
                            if (!snapshot.iconRow.isValid() && row.isValid()) {
                                snapshot.iconRow = row;
                            }
                            const QPersistentModelIndex component(hardwareComponent(row));
                            if (component.isValid() && !snapshot.components.contains(component)) {
                                snapshot.components.append(component);
                            }
                        }
                    }
                    if (source.kind == HeatMapSourceKind::Sensor) {
                        snapshot.members.insert(source.sensor);
                    }
                }
                snapshot.revision = ++m_heatMapRevision;
            }
            snapshot.dirty = false;
            snapshot.catalogDirty = false;
        }
        if (!card.heatMap) {
            card.heatMap = new HeatMapWidget(card.body->parentWidget(), m_heatMapFrames);
            card.frame->disableToolTipsFor(*card.heatMap);
            card.heatMap->setContentsMargins(6, 12, 6, 6);
            card.heatMap->hide();
            card.heatMap->setWindowSuspended(m_visualizationWindowSuspended
                && QGuiApplication::platformName().startsWith(u"wayland"));
            card.heatMap->setSmoothScrolling(smoothAnimation(card.favorite.id));
            applyCardTheme(card);
            card.body->insertWidget(1, card.heatMap, 1);
        }
        const bool showMap = card.heatMap->isHidden();
        if (showMap) {
            refreshCircularIndicator(card);
        }
        const auto& data = snapshot.data;
        QString title;
        const QPersistentModelIndex heatMapRow = data ? selectedRow : QPersistentModelIndex{};
        if (source.kind == HeatMapSourceKind::CpuGroup) {
            title = m_sourceRows.value(card.favorite.id).data().toString();
        } else if (source.kind != HeatMapSourceKind::Sensor) {
            title = heatMapGroupTitle(source.kind);
        } else if (data) {
            title = data->cells.first().name;
        } else if (source.sensor != card.favorite.id) {
            title = source.sensor.channel;
        }
        const bool identityChanged = card.heatMapTitle != title || card.heatMapRow != heatMapRow
            || card.heatMapComponents != snapshot.components || card.heatMapIconRow != snapshot.iconRow;
        const bool dataChanged = card.heatMapRevision != snapshot.revision;
        if (!identityChanged && !dataChanged && !showMap && !card.heatMapTextDirty) {
            continue;
        }
        card.heatMapTitle = title;
        card.heatMapRow = heatMapRow;
        card.heatMapComponents = snapshot.components;
        card.heatMapIconRow = snapshot.iconRow;
        card.heatMapTextDirty = false;
        if (!data || data->cells.isEmpty()) {
            const auto unit = data ? QStringView(data->unit) : QStringView{};
            card.heatMap->setEmptyText(unit == u"°C" ? tr("No temperature readings")
                : unit == u"W" ? tr("No power readings")
                : unit == u"MHz" ? tr("No frequency readings") : tr("No load readings"));
        }
        if (dataChanged) {
            card.heatMap->setData(data ? *data : HeatMapData{}, !sync && !showMap);
            card.heatMapRevision = snapshot.revision;
        }
        if (showMap) {
            card.heatMap->show();
        }
        if (identityChanged || showMap) {
            refreshIdentity(card);
            applyCardTheme(card);
        }
        refreshCircularIndicator(card);
        if (showMap) {
            hideChart(card);
            if (card.speedometer) {
                card.speedometer->hide();
            }
            card.value->hide();
            card.statistics->hide();
            updateVisualizationFit(card, card.frame->size());
        }
    }
    m_heatMapSnapshots.removeIf([&active](const auto& entry) { return !active.contains(entry.key()); });
}

QString FavoritesMonitorPage::heatMapGroupTitle(HeatMapSourceKind kind)
{
    switch (kind) {
    case HeatMapSourceKind::PhysicalCores: return tr("Physical cores");
    case HeatMapSourceKind::LogicalThreads: return tr("Logical threads");
    case HeatMapSourceKind::CoreFrequency: return tr("Core frequency (CPUFreq)");
    case HeatMapSourceKind::CoreTemperature: return tr("Physical core temperatures");
    case HeatMapSourceKind::CcdTemperature: return tr("CCD temperatures");
    case HeatMapSourceKind::CorePower: return tr("Physical core power");
    case HeatMapSourceKind::EffectiveClock: return tr("Effective Clock (CPU threads)");
    case HeatMapSourceKind::BusyClock: return tr("Busy Clock (CPU threads)");
    case HeatMapSourceKind::L3Clock: return tr("L3 clock by CCD");
    case HeatMapSourceKind::GpuUtilization: return tr("GPU utilization");
    case HeatMapSourceKind::StorageBusy: return tr("Storage busy");
    case HeatMapSourceKind::Sensor: return {};
    case HeatMapSourceKind::CpuGroup: return {};
    }
    return {};
}

void FavoritesMonitorPage::changeEvent(QEvent* event)
{
    QWidget::changeEvent(event);
    if (event->type() == QEvent::LanguageChange && m_choose) {
        retranslateUi();
    } else if (m_body && (event->type() == QEvent::FontChange || event->type() == QEvent::ApplicationFontChange
                          || event->type() == QEvent::StyleChange || event->type() == QEvent::LocaleChange)) {
        scheduleRelayout();
    }
}

void FavoritesMonitorPage::setVisualizationWindowSuspended(bool suspended)
{
    m_visualizationWindowSuspended = suspended;
    for (const auto& card : m_cards) {
        if (card.speedometer) {
            card.speedometer->setWindowSuspended(suspended);
        }
        if (card.circularPanel) {
            card.circularPanel->indicator.setWindowSuspended(suspended);
        }
        if (card.indicatorBar) {
            card.indicatorBar->setWindowSuspended(suspended);
        }
        if (card.heatMap) {
            card.heatMap->setWindowSuspended(suspended);
        }
    }
    if (suspended) {
        m_heatMapsNeedSync = true;
    } else {
        scheduleHeatMapRefresh();
    }
}

bool FavoritesMonitorPage::eventFilter(QObject* watched, QEvent* event)
{
    auto* surface = window()->windowHandle();
    if (watched == surface) {
        if (event->type() == QEvent::Expose) {
            if (surface->isExposed()) {
                if (!m_awaitingExposure && !window()->isMinimized()) {
                    setVisualizationWindowSuspended(false);
                }
                scheduleChartRefresh();
                scheduleHeatMapRefresh();
            } else {
                m_awaitingExposure = false;
                setVisualizationWindowSuspended(true);
                suspendCharts();
            }
        } else if (event->type() == QEvent::UpdateRequest && std::exchange(m_chartFrameRequested, false)) {
            advanceChartFrame();
        }
    }
    if (watched == window() && event->type() == QEvent::WindowStateChange) {
        const auto previous = static_cast<QWindowStateChangeEvent*>(event)->oldState();
        if (window()->isMinimized()) {
            m_awaitingExposure = true;
            setVisualizationWindowSuspended(true);
            suspendCharts();
        } else {
            if (previous.testFlag(Qt::WindowMinimized)) {
                m_awaitingExposure = false;
            }
            if (!QGuiApplication::platformName().startsWith(u"wayland")) {
                for (const auto& card : std::as_const(m_cards)) {
                    if (card.heatMap) {
                        card.heatMap->setWindowSuspended(false);
                    }
                }
            } else if (previous.testFlag(Qt::WindowMinimized) && surface && surface->isExposed()) {
                setVisualizationWindowSuspended(false);
            }
            scheduleChartRefresh();
            scheduleHeatMapRefresh();
        }
    }
    if (watched == window() && event->type() == QEvent::WindowActivate && !window()->isMinimized()) {
        // Wayland may clear the minimized flag before the window is shown again.
        m_awaitingExposure = false;
        setVisualizationWindowSuspended(false);
    }
    if ((watched == m_body && (event->type() == QEvent::Resize || event->type() == QEvent::Show))
        || (watched == this && event->type() == QEvent::DevicePixelRatioChange)) {
        scheduleRelayout();
    }
    if (watched == this && event->type() == QEvent::Hide) {
        suspendCharts(/*releaseBuffers=*/true);
    }
    if (watched == m_body && event->type() == QEvent::Hide) {
        cancelTileResize();
        suspendCharts();
    }
    if (watched == m_cardContainer && event->type() == QEvent::Show) {
        scheduleChartRefresh();
        scheduleHeatMapRefresh();
    } else if (watched == m_cardContainer && event->type() == QEvent::Hide) {
        m_heatMapsNeedSync = true;
        suspendCharts();
    }
    auto* widget = qobject_cast<QWidget*>(watched);
    if (widget && widget->parentWidget() == m_cardContainer) {
        const auto id = widget->property("sensorId").value<SensorId>();
        if (event->type() == QEvent::ContextMenu) {
            const auto* context = static_cast<QContextMenuEvent*>(event);
            widget->setFocus(context->reason() == QContextMenuEvent::Mouse ? Qt::MouseFocusReason : Qt::ShortcutFocusReason);
            const auto position = context->reason() == QContextMenuEvent::Mouse
                ? context->globalPos() : widget->mapToGlobal(widget->rect().center());
            showCardMenu(id, position);
            return true;
        }
        if (event->type() == QEvent::KeyPress) {
            const auto* key = static_cast<QKeyEvent*>(event);
            if (key->key() == Qt::Key_Menu || (key->key() == Qt::Key_F10 && key->modifiers() == Qt::ShiftModifier)) {
                showCardMenu(id, widget->mapToGlobal(widget->rect().center()));
                return true;
            }
        }
    }
    if (m_layout.mode != FavoriteLayoutMode::Tiles) {
        return QWidget::eventFilter(watched, event);
    }
    if (widget && widget->parentWidget() == m_cardContainer) {
        if (event->type() == QEvent::FocusIn || event->type() == QEvent::MouseButtonPress) {
            selectTile(widget->property("sensorId").value<SensorId>());
            if (event->type() == QEvent::MouseButtonPress) {
                widget->setFocus(Qt::MouseFocusReason);
            }
        }
        if (event->type() == QEvent::KeyPress && m_drag
            && static_cast<QKeyEvent*>(event)->key() == Qt::Key_Escape) {
            cancelTileResize();
            return true;
        }
    } else if (widget && widget->objectName() == QStringLiteral("favoriteTileResizeHandle")) {
        switch (event->type()) {
        case QEvent::MouseButtonPress:
        case QEvent::MouseButtonDblClick: {
            const auto* mouse = static_cast<QMouseEvent*>(event);
            const auto index = m_order.indexOf(m_selectedTile);
            if (mouse->button() != Qt::LeftButton || index < 0 || index >= m_tilePositions.size()) {
                break;
            }
            const auto origin = m_tilePositions.at(index);
            const bool reverse = mouse->modifiers().testFlag(Qt::ShiftModifier);
            const auto direction = [reverse](int end, int span, int total) {
                return !reverse && end == total - 1 && span < total ? -1 : 1;
            };
            const QPoint growthDirection(direction(origin.right(), origin.width(), m_tileGrid.cells.width()),
                                         direction(origin.bottom(), origin.height(), m_tileGrid.cells.height()));
            widget->parentWidget()->setFocus(Qt::MouseFocusReason);
            m_drag = TileDrag{index, mouse->globalPosition(), growthDirection, origin.size(), m_tilePositions};
            return true;
        }
        case QEvent::MouseMove:
            if (m_drag) {
                updateTileResize(static_cast<QMouseEvent*>(event)->globalPosition());
                return true;
            }
            break;
        case QEvent::MouseButtonRelease:
            if (m_drag && static_cast<QMouseEvent*>(event)->button() == Qt::LeftButton) {
                finishTileResize();
                return true;
            }
            break;
        case QEvent::UngrabMouse:
            cancelTileResize();
            break;
        default:
            break;
        }
    }
    return QWidget::eventFilter(watched, event);
}

void FavoritesMonitorPage::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    window()->installEventFilter(this);
    if (auto* surface = window()->windowHandle()) {
        surface->installEventFilter(this);
    }
    for (auto& card : m_cards) {
        if (const auto mode = m_layout.visualizationFor(card.favorite.id);
            mode == FavoriteVisualizationMode::CircularIndicator || mode == FavoriteVisualizationMode::IndicatorBar) {
            refreshValue(card);
        }
    }
    scheduleChartRefresh();
    scheduleHeatMapRefresh();
}

FavoritesMonitorPage::Card FavoritesMonitorPage::createCard(const FavoriteSensor& favorite)
{
    Card card;
    card.favorite = favorite;
    card.frame = new CardFrame(m_cardContainer);
    card.frame->setObjectName(QStringLiteral("favoriteCard"));
    card.frame->setProperty("sensorId", QVariant::fromValue(favorite.id));
    card.frame->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    card.frame->setFocusPolicy(Qt::StrongFocus);
    card.frame->installEventFilter(this);

    auto* layout = new QVBoxLayout(card.frame);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    auto* headerWidget = card.header = new QWidget(card.frame);
    card.frame->setHeader(headerWidget);
    auto* header = card.headerLayout = new QHBoxLayout(headerWidget);
    header->setContentsMargins(cardPadding, headerPadding, cardPadding, headerPadding);
    header->setSpacing(9);
    headerWidget->setMinimumHeight(iconTile + 2 * headerPadding);
    card.icon = new CardIcon(headerWidget);
    header->addWidget(card.icon, 0, Qt::AlignVCenter);
    card.abbreviation = new QLabel(headerWidget);
    card.abbreviation->setObjectName(QStringLiteral("favoriteCardAbbreviation"));
    card.abbreviation->setTextFormat(Qt::PlainText);
    auto abbreviationFont = card.abbreviation->font();
    abbreviationFont.setBold(true);
    abbreviationFont.setPixelSize(iconTile - 8);
    card.abbreviation->setFont(abbreviationFont);
    card.abbreviation->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    header->addWidget(card.abbreviation);
    auto* labels = new QVBoxLayout;
    labels->setSpacing(headerLabelGap);
    card.name = cardLabel(headerWidget, QStringLiteral("favoriteCardName"));
    emphasize(*card.name);
    labels->addWidget(card.name);
    card.component = cardLabel(headerWidget, QStringLiteral("favoriteCardComponent"));
    labels->addWidget(card.component);
    header->addLayout(labels, 1);
    layout->addWidget(headerWidget);

    auto* contents = new QWidget(card.frame);
    auto* body = card.body = new QVBoxLayout(contents);
    body->setContentsMargins(cardPadding, bodyTop, cardPadding, bodyBottom);
    body->setSpacing(bodyGap);
    auto* readingBlock = new QWidget(contents);
    card.readings = new QGridLayout(readingBlock);
    card.readings->setContentsMargins(0, 0, 0, 0);
    card.readings->setHorizontalSpacing(statisticsGap);
    card.readings->setVerticalSpacing(bodyGap);
    card.readings->setColumnStretch(0, 1);
    card.value = new ReadingLabel(true, readingBlock);
    card.value->setObjectName(QStringLiteral("favoriteCardValue"));
    card.readings->addWidget(card.value, 0, 0);
    body->addWidget(readingBlock);
    card.status = cardLabel(readingBlock, QStringLiteral("favoriteCardStatus"));
    card.status->hide();
    card.readings->addWidget(card.status, 2, 0, 1, 2);
    card.chart = new FavoriteChart(contents, favorite.id.source == u"network-activity");
    connect(card.chart, &FavoriteChart::resizePreviewRequested, this, [this] {
        if (chartsActive()) {
            m_chartResizeTimer.start(chartResizePause);
        }
    });
    card.chart->setWindowDuration(std::chrono::minutes(chartHistoryMinutes(favorite.id)));
    card.chart->setSmoothScrolling(smoothAnimation(favorite.id));
    card.chart->hide();
    card.chart->setThickLine(m_layout.thickChartLines.contains(favorite.id));
    body->addWidget(card.chart, 1);
    if (supportsCircularIndicator(favorite.id)) {
        card.circularPanel = new CircularIndicatorPanel(contents);
        card.circularPanel->hide();
        body->addWidget(card.circularPanel, 1);
    }
    body->addStretch();
    layout->addWidget(contents, 1);

    card.statistics = new CardStatistics(readingBlock);
    card.readings->addWidget(card.statistics, 1, 0);
    const auto makeField = [statistics = card.statistics](const QString& text, const QString& objectName) {
        auto* value = new ReadingLabel(false, statistics);
        value->setObjectName(objectName);
        value->setPrefix(text);
        value->hide();
        return value;
    };
    card.minimum = makeField(tr("Min."), QStringLiteral("favoriteCardMinimum"));
    card.maximum = makeField(tr("Max."), QStringLiteral("favoriteCardMaximum"));
    card.statistics->setFields(card.minimum, card.maximum);
    card.resizeHandle = new TileResizeHandle(card.frame);
    card.resizeHandle->installEventFilter(this);
    card.frame->setResizeHandle(card.resizeHandle);
    card.resetSize = new QAction(tr("Reset tile size"), card.frame);
    card.resetSize->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_0));
    card.resetSize->setShortcutContext(Qt::WidgetWithChildrenShortcut);
    card.resetSize->setEnabled(false);
    card.frame->addAction(card.resetSize);
    connect(card.resetSize, &QAction::triggered, this, [this, id = favorite.id] {
        cancelTileResize();
        auto layout = manualTileLayout(m_tilePositions);
        layout.tileSizes.remove(id);
        Q_EMIT favoriteTileLayoutRequested(layout);
    });
    const auto resizeHelp = tr("Drag to resize. At an edge, drag inward to grow, or start with Shift to shrink. Escape cancels. Ctrl+0 resets.");
    card.resizeHandle->setToolTip(resizeHelp);
    card.resizeHandle->setAccessibleName(resizeHelp);
    card.frame->disableToolTipsFor(*card.frame);
    applyCardTheme(card);
    return card;
}

void FavoritesMonitorPage::showCardMenu(const SensorId& id, const QPoint& globalPosition)
{
    const auto card = m_cards.constFind(id);
    if (card == m_cards.cend()) {
        return;
    }
    const auto& theme = m_theme ? *m_theme : UiTheme::resolve(InterfaceTheme::System);
    auto* menu = new CardMenu(card->frame, theme);
    auto* contents = new QVBoxLayout(menu);
    contents->setContentsMargins(popupContentPadding, popupContentPadding, popupContentPadding, popupContentPadding);
    contents->setSpacing(5);
    const auto addDivider = [&] {
        auto* divider = new QFrame(menu);
        divider->setObjectName(QStringLiteral("cardMenuSeparator"));
        divider->setFixedHeight(1);
        contents->addWidget(divider);
    };
    const auto addAction = [&](const QString& text, auto action, bool enabled = true) {
        auto* button = new QPushButton(text, menu);
        button->setEnabled(enabled);
        contents->addWidget(button);
        if (enabled) {
            menu->addRow({button});
        }
        connect(button, &QPushButton::clicked, menu, [menu, action] {
            menu->close();
            action();
        });
        return button;
    };
    QAbstractButton* initial = nullptr;
    if (!isCpuGroupFavorite(id)) {
        const auto* reading = m_model.currentReading(card->row);
        const bool comparable = !reading || !reading->isFresh()
            || (reading->thresholdComparable && (reading->value || reading->memoryBytes()));
        const bool limitsSupported = (Model::supportsUserThresholds(card->row) && comparable)
            || m_thresholdRules.contains(id);
        auto* limits = addAction(tr("Configure thresholds…"), [this, id] { Q_EMIT configureLimitsRequested(id); }, limitsSupported);
        limits->setObjectName(QStringLiteral("favoriteConfigureLimits"));
        if (!limitsSupported) {
            const auto reason = card->row.isValid() ? tr("This sensor has no readings that support limits.")
                                                   : tr("Sensor not found");
            limits->setToolTip(reason);
            limits->setAccessibleDescription(reason);
        }
        const bool scaleSupported = m_layout.manualScales.contains(id)
            || m_model.numericHistorySupport(card->row).value_or(false) || m_model.sensorScale(card->row, false);
        auto* range = addAction(tr("Scale range…"), [this, id] { Q_EMIT configureScaleRequested(id); }, scaleSupported);
        range->setObjectName(QStringLiteral("favoriteScaleRange"));
        addDivider();

        auto* heading = new QLabel(tr("Show as"), menu);
        emphasize(*heading);
        contents->addWidget(heading);
        auto* row = new QHBoxLayout;
        row->setSpacing(5);
        contents->addLayout(row);
        auto* choices = new QButtonGroup(menu);
        QList<QWidget*> visualizationButtons;
        const auto selected = m_layout.visualizationFor(id);
        const auto addChoice = [&](const QString& name, FavoriteVisualizationMode mode, const QString& icon = {}) {
            auto* button = new QToolButton(menu);
            button->setFixedSize(40, 34);
            button->setToolTip(name);
            button->setAccessibleName(name);
            button->setCheckable(true);
            choices->addButton(button);
            button->setChecked(mode == selected);
            if (icon.isEmpty()) {
                button->setText(QStringLiteral("123"));
                auto font = button->font();
                font.setBold(true);
                button->setFont(font);
            } else {
                const QSize extent(20, 20);
                button->setIconSize(extent);
                button->setIcon(statusSvgIcon(icon, theme.text, theme.mutedText, extent));
            }
            row->addWidget(button);
            visualizationButtons.append(button);
            connect(button, &QToolButton::clicked, menu, [this, menu, id, mode] {
                menu->close();
                auto layout = m_layout;
                layout.cardVisualizations.insert(id, mode);
                Q_EMIT favoriteVisualizationRequested(layout);
            });
        };
        addChoice(tr("Chart"), FavoriteVisualizationMode::Chart, QStringLiteral("ui_charts.svg"));
        addChoice(tr("Circular indicator"), FavoriteVisualizationMode::CircularIndicator, QStringLiteral("ui_circular_indicator.svg"));
        addChoice(tr("Speedometer"), FavoriteVisualizationMode::Speedometer, QStringLiteral("ui_speedometer.svg"));
        addChoice(tr("Heat map"), FavoriteVisualizationMode::HeatMap, QStringLiteral("ui_heat_map.svg"));
        addChoice(tr("Indicator bar"), FavoriteVisualizationMode::IndicatorBar, QStringLiteral("ui_indicator_bar.svg"));
        addChoice(tr("Number"), FavoriteVisualizationMode::None);
        row->addStretch();
        menu->addRow(visualizationButtons);
        initial = choices->checkedButton();
    }

    if (m_layout.visualizationFor(id) == FavoriteVisualizationMode::IndicatorBar) {
        auto* orientations = new QHBoxLayout;
        orientations->setSpacing(5);
        contents->addLayout(orientations);
        auto* group = new QButtonGroup(menu);
        QList<QWidget*> buttons;
        const auto current = m_layout.indicatorBarOrientations.value(id);
        const auto addOrientation = [&](const QString& label, IndicatorBarOrientation orientation) {
            auto* button = new QToolButton(menu);
            button->setText(label);
            button->setToolButtonStyle(Qt::ToolButtonTextOnly);
            button->setAccessibleName(label);
            button->setMinimumHeight(28);
            button->setCheckable(true);
            group->addButton(button);
            button->setChecked(current == orientation);
            orientations->addWidget(button, 1);
            buttons.append(button);
            connect(button, &QToolButton::clicked, menu, [this, menu, id, orientation] {
                menu->close();
                auto layout = m_layout;
                if (orientation == IndicatorBarOrientation::Auto) {
                    layout.indicatorBarOrientations.remove(id);
                } else {
                    layout.indicatorBarOrientations.insert(id, orientation);
                }
                Q_EMIT favoriteVisualizationRequested(layout);
            });
        };
        addOrientation(tr("Auto"), IndicatorBarOrientation::Auto);
        addOrientation(tr("Horizontal"), IndicatorBarOrientation::Horizontal);
        addOrientation(tr("Vertical"), IndicatorBarOrientation::Vertical);
        menu->addRow(buttons);
    }

    auto* animation = new QCheckBox(tr("Smooth animation"), menu);
    animation->setObjectName(QStringLiteral("favoriteSmoothAnimation"));
    animation->setChecked(smoothAnimation(id));
    contents->addWidget(animation);
    menu->addRow({animation});
    connect(animation, &QCheckBox::clicked, menu, [this, menu, id](bool enabled) {
        menu->close();
        auto layout = m_layout;
        layout.smoothAnimations.insert(id, enabled);
        Q_EMIT favoriteVisualizationRequested(layout);
    });

    if (m_layout.visualizationFor(id) == FavoriteVisualizationMode::Chart) {
        auto* axis = new QHBoxLayout;
        auto* axisLabel = new QLabel(tr("Y axis"), menu);
        axis->addWidget(axisLabel);
        auto* axisModes = new QButtonGroup(menu);
        QList<QWidget*> buttons;
        for (const bool sensorRange : {false, true}) {
            auto* mode = new QToolButton(menu);
            mode->setText(sensorRange ? tr("By sensor range") : tr("By data"));
            mode->setToolTip(sensorRange ? tr("Use the sensor scale when available.") : tr("Fit the visible samples."));
            mode->setObjectName(sensorRange ? QStringLiteral("favoriteAxisSensorRange") : QStringLiteral("favoriteAxisData"));
            mode->setCheckable(true);
            axisModes->addButton(mode);
            mode->setChecked(m_layout.chartSensorRanges.contains(id) == sensorRange);
            axis->addWidget(mode);
            buttons.append(mode);
            connect(mode, &QToolButton::clicked, menu, [this, menu, id, sensorRange] {
                auto layout = m_layout;
                if (sensorRange) {
                    layout.chartSensorRanges.insert(id);
                } else {
                    layout.chartSensorRanges.remove(id);
                }
                menu->close();
                Q_EMIT favoriteVisualizationRequested(layout);
            });
        }
        axis->addStretch();
        contents->addLayout(axis);
        menu->addRow(buttons);

        auto* thick = new QCheckBox(tr("Thick line"), menu);
        thick->setObjectName(QStringLiteral("favoriteThickChartLine"));
        thick->setChecked(m_layout.thickChartLines.contains(id));
        contents->addWidget(thick);
        menu->addRow({thick});
        connect(thick, &QCheckBox::clicked, menu, [this, menu, id](bool enabled) {
            menu->close();
            auto layout = m_layout;
            if (enabled) {
                layout.thickChartLines.insert(id);
            } else {
                layout.thickChartLines.remove(id);
            }
            Q_EMIT favoriteVisualizationRequested(layout);
        });

        auto* historyRow = new QHBoxLayout;
        auto* label = new QLabel(tr("History size"), menu);
        auto* slider = new QSlider(Qt::Horizontal, menu);
        auto* readout = new QLabel(menu);
        slider->setObjectName(QStringLiteral("favoriteHistoryMinutes"));
        readout->setObjectName(QStringLiteral("favoriteHistoryReadout"));
        slider->setRange(FavoriteChartSettings::minimumHistoryMinutes, FavoriteChartSettings::maximumHistoryMinutes);
        slider->setValue(chartHistoryMinutes(id));
        slider->setPageStep(1);
        slider->setTracking(false);
        slider->setAccessibleName(label->text());
        label->setBuddy(slider);
        readout->setMinimumWidth(readout->fontMetrics().horizontalAdvance(
            tr("%1 min").arg(FavoriteChartSettings::maximumHistoryMinutes)));
        readout->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        historyRow->addWidget(label);
        historyRow->addWidget(slider, 1);
        historyRow->addWidget(readout);
        contents->addLayout(historyRow);
        menu->addRow({slider});

        const auto showMinutes = [this, readout](int minutes) { readout->setText(tr("%1 min").arg(minutes)); };
        showMinutes(slider->value());
        connect(slider, &QSlider::sliderMoved, menu, showMinutes);
        connect(slider, &QSlider::valueChanged, menu, [this, slider, showMinutes, id](int minutes) {
            auto layout = m_layout;
            layout.cardHistoryMinutes.insert(id, minutes);
            Q_EMIT favoriteVisualizationRequested(layout);
            // If saving failed, show the currently applied value.
            const QSignalBlocker blocker(slider);
            slider->setValue(chartHistoryMinutes(id));
            showMinutes(slider->value());
        });
    }

    if (m_colors.enabled) {
        addDivider();
        auto* colorHeading = new QLabel(tr("Set color"), menu);
        emphasize(*colorHeading);
        contents->addWidget(colorHeading);
        auto* swatches = new QHBoxLayout;
        swatches->setSpacing(4);
        contents->addLayout(swatches);
        auto* palette = new QButtonGroup(menu);
        const std::array<QString, favoriteAccentCount> names{
            tr("Steel blue"), tr("Indigo"), tr("Teal"), tr("Olive green"), tr("Sea green"),
            tr("Ochre"), tr("Lavender"), tr("Slate violet"), tr("Rose red"), tr("Blue gray"),
        };
        QList<QWidget*> colorButtons;
        for (int index = 0; index < favoriteAccentCount; ++index) {
            auto* button = new QToolButton(menu);
            button->setObjectName(QStringLiteral("favoriteAccentChoice"));
            button->setFixedSize(26, 26);
            button->setIconSize(QSize(18, 18));
            const auto& label = names[static_cast<std::size_t>(index)];
            button->setToolTip(label);
            button->setAccessibleName(label);
            button->setCheckable(true);
            palette->addButton(button);
            button->setChecked(tileAccentIndex(id) == index);
            QIcon icon;
            addStatusGlyph(icon, button->iconSize(), QIcon::Normal, QIcon::Off, [&](QPainter& painter) {
                painter.setPen(Qt::NoPen);
                painter.setBrush(favoriteAccent(theme.favorites, index));
                painter.drawRoundedRect(QRectF(0, 0, 18, 18), 4, 4);
            });
            button->setIcon(icon);
            swatches->addWidget(button);
            colorButtons.append(button);
            connect(button, &QToolButton::clicked, menu, [this, menu, id, index] {
                menu->close();
                Q_EMIT favoriteAccentRequested(id, index);
            });
        }
        swatches->addStretch();
        menu->addRow(colorButtons);

        const auto component = m_layout.visualizationFor(id);
        if (std::ranges::find(manualColorComponents, component) != manualColorComponents.end()) {
            auto* modes = new QHBoxLayout;
            contents->addLayout(modes);
            auto* modeGroup = new QButtonGroup(menu);
            QList<QWidget*> modeButtons;
            for (const auto& [mode, label] : {std::pair{FavoriteColorMode::Classic, tr("Classic")},
                                             std::pair{FavoriteColorMode::Manual, tr("Manual")}}) {
                auto* button = new QPushButton(label, menu);
                button->setObjectName(QStringLiteral("favoriteColorMode"));
                button->setCheckable(true);
                modeGroup->addButton(button);
                button->setChecked(m_layout.colorModes.value(id) == mode);
                modes->addWidget(button);
                modeButtons.append(button);
                connect(button, &QPushButton::clicked, menu, [this, menu, id, mode] {
                    menu->close();
                    auto layout = m_layout;
                    if (mode == FavoriteColorMode::Classic) {
                        layout.colorModes.remove(id);
                    } else {
                        layout.colorModes.insert(id, mode);
                        layout.initializeManualSamples(id, tileAccentIndex(id));
                    }
                    Q_EMIT favoriteVisualizationRequested(layout);
                });
            }
            menu->addRow(modeButtons);

            if (m_layout.colorModes.value(id) == FavoriteColorMode::Manual) {
                auto* sampleRow = new QHBoxLayout;
                sampleRow->setSpacing(4);
                contents->addLayout(sampleRow);
                auto* samples = new QButtonGroup(menu);
                QList<QWidget*> sampleButtons;
                const int selectedSample = m_layout.manualSamples.value(id).value(component, std::max(0, tileAccentIndex(id)));
                const std::array<QString, favoriteAccentCount> solidNames{
                    tr("Bright blue"), tr("Cornflower blue"), tr("Turquoise"), tr("Bright green"), tr("Emerald"),
                    tr("Orange"), tr("Violet"), tr("Orchid"), tr("Rose red"), tr("Blue gray"),
                };
                for (int index = 0; index < favoriteAccentCount; ++index) {
                    auto* button = new QToolButton(menu);
                    button->setObjectName(QStringLiteral("favoriteManualSample"));
                    button->setFixedSize(26, 26);
                    button->setIconSize(QSize(20, 20));
                    const auto& label = solidNames.at(static_cast<std::size_t>(index));
                    button->setToolTip(label);
                    button->setAccessibleName(label);
                    button->setCheckable(true);
                    samples->addButton(button);
                    button->setChecked(index == selectedSample);
                    QIcon icon;
                    addStatusGlyph(icon, button->iconSize(), QIcon::Normal, QIcon::Off, [&](QPainter& painter) {
                        painter.setPen(Qt::NoPen);
                        painter.setBrush(UiTheme::manualSolidAccents().at(static_cast<std::size_t>(index)));
                        painter.drawRoundedRect(QRectF(1, 1, 18, 18), 4, 4);
                    });
                    button->setIcon(icon);
                    sampleRow->addWidget(button);
                    sampleButtons.append(button);
                    connect(button, &QToolButton::clicked, menu, [this, menu, id, component, index] {
                        menu->close();
                        auto layout = m_layout;
                        layout.manualSamples[id].insert(component, index);
                        Q_EMIT favoriteVisualizationRequested(layout);
                    });
                }
                sampleRow->addStretch();
                menu->addRow(sampleButtons);
            }
        }
    }
    if (card->resetSize->isEnabled()) {
        addAction(card->resetSize->text(), [reset = card->resetSize] { reset->trigger(); });
    }
    addDivider();
    addAction(tr("Remove from monitoring"), [this, id] {
        // Removing the tile destroys the menu and its buttons.
        QMetaObject::invokeMethod(this, [this, id] { Q_EMIT removeFavoriteRequested(id); }, Qt::QueuedConnection);
    });
    menu->popup(globalPosition, initial);
}

void FavoritesMonitorPage::refreshIdentity(Card& card)
{
    const QModelIndex row = card.heatMapRow.isValid() ? card.heatMapRow : card.row;
    const auto component = hardwareComponent(row);
    card.componentRow = component;
    auto name = card.heatMapTitle;
    if (name.isEmpty()) {
        name = row.data().toString();
    }
    auto context = component.data().toString();
    auto abbreviation = component.data(Model::ComponentAbbreviationRole).toString();
    if (abbreviation.isEmpty()) {
        abbreviation = cardAbbreviation(card.favorite.id);
    }
    if (usesHeatMap(card)) {
        const auto source = heatMapSource(card.favorite.id);
        if (source.kind == HeatMapSourceKind::Sensor) {
            if (!card.heatMapRow.isValid()) {
                abbreviation = cardAbbreviation(source.sensor);
            } else {
                name = row.data().toString();
            }
            if (context.isEmpty() || !card.heatMapRow.isValid()) {
                context = source.sensor.component;
            }
        } else {
            if (card.compact) {
                context.clear();
            }
            switch (source.kind) {
            case HeatMapSourceKind::GpuUtilization: abbreviation = QStringLiteral("GPU"); break;
            case HeatMapSourceKind::StorageBusy: abbreviation = QStringLiteral("DRV"); break;
            default: abbreviation = QStringLiteral("CPU"); break;
            }
            QStringList titles;
            for (const auto& root : card.heatMapComponents) {
                const auto title = root.data().toString();
                if (!title.isEmpty() && !titles.contains(title)) {
                    titles.append(title);
                }
            }
            if (!card.compact && !titles.isEmpty()) {
                context = titles.join(QStringLiteral(" · "));
            } else if (component.data(Model::ComponentAbbreviationRole).toString() != abbreviation) {
                context.clear();
            }
            if (card.heatMapComponents.size() == 1) {
                const auto type = card.heatMapComponents.first().data(Model::ComponentAbbreviationRole).toString();
                if (!type.isEmpty()) {
                    abbreviation = type;
                }
            }
        }
    }
    if (name.isEmpty()) {
        name = card.favorite.name.isEmpty() ? card.favorite.id.channel : card.favorite.name;
    }
    if (context.isEmpty() && !usesHeatMap(card)) {
        context = card.favorite.component.isEmpty() ? card.favorite.id.component : card.favorite.component;
    }
    if (card.name->text() != name) {
        card.name->setText(name);
    }
    if (card.component->text() != context) {
        card.component->setText(context);
    }
    if (card.abbreviation->text() != abbreviation) {
        card.abbreviation->setText(abbreviation);
    }
    refreshIdentityTooltips(card);
    refreshIcon(card);
}


void FavoritesMonitorPage::refreshIdentityTooltips(const Card& card) const
{
    const auto name = card.heatMapTitle.isEmpty() ? card.name->text() : card.heatMapTitle;
    const auto context = card.component->text();
    const auto contextualName = QStringLiteral("%1\n%2").arg(name, context);
    const auto details = usesHeatMap(card) ? card.heatMapRow.data(Qt::ToolTipRole).toString()
                                          : card.row.data(Qt::ToolTipRole).toString();
    const auto fullName = QStringLiteral("<b>%1</b><br>%2").arg(name.toHtmlEscaped(), context.toHtmlEscaped());
    // Model descriptions can be rich text. Keep that content with the full card title.
    auto help = details.isEmpty() ? contextualName.toHtmlEscaped().replace(QLatin1Char('\n'), QStringLiteral("<br>"))
        : fullName + QStringLiteral("<br><br>") + (Qt::mightBeRichText(details) ? details
            : details.toHtmlEscaped().replace(QLatin1Char('\n'), QStringLiteral("<br>")));
    if (const auto scale = m_model.sensorScale(card.row)) {
        const auto preferredUnit = scale->unit == u"B/s" && card.favorite.id.source != u"network-activity"
            ? MemoryVolumeUnit::Megabytes : m_chartUnit;
        help += QStringLiteral("<br><br>") + describeSensorScale(scale, preferredUnit, locale()).toHtmlEscaped();
    }
    help = QStringLiteral("<qt>") + help + QStringLiteral("</qt>");
    for (auto* label : std::array<QWidget*, 4>{card.name, card.component, card.abbreviation, card.frame}) {
        if (label->toolTip() != help) {
            label->setToolTip(help);
        }
    }
}

void FavoritesMonitorPage::refreshValue(Card& card)
{
    refreshRingData(card);
    if (!card.row.isValid()) {
        if (usesCircularIndicator(card)) {
            card.circularPanel->indicator.setData(std::nullopt);
        }
        card.chart->setLatestFresh(false);
        refreshSpeedometer(card, nullptr);
        if (card.warning != SensorWarningLevel::Unknown) {
            card.warning = SensorWarningLevel::Unknown;
            applyCardTheme(card);
        }
        card.value->setReading(QStringLiteral("—"), {});
        setCardStatus(card, tr("Sensor not found"));
        refreshCircularIndicator(card);
        refreshIndicatorBar(card);
        return;
    }

    const QModelIndex row = card.row;
    const auto current = row.siblingAtColumn(SensorTreeModel::Current);
    const auto value = current.data().toString();
    const auto statusRole = current.data(SensorTreeModel::StatusRole);
    auto status = statusRole.isValid() ? static_cast<SensorStatus>(statusRole.toInt())
        : (value.isEmpty() ? SensorStatus::Unavailable : SensorStatus::Fresh);
    card.chart->setLatestFresh(status == SensorStatus::Fresh);
    const auto warningLevel = static_cast<SensorWarningLevel>(current.data(Model::WarningLevelRole).toInt());
    if (card.warning != warningLevel) {
        card.warning = warningLevel;
        applyCardTheme(card);
    }
    auto tooltip = current.data(Qt::ToolTipRole).toString();
    auto shown = value.isEmpty() ? QStringLiteral("—") : value;
    if (card.compact && isSmartWarning(card.favorite.id)
        && (status == SensorStatus::Fresh || status == SensorStatus::Stale)) {
        const auto warning = current.data(Model::TranslationSourceRole).value<LocalizedText>();
        if (warning.context == "StorageSmartSource" && warning.source == "Warning · %1"
            && !warning.argument.isEmpty()) {
            shown = tr("SMART alert");
            if (status == SensorStatus::Stale) {
                shown.prepend(QStringLiteral("[~] "));
            }
            if (tooltip.isEmpty()) {
                tooltip = value;
            } else if (!tooltip.contains(value) && !tooltip.contains(value.toHtmlEscaped())) {
                tooltip.prepend(Qt::mightBeRichText(tooltip) ? value.toHtmlEscaped() + QStringLiteral("<br>")
                                                            : value + QLatin1Char('\n'));
            }
        }
    }
    card.value->setReading(shown, tooltip);
    QString statusText;
    switch (status) {
    case SensorStatus::Fresh: break;
    case SensorStatus::Stale: statusText = tr("Stale"); break;
    case SensorStatus::Error: statusText = tr("Read error"); break;
    case SensorStatus::Unavailable: statusText = tr("Unavailable"); break;
    }
    const bool snapshot = isSnapshot(row, current);
    if (snapshot) {
        statusText = status == SensorStatus::Fresh ? tr("Snapshot")
            : tr("%1 · %2").arg(tr("Snapshot"), statusText);
    }
    QString alert;
    switch (warningLevel) {
    case SensorWarningLevel::Warning: alert = tr("Warning"); break;
    case SensorWarningLevel::Critical: alert = tr("Critical"); break;
    case SensorWarningLevel::HardwareAlarm: alert = tr("Hardware alarm"); break;
    case SensorWarningLevel::SensorFault: alert = tr("Sensor fault"); break;
    case SensorWarningLevel::Unknown:
    case SensorWarningLevel::Normal: break;
    }
    if (!alert.isEmpty()) {
        statusText = status == SensorStatus::Fresh && !snapshot ? alert : tr("%1 · %2").arg(alert, statusText);
    }
    const auto* reading = m_model.currentReading(card.row);
    const auto scale = m_model.sensorScale(card.row);
    QString outside;
    if (scale && reading && reading->isFresh() && reading->unit == scale->unit) {
        if (const auto actual = sensorScaleValue(*reading)) {
            switch (scale->overflow(*actual)) {
            case ScaleOverflow::Above: outside = QStringLiteral("↑ ") + tr("Above scale"); break;
            case ScaleOverflow::Below: outside = QStringLiteral("↓ ") + tr("Below scale"); break;
            case ScaleOverflow::None: break;
            }
        }
    }
    if (!outside.isEmpty()) {
        statusText = statusText.isEmpty() ? outside : tr("%1 · %2").arg(statusText, outside);
    }
    const bool showPackageScale = scale && isRaplPackagePower(card.favorite.id)
        && m_layout.visualizationFor(card.favorite.id) == FavoriteVisualizationMode::IndicatorBar;
    if (showPackageScale) {
        const auto range = tr("Scale %1–%2 %3").arg(locale().toString(static_cast<double>(scale->minimum), 'g', 10),
            locale().toString(static_cast<double>(scale->maximum), 'g', 10), scale->unit);
        statusText = statusText.isEmpty() ? range : tr("%1 · %2").arg(statusText, range);
    }
    refreshIdentityTooltips(card);
    setCardStatus(card, statusText, tooltip,
                  status != SensorStatus::Fresh || snapshot || !alert.isEmpty() || !outside.isEmpty() || showPackageScale);
    refreshCircularIndicator(card);
    refreshIndicatorBar(card);
}

void FavoritesMonitorPage::setCardStatus(Card& card, const QString& text, const QString& tooltip, bool essential)
{
    setLabelText(*card.status, text, tooltip);
    if (essential != card.statusEssential) {
        card.statusEssential = essential;
        card.status->setVisible(essential && (!usesHeatMap(card) || usesFavoriteStatus(card)));
        if (card.indicatorBar && m_layout.visualizationFor(card.favorite.id) == FavoriteVisualizationMode::IndicatorBar) {
            updateVisualizationFit(card, card.frame->size());
        }
    }
}

void FavoritesMonitorPage::refreshStatistics(Card& card)
{
    const auto showFields = [this, &card](bool minimum, bool maximum) {
        if (card.statistics->showFields(minimum, maximum)) {
            if (usesHeatMap(card)) {
                card.statistics->hide();
            }
            if (usesCircularIndicator(card)) {
                refreshCircularIndicator(card);
            }
            updateVisualizationFit(card, card.frame->size());
            scheduleChartRefresh();
        }
    };
    if (!card.row.isValid()) {
        showFields(false, false);
        if (card.circularPanel) {
            card.circularPanel->relayout();
        }
        return;
    }

    const QModelIndex row = card.row;
    const auto metadata = row.data(Model::ReadingStatisticsRole);
    const bool hasSessionStatistics = metadata.isValid()
        ? static_cast<Model::ReadingStatistics>(metadata.toInt()) == Model::ReadingStatistics::Session
        : row.data(Model::StatisticsUnitRole).isValid();
    const auto minimum = row.siblingAtColumn(Model::Minimum);
    const auto maximum = row.siblingAtColumn(Model::Maximum);
    const bool groupSummary = row.data(Model::GroupSummaryIdRole).isValid();
    const bool showMinimum = (hasSessionStatistics || (groupSummary && minimum.data(Model::DiagnosticValueRole).isValid()))
        && !minimum.data(Model::SnapshotColumnEndRole).isValid();
    const bool showMaximum = (hasSessionStatistics || (groupSummary && maximum.data(Model::DiagnosticValueRole).isValid()))
        && !maximum.data(Model::SnapshotColumnEndRole).isValid();
    showFields(showMinimum, showMaximum);
    const auto updateField = [](ReadingLabel& label, const QModelIndex& cell) {
        const auto text = cell.data(Qt::DisplayRole).toString();
        return label.setReading(text.isEmpty() ? QStringLiteral("—") : text, cell.data(Qt::ToolTipRole).toString());
    };
    const bool minimumChanged = showMinimum && updateField(*card.minimum, minimum);
    const bool maximumChanged = showMaximum && updateField(*card.maximum, maximum);
    if ((minimumChanged || maximumChanged) && card.indicatorBar
        && m_layout.visualizationFor(card.favorite.id) == FavoriteVisualizationMode::IndicatorBar
        && card.tileSpan.height() == 1 && card.tileSpan.width() >= 2) {
        updateVisualizationFit(card, card.frame->size());
    }
    if ((minimumChanged || maximumChanged) && card.circularPanel && card.circularPanel->isVisible()) {
        card.circularPanel->relayout();
    }
}

void FavoritesMonitorPage::refreshIcon(Card& card)
{
    QIcon icon;
    if (!card.compact && m_sensorIcons) {
        const bool map = usesHeatMap(card);
        const auto& row = map ? (card.heatMapRow.isValid() ? card.heatMapRow : card.heatMapIconRow) : card.row;
        icon = sensorIconFor(row, palette(), iconExtent, m_iconSet);
        if (map && icon.isNull()) {
            const auto ink = palette().color(QPalette::WindowText);
            icon = statusSvgIcon(QStringLiteral("ui_heat_map.svg"), ink, ink, QSize(iconExtent, iconExtent));
        }
    }
    card.icon->setIcon(std::move(icon));
}

void FavoritesMonitorPage::placeReadingStatistics(Card& card, int tileWidth, bool onRight, bool vertical)
{
    const int row = onRight ? 0 : vertical ? 4 : 1;
    const int column = onRight ? 1 : 0;
    const auto* occupant = card.readings->itemAtPosition(row, column);
    if (!occupant || occupant->widget() != card.statistics) {
        card.readings->removeWidget(card.statistics);
        card.readings->addWidget(card.statistics, row, column, vertical ? Qt::AlignBottom : Qt::AlignVCenter);
    }
    const int width = std::max(0, tileWidth - 2 * cardPadding) * 2 / 5;
    card.statistics->setMinimumWidth(onRight ? width : 0);
    card.statistics->setMaximumWidth(onRight ? width : QWIDGETSIZE_MAX);
}

int FavoritesMonitorPage::tileAccentIndex(const SensorId& id) const
{
    if (!m_colors.enabled) {
        return -1;
    }
    return m_colors.baseAccentIndex(id);
}

QColor FavoritesMonitorPage::tileAccent(const SensorId& id) const
{
    return m_theme ? favoriteAccent(m_theme->favorites, tileAccentIndex(id)) : QColor{};
}

void FavoritesMonitorPage::applyCardTheme(Card& card) const
{
    if (!m_theme) {
        return;
    }
    const auto& theme = m_theme->favorites;
    const bool alert = (!usesHeatMap(card) || usesFavoriteStatus(card)) && card.warning >= SensorWarningLevel::Warning;
    const auto warning = card.warning == SensorWarningLevel::Warning ? theme.warning : theme.critical;
    const auto id = card.favorite.id;
    const auto accent = tileAccent(id);
    const bool colored = accent.isValid();
    const auto& themeAccent = m_theme->visualizationAccent;
    const auto& visualAccent = colored ? accent : themeAccent;
    const auto themeGradient = !colored
        ? QGradientStops{{0, interpolateColor(theme.card, themeAccent, 0.16F)}, {1, themeAccent}}
        : QGradientStops{};
    const auto themeTrack = !colored ? interpolateColor(theme.card, themeAccent, 0.08F) : QColor{};
    const bool manual = colored && m_layout.colorModes.value(id) == FavoriteColorMode::Manual;
    const auto samples = m_layout.manualSamples.value(id);
    const auto sampleFor = [&](FavoriteVisualizationMode component) {
        return static_cast<std::size_t>(samples.value(component, tileAccentIndex(id)));
    };
    const auto solid = [&](FavoriteVisualizationMode component) -> QColor {
        return manual ? UiTheme::manualSolidAccents().at(sampleFor(component)) : QColor{};
    };
    const auto gradient = [&](FavoriteVisualizationMode component) -> QGradientStops {
        return manual ? manualScaleStops(solid(component), theme.card.lightnessF() < 0.5,
                                         static_cast<int>(sampleFor(component)))
                      : themeGradient;
    };
    card.frame->setColors(colored ? interpolateColor(theme.card, accent, 0.08F) : theme.card,
                          colored ? interpolateColor(theme.card, accent, 0.22F) : theme.header,
                          colored ? interpolateColor(theme.border, accent, 0.65F) : theme.border, colored);
    card.icon->setBackground(colored ? interpolateColor(theme.card, accent, 0.16F) : theme.iconBackground);
    card.chart->setTheme(*m_theme, manual ? solid(FavoriteVisualizationMode::Chart) : visualAccent);
    if (card.circularPanel) {
        card.circularPanel->indicator.setTheme(*m_theme, visualAccent,
            solid(FavoriteVisualizationMode::CircularIndicator), themeGradient, themeTrack);
    }
    if (card.speedometer) {
        card.speedometer->setTheme(*m_theme, visualAccent, visualAccent,
                                   gradient(FavoriteVisualizationMode::Speedometer), themeTrack);
    }
    if (card.indicatorBar) {
        card.indicatorBar->setTheme(*m_theme, visualAccent, gradient(FavoriteVisualizationMode::IndicatorBar), themeTrack);
    }
    if (card.heatMap) {
        card.heatMap->setTheme(*m_theme, accent, themeGradient);
    }
    setLabelColor(*card.component, m_theme->mutedText);
    setLabelColor(*card.status, alert ? warning : m_theme->mutedText);
}

void FavoritesMonitorPage::refreshMissingRows()
{
    for (auto& card : m_cards) {
        if (!card.row.isValid()) {
            refreshIdentity(card);
            refreshValue(card);
            refreshStatistics(card);
        }
    }
    scheduleChartRefresh();
}

void FavoritesMonitorPage::refreshChangedRows(const QModelIndex& first, const QModelIndex& last,
                                              const QList<int>& roles)
{
    const bool displayChanged = roles.isEmpty() || roles.contains(Qt::DisplayRole)
        || roles.contains(Qt::EditRole) || roles.contains(SensorTreeModel::TranslationSourceRole);
    const bool identityChanged = first.column() == SensorTreeModel::Sensor
        && (displayChanged || roles.contains(SensorTreeModel::KindRole)
            || roles.contains(SensorTreeModel::SensorIdRole) || roles.contains(Model::MonitorTitleRole)
            || roles.contains(Model::ComponentAbbreviationRole) || roles.contains(Model::GroupSummaryIdRole));
    const bool snapshotChanged = roles.contains(Model::SnapshotColumnEndRole)
        || roles.contains(Model::ReadingStatisticsRole);
    const bool tooltipChanged = roles.contains(Qt::ToolTipRole);
    const bool identityTooltipChanged = first.column() == Model::Sensor
        && (tooltipChanged || roles.contains(Model::UserDescriptionRole) || roles.contains(Model::TooltipTranslationRole));
    const bool valueChanged = snapshotChanged
        || (first.column() <= Model::Current && last.column() >= Model::Current
            && (displayChanged || tooltipChanged || roles.contains(Model::StatusRole)
                || roles.contains(Model::WarningLevelRole)));
    const bool scaleChanged = first.column() == Model::Sensor
        && (roles.isEmpty() || roles.contains(Model::ConfirmedRangeRole) || roles.contains(Model::SensorUnitRole)
            || roles.contains(Model::ManualScaleRole) || roles.contains(Model::HardwareScaleRole)
            || roles.contains(Model::FallbackScaleRole) || roles.contains(Model::PackagePptScaleRole));
    const bool statisticsChanged = snapshotChanged || roles.contains(Model::StatisticsUnitRole)
        || (first.column() <= Model::Maximum && last.column() >= Model::Minimum && (displayChanged || tooltipChanged));
    if (!m_heatMapSnapshots.isEmpty() && first.column() == Model::Sensor
        && (roles.isEmpty() || roles.contains(Model::SensorIdRole) || roles.contains(Model::GroupSummaryIdRole))) {
        // The prior ID is no longer accessible from this row.
        invalidateHeatMaps();
    } else if (!m_heatMapSnapshots.isEmpty() && first.column() == Model::Sensor
        && (scaleChanged || displayChanged || roles.contains(Model::DisplayOrderRole)
            || roles.contains(Model::CpuPackageRole) || roles.contains(Model::CpuSensorLocationRole)
            || roles.contains(Model::NumericHistoryRole)
            || roles.contains(Model::ConfirmedRangeRole) || roles.contains(Model::DecimalPlacesRole))) {
        // Device titles also affect the labels of their descendant sensors.
        heatMapCatalogRowsChanged(first.parent(), first.row(), last.row());
    }
    if (!m_heatMapSnapshots.isEmpty() && (valueChanged || statisticsChanged)) {
        for (int i = first.row(); i <= last.row(); ++i) {
            const auto row = m_model.index(i, Model::Sensor, first.parent());
            const auto id = row.data(row.data(Model::GroupSummaryIdRole).isValid() ? Model::GroupSummaryIdRole
                                                                                 : Model::SensorIdRole).value<SensorId>();
            const HeatMapSource source{HeatMapSourceKind::Sensor, id};
            if (auto snapshot = m_heatMapSnapshots.find(source); snapshot != m_heatMapSnapshots.end()) {
                snapshot->dirty = true;
                scheduleHeatMapRefresh();
            }
            for (auto it = m_heatMapSnapshots.begin(); it != m_heatMapSnapshots.end(); ++it) {
                if (it.key().kind == HeatMapSourceKind::CpuGroup && it->members.contains(id)) {
                    it->dirty = true;
                    scheduleHeatMapRefresh();
                }
            }
        }
    }
    if (snapshotChanged || identityChanged || roles.contains(Model::NumericHistoryRole)) {
        scheduleChartRefresh();
    }
    if (!identityChanged && !identityTooltipChanged && !valueChanged && !statisticsChanged && !scaleChanged) {
        return;
    }

    for (auto& card : m_cards) {
        const bool rowChanged = includesRow(first, last, card.row);
        if (identityChanged && (rowChanged || includesRow(first, last, card.componentRow)
            || includesRow(first, last, card.heatMapRow)
            || std::ranges::any_of(card.heatMapComponents, [&](const auto& component) {
                return includesRow(first, last, component);
            }))) {
            if (rowChanged && card.row.data(Model::SensorIdRole).value<SensorId>() != card.favorite.id
                && card.row.data(Model::GroupSummaryIdRole).value<SensorId>() != card.favorite.id) {
                card.row = QPersistentModelIndex{};
                refreshValue(card);
                refreshStatistics(card);
            }
            refreshIdentity(card);
        } else if (identityTooltipChanged && rowChanged) {
            refreshIdentityTooltips(card);
        }
        if ((valueChanged || scaleChanged || statisticsChanged) && rowChanged) {
            refreshValue(card);
            refreshSpeedometer(card, m_model.currentReading(card.row));
            if (m_layout.chartSensorRanges.contains(card.favorite.id)) {
                scheduleChartRefresh();
            }
        }
        if (statisticsChanged && rowChanged) {
            refreshStatistics(card);
        }
    }
}

FavoriteCardLayoutMetrics FavoritesMonitorPage::cardLayoutMetrics() const
{
    const QFontMetrics regular(font(), this);
    auto boldFont = font();
    boldFont.setBold(true);
    const QFontMetrics bold(boldFont, this);
    const int line = regular.height();
    const int statisticsLabel = std::max(regular.horizontalAdvance(tr("Min.")),
                                         regular.horizontalAdvance(tr("Max.")));
    const int statisticsMargins = 2 * (statisticsInset + statisticsPadding);
    // Reserve stable space for signed/grouped numbers and units. Individual readings
    // can wrap or fit their font inside the allocated geometry without moving the grid.
    const int narrowWidth = std::max({
        cardWidthFloor,
        2 * cardPadding + bold.horizontalAdvance(QStringLiteral("-1 234 567 890,123 MiB")),
        statisticsMargins + statisticsLabel + fieldGap + regular.horizontalAdvance(QStringLiteral("-1 234 567,89 MB/s"))
    });
    const int wideWidth = std::max(narrowWidth, statisticsMargins + statisticsGap
        + 2 * (statisticsLabel + fieldGap + regular.horizontalAdvance(QStringLiteral("-123 456,78 MiB"))));
    const int headerHeight = 2 * headerPadding + std::max(iconTile, bold.height() + headerLabelGap + line);
    const int bodyHeight = bodyTop + bodyBottom + 2 * bodyGap + readingHeight(regular, true) + line;
    const int fieldHeight = readingHeight(regular, false);
    const int wideHeight = headerHeight + bodyHeight + statisticsBottom + statisticsTop + statisticsInnerBottom
        + fieldHeight;
    return {{narrowWidth, wideHeight + statisticsGap + fieldHeight}, {wideWidth, wideHeight}, gridSpacing};
}

QSize FavoritesMonitorPage::compactTileMinimum() const
{
    const QFontMetrics regular(font(), this);
    auto boldFont = font();
    boldFont.setBold(true);
    const QFontMetrics bold(boldFont, this);
    const auto width = 2 * cardPadding + std::max(106, bold.horizontalAdvance(QStringLiteral("987 654 321 MHz")));
    const auto height = 2 * compactHeaderPadding + bold.height() + bodyTop + bodyBottom + 2 * bodyGap
        + readingHeight(regular, true) + regular.height();
    return {width, height};
}

QSize FavoritesMonitorPage::preferredTileSize(const SensorId& id) const
{
    return m_layout.tileSizes.value(id, QSize(1, 1));
}

FavoriteLayoutSettings FavoritesMonitorPage::manualTileLayout(const QList<QRect>& positions) const
{
    auto layout = m_layout;
    if (layout.tileAutoLayout) {
        layout.tileAutoLayout = false;
        for (qsizetype i = 0; i < positions.size(); ++i) {
            const auto& id = m_order.at(i);
            const auto size = positions.at(i).size();
            if (size == QSize(1, 1)) {
                layout.tileSizes.remove(id);
            } else {
                layout.tileSizes.insert(id, size);
            }
        }
    }
    return layout;
}

void FavoritesMonitorPage::applyCardGeometry(Card& card, const QRect& geometry,
                                             const FavoriteCardLayoutMetrics& metrics, QSize tileSpan)
{
    const bool previewChanged = card.circularPanel && card.tileSpan != tileSpan;
    card.tileSpan = tileSpan;
    const bool tiles = !tileSpan.isEmpty();
    const bool singleTile = tileSpan == QSize(1, 1);
    const bool vertical = tileSpan.width() == 1 && tileSpan.height() >= 2;
    const bool horizontal = tileSpan.height() == 1 && tileSpan.width() >= 2;
    const bool compact = tiles && (tileSpan.width() == 1 || tileSpan.height() == 1);
    if (compact != card.compact) {
        card.compact = compact;
        const auto padding = compact ? compactHeaderPadding : headerPadding;
        card.header->setMinimumHeight(compact ? 0 : iconTile + 2 * headerPadding);
        card.headerLayout->setContentsMargins(cardPadding, padding, cardPadding, padding);
        card.headerLayout->setSpacing(compact ? 6 : 9);
        auto abbreviationFont = card.header->font();
        abbreviationFont.setBold(true);
        if (!compact) {
            abbreviationFont.setPixelSize(iconTile - 8);
        }
        card.abbreviation->setFont(abbreviationFont);
        card.name->setFont(card.header->font());
        emphasize(*card.name, compact ? 0.86 : 1.0);
        card.component->setVisible(!compact);
        refreshIdentity(card);
        if (isSmartWarning(card.favorite.id)) {
            refreshValue(card);
        }
    }
    if (card.statistics->parentWidget() != card.circularPanel) {
        card.statistics->setCompact(singleTile);
    }
    if (previewChanged) {
        refreshValue(card);
    }
    card.value->setStacked(vertical);
    card.minimum->setStacked(vertical);
    card.maximum->setStacked(vertical);
    const bool statisticsBelowBar = card.statistics->parentWidget() == card.body->parentWidget();
    card.value->setCentered(horizontal || statisticsBelowBar);
    card.minimum->setCentered(horizontal || statisticsBelowBar);
    card.maximum->setCentered(horizontal || statisticsBelowBar);
    card.readings->setHorizontalSpacing(vertical ? 0 : statisticsGap);
    const bool statisticsOnRight = tiles ? tileSpan.width() >= 2
                                        : geometry.width() >= metrics.wideMinimum.width();
    if (card.statistics->parentWidget() == card.value->parentWidget()) {
        placeReadingStatistics(card, geometry.width(), statisticsOnRight, vertical);
    }
    card.resetSize->setEnabled(tiles && (m_layout.tileAutoLayout ? tileSpan : preferredTileSize(card.favorite.id))
        != QSize(1, 1));
    updateVisualizationFit(card, geometry.size());
    card.frame->layout()->activate();
    card.frame->setGeometry(geometry);
    if (card.circularPanel && !card.circularPanel->isHidden()) {
        card.circularPanel->relayout();
    }
    updateResizeHandle(card);
    card.frame->show();
}

void FavoritesMonitorPage::updateVisualizationFit(Card& card, QSize size)
{
    const auto mode = m_layout.visualizationFor(card.favorite.id);
    if (card.indicatorBar && mode != FavoriteVisualizationMode::IndicatorBar) {
        card.indicatorBar->hide();
    }
    if (usesHeatMap(card)) {
        card.statistics->hide();
        refreshCircularIndicator(card);
        card.body->setStretch(0, 0);
        card.readings->setRowStretch(3, 0);
        card.chartFits = false;
        card.frame->setProperty("favoriteChartFits", false);
        return;
    }
    const int headerHeight = std::max(card.header->sizeHint().height(), card.header->minimumHeight());
    const bool showBar = mode == FavoriteVisualizationMode::IndicatorBar && card.indicatorBar
        && placeIndicatorBar(card, size, headerHeight);
    const bool inlineBar = showBar && card.readings->indexOf(card.indicatorBar) >= 0;
    // Reserve space for an exceptional status even when the tile is currently healthy.
    const int statusReserve = card.status->isHidden() ? card.status->sizeHint().height() + bodyGap : 0;
    const int contentHeight = card.readings->sizeHint().height() + statusReserve + bodyTop + bodyBottom + bodyGap;
    const auto fits = [&](QSize minimum) {
        return size.width() >= minimum.width() + 2 * cardPadding
            && size.height() >= headerHeight + contentHeight + minimum.height();
    };
    const bool showSpeedometer = mode == FavoriteVisualizationMode::Speedometer
        && card.speedometer && card.speedometer->hasScale() && fits(card.speedometer->minimumSizeHint());
    const bool vertical = card.tileSpan.width() == 1 && card.tileSpan.height() >= 2;
    const bool showRing = card.circularPanel && !card.circularPanel->isHidden();
    const int readingsStretch = vertical && !showSpeedometer && !showRing && !showBar ? 1 : 0;
    card.body->setStretch(0, inlineBar ? 1 : readingsStretch);
    card.readings->setRowStretch(0, inlineBar ? 1 : 0);
    card.readings->setRowStretch(3, readingsStretch);
    if (card.speedometer) {
        card.speedometer->setVisible(showSpeedometer);
    }
    card.chartFits = mode == FavoriteVisualizationMode::Chart
        && !card.compact && fits(FavoriteChart::minimumSizeForFont(card.chart->font()));
    card.frame->setProperty("favoriteChartFits", card.chartFits);
    if (!card.chartFits) {
        hideChart(card);
    }
}

bool FavoritesMonitorPage::placeIndicatorBar(Card& card, QSize size, int headerHeight)
{
    const int width = size.width() - 2 * cardPadding;
    const int height = size.height() - headerHeight - bodyTop - bodyBottom - bodyGap;
    const bool tall = card.tileSpan.width() == 1 && card.tileSpan.height() >= 2;
    const auto preference = m_layout.indicatorBarOrientations.value(card.favorite.id);
    const bool compactCandidate = tall && card.indicatorBar->hasData()
        && preference != IndicatorBarOrientation::Horizontal;
    setCompactVerticalBar(card, compactCandidate);
    const int statisticsHeight = card.statistics->isHidden() ? 0
        : card.statistics->sizeHint().height() - card.statistics->layout()->contentsMargins().top() + bodyGap;
    const int statusHeight = card.status->isHidden() ? 0 : card.status->sizeHint().height() + bodyGap;
    const int verticalSpace = height - card.value->sizeHint().height() - statusHeight - statisticsHeight
        - (compactCandidate ? 2 * (verticalBarGap - bodyGap) : 0);
    auto orientation = preference == IndicatorBarOrientation::Vertical ? Qt::Vertical : Qt::Horizontal;
    if (preference == IndicatorBarOrientation::Auto && verticalSpace > width) {
        orientation = Qt::Vertical;
    }
    const auto minimum = FavoriteIndicatorBar::minimumExtent(orientation);
    const bool vertical = orientation == Qt::Vertical;
    const int verticalTrackWidth = tall ? qRound(size.width() * 0.35) : size.width() / 2;
    if (vertical) {
        placeInlineIndicatorBar(card, false, size.width());
    }
    const int bottomInset = card.tileSpan.width() >= 2 && !card.statistics->isHidden()
        ? wideVerticalBarBottomGap - bodyGap : 0;
    const bool below = vertical && card.indicatorBar->hasData() && verticalSpace - bottomInset >= minimum.height()
        && width >= verticalTrackWidth && verticalTrackWidth >= minimum.width();
    placeIndicatorBarStatistics(card, below, size.width());
    const bool wide = card.tileSpan.height() == 1 && card.tileSpan.width() >= 2;
    const int compactHeaderHeight = 2 * compactHeaderPadding
        + std::max(card.abbreviation->sizeHint().height(), card.name->sizeHint().height());
    const int trackHeight = qRound((size.height() - compactHeaderHeight) * 0.30);
    const bool inlineBar = wide && !vertical && card.indicatorBar->hasData() && trackHeight >= minimum.height()
        && height - statusHeight >= std::max({trackHeight, statisticsHeight, card.value->sizeHint().height()})
        && width - 2 * inlineBarGap - width * 3 / 10 - width / 4 >= minimum.width();
    placeInlineIndicatorBar(card, inlineBar, size.width());
    if (inlineBar) {
        card.indicatorBar->setFixedHeight(trackHeight);
    }
    const int barSpace = height - card.readings->sizeHint().height();
    const bool visible = below || inlineBar || (!wide && !vertical && card.indicatorBar->hasData()
        && width >= minimum.width() && barSpace >= minimum.height());
    const double largeTrackFraction = card.tileSpan.isEmpty() ? 0.25 : 0.35;
    const int largeTrackHeight = std::min(barSpace, qRound((size.height() - headerHeight) * largeTrackFraction));
    card.indicatorBar->setHorizontalTrackHeight(inlineBar ? trackHeight
        : !card.compact && visible && !vertical ? largeTrackHeight : 0);
    card.indicatorBar->setVerticalTrackWidth(verticalTrackWidth);
    card.indicatorBar->setOrientation(orientation);
    card.indicatorBar->setVisible(visible);
    return visible;
}

void FavoritesMonitorPage::placeInlineIndicatorBar(Card& card, bool inlineBar, int tileWidth)
{
    if (!card.indicatorBar) {
        return;
    }
    const bool wasInline = card.readings->indexOf(card.indicatorBar) >= 0;
    if (wasInline != inlineBar) {
        if (inlineBar) {
            card.body->removeWidget(card.indicatorBar);
            card.readings->addWidget(card.indicatorBar, 0, 1);
        } else {
            card.readings->removeWidget(card.indicatorBar);
            card.body->insertWidget(1, card.indicatorBar, 1);
            card.indicatorBar->setMinimumHeight(0);
            card.indicatorBar->setMaximumHeight(QWIDGETSIZE_MAX);
        }
        card.readings->setColumnStretch(0, inlineBar ? 0 : 1);
        card.readings->setColumnStretch(1, inlineBar ? 1 : 0);
        card.readings->addWidget(card.status, 2, 0, 1, inlineBar ? 3 : 2);
        card.body->setContentsMargins(cardPadding, bodyTop, cardPadding, inlineBar ? bodyTop : bodyBottom);
    }
    const int horizontalSpacing = inlineBar ? inlineBarGap
        : card.tileSpan.width() == 1 && card.tileSpan.height() >= 2 ? 0 : statisticsGap;
    if (card.readings->horizontalSpacing() != horizontalSpacing) {
        card.readings->setHorizontalSpacing(horizontalSpacing);
    }
    if (inlineBar) {
        const int width = tileWidth - 2 * cardPadding;
        const int valueWidth = std::min(width * 3 / 10, card.value->preferredReadingWidth(tileWidth));
        if (card.readings->columnMinimumWidth(0) != valueWidth) {
            card.readings->setColumnMinimumWidth(0, valueWidth);
        }
        card.value->setCentered(false);
        card.statistics->setFixedWidth(std::min(width / 4, card.statistics->ringSize(false).width()));
        card.minimum->setCentered(false);
        card.maximum->setCentered(false);
        const auto* statistics = card.readings->itemAtPosition(0, 2);
        if (!statistics || statistics->widget() != card.statistics) {
            card.readings->removeWidget(card.statistics);
            card.readings->addWidget(card.statistics, 0, 2, Qt::AlignVCenter);
        }
    } else if (wasInline) {
        card.readings->setColumnMinimumWidth(0, 0);
        const bool wide = card.tileSpan.height() == 1 && card.tileSpan.width() >= 2;
        card.value->setCentered(wide);
        card.minimum->setCentered(wide);
        card.maximum->setCentered(wide);
        if (card.statistics->parentWidget() == card.value->parentWidget()) {
            const bool tall = card.tileSpan.width() == 1 && card.tileSpan.height() >= 2;
            const bool onRight = card.tileSpan.isEmpty() ? tileWidth >= cardLayoutMetrics().wideMinimum.width()
                                                        : card.tileSpan.width() >= 2;
            placeReadingStatistics(card, tileWidth, onRight, tall);
        }
    }
}

void FavoritesMonitorPage::placeIndicatorBarStatistics(Card& card, bool below, int tileWidth)
{
    const bool tall = card.tileSpan.width() == 1 && card.tileSpan.height() >= 2;
    setCompactVerticalBar(card, below && tall);
    const int topInset = below && card.tileSpan.width() >= 2 ? wideVerticalBarBottomGap - bodyGap : 0;
    auto* fields = card.statistics->layout();
    if (fields->contentsMargins().top() != topInset) {
        fields->setContentsMargins(0, topInset, 0, 0);
    }
    auto* contents = card.body->parentWidget();
    const bool wasBelow = card.statistics->parentWidget() == contents;
    if (wasBelow == below || card.statistics->parentWidget() == card.circularPanel) {
        return;
    }
    const bool wide = card.tileSpan.height() == 1 && card.tileSpan.width() >= 2;
    if (below) {
        card.readings->removeWidget(card.statistics);
        card.statistics->setMinimumWidth(0);
        card.statistics->setMaximumWidth(QWIDGETSIZE_MAX);
        card.body->insertWidget(card.body->indexOf(card.indicatorBar) + 1, card.statistics);
    } else {
        card.body->removeWidget(card.statistics);
        card.statistics->setParent(card.value->parentWidget());
        const bool onRight = card.tileSpan.isEmpty() ? tileWidth >= cardLayoutMetrics().wideMinimum.width()
                                                    : card.tileSpan.width() >= 2;
        placeReadingStatistics(card, tileWidth, onRight, tall);
    }
    card.minimum->setCentered(below || wide);
    card.maximum->setCentered(below || wide);
    card.value->setCentered(below || wide);
    card.statistics->setCompact(card.tileSpan == QSize(1, 1));
}

void FavoritesMonitorPage::setCompactVerticalBar(Card& card, bool enabled)
{
    card.value->setCompactStack(enabled);
    card.minimum->setCompactStack(enabled);
    card.maximum->setCompactStack(enabled);
    const int spacing = enabled ? verticalBarGap : bodyGap;
    if (card.body->spacing() != spacing) {
        card.body->setSpacing(spacing);
    }
    auto* statistics = card.statistics->layout();
    const int statisticsSpacing = enabled ? verticalBarStatisticsGap : 0;
    if (!usesCircularIndicator(card) && statistics->spacing() != statisticsSpacing) {
        statistics->setSpacing(statisticsSpacing);
    }
}

bool FavoritesMonitorPage::chartsActive() const
{
    const auto* surface = window()->windowHandle();
    return m_chartHistory && isVisible() && !window()->isMinimized()
        && (!surface || surface->isExposed()) && m_cardContainer->isVisible()
        && std::ranges::any_of(m_cards, &Card::chartFits);
}

void FavoritesMonitorPage::hideChart(Card& card)
{
    if (!card.chart->isHidden()) {
        card.chart->hide();
        card.chart->clear();
        card.chartRevision = 0;
    }
}

void FavoritesMonitorPage::suspendCharts(bool releaseBuffers)
{
    m_chartTimer.stop();
    m_chartResizeTimer.stop();
    m_chartFrameRequested = false;
    for (auto& card : m_cards) {
        hideChart(card);
        if (releaseBuffers) {
            card.chart->releaseBuffers();
        }
    }
}

void FavoritesMonitorPage::scheduleChartRefresh()
{
    if (!chartsActive()) {
        suspendCharts();
        return;
    }
    if (std::exchange(m_chartRefreshPending, true)) {
        return;
    }
    QMetaObject::invokeMethod(this, [this] {
        m_chartRefreshPending = false;
        refreshCharts();
    }, Qt::QueuedConnection);
}

void FavoritesMonitorPage::refreshCharts(bool force, bool animationFrame)
{
    if (!chartsActive()) {
        suspendCharts();
        return;
    }
    const auto now = FavoriteSampleHistory::Clock::now();
    bool animate = false;
    std::optional<FavoriteSampleHistory::Clock::time_point> nextAdvance;
    for (auto& card : m_cards) {
        if (!card.chartFits) {
            continue;
        }
        const auto revision = m_chartHistory->revision(card.favorite.id);
        if (!m_model.numericHistorySupport(card.row).value_or(revision != 0)) {
            hideChart(card);
            continue;
        }
        const bool opening = card.chart->isHidden();
        const bool changed = revision != card.chartRevision;
        const bool rangeChanged = card.chart->setSensorRange(m_layout.chartSensorRanges.contains(card.favorite.id)
            ? m_model.sensorScale(card.row) : std::nullopt);
        if (changed) {
            card.chart->setRecords(m_chartHistory->recordsForChart(
                card.favorite.id, now, std::chrono::minutes(chartHistoryMinutes(card.favorite.id))));
            card.chartRevision = revision;
        }
        if (opening) {
            card.chart->show();
        }
        const bool smooth = smoothAnimation(card.favorite.id);
        auto deadline = card.chart->windowEnd().value_or(now - chartWindowInterval) + chartWindowInterval;
        if (force || opening || changed || rangeChanged || (!smooth && now >= deadline) || card.chartUnit != m_chartUnit) {
            card.chart->refresh(now, m_chartUnit);
            card.chartUnit = m_chartUnit;
            deadline = now + chartWindowInterval;
        }
        if (smooth) {
            animate |= !animationFrame || card.chart->advanceFrame(now);
        } else if (!nextAdvance || deadline < *nextAdvance) {
            nextAdvance = deadline;
        }
    }
    const bool startedAnimating = animate && !m_hasAnimatedCharts;
    m_hasAnimatedCharts = animate;
    if (animate) {
        if ((startedAnimating || !m_chartTimer.isActive()) && !m_chartFrameRequested) {
            m_chartTimer.start(chartFrameInterval);
        }
    } else if (nextAdvance) {
        // New readings already move their charts. Only idle charts need the timer.
        const auto delay = std::chrono::ceil<std::chrono::milliseconds>(*nextAdvance - FavoriteSampleHistory::Clock::now());
        m_chartTimer.start(std::max(std::chrono::milliseconds(1), delay));
    } else {
        m_chartTimer.stop();
    }
}

void FavoritesMonitorPage::advanceChartFrame()
{
    refreshCharts(false, true);
}

void FavoritesMonitorPage::applyTilePositions(const QList<QRect>& positions)
{
    const auto metrics = cardLayoutMetrics();
    for (qsizetype i = 0; i < positions.size(); ++i) {
        applyCardGeometry(m_cards[m_order.at(i)], m_tileGrid.pixels(positions.at(i)), metrics,
                          positions.at(i).size());
    }
    scheduleChartRefresh();
}

void FavoritesMonitorPage::updateResizeHandle(Card& card)
{
    const bool selected = m_layout.mode == FavoriteLayoutMode::Tiles && card.favorite.id == m_selectedTile;
    card.frame->setSelected(selected);
    card.resizeHandle->setVisible(selected);
}

void FavoritesMonitorPage::selectTile(const SensorId& id)
{
    if (m_selectedTile == id || m_drag) {
        return;
    }
    const auto previous = m_cards.find(std::exchange(m_selectedTile, id));
    if (previous != m_cards.end()) {
        updateResizeHandle(*previous);
    }
    const auto current = m_cards.find(id);
    if (current != m_cards.end()) {
        updateResizeHandle(*current);
    }
}

void FavoritesMonitorPage::updateTileResize(const QPointF& globalPosition)
{
    auto& drag = *m_drag;
    const auto origin = m_tilePositions.at(drag.index).size();
    const auto delta = globalPosition - drag.start;
    const auto step = [this](int original, qreal movement, int extent, int cells) {
        const auto cell = (extent + static_cast<qreal>(m_tileGrid.spacing)) / cells;
        return std::clamp(qRound(original + movement / cell), 1, cells);
    };
    const QSize requested(step(origin.width(), delta.x() * drag.growthDirection.x(),
                               m_tileGrid.available.width(), m_tileGrid.cells.width()),
                          step(origin.height(), delta.y() * drag.growthDirection.y(),
                               m_tileGrid.available.height(), m_tileGrid.cells.height()));
    if (requested == drag.lastRequested) {
        return;
    }
    drag.lastRequested = requested;
    if (requested == origin) {
        drag.preview = m_tilePositions;
        applyTilePositions(drag.preview);
        return;
    }
    QList<QSize> preferred;
    preferred.reserve(m_order.size());
    for (qsizetype i = 0; i < m_order.size(); ++i) {
        preferred.append(m_layout.tileAutoLayout ? m_tilePositions.at(i).size() : preferredTileSize(m_order.at(i)));
    }
    const auto positions = layoutFavoriteTiles(m_tileGrid.cells, preferred, m_tilePositions,
                                                FavoriteTileResize{static_cast<int>(drag.index), requested});
    if (positions) {
        drag.preview = *positions;
        applyTilePositions(drag.preview);
    }
}

void FavoritesMonitorPage::finishTileResize()
{
    const auto drag = std::exchange(m_drag, std::nullopt);
    const auto id = m_order.at(drag->index);
    const auto requested = drag->preview.at(drag->index).size();
    if (requested != m_tilePositions.at(drag->index).size()) {
        auto layout = manualTileLayout(drag->preview);
        if (requested == QSize(1, 1)) {
            layout.tileSizes.remove(id);
        } else {
            layout.tileSizes.insert(id, requested);
        }
        m_applyingTilePositions = true;
        Q_EMIT favoriteTileLayoutRequested(layout);
        m_applyingTilePositions = false;
        if (m_layout == layout) {
            m_tilePositions = drag->preview;
        }
    }
    applyTilePositions(m_tilePositions);
}

void FavoritesMonitorPage::cancelTileResize()
{
    if (m_drag) {
        m_drag.reset();
        applyTilePositions(m_tilePositions);
    }
}

void FavoritesMonitorPage::scheduleRelayout()
{
    if (std::exchange(m_layoutPending, true)) {
        return;
    }
    QMetaObject::invokeMethod(this, [this] {
        m_layoutPending = false;
        relayoutCards();
    }, Qt::QueuedConnection);
}

void FavoritesMonitorPage::relayoutCards()
{
    cancelTileResize();
    if (m_order.isEmpty()) {
        m_body->setCurrentWidget(m_empty);
        return;
    }
    const auto available = m_body->contentsRect().size();
    if (m_layout.mode == FavoriteLayoutMode::Tiles) {
        m_tileGrid = favoriteTileGrid(available, compactTileMinimum(), gridSpacing);
        std::optional<QList<QRect>> tiles;
        if (m_layout.tileAutoLayout) {
            tiles = layoutAutomaticFavoriteTiles(static_cast<int>(m_order.size()), m_tileGrid.cells);
        } else {
            QList<QSize> preferred;
            preferred.reserve(m_order.size());
            for (const auto& id : m_order) {
                preferred.append(preferredTileSize(id));
            }
            tiles = layoutFavoriteTiles(m_tileGrid.cells, preferred, m_tilePositions);
        }
        if (!tiles) {
            m_body->setCurrentWidget(m_insufficientSpace);
            return;
        }
        m_tilePositions = *tiles;
        applyTilePositions(m_tilePositions);
        m_body->setCurrentWidget(m_cardContainer);
        scheduleHeatMapRefresh();
        return;
    }
    const auto metrics = cardLayoutMetrics();
    const auto positions = layoutFavoriteCards(static_cast<int>(m_order.size()), available, metrics);
    if (!positions) {
        m_body->setCurrentWidget(m_insufficientSpace);
        return;
    }
    for (qsizetype i = 0; i < positions->size(); ++i) {
        applyCardGeometry(m_cards[m_order.at(i)], positions->at(i), metrics);
    }
    m_body->setCurrentWidget(m_cardContainer);
    scheduleChartRefresh();
    scheduleHeatMapRefresh();
}

void FavoritesMonitorPage::retranslateUi()
{
    m_emptyHeading->setText(tr("No sensors selected"));
    m_emptyText->setText(tr("Select the sensors you want to monitor here."));
    m_choose->setText(tr("Choose sensors…"));
    m_spaceHeading->setText(tr("Not enough room for all cards"));
    m_spaceText->setText(tr("Enlarge the window if your screen allows it, or select fewer sensors."));
    m_editFavorites->setText(tr("Edit monitored sensors…"));
    const auto resizeHelp = tr("Drag to resize. At an edge, drag inward to grow, or start with Shift to shrink. Escape cancels. Ctrl+0 resets.");
    for (auto& card : m_cards) {
        card.resizeHandle->setToolTip(resizeHelp);
        card.resizeHandle->setAccessibleName(resizeHelp);
        card.resetSize->setText(tr("Reset tile size"));
        card.minimum->setPrefix(tr("Min."));
        card.maximum->setPrefix(tr("Max."));
        card.heatMapTextDirty = true;
        if (card.indicatorBar) {
            card.indicatorBar->setAccessibleName(tr("Indicator bar"));
        }
        refreshIdentity(card);
        refreshValue(card);
        refreshStatistics(card);
    }
    invalidateHeatMaps();
    scheduleRelayout();
}
}
