#include "ui/SensorOverlayScrollBar.h"

#include "ui/LoadPalette.h"
#include "ui/UiTheme.h"

#include <QAbstractScrollArea>
#include <QCoreApplication>
#include <QMouseEvent>
#include <QPainter>
#include <QScrollBar>
#include <QStyle>
#include <algorithm>

namespace lhm {
namespace {
class OverlayHostScrollBar final : public QScrollBar {
public:
    explicit OverlayHostScrollBar(QWidget* parent) : QScrollBar(Qt::Vertical, parent) {}
    QSize sizeHint() const override
    {
        auto size = QScrollBar::sizeHint();
        size.setWidth(SensorOverlayScrollBar::zoneWidth);
        return size;
    }

protected:
    void paintEvent(QPaintEvent*) override {}
};

class VerticalScrollStyler final : public QObject {
public:
    explicit VerticalScrollStyler(QObject* parent) : QObject(parent) {}

protected:
    bool eventFilter(QObject* object, QEvent* event) override
    {
        if (event->type() != QEvent::Show)
            return false;
        auto* view = qobject_cast<QAbstractScrollArea*>(object);
        if (!view || view->verticalScrollBarPolicy() == Qt::ScrollBarAlwaysOff
            || dynamic_cast<OverlayHostScrollBar*>(view->verticalScrollBar())
            || view->findChild<QWidget*>(QStringLiteral("sensorOverlayScrollBar"), Qt::FindDirectChildrenOnly))
            return false;
        auto* host = new OverlayHostScrollBar(view);
        view->setVerticalScrollBar(host);
        new SensorOverlayScrollBar(*view, host);
        return false;
    }
};
}

void SensorOverlayScrollBar::installForApplication()
{
    auto* app = QCoreApplication::instance();
    if (!app->property("lhmVerticalScrollStyler").toBool()) {
        app->installEventFilter(new VerticalScrollStyler(app));
        app->setProperty("lhmVerticalScrollStyler", true);
    }
}

SensorOverlayScrollBar::SensorOverlayScrollBar(QAbstractScrollArea& view, QScrollBar* host)
    : QWidget(host ? static_cast<QWidget*>(host) : static_cast<QWidget*>(&view)),
      m_view(view), m_scroll(*view.verticalScrollBar())
{
    setObjectName(QStringLiteral("sensorOverlayScrollBar"));
    if (!host)
        setTheme(UiTheme::resolve(InterfaceTheme::System));
    setFocusPolicy(Qt::NoFocus);
    hide();
    m_expansion.setDuration(140);
    m_expansion.setEasingCurve(QEasingCurve::OutCubic);
    m_expansion.setStartValue(0.0);
    m_expansion.setEndValue(0.0);
    connect(&m_expansion, &QVariantAnimation::valueChanged, this, qOverload<>(&QWidget::update));
    m_scrollPulse.setSingleShot(true);
    m_scrollPulse.setInterval(560);
    connect(&m_scrollPulse, &QTimer::timeout, this, qOverload<>(&QWidget::update));
    connect(&m_scroll, &QScrollBar::rangeChanged, this, &SensorOverlayScrollBar::updateVisibility);
    connect(&m_scroll, &QScrollBar::valueChanged, this, [this] {
        if (isVisible()) {
            m_scrollPulse.start();
            update();
        }
    });
    if (host) {
        m_enabled = true;
        setGeometry(host->rect());
        host->installEventFilter(this);
        updateVisibility();
    }
}

bool SensorOverlayScrollBar::eventFilter(QObject* object, QEvent* event)
{
    if (object == parentWidget() && event->type() == QEvent::Resize) {
        setGeometry(parentWidget()->rect());
        updateVisibility();
    }
    return QWidget::eventFilter(object, event);
}

void SensorOverlayScrollBar::setTheme(const UiTheme& theme)
{
    m_idle = theme.mutedText;
    m_active = theme.link;
    update();
}

void SensorOverlayScrollBar::placeBeside(const QRect& viewport, bool enabled)
{
    m_enabled = enabled;
    setGeometry(viewport.right() + 1, viewport.top(), zoneWidth, viewport.height());
    updateVisibility();
}

void SensorOverlayScrollBar::updateVisibility()
{
    setVisible(m_enabled && m_scroll.maximum() > m_scroll.minimum() && height() > 4);
    update();
}

QRect SensorOverlayScrollBar::track() const
{
    return rect().adjusted(0, 2, 0, -2);
}

QRect SensorOverlayScrollBar::thumb() const
{
    const auto area = track();
    const auto page = m_scroll.pageStep();
    const auto extent = static_cast<double>(m_scroll.maximum()) - m_scroll.minimum() + page;
    const int length = std::clamp(qRound(area.height() * page / extent), std::min(24, area.height()), area.height());
    const int top = QStyle::sliderPositionFromValue(m_scroll.minimum(), m_scroll.maximum(),
        m_scroll.sliderPosition(), area.height() - length);
    return {area.left(), area.top() + top, area.width(), length};
}

void SensorOverlayScrollBar::updateExpansion()
{
    const qreal target = m_hovered || m_scroll.isSliderDown() ? 1 : 0;
    if (isVisible() && m_expansion.endValue().toReal() != target) {
        const auto current = m_expansion.currentValue();
        m_expansion.stop();
        m_expansion.setStartValue(current);
        m_expansion.setEndValue(target);
        m_expansion.start();
    }
    update();
}

bool SensorOverlayScrollBar::event(QEvent* event)
{
    if (event->type() == QEvent::UngrabMouse) {
        finishDrag();
    }
    return QWidget::event(event);
}

void SensorOverlayScrollBar::enterEvent(QEnterEvent* event)
{
    QWidget::enterEvent(event);
    m_hovered = true;
    updateExpansion();
}

void SensorOverlayScrollBar::leaveEvent(QEvent* event)
{
    QWidget::leaveEvent(event);
    m_hovered = false;
    updateExpansion();
}

void SensorOverlayScrollBar::hideEvent(QHideEvent* event)
{
    QWidget::hideEvent(event);
    m_hovered = false;
    finishDrag();
    m_expansion.stop();
    m_expansion.setStartValue(0.0);
    m_expansion.setEndValue(0.0);
    m_scrollPulse.stop();
}

void SensorOverlayScrollBar::paintEvent(QPaintEvent*)
{
    if (height() <= 4 || m_scroll.maximum() <= m_scroll.minimum()) {
        return;
    }
    const auto handle = thumb();
    const auto expanded = m_expansion.currentValue().toReal();
    const auto width = 3 + 4 * expanded;
    const QRectF shape(handle.right() - width, handle.y(), width, handle.height());
    const auto feedback = m_scrollPulse.isActive() ? std::max(0.65, expanded) : expanded;
    const auto idle = m_idle.isValid() ? m_idle : palette().color(QPalette::PlaceholderText);
    const auto active = m_active.isValid() ? m_active : palette().color(QPalette::Link);
    auto color = interpolateColor(idle, active, static_cast<float>(feedback));
    color.setAlphaF(static_cast<float>(0.48 + 0.46 * feedback));
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Qt::NoPen);
    painter.setBrush(color);
    painter.drawRoundedRect(shape, width / 2, width / 2);
}

void SensorOverlayScrollBar::mousePressEvent(QMouseEvent* event)
{
    if (event->button() != Qt::LeftButton) {
        event->ignore();
        return;
    }
    const auto handle = thumb();
    m_view.setFocus(Qt::MouseFocusReason);
    const int y = qFloor(event->position().y());
    if (handle.contains(event->position().toPoint())) {
        m_grabOffset = y - handle.top();
        m_scroll.setSliderDown(true);
        updateExpansion();
    } else {
        m_scroll.triggerAction(y < handle.top() ? QAbstractSlider::SliderPageStepSub : QAbstractSlider::SliderPageStepAdd);
    }
    event->accept();
}

void SensorOverlayScrollBar::mouseMoveEvent(QMouseEvent* event)
{
    if (m_scroll.isSliderDown()) {
        const auto area = track();
        const int travel = area.height() - thumb().height();
        const int position = std::clamp(qFloor(event->position().y()) - area.top() - m_grabOffset, 0, travel);
        m_scroll.setSliderPosition(QStyle::sliderValueFromPosition(m_scroll.minimum(), m_scroll.maximum(), position, travel));
    }
}

void SensorOverlayScrollBar::mouseReleaseEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton) {
        finishDrag();
    }
}

void SensorOverlayScrollBar::finishDrag()
{
    if (m_scroll.isSliderDown()) {
        m_scroll.setSliderDown(false);
        updateExpansion();
    }
}

void SensorOverlayScrollBar::wheelEvent(QWheelEvent* event)
{
    QCoreApplication::sendEvent(m_view.viewport(), event);
}
}
