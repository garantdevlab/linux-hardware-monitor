#include "ui/FavoriteSpeedometer.h"
#include "ui/LoadPalette.h"
#include "models/SensorTreeModel.h"
#include "ui/UiTheme.h"

#include <QConicalGradient>
#include <QEasingCurve>
#include <QEvent>
#include <QFontMetricsF>
#include <QLocale>
#include <QPainter>
#include <QPainterPath>
#include <QWindow>
#include <algorithm>
#include <cmath>
#include <numbers>

namespace {
constexpr int minorIntervals = 5;
constexpr qreal labelGap = 5;
constexpr qreal labelEdgePadding = 2;
constexpr qreal bottomInset = 18;
constexpr int animationDurationMs = 360;
constexpr int frameIntervalMs = 33;

struct ScaleMargins {
    qreal side;
    qreal top;
};

ScaleMargins scaleMargins(const QFontMetricsF& metrics, const QString& first, const QString& last)
{
    return {std::max(metrics.horizontalAdvance(first), metrics.horizontalAdvance(last)) + labelGap + labelEdgePadding,
            metrics.height() + labelGap + labelEdgePadding};
}

QPointF direction(double position)
{
    const auto angle = std::numbers::pi * position;
    return {-std::cos(angle), -std::sin(angle)};
}
}

namespace lhm {
FavoriteSpeedometer::FavoriteSpeedometer(QWidget* parent)
    : QWidget(parent), m_frameTimer(this)
{
    setObjectName(QStringLiteral("favoriteSpeedometer"));
    setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
    setTheme(UiTheme::resolve(InterfaceTheme::SoftBlueDark), {});
    m_frameTimer.setSingleShot(true);
    m_frameTimer.setTimerType(Qt::PreciseTimer);
    connect(&m_frameTimer, &QTimer::timeout, this, &FavoriteSpeedometer::advanceAnimation);
}

QString FavoriteSpeedometer::tickLabel(double value) const
{
    const auto step = m_scale ? (m_scale->majorTicks[1] - m_scale->majorTicks[0]) : 0;
    const bool whole = m_unit == u"%" || m_unit == u"MHz" || m_unit == u"RPM" || m_unit == u"MB" || m_unit == u"MiB";
    const auto resolution = whole ? 1.0L : isTemperatureUnit(m_unit) ? 0.1L : 0.001L;
    if (step > 0 && step < resolution) {
        const auto digits = std::ceil(-std::log10(step)) + 1;
        const auto label = digits <= 12 ? locale().toString(value, 'f', static_cast<int>(digits))
                                        : locale().toString(value, 'g', QLocale::FloatingPointShortest);
        return m_unit.isEmpty() || m_unit == u"%" ? label : label + u' ' + m_unit;
    }
    if (m_unit == u"%") {
        return locale().toString(value, 'f', 0);
    }
    // Keep quarter marks distinct even for a 0.1 V range.
    return SensorTreeModel::formatValue(value, m_unit, locale(), m_unit == u"MHz" ? std::optional{0} : std::nullopt);
}

QSize FavoriteSpeedometer::minimumSizeHint() const
{
    if (!m_scale) {
        return {};
    }
    const QFontMetricsF metrics(font());
    const auto margins = scaleMargins(metrics, tickLabel(static_cast<double>(m_scale->minimum)), tickLabel(static_cast<double>(m_scale->maximum)));
    const auto radius = std::max(58.0, 3.5 * metrics.height());
    return QSizeF(2 * (radius + margins.side), radius + margins.top + bottomInset).toSize();
}

void FavoriteSpeedometer::setTheme(const UiTheme& theme, const QColor& accent, const QColor& fillAccent,
                                    const QGradientStops& gradient, const QColor& trackColor)
{
    const bool dark = theme.favorites.card.lightnessF() < 0.5;
    m_dark = dark;
    m_accent = fillAccent;
    m_gradient = gradient;
    m_ticks = accent.isValid() ? accent : theme.link;
    m_track = trackColor.isValid() ? trackColor : indicatorTrackColor(theme.favorites.card, accent, theme.text);
    m_label = theme.text;
    m_hub = theme.favorites.card;
    m_start = fillAccent.isValid() ? fillAccent : QColor(dark ? "#ff9c45" : "#b84a00");
    m_end = fillAccent.isValid() ? fillAccent.lighter(130) : QColor(dark ? "#ff5057" : "#bd2434");
    m_scaleMarks = {};
    if (canUpdate()) {
        update();
    }
}

bool FavoriteSpeedometer::setScale(std::optional<SpeedometerScale> scale, QStringView unit)
{
    const bool rangeChanged = m_unit != unit || m_scale.has_value() != scale.has_value()
        || (m_scale && scale && m_scale->majorTicks != scale->majorTicks);
    const auto previous = m_scale ? m_scale->needlePosition : std::nullopt;
    if (m_unit != unit) {
        m_unit = unit.toString();
    }
    m_scale = std::move(scale);
    const auto target = m_scale ? m_scale->needlePosition : std::nullopt;
    if (rangeChanged) {
        // Publish the new labels and the position on that scale in the same frame.
        m_scaleMarks = {};
        finishAnimation();
        updateAccessibleRange();
        return true;
    }
    if (target == previous) {
        return false;
    }
    if (!m_smooth || !target || !m_position || !canUpdate()) {
        finishAnimation();
        return false;
    }
    m_animationStart = *m_position;
    m_animationClock.start();
    if (!m_frameTimer.isActive()) {
        m_frameTimer.start(frameIntervalMs);
    }
    return false;
}

void FavoriteSpeedometer::updateAccessibleRange()
{
    setAccessibleDescription(m_scale ? tickLabel(static_cast<double>(m_scale->minimum)) + QStringLiteral(" – ") + tickLabel(static_cast<double>(m_scale->maximum))
                                     : QString{});
}

void FavoriteSpeedometer::setSmoothScrolling(bool enabled)
{
    m_smooth = enabled;
    if (!enabled) {
        finishAnimation();
    }
}

bool FavoriteSpeedometer::canUpdate() const
{
    const auto* surface = window()->windowHandle();
    return !m_windowSuspended && isVisible() && !window()->isMinimized() && (!surface || surface->isExposed());
}

void FavoriteSpeedometer::setWindowSuspended(bool suspended)
{
    if (m_windowSuspended == suspended) {
        return;
    }
    m_windowSuspended = suspended;
    finishAnimation();
}

void FavoriteSpeedometer::advanceAnimation()
{
    const auto elapsed = m_animationClock.elapsed();
    if (elapsed >= animationDurationMs || !canUpdate()) {
        finishAnimation();
        return;
    }
    const QEasingCurve easing(QEasingCurve::OutCubic);
    const double progress = static_cast<double>(elapsed) / animationDurationMs;
    m_position = std::lerp(m_animationStart, *m_scale->needlePosition, easing.valueForProgress(progress));
    update();
    m_frameTimer.start(std::min(frameIntervalMs, animationDurationMs - static_cast<int>(elapsed)));
}

void FavoriteSpeedometer::finishAnimation()
{
    m_frameTimer.stop();
    m_position = m_scale ? m_scale->needlePosition : std::nullopt;
    if (canUpdate()) {
        update();
    }
}

void FavoriteSpeedometer::hideEvent(QHideEvent* event)
{
    finishAnimation();
    QWidget::hideEvent(event);
}

void FavoriteSpeedometer::resizeEvent(QResizeEvent* event)
{
    m_scaleMarks = {};
    QWidget::resizeEvent(event);
}

void FavoriteSpeedometer::changeEvent(QEvent* event)
{
    QWidget::changeEvent(event);
    switch (event->type()) {
    case QEvent::LocaleChange:
        updateAccessibleRange();
        [[fallthrough]];
    case QEvent::FontChange:
    case QEvent::ApplicationFontChange:
        m_scaleMarks = {};
        if (canUpdate()) {
            update();
        }
        break;
    default:
        break;
    }
}

void FavoriteSpeedometer::rebuildScaleMarks()
{
    const QFontMetricsF metrics(font());
    const auto margins = scaleMargins(metrics, tickLabel(static_cast<double>(m_scale->minimum)), tickLabel(static_cast<double>(m_scale->maximum)));
    m_radius = std::min(width() / 2.0 - margins.side, height() - margins.top - bottomInset);
    if (m_radius <= 0) {
        return;
    }
    const auto scaleHeight = m_radius + margins.top + bottomInset;
    m_center = QPointF(width() / 2.0, (height() - scaleHeight) / 2 + margins.top + m_radius);
    m_thickness = std::clamp(m_radius * 0.088, 5.0, 24.0);
    const auto trackRadius = m_radius - m_thickness / 2;
    m_arc = QRectF(m_center - QPointF(trackRadius, trackRadius), QSizeF(2 * trackRadius, 2 * trackRadius));

    m_scaleMarks = QPixmap(size() * devicePixelRatioF());
    m_scaleMarks.setDevicePixelRatio(devicePixelRatioF());
    m_scaleMarks.fill(Qt::transparent);
    QPainter painter(&m_scaleMarks);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setFont(font());

    const auto majorIntervals = static_cast<int>(m_scale->majorTicks.size()) - 1;
    const auto intervals = majorIntervals * minorIntervals;
    QColor minor = m_ticks;
    minor.setAlpha(145);
    for (int tick = 0; tick <= intervals; ++tick) {
        const auto ray = direction(static_cast<double>(tick) / intervals);
        const bool major = tick % minorIntervals == 0;
        const auto inset = major ? m_thickness + 6 : m_thickness * 0.48;
        painter.setPen(QPen(major ? m_ticks : minor, major ? 1.7 : 1.0));
        painter.drawLine(m_center + ray * (m_radius - inset), m_center + ray * m_radius);
        const bool singleValue = m_scale->minimum == m_scale->maximum;
        if (major && (!singleValue
                      || tick == qRound(m_scale->needlePosition.value_or(0.0) * intervals))) {
            const auto label = tickLabel(static_cast<double>(m_scale->majorTicks[static_cast<std::size_t>(tick / minorIntervals)]));
            const auto halfWidth = metrics.horizontalAdvance(label) / 2;
            const auto halfHeight = metrics.height() / 2;
            const auto offset = labelGap + std::abs(ray.x()) * halfWidth + std::abs(ray.y()) * halfHeight;
            const auto anchor = m_center + ray * (m_radius + offset);
            painter.setPen(m_label);
            painter.drawText(anchor + QPointF(-halfWidth, (metrics.ascent() - metrics.descent()) / 2), label);
        }
    }
}

void FavoriteSpeedometer::paintEvent(QPaintEvent*)
{
    if (!m_scale) {
        return;
    }
    const auto dpr = devicePixelRatioF();
    if (m_scaleMarks.size() != size() * dpr || m_scaleMarks.devicePixelRatio() != dpr) {
        rebuildScaleMarks();
    }
    if (m_radius <= 0) {
        return;
    }

    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(QPen(m_track, m_thickness, Qt::SolidLine, Qt::FlatCap));
    painter.drawArc(m_arc, 180 * 16, -180 * 16);

    if (m_position && *m_position > 0) {
        QConicalGradient gradient(m_center, 0);
        if (!m_gradient.isEmpty()) {
            for (const auto& [position, color] : m_gradient) {
                gradient.setColorAt((1.0 - position) / 2, color);
            }
            gradient.setColorAt(1, m_gradient.back().second);
        } else if (m_accent.isValid()) {
            for (int i = 0; i <= 4; ++i) {
                const auto stop = i / 4.0;
                gradient.setColorAt((1.0 - stop) / 2, accentScaleColor(stop, m_accent, m_dark));
            }
        } else {
            gradient.setColorAt(0, m_end);
            gradient.setColorAt(0.26, m_start);
            gradient.setColorAt(0.5, m_start);
            gradient.setColorAt(1, m_end);
        }
        QPainterPath fill;
        fill.arcMoveTo(m_arc, 180);
        fill.arcTo(m_arc, 180, -180 * *m_position);
        painter.setPen(QPen(QBrush(gradient), m_thickness, Qt::SolidLine, Qt::FlatCap));
        painter.drawPath(fill);
    }
    painter.drawPixmap(0, 0, m_scaleMarks);

    if (m_position) {
        const auto ray = direction(*m_position);
        const QPointF side(-ray.y(), ray.x());
        const auto needleWidth = std::clamp(m_radius * 0.04, 2.4, 9.0);
        const auto tip = m_center + ray * (m_radius - m_thickness * 0.26);
        const auto base = m_center - ray * (needleWidth * 0.45);
        QLinearGradient gradient(m_center, tip);
        gradient.setColorAt(0, m_gradient.isEmpty() ? m_start : m_gradient.front().second);
        gradient.setColorAt(1, !m_gradient.isEmpty() ? gradientColor(m_gradient, *m_position)
            : m_accent.isValid() && *m_position >= 0.8
                ? accentScaleColor(1.0, m_accent, m_dark) : m_start.lighter(120));
        painter.setPen(Qt::NoPen);
        painter.setBrush(gradient);
        painter.drawPolygon(QPolygonF{base + side * needleWidth, tip, base - side * needleWidth});
    }

    const auto hubRadius = std::clamp(m_radius * 0.074, 5.0, 15.0);
    painter.setPen(QPen(m_ticks, std::clamp(hubRadius * 0.25, 1.5, 3.0)));
    painter.setBrush(m_hub);
    painter.drawEllipse(m_center, hubRadius, hubRadius);
}
}
