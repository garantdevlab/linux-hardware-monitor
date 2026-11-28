#include "ui/FavoriteChart.h"
#include "ui/FavoriteChartGeometry.h"
#include "models/SensorTreeModel.h"
#include "ui/UiTheme.h"

#include <QEvent>
#include <QFontMetrics>
#include <QHelpEvent>
#include <QLinearGradient>
#include <QLocale>
#include <QPainter>
#include <QPaintEvent>
#include <QRadialGradient>
#include <QToolTip>
#include <QTransform>
#include <QtMath>
#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <iterator>
#include <limits>
#include <type_traits>
#include <utility>

namespace lhm {
namespace {
constexpr qreal markerRadius = 2.5;
constexpr qreal glowRadius = 6.5;
constexpr int plotRightPadding = 8;
constexpr qreal vectorEdgeWidth = 4;
constexpr auto liveTransitionDuration = std::chrono::milliseconds(220);

void drawOverflowMarker(QPainter& painter, const QPointF& point, ScaleOverflow overflow)
{
    const auto inward = overflow == ScaleOverflow::Above ? 6 : -6;
    painter.drawPolygon(QPolygonF{point, point + QPointF(-4, inward), point + QPointF(4, inward)});
}

QPen linePen(const QColor& color, bool thick)
{
    return {color, thick ? 3.5 : 1.35, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin};
}

QFont axisFont(QFont font)
{
    if (font.pixelSize() > 0) {
        font.setPixelSize(std::max(10, font.pixelSize() - 2));
    } else {
        font.setPointSizeF(std::max(8.0, font.pointSizeF() - 1.0));
    }
    return font;
}

int axisGutter(const QFontMetrics& metrics)
{
    return metrics.horizontalAdvance(QStringLiteral("−1234.56")) + 10;
}

QRectF chartPlot(QSize size, const QFontMetrics& metrics)
{
    const int gutter = std::min(axisGutter(metrics), size.width() / 2);
    return {qreal(gutter), qreal(metrics.height() + 3), qreal(size.width() - gutter - plotRightPadding),
            qreal(size.height() - 2 * metrics.height() - 7)};
}

QRectF plotDataRect(const QRectF& plot)
{
    // Leave room for the endpoint halo while keeping the label gutters clear.
    return plot.adjusted(0, -2, glowRadius, 2);
}

QTransform plotTransform(const QRectF& layer, const QRectF& view)
{
    const auto sx = view.width() / layer.width();
    const auto sy = view.height() / layer.height();
    return {sx, 0, 0, sy, view.x() - sx * layer.x(), view.y() - sy * layer.y()};
}

QString axisNumber(long double value, int precision, const QLocale& locale)
{
    if (std::abs(value) <= std::numeric_limits<double>::max()
        && precision <= std::numeric_limits<double>::max_digits10) {
        const auto scalar = static_cast<double>(value);
        if (scalar != 0 || value == 0) {
            return locale.toString(scalar, 'g', precision);
        }
    }
    // QLocale only formats doubles. Retain finite wide-range ticks and
    // high-precision offsets by formatting the long double directly.
    std::array<char, 96> buffer;
    const auto [end, error] = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value,
                                           std::chars_format::general, precision);
    if (error != std::errc{}) {
        return {};
    }
    auto text = QString::fromLatin1(buffer.data(), end - buffer.data());
    text.replace(QStringLiteral("."), locale.decimalPoint());
    text.replace(QStringLiteral("-"), locale.negativeSign());
    text.replace(QStringLiteral("+"), locale.positiveSign());
    return text;
}

QString exactReading(const FavoriteHistoryEntry& record, const QLocale& locale, MemoryVolumeUnit rateUnit)
{
    if (record.unit == u"B/s") {
        if (const auto* scalar = std::get_if<double>(&*record.value)) {
            return SensorTreeModel::formatDataRate(*scalar, rateUnit, locale);
        }
    }
    if (record.unit == u"%") {
        if (const auto* scalar = std::get_if<double>(&*record.value)) {
            return SensorTreeModel::formatValue(*scalar, record.unit, locale);
        }
    }
    const auto value = std::visit([&locale](auto reading) {
        using T = decltype(reading);
        if constexpr (std::is_same_v<T, MemoryBytes>) {
            return locale.toString(reading.value);
        } else if constexpr (std::is_same_v<T, quint64>) {
            return locale.toString(reading);
        } else {
            return locale.toString(reading, 'g', QLocale::FloatingPointShortest);
        }
    }, *record.value);
    return record.unit.isEmpty() ? value : value + u' ' + record.unit;
}
}

FavoriteChart::FavoriteChart(QWidget* parent, bool usePreferredRateUnits)
    : QWidget(parent), m_usePreferredRateUnits(usePreferredRateUnits), m_noDataText(tr("No chart data"))
{
    setObjectName(QStringLiteral("favoriteChart"));
    setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
    setAccessibleName(tr("Chart"));
    setAccessibleDescription(m_noDataText);
    m_axisFont = axisFont(font());
    setTheme(UiTheme::resolve(InterfaceTheme::System));
}

QSize FavoriteChart::minimumSizeForFont(const QFont& font)
{
    const QFontMetrics metrics(axisFont(font));
    return {std::max(164, axisGutter(metrics) + 99), 2 * metrics.height() + 46};
}

void FavoriteChart::setTheme(const UiTheme& theme, const QColor& accent)
{
    const auto& lineColor = accent.isValid() ? accent : theme.visualizationAccent;
    auto gridColor = theme.link;
    gridColor.setAlpha(58);
    if (m_lineColor == lineColor && m_gridColor == gridColor && m_labelColor == theme.mutedText) {
        return;
    }
    m_lineColor = lineColor;
    m_gridColor = gridColor;
    m_labelColor = theme.mutedText;
    if (m_dataLayer.isNull()) {
        update();
    } else {
        m_needsRaster = true;
        scheduleUpdate();
    }
}

void FavoriteChart::setLatestFresh(bool fresh)
{
    if (m_latestFresh == fresh) {
        return;
    }
    m_latestFresh = fresh;
    if (!m_hoverPoints.isEmpty()) {
        requestPreparation();
    }
}

void FavoriteChart::setSmoothScrolling(bool enabled)
{
    if (m_smoothScrolling != enabled) {
        m_smoothScrolling = enabled;
        requestPreparation();
    }
}

void FavoriteChart::setThickLine(bool thick)
{
    if (m_thickLine != thick) {
        m_thickLine = thick;
        m_needsRaster = true;
        scheduleUpdate();
    }
}

void FavoriteChart::setWindowDuration(std::chrono::minutes duration)
{
    duration = std::clamp(duration, std::chrono::minutes{1}, FavoriteSampleHistory::retention);
    if (m_windowDuration != duration) {
        m_windowDuration = duration;
        requestPreparation();
    }
}

void FavoriteChart::setRecords(QList<FavoriteHistoryEntry> records)
{
    // Hover points still index the records belonging to the displayed layer.
    m_pendingRecords = std::move(records);
    requestPreparation();
}

bool FavoriteChart::setSensorRange(std::optional<SensorScale> range)
{
    if (m_sensorRange == range) {
        return false;
    }
    m_sensorRange = std::move(range);
    m_liveEndpoint.reset();
    requestPreparation();
    return true;
}

void FavoriteChart::refresh(FavoriteSampleHistory::Clock::time_point now, MemoryVolumeUnit unit)
{
    if (m_memoryUnit != unit) {
        m_memoryUnit = unit;
        m_needsPreparation = true;
    }
    advanceFrame(now);
}

bool FavoriteChart::advanceFrame(FavoriteSampleHistory::Clock::time_point now)
{
    const bool newWindow = !m_windowEnd || now < *m_windowEnd;
    const bool changed = m_windowEnd != now;
    m_windowEnd = now;
    if (newWindow || m_needsPreparation || (m_firstVisibleExpiry && now > *m_firstVisibleExpiry)
        || (m_nextVisibleArrival && now >= *m_nextVisibleArrival)) {
        requestPreparation();
    } else if (changed && !m_hoverPoints.isEmpty()) {
        const auto elapsed = std::chrono::duration<qreal>(now - m_preparedEnd).count();
        const auto duration = std::chrono::duration<qreal>(m_windowDuration).count();
        m_displayedEnd = now;
        m_scrollOffset = -elapsed * m_plot.width() / duration;
        update(plotDataRect(m_viewPlot).toAlignedRect());
    }
    return m_needsPreparation || !m_hoverPoints.isEmpty() || m_nextVisibleArrival.has_value();
}

void FavoriteChart::finishResizePreview()
{
    if (m_viewPlot != m_plot) {
        requestPreparation();
    }
}

void FavoriteChart::requestPreparation()
{
    m_needsPreparation = true;
    scheduleUpdate();
}

void FavoriteChart::scheduleUpdate()
{
    if (!m_windowEnd || !isVisible() || std::exchange(m_updateQueued, true)) {
        return;
    }
    QMetaObject::invokeMethod(this, [this] {
        m_updateQueued = false;
        if (!m_windowEnd || !isVisible()) {
            return;
        }
        if (m_needsPreparation) {
            prepare();
        } else if (std::exchange(m_needsRaster, false)) {
            updateFill();
            updateGlow();
            updateDataLayer();
            update();
        }
    }, Qt::QueuedConnection);
}

void FavoriteChart::clear()
{
    const bool hadData = !m_hoverPoints.isEmpty();
    m_records = {};
    m_pendingRecords.reset();
    m_windowEnd.reset();
    m_needsPreparation = false;
    m_needsRaster = false;
    clearDrawing();
    m_dataLayer = QPixmap{};
    setAccessibleDescription(m_noDataText);
    if (hadData) {
        update();
    }
}

void FavoriteChart::releaseBuffers()
{
    // Normal refreshes retain the storage for reuse.
    m_records.squeeze();
    m_segments.squeeze();
    m_labels.squeeze();
    m_hoverPoints.squeeze();
    m_markers.squeeze();
    m_overflowMarkers.squeeze();
    m_gridY.squeeze();
    m_tickLabels.squeeze();
    m_resets.squeeze();
}

void FavoriteChart::clearDrawing()
{
    m_segments = {};
    m_labels = {};
    m_hoverPoints = {};
    m_markers = {};
    m_overflowMarkers = {};
    m_liveOverflow = ScaleOverflow::None;
    m_gridY = {};
    m_tickLabels = {};
    m_resets = {};
    m_axisCaption.clear();
    m_plot = {};
    m_viewPlot = {};
    m_fill = QBrush{};
    m_glow = QBrush{};
    m_latestMarker.reset();
    m_liveEndpoint.reset();
    m_firstVisibleExpiry.reset();
    m_nextVisibleArrival.reset();
    m_scrollOffset = 0;
}

void FavoriteChart::updateFill()
{
    QLinearGradient gradient(m_plot.topLeft(), m_plot.bottomLeft());
    auto top = m_lineColor;
    auto bottom = m_lineColor;
    top.setAlpha(105);
    bottom.setAlpha(16);
    gradient.setColorAt(0, top);
    gradient.setColorAt(1, bottom);
    m_fill = QBrush(gradient);
}

void FavoriteChart::updateGlow()
{
    if (!m_latestMarker) {
        return;
    }
    QRadialGradient gradient(*m_latestMarker, glowRadius);
    auto color = m_lineColor;
    color.setAlpha(115);
    gradient.setColorAt(0, color);
    gradient.setColorAt(markerRadius / glowRadius, color);
    color.setAlpha(0);
    gradient.setColorAt(1, color);
    m_glow = QBrush(gradient);
}

qreal FavoriteChart::LiveEndpoint::heightAt(FavoriteSampleHistory::Clock::time_point now) const
{
    const auto elapsed = std::chrono::duration<qreal>(now - start);
    const auto progress = std::clamp(elapsed / liveTransitionDuration, 0.0, 1.0);
    return std::lerp(from, target, progress * progress * (3 - 2 * progress));
}

void FavoriteChart::prepare()
{
    const bool hadData = !m_hoverPoints.isEmpty();
    const auto previousEndpoint = m_liveEndpoint;
    clearDrawing();
    m_needsPreparation = false;
    m_needsRaster = false;
    if (m_pendingRecords) {
        m_records = std::move(*m_pendingRecords);
        m_pendingRecords.reset();
    }
    m_displayedEnd = m_preparedEnd = *m_windowEnd;
    const auto cutoff = m_preparedEnd - FavoriteSampleHistory::retention;
    const auto first = std::ranges::lower_bound(std::as_const(m_records), cutoff, {}, &FavoriteHistoryEntry::time);
    if (first != m_records.cbegin()) {
        std::optional<FavoriteHistoryEntry> context;
        const auto adjacent = [](const FavoriteHistoryEntry& record) {
            return record.kind != FavoriteHistoryKind::StatisticsReset;
        };
        const auto before = std::find_if(std::make_reverse_iterator(first), m_records.crend(), adjacent);
        const auto after = std::find_if(first, m_records.cend(), adjacent);
        if (before != m_records.crend() && after != m_records.cend() && after->time <= m_preparedEnd
            && before->kind == FavoriteHistoryKind::Sample && after->kind == FavoriteHistoryKind::Sample
            && before->value && after->value && before->unit == after->unit
            && before->value->index() == after->value->index()) {
            context = *before;
        }
        m_records.erase(m_records.cbegin(), first);
        if (context) {
            m_records.prepend(std::move(*context));
        }
    }
    const auto arrival = std::ranges::upper_bound(std::as_const(m_records), m_preparedEnd, {}, &FavoriteHistoryEntry::time);
    if (arrival != m_records.cend()) {
        m_nextVisibleArrival = arrival->time;
    }
    const QFontMetrics metrics(m_axisFont, this);
    const auto plot = chartPlot(size(), metrics);
    if (plot.isEmpty() || m_records.isEmpty()) {
        m_dataLayer = QPixmap{};
        setAccessibleDescription(m_noDataText);
        if (hadData) {
            update();
        }
        return;
    }

    const auto maximumTicks = std::clamp(qFloor(plot.height()) / (metrics.height() + 7) + 1, 2, 4);
    const auto geometry = buildFavoriteChartGeometry(m_records, m_preparedEnd,
        qRound(plot.width() * devicePixelRatioF()), maximumTicks, m_memoryUnit, m_windowDuration, m_sensorRange);
    if (geometry.segments.isEmpty()) {
        m_dataLayer = QPixmap{};
        setAccessibleDescription(m_noDataText);
        if (hadData) {
            update();
        }
        return;
    }
    const auto visibleBegin = std::ranges::lower_bound(std::as_const(m_records), m_preparedEnd - m_windowDuration,
                                                       {}, &FavoriteHistoryEntry::time);
    m_firstVisibleExpiry = visibleBegin->time + m_windowDuration;
    m_plot = plot;
    updateFill();
    const auto project = [this](const QPointF& point) {
        return m_plot.topLeft() + QPointF(point.x() * m_plot.width(), point.y() * m_plot.height());
    };

    const auto& newestSegment = geometry.segments.last();
    const auto& newest = newestSegment.last();
    const auto next = std::find_if(m_records.cbegin() + newest.recordIndex + 1, m_records.cend(),
        [](const FavoriteHistoryEntry& record) { return record.kind != FavoriteHistoryKind::StatisticsReset; });
    // Pin the live point to Now regardless of when the sensor took the sample.
    // A trailing gap keeps the endpoint at its historical time.
    if (m_latestFresh && (next == m_records.cend() || next->time > m_preparedEnd)) {
        m_latestMarker = project(newest.position);
        updateGlow();
        const auto target = newest.position.y();
        const auto predecessor = newestSegment.size() > 1
            ? std::optional{project(newestSegment.at(newestSegment.size() - 2).position)} : std::nullopt;
        m_liveEndpoint = LiveEndpoint{predecessor, target, target, m_preparedEnd};
        m_liveOverflow = newest.overflow;
        if (m_smoothScrolling && previousEndpoint && predecessor && m_liveOverflow == ScaleOverflow::None) {
            if (previousEndpoint->target == target) {
                m_liveEndpoint->from = previousEndpoint->from;
                m_liveEndpoint->start = previousEndpoint->start;
            } else {
                m_liveEndpoint->from = previousEndpoint->heightAt(m_preparedEnd);
            }
        }
    }

    for (const auto& segment : geometry.segments) {
        const bool live = m_liveEndpoint && &segment == &newestSegment;
        const auto start = project(segment.first().position);
        Segment paths{QPainterPath(start), {}};
        auto end = start;
        for (const auto& vertex : segment) {
            const auto point = project(vertex.position);
            if (vertex.recordIndex >= 0) {
                m_hoverPoints.append({point, vertex.recordIndex, vertex.overflow});
            }
            // Paint the live tail separately so it can stay at the right edge.
            if (!live || &vertex != &newest) {
                end = point;
                paths.line.lineTo(end);
                if (vertex.overflow != ScaleOverflow::None) {
                    m_overflowMarkers.emplaceBack(point, vertex.overflow);
                }
            }
        }
        if (!live && segment.last().overflow == ScaleOverflow::None) {
            m_markers.append(end);
        }
        if (segment.size() > (live ? 2 : 1)) {
            paths.fill = paths.line;
            paths.fill.lineTo(end.x(), m_plot.bottom());
            paths.fill.lineTo(start.x(), m_plot.bottom());
            paths.fill.closeSubpath();
            m_segments.append(std::move(paths));
        }
    }
    for (const qreal reset : geometry.resetPositions) {
        m_resets.append(project(QPointF(reset, 0)).x());
    }

    const QLocale locale;
    const auto rateUnit = m_usePreferredRateUnits ? m_memoryUnit : MemoryVolumeUnit::Megabytes;
    const auto displayScale = geometry.unit == u"B/s"
        ? dataRateScale(std::max(std::abs(geometry.minimum), std::abs(geometry.maximum)), rateUnit)
        : DataRateScale{1, geometry.unit};
    const auto scaleLabels = [&](long double origin) {
        QStringList labels;
        labels.reserve(geometry.yTicks.size());
        for (const auto tick : geometry.yTicks) {
            labels.append(geometry.unit == u"%" && !geometry.fixedRange
                ? locale.toString(static_cast<double>(tick - origin), 'f', 0)
                : axisNumber((tick - origin) / displayScale.divisor, geometry.fixedRange ? 8 : 5, locale));
        }
        return labels;
    };
    auto yLabels = scaleLabels(0);
    m_axisCaption = geometry.unit == u"B/s" ? displayScale.unit.toString() : QString{};
    const auto sameLabel = [&metrics, labelWidth = qFloor(plot.left()) - 5](const QString& a, const QString& b) {
        return metrics.elidedText(a, Qt::ElideRight, labelWidth)
            == metrics.elidedText(b, Qt::ElideRight, labelWidth);
    };
    if (std::ranges::adjacent_find(yLabels, sameLabel) != yLabels.end()) {
        const auto base = geometry.yTicks.first();
        yLabels = scaleLabels(base);
        const auto value = geometry.unit == u"%" && !geometry.fixedRange ? locale.toString(static_cast<double>(base), 'f', 0)
            : axisNumber(base / displayScale.divisor, std::numeric_limits<long double>::max_digits10, locale);
        const auto baseline = displayScale.unit.isEmpty() ? value : value + u' ' + displayScale.unit;
        m_axisCaption = tr("Offset %1").arg(baseline);
    }
    const auto scale = std::isfinite(geometry.maximum - geometry.minimum) ? 1.0L : 0.5L;
    const auto high = geometry.maximum * scale;
    const auto range = high - geometry.minimum * scale;
    m_tickLabels = std::move(yLabels);
    for (const auto tick : geometry.yTicks) {
        m_gridY.append(static_cast<qreal>(std::clamp((high - tick * scale) / range, 0.0L, 1.0L)));
    }
    m_leftTime = tr("−%1 min").arg(locale.toString(static_cast<qlonglong>(m_windowDuration.count())));
    m_middleTime = tr("−%1 min").arg(locale.toString(static_cast<qreal>(m_windowDuration.count()) / 2));
    m_rightTime = tr("Now");
    layoutAxes(plot, metrics);
    const auto scaleDescription = geometry.fixedRange
        ? QStringLiteral("%1 – %2 %3").arg(axisNumber(geometry.minimum / displayScale.divisor, 12, locale),
            axisNumber(geometry.maximum / displayScale.divisor, 12, locale), displayScale.unit.toString()).trimmed()
        : m_axisCaption.isEmpty() ? geometry.unit : m_axisCaption;
    const auto description = m_leftTime + QStringLiteral(" · ") + m_rightTime
        + (scaleDescription.isEmpty() ? QString{} : QStringLiteral(" · ") + scaleDescription);
    if (accessibleDescription() != description) {
        setAccessibleDescription(description);
    }
    updateDataLayer();
    update();
}

void FavoriteChart::layoutAxes(const QRectF& plot, const QFontMetrics& metrics)
{
    m_viewPlot = plot;
    m_labels.clear();
    const auto gutter = qFloor(plot.left());
    for (qsizetype i = 0; i < m_gridY.size(); ++i) {
        const auto y = plot.top() + m_gridY.at(i) * plot.height();
        m_labels.append({QRectF(0, y - metrics.height() / 2.0, gutter - 5, metrics.height()),
                         Qt::AlignRight | Qt::AlignVCenter,
                         metrics.elidedText(m_tickLabels.at(i), Qt::ElideRight, gutter - 5)});
    }
    if (!m_axisCaption.isEmpty()) {
        m_labels.append({QRectF(gutter, 0, plot.width(), metrics.height()), Qt::AlignRight | Qt::AlignVCenter,
                         metrics.elidedText(m_axisCaption, Qt::ElideRight, qFloor(plot.width()))});
    }
    const QRectF times(gutter, plot.bottom() + 3, plot.width(), metrics.height());
    m_labels.append({times, Qt::AlignLeft | Qt::AlignVCenter, m_leftTime});
    m_labels.append({times, Qt::AlignRight | Qt::AlignVCenter, m_rightTime});
    if (plot.width() >= 2 * std::max(metrics.horizontalAdvance(m_leftTime), metrics.horizontalAdvance(m_rightTime))
                         + metrics.horizontalAdvance(m_middleTime) + 8) {
        m_labels.append({times, Qt::AlignHCenter | Qt::AlignVCenter, m_middleTime});
    }
}

void FavoriteChart::updateDataLayer()
{
    if (m_hoverPoints.isEmpty()) {
        m_dataLayer = QPixmap{};
        return;
    }
    const auto bounds = plotDataRect(m_plot);
    const auto ratio = devicePixelRatioF();
    // Qt snaps a 1:1 pixmap blit to integer pixels. The extra raster column
    // keeps compositing on the filtered path for genuine subpixel scrolling.
    const QSize layerSize(qCeil(bounds.width() * ratio) + 1, qCeil(bounds.height() * ratio));
    if (m_dataLayer.size() != layerSize || m_dataLayer.devicePixelRatio() != ratio) {
        m_dataLayer = QPixmap(layerSize);
        m_dataLayer.setDevicePixelRatio(ratio);
    }
    m_dataLayer.fill(Qt::transparent);
    QPainter painter(&m_dataLayer);
    painter.scale(layerSize.width() / (bounds.width() * ratio), layerSize.height() / (bounds.height() * ratio));
    painter.translate(-bounds.topLeft());
    paintData(painter);
}

void FavoriteChart::paintData(QPainter& painter) const
{
    painter.setRenderHint(QPainter::Antialiasing);
    for (const auto& segment : m_segments) {
        painter.fillPath(segment.fill, m_fill);
    }
    painter.setPen(QPen(m_labelColor, 1, Qt::DashLine));
    for (const qreal reset : m_resets) {
        painter.drawLine(QPointF(reset, m_plot.top()), QPointF(reset, m_plot.bottom()));
    }
    painter.setPen(linePen(m_lineColor, m_thickLine));
    for (const auto& segment : m_segments) {
        painter.drawPath(segment.line);
    }
    painter.setPen(Qt::NoPen);
    painter.setBrush(m_lineColor);
    for (const auto& point : m_markers) {
        painter.drawEllipse(point, markerRadius, markerRadius);
    }
    painter.setBrush(m_labelColor);
    for (const auto& [point, overflow] : m_overflowMarkers) {
        drawOverflowMarker(painter, point, overflow);
    }
}

QPointF FavoriteChart::liveEndpointPosition() const
{
    return {m_plot.right(), m_plot.top() + m_liveEndpoint->heightAt(m_displayedEnd) * m_plot.height()};
}

void FavoriteChart::paintLiveEndpoint(QPainter& painter) const
{
    const auto tip = liveEndpointPosition();
    const auto offset = QPointF(m_scrollOffset, 0);
    const QPointF sample(m_latestMarker->x() + offset.x(), tip.y());
    const auto start = m_liveEndpoint->predecessor ? *m_liveEndpoint->predecessor + offset : sample;
    QPainterPath trace(start);
    trace.lineTo(sample);
    trace.lineTo(tip);
    auto area = trace;
    area.lineTo(tip.x(), m_plot.bottom());
    area.lineTo(start.x(), m_plot.bottom());
    area.closeSubpath();

    painter.setRenderHint(QPainter::Antialiasing);
    painter.fillPath(area, m_fill);
    painter.setPen(linePen(m_lineColor, m_thickLine));
    painter.drawPath(trace);
    painter.setPen(Qt::NoPen);
    if (m_liveOverflow != ScaleOverflow::None) {
        painter.setBrush(m_labelColor);
        drawOverflowMarker(painter, tip, m_liveOverflow);
        return;
    }
    painter.translate(tip - *m_latestMarker);
    painter.setBrush(m_glow);
    painter.drawEllipse(*m_latestMarker, glowRadius, glowRadius);
    painter.setBrush(m_lineColor);
    painter.drawEllipse(*m_latestMarker, markerRadius, markerRadius);
}

void FavoriteChart::paintEvent(QPaintEvent* event)
{
    QPainter painter(this);
    // Axes contain times and numeric values with technical units.
    painter.setLayoutDirection(Qt::LeftToRight);
    painter.setFont(m_axisFont);
    painter.setPen(m_labelColor);
    if (m_hoverPoints.isEmpty() || m_viewPlot.isEmpty()) {
        painter.drawText(rect(), Qt::AlignCenter, m_noDataText);
        return;
    }

    painter.setPen(QPen(m_gridColor, 1, Qt::DotLine));
    for (const qreal fraction : {0.25, 0.5, 0.75}) {
        const auto x = m_viewPlot.left() + fraction * m_viewPlot.width();
        painter.drawLine(QPointF(x, m_viewPlot.top()), QPointF(x, m_viewPlot.bottom()));
    }
    for (const qreal fraction : m_gridY) {
        const auto y = m_viewPlot.top() + fraction * m_viewPlot.height();
        painter.drawLine(QPointF(m_viewPlot.left(), y), QPointF(m_viewPlot.right(), y));
    }
    painter.setPen(QPen(m_gridColor, 1));
    painter.drawLine(m_viewPlot.bottomLeft(), m_viewPlot.bottomRight());
    painter.drawLine(m_viewPlot.topLeft(), m_viewPlot.bottomLeft());

    const auto transform = plotTransform(m_plot, m_viewPlot);
    const auto layer = transform.mapRect(plotDataRect(m_plot).translated(m_scrollOffset, 0));
    auto rasterClip = plotDataRect(m_viewPlot);
    if (!m_segments.isEmpty() && m_segments.first().line.elementAt(0).x + m_scrollOffset <= m_plot.left()) {
        // Filtering the cached pixels can drop intermediate heights where a steep
        // segment crosses the left axis. Clip the vector trace in screen space there.
        auto edge = rasterClip;
        edge.setWidth(std::min(vectorEdgeWidth, edge.width()));
        painter.save();
        painter.setClipRect(edge);
        painter.setWorldTransform(transform);
        painter.translate(m_scrollOffset, 0);
        paintData(painter);
        painter.restore();
        rasterClip.setLeft(edge.right());
    }
    painter.save();
    painter.setClipRect(rasterClip);
    painter.setRenderHint(QPainter::SmoothPixmapTransform);
    painter.drawPixmap(layer, m_dataLayer, QRectF(m_dataLayer.rect()));
    painter.restore();
    if (m_liveEndpoint) {
        painter.save();
        painter.setClipRect(plotDataRect(m_viewPlot));
        painter.setWorldTransform(transform);
        paintLiveEndpoint(painter);
        painter.restore();
    }

    painter.setPen(m_labelColor);
    for (const auto& label : m_labels) {
        if (event->rect().intersects(label.rectangle.toAlignedRect())) {
            painter.drawText(label.rectangle, static_cast<int>(label.alignment.toInt()), label.text);
        }
    }
}

void FavoriteChart::resizeEvent(QResizeEvent* event)
{
    QWidget::resizeEvent(event);
    if (!m_windowEnd) {
        return;
    }
    const QFontMetrics metrics(m_axisFont, this);
    const auto plot = chartPlot(size(), metrics);
    if (!plot.isEmpty() && !m_dataLayer.isNull() && m_dataLayer.devicePixelRatio() == devicePixelRatioF()) {
        layoutAxes(plot, metrics);
        if (m_viewPlot != m_plot) {
            emit resizePreviewRequested();
        }
    } else if (!m_records.isEmpty() || m_pendingRecords) {
        m_viewPlot = {};
        requestPreparation();
    }
    if (underMouse()) {
        QToolTip::hideText();
    }
}

void FavoriteChart::changeEvent(QEvent* event)
{
    QWidget::changeEvent(event);
    if (event->type() == QEvent::FontChange || event->type() == QEvent::LanguageChange
        || event->type() == QEvent::LocaleChange) {
        m_axisFont = axisFont(font());
        m_noDataText = tr("No chart data");
        setAccessibleName(tr("Chart"));
        if (m_hoverPoints.isEmpty()) {
            setAccessibleDescription(m_noDataText);
        }
        requestPreparation();
        update();
    }
}

bool FavoriteChart::event(QEvent* event)
{
    if (event->type() == QEvent::ToolTip) {
        showPointTooltip(*static_cast<QHelpEvent*>(event));
        return true;
    }
    const bool handled = QWidget::event(event);
    if (event->type() == QEvent::DevicePixelRatioChange && m_windowEnd) {
        requestPreparation();
    }
    return handled;
}

void FavoriteChart::showPointTooltip(QHelpEvent& event)
{
    if (!m_windowEnd || m_hoverPoints.isEmpty() || m_viewPlot.isEmpty()) {
        event.ignore();
        return;
    }
    const QLocale locale;
    const auto position = QPointF(event.pos());
    const auto transform = plotTransform(m_plot, m_viewPlot);
    const auto offset = QPointF(m_scrollOffset, 0);
    const auto* closest = static_cast<const HoverPoint*>(nullptr);
    qreal distance = 10 * 10;
    for (const auto& point : m_hoverPoints) {
        const auto pointOnScreen = transform.map(m_liveEndpoint && &point == &m_hoverPoints.last()
            ? liveEndpointPosition() : point.position + offset);
        if (!m_viewPlot.contains(pointOnScreen)) {
            continue;
        }
        const auto delta = pointOnScreen - position;
        const auto squared = QPointF::dotProduct(delta, delta);
        if (squared <= distance) {
            closest = &point;
            distance = squared;
        }
    }
    if (closest) {
        const auto& reading = m_records.at(closest->recordIndex);
        QString time;
        if (reading.receivedAt.isValid()) {
            const auto utc = reading.receivedAt.toUTC();
            time = locale.toString(utc.date(), QLocale::ShortFormat) + u' '
                + locale.toString(utc.time(), QStringLiteral("HH:mm:ss.zzz")) + QStringLiteral(" UTC");
        } else {
            const auto age = std::chrono::duration<double>(m_displayedEnd - reading.time).count();
            time = tr("%1 s ago").arg(locale.toString(age, 'f', 3));
        }
        auto text = exactReading(reading, locale,
            m_usePreferredRateUnits ? m_memoryUnit : MemoryVolumeUnit::Megabytes) + u'\n' + time;
        if (closest->overflow != ScaleOverflow::None) {
            text += u'\n' + (closest->overflow == ScaleOverflow::Above ? tr("Above scale") : tr("Below scale"));
        }
        QToolTip::showText(event.globalPos(), text, this);
        return;
    }
    if (m_viewPlot.contains(position) && std::ranges::any_of(m_resets, [this, &transform, position](qreal x) {
            return std::abs(transform.map(QPointF(x + m_scrollOffset, 0)).x() - position.x()) <= 4;
        })) {
        QToolTip::showText(event.globalPos(), tr("Statistics reset"), this);
        return;
    }
    if (position.y() < m_viewPlot.top() && position.x() >= m_viewPlot.left() && !m_axisCaption.isEmpty()) {
        QToolTip::showText(event.globalPos(), m_axisCaption, this);
        return;
    }
    QToolTip::hideText();
    event.ignore();
}
}
