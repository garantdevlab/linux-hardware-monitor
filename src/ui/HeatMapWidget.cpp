#include "ui/HeatMapWidget.h"
#include "models/SensorTreeModel.h"
#include "ui/LoadPalette.h"
#include "ui/UiTheme.h"

#include <QEasingCurve>
#include <QHelpEvent>
#include <QPaintEvent>
#include <QPainter>
#include <QResizeEvent>
#include <QToolTip>
#include <QWindow>
#include <algorithm>
#include <array>
#include <cmath>
#include <tuple>

namespace {
constexpr int cellGap = 6;
constexpr int legendGap = 12;
constexpr int legendHeight = 7;
constexpr qreal cellRadius = 6;
constexpr int textInset = 2;
constexpr qreal cellTextWidthFraction = 0.60;
constexpr int compactNumberPixels = 11;
constexpr int durationMs = 360;
constexpr int frameIntervalMs = 33;
constexpr std::array legendStops{0.0, 0.25, 0.5, 0.75, 1.0};

QFont boldFont(QFont font)
{
    font.setBold(true);
    return font;
}

int textWidth(const QFontMetrics& metrics, const QString& text)
{
    return std::max(metrics.horizontalAdvance(text), metrics.boundingRect(text).width());
}

QFont fitCellFont(const QFont& baseFont, int measuredWidth, int width, int height,
                  int maxGrowth, const QWidget& widget)
{
    const int baseSize = QFontInfo(baseFont).pixelSize();
    const int fittedSize = std::clamp(width * baseSize / std::max(1, measuredWidth), 1, baseSize * maxGrowth);
    auto font = baseFont;
    for (int pixels = fittedSize; pixels >= 1; --pixels) {
        if (pixels == baseSize) {
            font = baseFont;
        } else {
            font.setPixelSize(pixels);
        }
        if (QFontMetrics(font, &widget).height() <= height) {
            break;
        }
    }
    return font;
}

QString statusLabel(lhm::SensorStatus status)
{
    constexpr auto* context = "lhm::FavoritesMonitorPage";
    switch (status) {
    case lhm::SensorStatus::Fresh: return QCoreApplication::translate(context, "Current");
    case lhm::SensorStatus::Stale: return QCoreApplication::translate(context, "Stale");
    case lhm::SensorStatus::Unavailable: return QCoreApplication::translate(context, "Unavailable");
    case lhm::SensorStatus::Error: return QCoreApplication::translate(context, "Read error");
    }
    return {};
}

std::optional<double> freshValue(const lhm::HeatMapCell& cell)
{
    if (cell.status == lhm::SensorStatus::Fresh && cell.value && std::isfinite(*cell.value)) {
        return cell.value;
    }
    return std::nullopt;
}
}

namespace lhm {
HeatMapFrameScheduler::HeatMapFrameScheduler(QObject* parent)
    : QObject(parent), m_timer(this)
{
    m_timer.setObjectName(QStringLiteral("heatMapFrameTimer"));
    m_timer.setTimerType(Qt::PreciseTimer);
    m_timer.setInterval(frameIntervalMs);
    connect(&m_timer, &QTimer::timeout, this, &HeatMapFrameScheduler::advanceFrame);
}

void HeatMapFrameScheduler::setActive(HeatMapWidget* map, bool active)
{
    if (active) {
        m_active.insert(map);
        if (!m_timer.isActive()) {
            m_timer.start();
        }
    } else {
        m_active.remove(map);
        if (m_active.isEmpty()) {
            m_timer.stop();
        }
    }
}

void HeatMapFrameScheduler::advanceFrame()
{
    for (auto it = m_active.begin(); it != m_active.end();) {
        if ((*it)->advanceAnimation()) {
            ++it;
        } else {
            it = m_active.erase(it);
        }
    }
    if (m_active.isEmpty()) {
        m_timer.stop();
    }
}

HeatMapWidget::HeatMapWidget(QWidget* parent, HeatMapFrameScheduler* scheduler)
    : QWidget(parent), m_scheduler(scheduler ? scheduler : new HeatMapFrameScheduler(this))
{
    setObjectName(QStringLiteral("heatMap"));
    setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
    setAccessibleDescription(rangeLabel());
    m_clock.start();
    setTheme(UiTheme::resolve(InterfaceTheme::SoftBlueDark));
}

HeatMapWidget::~HeatMapWidget()
{
    if (m_scheduler) {
        m_scheduler->setActive(this, false);
    }
}

void HeatMapWidget::setTheme(const UiTheme& theme, const QColor& accent, const QGradientStops& gradient)
{
    const bool dark = theme.favorites.card.lightnessF() < 0.5;
    const auto themeAccent = theme.visualizationAccent.toHsv();
    const auto hue = themeAccent.hsvHueF();
    const auto saturation = hue < 0 ? 0.0F : std::max(0.65F, themeAccent.hsvSaturationF());
    const auto cellInk = QColor::fromHsvF(hue, saturation, 0.30F).toRgb();
    if (m_dark == dark && m_neutral == theme.control && m_text == theme.text && m_accent == accent
        && m_gradient == gradient && m_cellInk == cellInk) {
        return;
    }
    m_dark = dark;
    m_accent = accent;
    m_gradient = gradient;
    m_neutral = theme.control;
    m_text = theme.text;
    m_cellInk = cellInk;
    // Below this background luminance, white has the higher contrast ratio.
    m_whiteInkCutoff = std::sqrt(1.05 * (relativeLuminance(cellInk) + 0.05)) - 0.05;
    for (auto& cell : m_cells) {
        cell.target = targetColor(cell.reading);
        cell.painted = {};
    }
    finishAnimation();
    update();
}

void HeatMapWidget::setSmoothScrolling(bool enabled)
{
    m_smooth = enabled;
    if (!enabled) {
        finishAnimation();
    }
}

void HeatMapWidget::setWindowSuspended(bool suspended)
{
    if (m_suspended != suspended) {
        m_suspended = suspended;
        if (!suspended) {
            rebuildLayout();
        }
        finishAnimation();
        for (auto& cell : m_cells) {
            cell.painted = {};
        }
    }
}

void HeatMapWidget::setEmptyText(const QString& text)
{
    if (m_emptyText != text) {
        m_emptyText = text;
        if (canAnimate()) {
            update();
        }
    }
}

void HeatMapWidget::setData(const HeatMapData& data, bool animate)
{
    const bool scaleChanged = m_minimum != data.minimum || m_maximum != data.maximum || m_unit != data.unit
        || m_scaleConfirmed != data.scaleConfirmed || m_adaptiveScale != data.adaptiveScale;
    m_minimum = data.minimum;
    m_maximum = data.maximum;
    m_unit = data.unit;
    m_scaleConfirmed = data.scaleConfirmed;
    m_adaptiveScale = data.adaptiveScale;
    if (scaleChanged) {
        m_legendText.reset();
        setAccessibleDescription(rangeLabel());
    }
    const bool formatChanged = m_decimalPlaces != data.decimalPlaces;
    if (scaleChanged || formatChanged) {
        m_scaleValueWidths = {};
    }
    const bool geometryChanged = scaleChanged || formatChanged || m_fixedColumns != data.fixedColumns
        || data.cells.size() != m_cells.size()
        || !std::equal(data.cells.cbegin(), data.cells.cend(), m_cells.cbegin(), [](const auto& reading, const auto& cell) {
            return reading.id == cell.reading.id && reading.name == cell.reading.name && reading.number == cell.reading.number;
        });
    m_decimalPlaces = data.decimalPlaces;
    m_fixedColumns = data.fixedColumns;
    QHash<SensorId, qsizetype> previous;
    for (qsizetype i = 0; i < m_cells.size(); ++i) {
        previous.insert(m_cells[i].reading.id, i);
    }
    const bool visible = canAnimate();
    const bool smooth = animate && !scaleChanged && m_smooth && visible;
    const auto now = m_clock.elapsed();
    const bool showsValues = labelFormat() >= LabelFormat::NumberAndValue;
    const bool showsMissingWithoutScale = !hasScale() && (m_decimalPlaces || m_unit == u"°C" || m_unit == u"W");
    QRegion dirty;
    QList<Cell> next;
    next.reserve(data.cells.size());
    bool animating = false;
    for (const auto& reading : data.cells) {
        const QColor target = targetColor(reading);
        Cell cell{reading, target, {}, target, target, std::nullopt, {}, {}, {}};
        if (const auto old = previous.constFind(reading.id); old != previous.cend()) {
            const auto& prior = m_cells[*old];
            const auto previousValue = freshValue(prior.reading);
            const auto currentValue = freshValue(reading);
            const bool valueChanged = previousValue != currentValue;
            if (!scaleChanged && !formatChanged && !valueChanged) {
                cell.text = prior.text;
                cell.compactText = prior.compactText;
            }
            if (prior.reading.number == reading.number && prior.reading.name == reading.name) {
                cell.caption = prior.caption;
            }
            cell.painted = prior.painted;
            if (smooth && freshValue(reading) && freshValue(prior.reading)) {
                if (target == prior.target) {
                    cell.displayed = prior.displayed;
                    cell.start = prior.start;
                    cell.startedAt = prior.startedAt;
                } else if (prior.painted.isValid() && target != prior.painted) {
                    // A timer frame can still be waiting for its paint event.
                    cell.displayed = cell.start = prior.painted;
                    cell.startedAt = now;
                }
            } else if (geometryChanged) {
                cell.painted = {};
            }
            if (!geometryChanged && (prior.displayed != cell.displayed || prior.reading.status != reading.status
                || (showsValues && valueChanged)
                || (showsMissingWithoutScale && previousValue.has_value() != currentValue.has_value()))) {
                dirty += cellRect(next.size());
            }
        }
        animating |= cell.startedAt.has_value();
        next.append(std::move(cell));
    }
    m_cells = std::move(next);
    const auto oldLayout = m_layout;
    const bool valueWidthsChanged = !geometryChanged && visible
        && (valueWidth(false) != m_valueWidth || valueWidth(true) != m_compactValueWidth);
    if (geometryChanged || valueWidthsChanged) {
        rebuildLayout();
    }
    m_scheduler->setActive(this, animating);
    if (visible) {
        if (geometryChanged || valueWidthsChanged || oldLayout != m_layout) {
            update();
        } else if (!dirty.isEmpty()) {
            update(dirty);
        }
    }
}

bool HeatMapWidget::canAnimate() const
{
    const auto* surface = window()->windowHandle();
    return !m_suspended && isVisible() && !window()->isMinimized() && (!surface || surface->isExposed());
}

std::optional<double> HeatMapWidget::normalizedPosition(qsizetype index) const
{
    return normalizedPosition(m_cells.at(index).reading);
}

std::optional<double> HeatMapWidget::normalizedPosition(const HeatMapCell& cell) const
{
    const auto value = freshValue(cell);
    if (!value || !hasScale()) {
        return std::nullopt;
    }
    return normalizedScalePosition(cell.rawValue ? static_cast<long double>(*cell.rawValue) : *value, m_minimum, m_maximum);
}

QColor HeatMapWidget::targetColor(const HeatMapCell& cell) const
{
    const auto position = normalizedPosition(cell);
    return position ? scaleColor(*position) : m_neutral;
}

QColor HeatMapWidget::scaleColor(double fraction) const
{
    if (!m_gradient.isEmpty()) {
        return gradientColor(m_gradient, fraction);
    }
    if (!m_accent.isValid()) {
        return loadColor(fraction, m_dark);
    }
    return accentScaleColor(fraction, m_accent, m_dark);
}

QColor HeatMapWidget::displayedColor(qsizetype index) const
{
    return m_cells.at(index).displayed;
}

QString HeatMapWidget::valueText(qsizetype index) const
{
    const auto& cell = m_cells.at(index);
    if (cell.text.isNull()) {
        const auto value = freshValue(cell.reading);
        cell.text = value && cell.reading.rawValue ? locale().toString(*cell.reading.rawValue) + u' ' + m_unit
            : value ? SensorTreeModel::formatValue(*value, m_unit, locale(), m_decimalPlaces) : QStringLiteral("—");
    }
    return cell.text;
}

QString HeatMapWidget::cellToolTip(qsizetype index) const
{
    const auto& reading = m_cells.at(index).reading;
    auto value = reading.staleValue
        ? SensorTreeModel::formatValue(*reading.staleValue, m_unit, locale(), m_decimalPlaces) : valueText(index);
    if (reading.exactToolTip) {
        if (const auto exact = reading.staleValue ? reading.staleValue : freshValue(reading)) {
            value = locale().toString(*exact, 'g', QLocale::FloatingPointShortest) + u' ' + m_unit;
        }
    }
    auto text = QStringList{reading.name, value, statusLabel(reading.status)};
    if (reading.cpuPackage) {
        text.insert(1, QCoreApplication::translate("SystemTelemetrySource", "CPU package %1")
            .arg(locale().toString(*reading.cpuPackage)));
    }
    if (!reading.deviceIdentity.isEmpty()) {
        text.insert(1, reading.deviceIdentity);
    }
    if (legend() == Legend::Hidden) {
        text.append(scaleToolTip());
    }
    return text.join(u'\n');
}

bool HeatMapWidget::advanceAnimation()
{
    const bool visible = canAnimate();
    const auto now = m_clock.elapsed();
    const QEasingCurve easing(QEasingCurve::OutCubic);
    bool animating = false;
    QRegion dirty;
    for (qsizetype i = 0; i < m_cells.size(); ++i) {
        auto& cell = m_cells[i];
        if (!cell.startedAt) {
            continue;
        }
        const auto previous = cell.displayed;
        const auto elapsed = now - *cell.startedAt;
        if (!visible || elapsed >= durationMs) {
            cell.displayed = cell.target;
            cell.startedAt.reset();
        } else {
            const double progress = static_cast<double>(elapsed) / durationMs;
            cell.displayed = interpolateColor(cell.start, cell.target, static_cast<float>(easing.valueForProgress(progress)));
            animating = true;
        }
        if (visible && previous != cell.displayed) {
            dirty += cellRect(i);
        }
    }
    if (!dirty.isEmpty()) {
        update(dirty);
    }
    return animating;
}

void HeatMapWidget::finishAnimation()
{
    m_scheduler->setActive(this, false);
    for (auto& cell : m_cells) {
        cell.displayed = cell.target;
        cell.startedAt.reset();
    }
    if (canAnimate()) {
        update();
    }
}

void HeatMapWidget::hideEvent(QHideEvent* event)
{
    finishAnimation();
    for (auto& cell : m_cells) {
        cell.painted = {};
    }
    QWidget::hideEvent(event);
}

void HeatMapWidget::showEvent(QShowEvent* event)
{
    rebuildLayout();
    QWidget::showEvent(event);
}

QRect HeatMapWidget::cellRect(qsizetype index) const
{
    const auto& [columns, rows, gap, height, labels, legend] = m_layout;
    const int column = static_cast<int>(index % columns);
    const int row = static_cast<int>(index / columns);
    const auto edge = [gap](int slot, int extent, int count) {
        const int usable = extent - (count - 1) * gap;
        return static_cast<int>(static_cast<qint64>(slot) * usable / count) + slot * gap;
    };
    const auto area = contentsRect();
    const int x = edge(column, area.width(), columns);
    const int y = edge(row, height, rows);
    return {area.x() + x, area.y() + y, edge(column + 1, area.width(), columns) - x - gap,
                                      edge(row + 1, height, rows) - y - gap};
}

QFont HeatMapWidget::numberFont() const
{
    auto result = font();
    if (QFontInfo(result).pixelSize() > compactNumberPixels) {
        result.setPixelSize(compactNumberPixels);
    }
    result.setBold(true);
    return result;
}

const QString& HeatMapWidget::shortLabel(const Cell& cell) const
{
    if (cell.caption.isNull()) {
        cell.caption = cell.reading.number ? locale().toString(*cell.reading.number) : cell.reading.name;
    }
    return cell.caption;
}

QString HeatMapWidget::compactValueText(qsizetype index) const
{
    if (m_decimalPlaces || m_unit == u"°C" || m_unit == u"W" || m_cells.at(index).reading.rawValue) {
        return valueText(index);
    }
    const auto& cell = m_cells.at(index);
    if (cell.compactText.isNull()) {
        const auto value = freshValue(cell.reading);
        cell.compactText = value ? SensorTreeModel::formatValue(*value, m_unit, locale(), 0) : QStringLiteral("—");
    }
    return cell.compactText;
}

bool HeatMapWidget::hasScale() const
{
    return m_scaleConfirmed && std::isfinite(m_minimum) && std::isfinite(m_maximum) && m_minimum < m_maximum;
}

QString HeatMapWidget::legendLabel(double fraction) const
{
    const double value = static_cast<double>(std::lerp(m_minimum, m_maximum, static_cast<long double>(fraction)));
    if (m_unit == u"%" || std::trunc(value) == value) {
        return SensorTreeModel::formatValue(value, m_unit, locale(), 0);
    }
    if (m_unit == u"°C" || m_unit == u"W") {
        return locale().toString(value, 'g', 12) + u' ' + m_unit;
    }
    return SensorTreeModel::formatValue(value, m_unit, locale(), 3);
}

QString HeatMapWidget::rangeLabel() const
{
    if (!hasScale()) {
        return tr("Scale unavailable");
    }
    const auto& labels = legendText().labels;
    auto lower = labels.front();
    if (!m_unit.isEmpty()) {
        lower.chop(m_unit.size() + 1);
    }
    return lower + u'–' + labels.back();
}

QString HeatMapWidget::scaleToolTip() const
{
    return m_adaptiveScale && hasScale()
        ? rangeLabel() + u'\n' + tr("Adaptive scale based on this session’s readings.")
        : rangeLabel();
}

HeatMapWidget::PaintMetrics::PaintMetrics(const HeatMapWidget& widget)
    : valueFont(boldFont(widget.font())), smallFont(widget.numberFont()), bold(valueFont, &widget),
      small(smallFont, &widget), dashWidth(textWidth(small, QStringLiteral("—")))
{
}

const HeatMapWidget::PaintMetrics& HeatMapWidget::paintMetrics() const
{
    if (!m_metrics) {
        m_metrics.emplace(*this);
    }
    return *m_metrics;
}

const HeatMapWidget::LegendText& HeatMapWidget::legendText() const
{
    if (!m_legendText) {
        auto& legend = m_legendText.emplace();
        const auto& small = paintMetrics().small;
        int maxWidth = 0;
        for (size_t i = 0; i < legendStops.size(); ++i) {
            legend.labels[i] = legendLabel(legendStops[i]);
            legend.advances[i] = small.horizontalAdvance(legend.labels[i]);
            maxWidth = std::max(maxWidth, textWidth(small, legend.labels[i]));
        }
        legend.leftWidth = textWidth(small, legend.labels.front());
        legend.rightWidth = textWidth(small, legend.labels.back());
        legend.fullWidth = static_cast<int>(legendStops.size()) * (maxWidth + 4);
    }
    return *m_legendText;
}

int HeatMapWidget::scaleValueWidth(bool compact) const
{
    const auto& bold = paintMetrics().bold;
    const auto precision = m_decimalPlaces ? m_decimalPlaces
        : compact && m_unit != u"°C" && m_unit != u"W" ? std::optional{0} : std::nullopt;
    const auto width = [&](double value) {
        return textWidth(bold, SensorTreeModel::formatValue(value, m_unit, locale(), precision));
    };
    int result = std::max({textWidth(bold, QStringLiteral("—")), width(static_cast<double>(m_minimum)), width(static_cast<double>(m_maximum))});
    if (hasScale()) {
        // Reserve width for every digit at the largest magnitude inside the scale.
        const auto magnitude = static_cast<double>(std::max(std::abs(m_minimum), std::abs(m_maximum)));
        const auto basis = SensorTreeModel::formatValue(m_minimum < 0 ? -magnitude : magnitude, m_unit, locale(),
                                                       m_unit == u"W" ? std::optional{3} : precision);
        for (int digit = 0; digit < 10; ++digit) {
            auto widest = basis;
            const auto glyph = locale().toString(digit);
            for (qsizetype i = 0; i < widest.size() - m_unit.size(); ++i) {
                if (widest[i].isDigit() && glyph.size() == 1) {
                    widest[i] = glyph.front();
                }
            }
            result = std::max(result, textWidth(bold, widest));
        }
    }
    return result;
}

int HeatMapWidget::valueWidth(bool compact) const
{
    auto& cached = m_scaleValueWidths[compact];
    if (!cached) {
        cached = scaleValueWidth(compact);
    }
    int result = *cached;
    const auto& bold = paintMetrics().bold;
    for (qsizetype i = 0; i < m_cells.size(); ++i) {
        if (const auto value = freshValue(m_cells[i].reading);
            value && (!hasScale() || *value < m_minimum || *value > m_maximum)) {
            result = std::max(result, textWidth(bold, compact ? compactValueText(i) : valueText(i)));
        }
    }
    return result;
}

void HeatMapWidget::rebuildLayout()
{
    if (m_cells.isEmpty()) {
        m_layout = {};
        return;
    }
    const int count = static_cast<int>(m_cells.size());
    const auto& metrics = paintMetrics();
    const auto& [valueFont, smallFont, bold, small, dashWidth] = metrics;
    int nameWidth = 0;
    int shortWidth = 0;
    int smallWidth = 0;
    for (const auto& cell : std::as_const(m_cells)) {
        nameWidth = std::max(nameWidth, textWidth(bold, cell.reading.name));
        const auto& text = shortLabel(cell);
        shortWidth = std::max(shortWidth, textWidth(bold, text));
        smallWidth = std::max(smallWidth, textWidth(small, text));
    }
    if (m_decimalPlaces || m_unit == u"°C" || m_unit == u"W") {
        smallWidth = std::max(smallWidth, dashWidth);
    }
    // Keep enough room for the current readings, including those beyond the scale.
    m_valueWidth = valueWidth(false);
    m_compactValueWidth = valueWidth(true);
    const int twoLines = 2 * bold.height() + 2 * textInset;
    const auto area = contentsRect();
    const int width = area.width();
    const int maximumColumns = std::min(count, width);
    const int fixedColumns = std::clamp(m_fixedColumns, 0, std::max(0, maximumColumns));
    const auto& legend = legendText();
    const int fullLegendWidth = legend.fullWidth;
    const int compactLegendWidth = legend.leftWidth + legend.rightWidth + 16;
    const auto legendSpace = [&](Legend legend) {
        if (legend == Legend::Full) {
            return legendGap + legendHeight + 2 + small.height();
        }
        return legend == Legend::Compact ? legendGap + std::max(legendHeight, small.height()) : 0;
    };
    const auto find = [&](LabelFormat labels, Legend legend, int gap, int minWidth, int minHeight)
        -> std::optional<Grid> {
        const int height = area.height() - legendSpace(legend);
        std::optional<Grid> best;
        std::tuple<qint64, int, int> bestScore{};
        const int last = fixedColumns > 0 ? fixedColumns : maximumColumns;
        for (int columns = std::max(1, fixedColumns); columns <= last; ++columns) {
            const int rows = 1 + (count - 1) / columns;
            const int w = (width - (columns - 1) * gap) / columns;
            const int h = (height - (rows - 1) * gap) / rows;
            if (w < minWidth || h < minHeight) {
                continue;
            }
            // Prefer the largest minimum cell area, then the squarer shape and fewer empty slots.
            const auto score = std::tuple{static_cast<qint64>(w) * h, std::min(w, h), -(rows * columns - count)};
            if (!best || score > bestScore) {
                bestScore = score;
                best = Grid{columns, rows, gap, height, labels, legend};
            }
        }
        return best;
    };
    for (const auto labels : {LabelFormat::NameAndValue, LabelFormat::NumberAndValue, LabelFormat::Number}) {
        const bool numbersOnly = labels == LabelFormat::Number;
        const int minimumWidth = numbersOnly ? smallWidth + 2 : 2 * textInset
            + (labels == LabelFormat::NameAndValue ? std::max(m_valueWidth, nameWidth) : std::max(m_compactValueWidth, shortWidth));
        const int minimumHeight = numbersOnly ? small.height() + 2 : twoLines;
        for (const auto legend : {Legend::Full, Legend::Compact, Legend::Hidden}) {
            if ((!hasScale() && legend != Legend::Hidden) || (legend == Legend::Full && width < fullLegendWidth)
                || (legend == Legend::Compact && width < compactLegendWidth)) {
                continue;
            }
            if (const auto grid = find(labels, legend, numbersOnly ? 1 : cellGap, minimumWidth, minimumHeight)) {
                m_layout = *grid;
                m_cellLabelWidth = numbersOnly ? std::max(smallWidth, dashWidth)
                    : labels == LabelFormat::NameAndValue ? nameWidth : shortWidth;
                return;
            }
        }
    }
    // Keep the palette visible if there is room for the compact legend and distinct swatches.
    if (hasScale() && width >= compactLegendWidth) {
        if (const auto grid = find(LabelFormat::Color, Legend::Compact, 1, 4, 4)) {
            m_layout = *grid;
            return;
        }
    }
    // Keep every cell and its tooltip, using a one-pixel gap when possible.
    for (const int gap : {1, 0}) {
        if (const auto grid = find(LabelFormat::Color, Legend::Hidden, gap, 1, 1)) {
            m_layout = *grid;
            return;
        }
    }
    const int columns = fixedColumns > 0 ? fixedColumns : std::max(1, width);
    m_layout = Grid{columns, 1 + (count - 1) / columns,
                    0, area.height(), LabelFormat::Color, Legend::Hidden};
}

void HeatMapWidget::resizeEvent(QResizeEvent* event)
{
    rebuildLayout();
    QWidget::resizeEvent(event);
}

void HeatMapWidget::changeEvent(QEvent* event)
{
    QWidget::changeEvent(event);
    const auto type = event->type();
    if (type == QEvent::FontChange || type == QEvent::ApplicationFontChange || type == QEvent::StyleChange
        || type == QEvent::LocaleChange || type == QEvent::LanguageChange) {
        m_metrics.reset();
        m_legendText.reset();
        m_scaleValueWidths = {};
        if (type == QEvent::LocaleChange || type == QEvent::LanguageChange) {
            for (auto& cell : m_cells) {
                cell.text.clear();
                cell.compactText.clear();
                cell.caption.clear();
            }
        }
        setAccessibleDescription(rangeLabel());
        rebuildLayout();
        update();
    }
}

void HeatMapWidget::paintLegend(QPainter& painter) const
{
    if (legend() == Legend::Hidden) {
        return;
    }
    // Legend labels are numeric values with units, independent of UI direction.
    painter.save();
    painter.setLayoutDirection(Qt::LeftToRight);
    const auto& metrics = paintMetrics().small;
    const auto& text = legendText();
    const bool full = legend() == Legend::Full;
    const int leftLabel = text.leftWidth;
    const int rightLabel = text.rightWidth;
    const auto area = contentsRect();
    const int left = area.left() + (full ? (leftLabel + 1) / 2 : leftLabel + 4);
    const int right = area.left() + area.width() - (full ? (rightLabel + 1) / 2 : rightLabel + 4);
    const int top = area.top() + m_layout.height + legendGap;
    const int y = full ? top : top + (metrics.height() - legendHeight) / 2;
    QLinearGradient gradient(left, y, right, y);
    painter.setPen(m_text);
    for (size_t i = 0; i < legendStops.size(); ++i) {
        const auto fraction = legendStops[i];
        gradient.setColorAt(fraction, scaleColor(fraction));
        if (full) {
            const auto x = std::lerp(static_cast<double>(left), static_cast<double>(right), fraction);
            painter.drawText(QPointF(x - text.advances[i] / 2.0, y + legendHeight + 2 + metrics.ascent()), text.labels[i]);
        }
    }
    painter.setPen(Qt::NoPen);
    painter.setBrush(gradient);
    painter.drawRoundedRect(QRectF(left, y, right - left, legendHeight), legendHeight / 2.0, legendHeight / 2.0);
    painter.setPen(m_text);
    if (!full) {
        painter.drawText(area.left(), top + metrics.ascent(), text.labels.front());
        painter.drawText(area.left() + area.width() - rightLabel, top + metrics.ascent(), text.labels.back());
    }
    painter.restore();
}

void HeatMapWidget::paintEvent(QPaintEvent* event)
{
    QPainter painter(this);
    if (m_cells.isEmpty()) {
        painter.setPen(m_text);
        painter.drawText(rect(), Qt::AlignCenter | Qt::TextWordWrap, m_emptyText);
        return;
    }
    const auto& [valueFont, smallFont, bold, small, dashWidth] = paintMetrics();
    const auto labels = labelFormat();
    const bool twoLines = labels >= LabelFormat::NumberAndValue;
    const auto minimumCell = cellRect(0);
    const int textBoxWidth = qRound(minimumCell.width() * cellTextWidthFraction);
    const int textBoxHeight = minimumCell.height() - 2 * textInset;
    const int labelWidth = labels == LabelFormat::Color ? dashWidth : m_cellLabelWidth;
    const auto captionFont = fitCellFont(twoLines ? valueFont : smallFont, labelWidth, textBoxWidth,
                                         twoLines ? textBoxHeight / 2 : textBoxHeight, 1, *this);
    const QFontMetrics captionMetrics(captionFont, this);
    const int captionHeight = captionMetrics.height();
    const int reservedWidth = labels == LabelFormat::NameAndValue ? m_valueWidth : m_compactValueWidth;
    const auto readingFont = twoLines ? fitCellFont(valueFont, reservedWidth, textBoxWidth, textBoxHeight - captionHeight, 3, *this)
                                      : captionFont;
    const QFontMetrics readingMetrics(readingFont, this);
    const int valueHeight = readingMetrics.height();
    painter.setRenderHint(QPainter::Antialiasing);
    for (qsizetype i = 0; i < m_cells.size(); ++i) {
        const auto bounds = cellRect(i);
        if (!event->region().intersects(bounds)) {
            continue;
        }
        auto& cell = m_cells[i];
        if (bounds.width() >= 6 && bounds.height() >= 6) {
            const qreal radius = std::min({cellRadius, bounds.width() / 4.0, bounds.height() / 4.0});
            painter.setPen(Qt::NoPen);
            painter.setBrush(cell.displayed);
            painter.drawRoundedRect(QRectF(bounds), radius, radius);
        } else {
            painter.fillRect(bounds, cell.displayed);
        }
        cell.painted = cell.displayed;
        painter.setPen(relativeLuminance(cell.displayed) < m_whiteInkCutoff ? QColor(Qt::white) : m_cellInk);
        painter.setFont(captionFont);
        const bool unavailable = (cell.reading.exactToolTip || m_decimalPlaces || m_unit == u"°C" || m_unit == u"W")
            && !freshValue(cell.reading);
        if (labels == LabelFormat::Color) {
            if (unavailable && dashWidth <= bounds.width() && small.height() <= bounds.height()) {
                painter.drawText(bounds, Qt::AlignCenter | Qt::TextForceLeftToRight, valueText(i));
            }
            continue;
        }
        if (labels == LabelFormat::Number) {
            painter.drawText(bounds, Qt::AlignCenter | (unavailable ? Qt::TextForceLeftToRight : 0),
                             unavailable ? valueText(i) : shortLabel(cell));
        } else {
            const auto& title = labels == LabelFormat::NameAndValue ? cell.reading.name : shortLabel(cell);
            const int top = bounds.y() + (bounds.height() - captionHeight - valueHeight) / 2;
            const QRect caption(bounds.x(), top, bounds.width(), captionHeight);
            painter.drawText(caption, Qt::AlignCenter, title);
            const auto text = labels == LabelFormat::NameAndValue ? valueText(i) : compactValueText(i);
            const int width = textWidth(readingMetrics, text);
            painter.setFont(width > textBoxWidth ? fitCellFont(readingFont, width, textBoxWidth, valueHeight, 1, *this)
                                                 : readingFont);
            painter.drawText(QRect(bounds.x(), caption.bottom() + 1, bounds.width(), valueHeight),
                             Qt::AlignCenter | Qt::TextForceLeftToRight, text);
        }
    }
    const int legendTop = contentsRect().top() + m_layout.height;
    if (legend() != Legend::Hidden && event->region().intersects(QRect(0, legendTop, width(), height() - legendTop))) {
        painter.setFont(smallFont);
        paintLegend(painter);
    }
}

bool HeatMapWidget::event(QEvent* event)
{
    if (event->type() == QEvent::DevicePixelRatioChange || event->type() == QEvent::ScreenChangeInternal) {
        const bool handled = QWidget::event(event);
        m_metrics.reset();
        m_legendText.reset();
        m_scaleValueWidths = {};
        rebuildLayout();
        update();
        return handled;
    }
    if (event->type() == QEvent::ToolTip) {
        const auto* help = static_cast<QHelpEvent*>(event);
        for (qsizetype i = 0; i < m_cells.size(); ++i) {
            if (const auto bounds = cellRect(i); bounds.contains(help->pos())) {
                const auto tip = cellToolTip(i).toHtmlEscaped().replace(u'\n', QStringLiteral("<br>"));
                QToolTip::showText(help->globalPos(), tip, this, bounds);
                return true;
            }
        }
        if (!m_cells.isEmpty() && (legend() == Legend::Hidden || help->pos().y() >= contentsRect().top() + m_layout.height)) {
            const auto tip = scaleToolTip().toHtmlEscaped().replace(u'\n', QStringLiteral("<br>"));
            QToolTip::showText(help->globalPos(), tip, this);
        } else {
            QToolTip::hideText();
        }
        return true;
    }
    return QWidget::event(event);
}
}
