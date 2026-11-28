#include "ui/FavoriteIndicatorBar.h"
#include "ui/LoadPalette.h"
#include "ui/UiTheme.h"

#include <QEasingCurve>
#include <QPaintEvent>
#include <QPainter>
#include <QWindow>
#include <algorithm>
#include <cmath>

namespace {
constexpr int segmentGap = 3;
constexpr int minimumLength = 48;
constexpr int minimumThickness = 12;
constexpr int preferredThickness = 20;
constexpr qreal segmentRadius = 2.5;
constexpr int frameInterval = 33;
constexpr int animationDuration = 200;
}

namespace lhm {
FavoriteIndicatorBar::FavoriteIndicatorBar(QWidget* parent)
    : QWidget(parent), m_timer(this)
{
    setTheme(UiTheme::resolve(InterfaceTheme::SoftBlueDark));
    setObjectName(QStringLiteral("favoriteIndicatorBar"));
    setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
    m_timer.setObjectName(QStringLiteral("indicatorBarFrameTimer"));
    m_timer.setInterval(frameInterval);
    connect(&m_timer, &QTimer::timeout, this, &FavoriteIndicatorBar::advanceAnimation);
}

QSize FavoriteIndicatorBar::minimumExtent(Qt::Orientation orientation)
{
    return orientation == Qt::Horizontal ? QSize(minimumLength, minimumThickness)
                                         : QSize(minimumThickness, minimumLength);
}

void FavoriteIndicatorBar::setOrientation(Qt::Orientation orientation)
{
    if (m_orientation != orientation) {
        m_orientation = orientation;
        rebuildSegments();
        update();
    }
}

void FavoriteIndicatorBar::setVerticalTrackWidth(int width)
{
    if (m_verticalTrackWidth != width) {
        m_verticalTrackWidth = width;
        if (m_orientation == Qt::Vertical) {
            const auto previous = m_trackBounds;
            rebuildSegments();
            update(previous.united(m_trackBounds));
        }
    }
}

void FavoriteIndicatorBar::setHorizontalTrackHeight(int height)
{
    if (m_horizontalTrackHeight != height) {
        m_horizontalTrackHeight = height;
        if (m_orientation == Qt::Horizontal) {
            const auto previous = m_trackBounds;
            rebuildSegments();
            update(previous.united(m_trackBounds));
        }
    }
}

void FavoriteIndicatorBar::setTheme(const UiTheme& theme, const QColor& accent, const QGradientStops& gradient,
                                    const QColor& trackColor)
{
    const bool dark = theme.favorites.card.lightnessF() < 0.5;
    const auto track = trackColor.isValid() ? trackColor : indicatorTrackColor(theme.favorites.card, accent, theme.text);
    if (m_dark != dark || m_track != track || m_accent != accent || m_gradient != gradient) {
        m_dark = dark;
        m_track = track;
        m_accent = accent;
        m_gradient = gradient;
        if (m_target) {
            update(m_trackBounds);
        }
    }
}

void FavoriteIndicatorBar::setFill(std::optional<double> fill)
{
    if (m_target == fill) {
        return;
    }
    const bool hadData = m_target.has_value();
    m_target = fill;
    if (hadData && fill && m_smooth && canAnimate()) {
        m_start = m_displayed;
        m_clock.start();
        if (!m_timer.isActive()) {
            m_timer.start();
        }
    } else {
        finishAnimation();
        if (hadData != fill.has_value() && canAnimate()) {
            update(m_trackBounds);
        }
    }
}

void FavoriteIndicatorBar::setSmoothScrolling(bool enabled)
{
    m_smooth = enabled;
    if (!enabled) {
        finishAnimation();
    }
}

void FavoriteIndicatorBar::setWindowSuspended(bool suspended)
{
    if (m_suspended != suspended) {
        m_suspended = suspended;
        finishAnimation();
        if (!suspended && isVisible()) {
            update(m_trackBounds);
        }
    }
}

bool FavoriteIndicatorBar::canAnimate() const
{
    const auto* surface = window()->windowHandle();
    return !m_suspended && isVisible() && !window()->isMinimized() && (!surface || surface->isExposed());
}

void FavoriteIndicatorBar::finishAnimation()
{
    m_timer.stop();
    updateDisplayed(m_target.value_or(0));
}

void FavoriteIndicatorBar::advanceAnimation()
{
    const auto elapsed = m_clock.elapsed();
    if (!canAnimate() || elapsed >= animationDuration) {
        finishAnimation();
        return;
    }
    const auto progress = QEasingCurve(QEasingCurve::OutCubic).valueForProgress(
        static_cast<double>(elapsed) / animationDuration);
    updateDisplayed(std::lerp(m_start, *m_target, progress));
}

void FavoriteIndicatorBar::hideEvent(QHideEvent* event)
{
    finishAnimation();
    QWidget::hideEvent(event);
}

void FavoriteIndicatorBar::resizeEvent(QResizeEvent* event)
{
    rebuildSegments();
    QWidget::resizeEvent(event);
}

void FavoriteIndicatorBar::rebuildSegments()
{
    const bool horizontal = m_orientation == Qt::Horizontal;
    const int length = horizontal ? width() : height();
    const int cross = horizontal ? height() : width();
    if (length < minimumLength || cross < minimumThickness) {
        m_segmentCount = 0;
        m_trackBounds = {};
        return;
    }
    const int verticalWidth = m_verticalTrackWidth > 0 ? m_verticalTrackWidth : std::max(minimumThickness, cross / 2);
    const int horizontalHeight = m_horizontalTrackHeight > 0 ? m_horizontalTrackHeight : preferredThickness;
    const int thickness = std::min(cross, horizontal ? horizontalHeight : verticalWidth);
    const int inset = (cross - thickness) / 2;
    m_trackBounds = horizontal ? QRect(0, inset, length, thickness) : QRect(inset, 0, thickness, length);
    m_segmentCount = std::clamp(length / 13, 3, maximumSegments);
    const qreal segmentLength = static_cast<qreal>(length - (m_segmentCount - 1) * segmentGap) / m_segmentCount;
    for (int i = 0; i < m_segmentCount; ++i) {
        const qreal offset = i * (segmentLength + segmentGap);
        const auto index = static_cast<std::size_t>(i);
        m_segments[index] = horizontal
            ? QRectF(offset, inset, segmentLength, thickness)
            : QRectF(inset, length - offset - segmentLength, thickness, segmentLength);
        auto& path = m_roundedSegments[index];
        path.clear();
        path.addRoundedRect(m_segments[index], segmentRadius, segmentRadius);
    }
}

void FavoriteIndicatorBar::updateDisplayed(double fill)
{
    if (m_displayed == fill) {
        return;
    }
    if (canAnimate()) {
        updateSegments(fill);
    }
    m_displayed = fill;
}

void FavoriteIndicatorBar::updateSegments(double fill)
{
    const int last = std::clamp(static_cast<int>(std::ceil(std::max(fill, m_displayed) * m_segmentCount)),
                                0, m_segmentCount) - 1;
    if (last >= 0) {
        update(m_segments.front().united(m_segments[static_cast<std::size_t>(last)]).toAlignedRect());
    }
}

void FavoriteIndicatorBar::paintEvent(QPaintEvent* event)
{
    if (!m_target || m_segmentCount == 0 || !event->rect().intersects(m_trackBounds)) {
        return;
    }
    const bool horizontal = m_orientation == Qt::Horizontal;
    const qreal filledSegments = m_displayed * m_segmentCount;
    const int whole = static_cast<int>(filledSegments);
    const QRectF bounds(m_trackBounds);
    QLinearGradient fillGradient(horizontal ? bounds.topLeft() : bounds.bottomLeft(),
                                 horizontal ? bounds.topRight() : bounds.topLeft());
    if (!m_gradient.isEmpty()) {
        fillGradient.setStops(m_gradient);
    } else if (m_accent.isValid()) {
        for (int i = 0; i <= 4; ++i) {
            const auto stop = i / 4.0;
            fillGradient.setColorAt(stop, accentScaleColor(stop, m_accent, m_dark));
        }
    } else {
        for (int i = 0; i < 4; ++i) {
            fillGradient.setColorAt(i / 3.0, loadColor((i + 1) / 4.0, m_dark));
        }
    }
    const QBrush fillBrush(fillGradient);
    QPainter painter(this);
    const auto dirty = QRectF(event->rect());
    int first = 0;
    int end = m_segmentCount;
    if (!dirty.contains(QRectF(m_trackBounds))) {
        while (first < end && !dirty.intersects(m_segments[static_cast<std::size_t>(first)])) {
            ++first;
        }
        while (end > first && !dirty.intersects(m_segments[static_cast<std::size_t>(end - 1)])) {
            --end;
        }
    }
    const auto split = std::clamp(whole, first, end);
    const qreal partial = filledSegments - whole;
    painter.setRenderHint(QPainter::Antialiasing);
    for (int i = first; i < end; ++i) {
        const auto index = static_cast<std::size_t>(i);
        const auto& path = m_roundedSegments[index];
        if (i == whole && partial > 0.0) {
            const auto& segment = m_segments[index];
            auto filled = segment;
            auto empty = segment;
            if (horizontal) {
                filled.setWidth(segment.width() * partial);
                empty.setLeft(filled.right());
            } else {
                filled.setTop(segment.bottom() - segment.height() * partial);
                empty.setBottom(filled.top());
            }
            painter.save();
            painter.setClipRect(empty);
            painter.fillPath(path, m_track);
            painter.setClipRect(filled);
            painter.fillPath(path, fillBrush);
            painter.restore();
        } else {
            painter.fillPath(path, i < split ? fillBrush : QBrush(m_track));
        }
    }
}
}
