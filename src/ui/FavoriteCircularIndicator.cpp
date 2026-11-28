#include "ui/FavoriteCircularIndicator.h"
#include "models/SensorTreeModel.h"
#include "ui/LoadPalette.h"
#include "ui/UiTheme.h"

#include <QEvent>
#include <QFontInfo>
#include <QFontMetricsF>
#include <QPainter>
#include <QPainterPath>
#include <QtMath>
#include <algorithm>
#include <cmath>

namespace {
constexpr qreal gap = 3.0;
constexpr int ringInset = 1;
constexpr qreal thicknessRatio = 0.115 * 1.30;
constexpr qreal textPadding = 2.0;

QPainterPath sector(qreal outerRadius, qreal innerRadius, qreal start, qreal sweep, qreal corner = 0)
{
    const auto point = [](qreal radius, qreal angle) {
        const auto radians = qDegreesToRadians(angle);
        return QPointF(radius * std::cos(radians), -radius * std::sin(radians));
    };
    const QRectF outer(-outerRadius, -outerRadius, 2 * outerRadius, 2 * outerRadius);
    const QRectF inner(-innerRadius, -innerRadius, 2 * innerRadius, 2 * innerRadius);
    const qreal end = start - sweep;
    const qreal outerCut = qRadiansToDegrees(corner / outerRadius);
    const qreal innerCut = qRadiansToDegrees(corner / innerRadius);
    QPainterPath path;
    path.moveTo(point(outerRadius - corner, start));
    path.quadTo(point(outerRadius, start), point(outerRadius, start - outerCut));
    path.arcTo(outer, start - outerCut, -sweep + 2 * outerCut);
    path.quadTo(point(outerRadius, end), point(outerRadius - corner, end));
    path.lineTo(point(innerRadius + corner, end));
    path.quadTo(point(innerRadius, end), point(innerRadius, end + innerCut));
    path.arcTo(inner, end + innerCut, sweep - 2 * innerCut);
    path.quadTo(point(innerRadius, start), point(innerRadius + corner, start));
    path.closeSubpath();
    return path;
}

bool fits(QRectF ink, qreal y, qreal radius)
{
    // The ink rectangle's farthest corner must fit inside the hole.
    return std::hypot(ink.width() / 2, std::abs(y) + ink.height() / 2) <= radius;
}

void drawCentered(QPainter& painter, const QFont& font, const QString& text, const QRectF& ink, QPointF center)
{
    painter.setFont(font);
    painter.drawText(center - ink.center(), text);
}
}

namespace lhm {
FavoriteCircularIndicator::CenterLabel FavoriteCircularIndicator::fitLabel(int diameter) const
{
    auto digitsFont = font();
    digitsFont.setBold(true);
    auto unitFont = font();
    const auto radius = diameter * (0.5 - thicknessRatio) - textPadding;
    const int preferred = std::max(1, qRound(diameter * 0.22));
    int singleSize = 0;
    QRectF singleInk;
    for (int size = preferred; size >= 1; --size) {
        digitsFont.setPixelSize(size);
        singleInk = QFontMetricsF(digitsFont, this).tightBoundingRect(m_label);
        if (fits(singleInk, 0, radius)) {
            singleSize = size;
            break;
        }
    }
    // Split only when it lets the digits stay appreciably larger.
    for (int size = preferred; !m_unit.isEmpty() && size > singleSize && singleSize < 0.85 * size; --size) {
        digitsFont.setPixelSize(size);
        unitFont.setPixelSize(std::max(1, qRound(size * 0.65)));
        const auto digitsInk = QFontMetricsF(digitsFont, this).tightBoundingRect(m_number);
        const auto unitInk = QFontMetricsF(unitFont, this).tightBoundingRect(m_unit);
        const auto separation = std::clamp(size * 0.08, 1.0, 6.0);
        const auto digitsY = -(unitInk.height() + separation) / 2;
        const auto unitY = (digitsInk.height() + separation) / 2;
        if (fits(digitsInk, digitsY, radius) && fits(unitInk, unitY, radius)) {
            return {digitsFont, digitsInk, unitFont, unitInk, digitsY, unitY, size};
        }
    }
    if (singleSize == 0) {
        return {};
    }
    digitsFont.setPixelSize(singleSize);
    return {digitsFont, singleInk, {}, {}, 0, 0, singleSize};
}

const FavoriteCircularIndicator::CenterLabel& FavoriteCircularIndicator::fittedLabel(int diameter) const
{
    const auto found = std::ranges::find(m_labelFits, diameter, &LabelFit::diameter);
    if (found != m_labelFits.end()) {
        return found->label;
    }
    auto& entry = m_labelFits[m_nextLabelFit];
    entry = {diameter, fitLabel(diameter)};
    m_nextLabelFit = (m_nextLabelFit + 1) % m_labelFits.size();
    return entry.label;
}

FavoriteCircularIndicator::FavoriteCircularIndicator(QWidget* parent) : QWidget(parent)
{
    setObjectName(QStringLiteral("favoriteCircularIndicator"));
    setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
    setTheme(UiTheme::resolve(InterfaceTheme::SoftBlueDark));
    m_animation.setDuration(220);
    m_animation.setEasingCurve(QEasingCurve::OutCubic);
    connect(&m_animation, &QVariantAnimation::valueChanged, this, [this](const QVariant& value) {
        m_displayedFill = value.toDouble();
        update();
    });
}

void FavoriteCircularIndicator::setTheme(const UiTheme& theme, const QColor& accent, const QColor& solid,
                                         const QGradientStops& gradient, const QColor& trackColor)
{
    const bool dark = theme.favorites.card.lightnessF() < 0.5;
    const auto track = trackColor.isValid() ? trackColor : indicatorTrackColor(theme.favorites.card, accent, theme.text);
    if (m_dark != dark || m_text != theme.text || m_track != track || m_accent != accent || m_solid != solid
        || m_gradient != gradient) {
        m_dark = dark;
        m_track = track;
        m_text = theme.text;
        m_accent = accent;
        m_solid = solid;
        m_gradient = gradient;
        if (accent.isValid() || !gradient.isEmpty()) {
            for (std::size_t i = 0; i < m_sectorColors.size(); ++i) {
                const auto position = static_cast<qreal>(i) / (sectorCount - 1);
                m_sectorColors[i] = gradient.isEmpty() ? accentScaleColor(position, accent, dark)
                                                       : gradientColor(gradient, position);
            }
        }
        if (isVisible()) {
            update();
        }
    }
}

bool FavoriteCircularIndicator::setData(std::optional<CircularIndicatorData> data)
{
    const bool availabilityChanged = hasData() != data.has_value();
    if (availabilityChanged || (data && (data->percent != m_data->percent || data->fill != m_data->fill
                                         || data->text != m_data->text))) {
        m_data = data;
        m_animation.stop();
        const auto target = m_data ? m_data->fill : 0.0;
        if (!availabilityChanged && m_smooth && !m_suspended && isVisible() && m_displayedFill != target) {
            m_animation.setStartValue(m_displayedFill);
            m_animation.setEndValue(target);
            m_animation.start();
        } else {
            m_displayedFill = target;
        }
        updateLabel();
        if (isVisible()) {
            update();
        }
    }
    return availabilityChanged;
}

void FavoriteCircularIndicator::setSmoothScrolling(bool enabled)
{
    m_smooth = enabled;
    if (!enabled && m_animation.state() == QAbstractAnimation::Running) {
        m_animation.setCurrentTime(m_animation.duration());
    }
}

void FavoriteCircularIndicator::setWindowSuspended(bool suspended)
{
    m_suspended = suspended;
    if (suspended && m_animation.state() == QAbstractAnimation::Running) {
        m_animation.setCurrentTime(m_animation.duration());
    }
}

void FavoriteCircularIndicator::hideEvent(QHideEvent* event)
{
    if (m_animation.state() == QAbstractAnimation::Running) {
        m_animation.setCurrentTime(m_animation.duration());
    }
    QWidget::hideEvent(event);
}

void FavoriteCircularIndicator::updateLabel()
{
    QString label;
    if (m_data) {
        if (!m_data->text.isEmpty()) {
            label = m_data->text;
        } else if (const auto* scalar = std::get_if<double>(&m_data->percent)) {
            label = SensorTreeModel::formatValue(*scalar, u"%", locale());
        } else {
            label = locale().toString(std::get<quint64>(m_data->percent)) + QStringLiteral(" %");
        }
    }
    if (label != m_label) {
        m_label = std::move(label);
        const auto space = m_label.lastIndexOf(u' ');
        const bool hasUnit = space >= 0 && space + 1 < m_label.size() && !m_label.at(space + 1).isDigit();
        m_number = hasUnit ? m_label.left(space) : m_label;
        m_unit = hasUnit ? m_label.mid(space + 1) : QString{};
        for (auto& entry : m_labelFits) {
            entry.diameter = 0;
        }
        setAccessibleName(m_label);
    }
}

bool FavoriteCircularIndicator::centerTextFits(int extent) const
{
    const int diameter = extent - 2 * ringInset;
    return hasData() && diameter > 0
        && fittedLabel(diameter).digitSize >= std::max(12, QFontInfo(font()).pixelSize());
}

void FavoriteCircularIndicator::setCenterLabelVisible(bool visible)
{
    if (m_centerLabelVisible != visible) {
        m_centerLabelVisible = visible;
        update();
    }
}

void FavoriteCircularIndicator::changeEvent(QEvent* event)
{
    QWidget::changeEvent(event);
    if (event->type() == QEvent::LocaleChange) {
        updateLabel();
        if (isVisible()) {
            update();
        }
    } else if (event->type() == QEvent::FontChange || event->type() == QEvent::ApplicationFontChange
               || event->type() == QEvent::DevicePixelRatioChange || event->type() == QEvent::ScreenChangeInternal) {
        for (auto& entry : m_labelFits) {
            entry.diameter = 0;
        }
    }
}

void FavoriteCircularIndicator::rebuildSectors(int diameter)
{
    if (diameter == m_sectorDiameter) {
        return;
    }
    m_sectorDiameter = diameter;
    constexpr qreal pitch = 360.0 / sectorCount;
    const qreal outer = diameter / 2.0;
    const qreal inner = outer - thicknessRatio * diameter;
    const qreal corner = std::min(1.8, diameter * 0.009);
    for (int i = 0; i < sectorCount; ++i) {
        m_sectors[static_cast<std::size_t>(i)] = sector(outer, inner, 90 - i * pitch, pitch - gap, corner);
    }
}

void FavoriteCircularIndicator::paintEvent(QPaintEvent*)
{
    const int diameter = std::min(width(), height()) - 2 * ringInset;
    if (!m_data || diameter <= 2) {
        return;
    }
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    const QPointF center(width() / 2.0, height() / 2.0);
    rebuildSectors(diameter);
    painter.translate(center);
    const auto neutralFill = loadColor(m_displayedFill, m_dark);
    const bool hasSectorColors = m_accent.isValid() || !m_gradient.isEmpty();
    const auto color = [&](int sectorIndex) {
        return m_solid.isValid() ? m_solid
            : hasSectorColors ? m_sectorColors[static_cast<std::size_t>(sectorIndex)] : neutralFill;
    };
    const auto filledSectors = m_displayedFill * sectorCount;
    const int whole = static_cast<int>(filledSectors);
    for (int i = 0; i < sectorCount; ++i) {
        painter.fillPath(m_sectors[static_cast<std::size_t>(i)], i < whole ? color(i) : m_track);
    }
    if (const auto fraction = filledSectors - whole; fraction > 0.0) {
        constexpr qreal pitch = 360.0 / sectorCount;
        const qreal outer = diameter / 2.0;
        const qreal inner = outer - thicknessRatio * diameter;
        const auto partial = sector(outer + 1, inner - 1, 90 - whole * pitch, (pitch - gap) * fraction);
        painter.fillPath(m_sectors[static_cast<std::size_t>(whole)].intersected(partial), color(whole));
    }
    if (!m_centerLabelVisible) {
        return;
    }
    // The center contains one numeric value and its unit, including when the
    // unit occupies a second line. Keep that run LTR inside an RTL interface.
    painter.setLayoutDirection(Qt::LeftToRight);
    painter.setPen(m_text);
    const auto& label = fittedLabel(diameter);
    if (!label.unitInk.isEmpty()) {
        drawCentered(painter, label.digitsFont, m_number, label.digitsInk, QPointF(0, label.digitsY));
        drawCentered(painter, label.unitFont, m_unit, label.unitInk, QPointF(0, label.unitY));
    } else if (label.digitSize > 0) {
        drawCentered(painter, label.digitsFont, m_label, label.digitsInk, QPointF{});
    }
}
}
