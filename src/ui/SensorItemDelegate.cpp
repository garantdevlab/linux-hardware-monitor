#include "ui/SensorItemDelegate.h"
#include "ui/SensorIcons.h"
#include "ui/SensorTreeView.h"
#include "ui/UiTheme.h"
#include "ui/TextDirection.h"
#include "models/SensorPanelModel.h"
#include "models/SensorTreeModel.h"
#include "core/SensorThresholds.h"
#include "core/SensorTypes.h"

#include <QApplication>
#include <QCache>
#include <QHash>
#include <QHelpEvent>
#include <QTextDocumentFragment>
#include <QToolTip>
#include <QPainter>
#include <QPainterPath>
#include <QStyleOptionViewItem>
#include <cmath>
#include <memory>

namespace {
constexpr int sectionContentInset = 6; // Logical pixels, applied to the sensor name and icon.
constexpr int favoriteIconGap = 3;

QModelIndex sourceIndex(const QModelIndex& index)
{
    // A continuation pane can project nested rows as roots.
    const auto* panel = qobject_cast<const QAbstractProxyModel*>(index.model());
    return panel ? panel->mapToSource(index) : index;
}

enum class ColoredIcon {
    Temperature, Voltage, Power, Frequency, Utilization, Fan, Performance, Bus,
    Current, Memory, MemoryTimings, StorageSmart, StorageIo, Humidity, Information, Error, Favorite, None
};

ColoredIcon coloredIconFor(const QModelIndex& index, lhm::SensorKind kind, bool sectionHeading)
{
    using Kind = lhm::SensorKind;
    const auto id = index.data(lhm::SensorTreeModel::SensorIdRole).value<lhm::SensorId>();
    QString groupKey;
    QStringView quantity = id.quantity;
    if (sectionHeading) {
        // Nested group keys end with the same quantity used by their readings.
        groupKey = index.data(lhm::SensorTreeModel::GroupIdRole).toString();
        quantity = QStringView(groupKey).sliced(groupKey.lastIndexOf(QLatin1Char('/')) + 1);
    }
    if (quantity == u"cppc-performance" || quantity == u"gpu-performance") {
        return ColoredIcon::Performance;
    }
    if (quantity == u"gpu-pcie") {
        return ColoredIcon::Bus;
    }
    if (quantity == u"current") {
        return ColoredIcon::Current;
    }
    if (quantity == u"humidity") {
        return ColoredIcon::Humidity;
    }
    if (quantity == u"storage-smart") {
        return id.channel == u"SmartTemperature" ? ColoredIcon::Temperature : ColoredIcon::StorageSmart;
    }
    if (quantity == u"storage-activity") {
        return id.channel == u"busy" ? ColoredIcon::Utilization : ColoredIcon::StorageIo;
    }
    if (quantity == u"memory-timings" || quantity == u"memory-secondary-timings") {
        return kind == Kind::Frequency ? ColoredIcon::Frequency : ColoredIcon::MemoryTimings;
    }
    switch (kind) {
    case Kind::Temperature: return ColoredIcon::Temperature;
    case Kind::Voltage: return ColoredIcon::Voltage;
    case Kind::Power: return ColoredIcon::Power;
    case Kind::Frequency: return ColoredIcon::Frequency;
    case Kind::Load: return ColoredIcon::Utilization;
    case Kind::Fan: return ColoredIcon::Fan;
    case Kind::Memory: return ColoredIcon::Memory;
    case Kind::Drive: return ColoredIcon::None;
    case Kind::Information: return ColoredIcon::Information;
    }
    return ColoredIcon::None;
}

const auto& coloredIcons(int extent)
{
    constexpr std::array files{
        "sensor_temperature.png", "sensor_voltage.png", "sensor_power.png", "sensor_frequency.png",
        "sensor_utilization.png", "sensor_fan.png", "sensor_performance.png", "sensor_bus.png",
        "sensor_current.png", "sensor_memory.png", "sensor_memory_timings.png", "sensor_storage_smart.png",
        "sensor_storage_io.png", "sensor_humidity.png", "sensor_information.png", "error.png", "star.png",
    };
    static_assert(files.size() == static_cast<std::size_t>(ColoredIcon::None));
    static QHash<int, std::array<QIcon, files.size()>> cache;
    if (const auto cached = cache.constFind(extent); cached != cache.cend()) {
        return cached.value();
    }

    std::array<QIcon, files.size()> icons;
    for (std::size_t i = 0; i < files.size(); ++i) {
        const QPixmap source(QStringLiteral(":/sensor-icons/") + QLatin1StringView(files[i]));
        if (source.isNull()) {
            continue;
        }
        for (const int scale : {1, 2, 3, 4}) {
            auto pixmap = source.scaled(extent * scale, extent * scale, Qt::KeepAspectRatio, Qt::SmoothTransformation);
            pixmap.setDevicePixelRatio(scale);
            // Supplying each mode prevents the style from synthesizing a tinted variant.
            for (const auto mode : {QIcon::Normal, QIcon::Active, QIcon::Selected, QIcon::Disabled}) {
                icons[i].addPixmap(pixmap, mode);
            }
        }
    }
    return cache.insert(extent, std::move(icons)).value();
}

QColor mixed(const QColor& base, const QColor& accent, int amount)
{
    return QColor((base.red() * (100 - amount) + accent.red() * amount) / 100,
                  (base.green() * (100 - amount) + accent.green() * amount) / 100,
                  (base.blue() * (100 - amount) + accent.blue() * amount) / 100);
}

// Small item symbols, rasterized only when appearance changes.
// Both normal/selected colors and 1x/2x sizes are cached by QIcon, not by cells.
QIcon makeIcon(int extent, const auto& draw)
{
    QIcon icon;
    for (auto mode : {QIcon::Normal, QIcon::Selected}) {
        for (int scale : {1, 2}) {
            QPixmap pixmap(extent * scale, extent * scale);
            pixmap.setDevicePixelRatio(scale);
            pixmap.fill(Qt::transparent);
            QPainter p(&pixmap);
            p.setRenderHint(QPainter::Antialiasing);
            p.scale(static_cast<double>(extent) / 16.0, static_cast<double>(extent) / 16.0);
            draw(p, mode);
            p.end();
            icon.addPixmap(pixmap, mode);
        }
    }
    return icon;
}

QIcon makeSensorIcon(int kind, int extent, const QPalette& palette)
{
    return makeIcon(extent, [&](QPainter& p, QIcon::Mode mode) {
        const QColor ink = palette.color(mode == QIcon::Selected ? QPalette::HighlightedText : QPalette::Text);
        p.setPen(QPen(ink, 1.3, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        using Kind = lhm::SensorKind;
        switch (static_cast<Kind>(kind)) {
        case Kind::Temperature:
            p.drawRoundedRect(QRectF(6, 1.5, 4, 9), 2, 2);
            p.setBrush(ink);
            p.drawEllipse(QPointF(8, 11.5), 3, 3);
            p.drawLine(QPointF(8, 5), QPointF(8, 10));
            break;
        case Kind::Voltage: {
            QPainterPath path;
            path.moveTo(3, 3); path.lineTo(8, 13); path.lineTo(13, 3);
            p.drawPath(path);
            break;
        }
        case Kind::Power: {
            QPolygonF bolt{QPointF(9, 1), QPointF(3, 9), QPointF(7, 9),
                           QPointF(6, 15), QPointF(13, 6), QPointF(9, 6)};
            p.setBrush(ink); p.drawPolygon(bolt);
            break;
        }
        case Kind::Frequency: {
            QPainterPath path;
            path.moveTo(1, 9); path.cubicTo(4, 9, 3, 3, 6, 3);
            path.cubicTo(9, 3, 7, 13, 10, 13); path.cubicTo(13, 13, 12, 7, 15, 7);
            p.drawPath(path);
            break;
        }
        case Kind::Load:
            p.setBrush(ink);
            p.drawRect(QRectF(2, 10, 2, 4)); p.drawRect(QRectF(7, 6, 2, 8));
            p.drawRect(QRectF(12, 2, 2, 12));
            break;
        case Kind::Fan:
            p.translate(8, 8);
            for (int blade = 0; blade < 3; ++blade) {
                p.drawEllipse(QRectF(0, -6, 4, 6)); p.rotate(120);
            }
            p.setBrush(ink); p.drawEllipse(QPointF(0, 0), 1.5, 1.5);
            break;
        case Kind::Memory:
            p.drawRect(QRectF(4, 4, 8, 8));
            for (int pin : {5, 8, 11}) {
                p.drawLine(pin, 1, pin, 3); p.drawLine(pin, 13, pin, 15);
                p.drawLine(1, pin, 3, pin); p.drawLine(13, pin, 15, pin);
            }
            break;
        case Kind::Drive:
            p.drawRoundedRect(QRectF(2, 3, 12, 10), 2, 2);
            p.drawLine(3, 9, 13, 9); p.drawPoint(11, 11);
            break;
        case Kind::Information:
            p.drawEllipse(QRectF(2, 2, 12, 12));
            p.drawPoint(8, 5); p.drawLine(8, 8, 8, 11);
            break;
        }
    });
}

struct StandardIconStyle {
    int extent;
    quint64 text;
    quint64 highlightedText;

    friend bool operator==(const StandardIconStyle&, const StandardIconStyle&) = default;

    friend size_t qHash(const StandardIconStyle& style, size_t seed = 0) noexcept
    {
        return qHashMulti(seed, style.extent, style.text, style.highlightedText);
    }
};

constexpr auto sensorKindCount = static_cast<std::size_t>(lhm::SensorKind::Information) + 1;

const auto& standardIcons(int extent, const QPalette& palette)
{
    using Icons = std::array<QIcon, sensorKindCount>;
    static QCache<StandardIconStyle, Icons> cache(32);
    const StandardIconStyle style{extent, palette.color(QPalette::Text).rgba64(),
                                  palette.color(QPalette::HighlightedText).rgba64()};
    if (const auto* icons = cache.object(style)) {
        return *icons;
    }
    auto icons = std::make_unique<Icons>();
    for (std::size_t i = 0; i < icons->size(); ++i) {
        (*icons)[i] = makeSensorIcon(static_cast<int>(i), extent, palette);
    }
    const auto& result = *icons;
    cache.insert(style, icons.release());
    return result;
}

QIcon makeFavoriteStar(int extent, const QPalette& palette)
{
    return makeIcon(extent, [&](QPainter& painter, QIcon::Mode mode) {
        painter.setPen(Qt::NoPen);
        painter.setBrush(palette.color(mode == QIcon::Selected ? QPalette::HighlightedText : QPalette::Text));
        painter.drawPolygon(QPolygonF{{8, 0.8}, {10.1, 5.4}, {15.2, 6.1}, {11.5, 9.7}, {12.3, 14.7},
                                     {8, 12.2}, {3.7, 14.7}, {4.5, 9.7}, {0.8, 6.1}, {5.9, 5.4}});
    });
}

double luminance(const QColor& color)
{
    const auto linear = [](double channel) {
        return channel <= 0.04045 ? channel / 12.92 : std::pow((channel + 0.055) / 1.055, 2.4);
    };
    return 0.2126 * linear(color.redF()) + 0.7152 * linear(color.greenF()) + 0.0722 * linear(color.blueF());
}

QColor contrastInk(double background)
{
    return background < 0.179 ? QColor(Qt::white) : QColor(Qt::black);
}

QColor warningAccent(QColor accent, QColor background)
{
    const double backdrop = luminance(background);
    const auto ink = contrastInk(backdrop);
    for (int amount = 0; amount < 100; amount += 10) {
        const auto candidate = mixed(accent, ink, amount);
        const double foreground = luminance(candidate);
        // Leave a margin for alternating and hovered backgrounds.
        if ((qMax(foreground, backdrop) + 0.05) / (qMin(foreground, backdrop) + 0.05) >= 3.5) {
            return candidate;
        }
    }
    return ink;
}

using WarningLevel = lhm::SensorWarningLevel;

QIcon makeWarningIcon(WarningLevel level, QColor accent, bool historical, int extent, const QPalette& palette)
{
    QPainterPath outline;
    switch (level) {
    case WarningLevel::Warning:
        outline.addPolygon({{8, 2}, {14.3, 13.5}, {1.7, 13.5}});
        break;
    case WarningLevel::Critical:
        outline.addPolygon({{5, 1.6}, {11, 1.6}, {14.4, 5}, {14.4, 11},
                            {11, 14.4}, {5, 14.4}, {1.6, 11}, {1.6, 5}});
        break;
    case WarningLevel::HardwareAlarm:
        outline.moveTo(2.2, 11.8);
        outline.lineTo(4, 9);
        outline.lineTo(4, 6.3);
        outline.cubicTo(4, 0.4, 12, 0.4, 12, 6.3);
        outline.lineTo(12, 9);
        outline.lineTo(13.8, 11.8);
        break;
    case WarningLevel::SensorFault:
        outline.addPolygon({{8, 1.5}, {14.5, 8}, {8, 14.5}, {1.5, 8}});
        break;
    case WarningLevel::Unknown:
    case WarningLevel::Normal:
        return {};
    }
    outline.closeSubpath();

    const auto normal = warningAccent(accent, palette.color(QPalette::Base));
    const auto selected = warningAccent(accent, palette.color(QPalette::Highlight));
    return makeIcon(extent, [&](QPainter& p, QIcon::Mode mode) {
        const auto color = mode == QIcon::Selected ? selected : normal;
        p.setPen(QPen(color, 1.5, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        if (!historical) {
            p.setBrush(color);
        }
        p.drawPath(outline);

        if (level == WarningLevel::HardwareAlarm) {
            p.drawLine(QPointF(7.1, 14), QPointF(8.9, 14));
            return;
        }
        p.setPen(QPen(historical ? color : contrastInk(luminance(color)), 1.5, Qt::SolidLine, Qt::RoundCap));
        if (level == WarningLevel::SensorFault) {
            p.drawLine(QPointF(6.2, 6.2), QPointF(9.8, 9.8));
            p.drawLine(QPointF(9.8, 6.2), QPointF(6.2, 9.8));
        } else {
            p.drawLine(QPointF(8, 5.6), QPointF(8, 8.6));
            p.drawPoint(QPointF(8, 10.8));
        }
    });
}
}

namespace lhm {
QIcon sensorIconFor(const QModelIndex& sourceIndex, const QPalette& palette, int extent, SensorIconSet set)
{
    if (!sourceIndex.isValid() || sourceIndex.column() != SensorTreeModel::Sensor || extent <= 0) {
        return {};
    }
    const bool sectionHeading = sourceIndex.data(SensorTreeModel::ComponentRole).toBool();
    if (sectionHeading && !sourceIndex.parent().isValid()) {
        return {};
    }
    const auto kind = sourceIndex.data(SensorTreeModel::KindRole);
    const auto kindIndex = static_cast<std::size_t>(kind.toInt());
    if (!kind.isValid() || kindIndex >= sensorKindCount) {
        return {};
    }
    if (set == SensorIconSet::Colored) {
        const auto colored = static_cast<std::size_t>(
            coloredIconFor(sourceIndex, static_cast<SensorKind>(kindIndex), sectionHeading));
        const auto& icons = coloredIcons(extent);
        if (colored < icons.size() && !icons[colored].isNull()) {
            return icons[colored];
        }
    }
    return standardIcons(extent, palette)[kindIndex];
}

SensorItemDelegate::SensorItemDelegate(SensorTreeView* view)
    : QStyledItemDelegate(view), m_view(view)
{
}

void SensorItemDelegate::setAppearance(const SensorTableMetrics& metrics, const QPalette& palette)
{
    m_rowHeight = metrics.rowHeight;
    m_indentation = metrics.indentation;
    m_iconExtent = metrics.iconExtent;
    if (m_iconSet == SensorIconSet::Colored) {
        m_coloredIcons = coloredIcons(m_iconExtent);
    }
    m_iconPalette = palette;
    standardIcons(m_iconExtent, m_iconPalette);
    m_standardStar = makeFavoriteStar(m_iconExtent, palette);
    m_favoriteDecorations = {};
    const std::array accents{QColor(231, 141, 21), QColor(231, 71, 80), QColor(161, 87, 205), QColor(19, 125, 144)};
    for (std::size_t i = 0; i < m_warningIcons.size(); ++i) {
        const auto level = static_cast<WarningLevel>(static_cast<int>(WarningLevel::Warning) + static_cast<int>(i));
        m_warningIcons[i] = makeWarningIcon(level, accents[i], false, metrics.iconExtent, palette);
        if (i < m_historicalWarningIcons.size()) {
            m_historicalWarningIcons[i] = makeWarningIcon(level, accents[i], true, metrics.iconExtent, palette);
        }
    }
}

bool SensorItemDelegate::setVisualOptions(bool rowHover, bool sensorIcons, SensorIconSet iconSet)
{
    const bool changed = rowHover != m_rowHover || sensorIcons != m_sensorIcons || iconSet != m_iconSet;
    if (iconSet != m_iconSet && iconSet == SensorIconSet::Colored) {
        m_coloredIcons = coloredIcons(m_iconExtent);
    }
    if (iconSet != m_iconSet) {
        m_favoriteDecorations = {};
    }
    m_rowHover = rowHover;
    m_sensorIcons = sensorIcons;
    m_iconSet = iconSet;
    return changed;
}

void SensorItemDelegate::setHoveredIndex(const QModelIndex& index)
{
    m_hovered = index;
}

int SensorItemDelegate::extraNameInset(const QModelIndex& index) const
{
    if (index.column() != SensorTreeModel::Sensor) {
        return 0;
    }
    const int projectedInset = m_indentation * index.data(SensorPanelModel::ExtraIndentRole).toInt();
    const auto source = sourceIndex(index);
    const bool sectionReading = source.parent().parent().isValid()
        && !source.data(SensorTreeModel::ComponentRole).toBool();
    return projectedInset + (sectionReading ? sectionContentInset : 0);
}

void SensorItemDelegate::paint(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const
{
    if (m_view && index.column() == SensorTreeModel::Current) {
        auto adjusted = option;
        initStyleOption(&adjusted, index);
        const int amount = m_view->valueFlashAmount(index, adjusted.text,
                                                    adjusted.state.testFlag(QStyle::State_Selected));
        if (amount > 0) {
            const auto base = adjusted.backgroundBrush.style() == Qt::NoBrush
                ? adjusted.palette.color(adjusted.features.testFlag(QStyleOptionViewItem::Alternate)
                    ? QPalette::AlternateBase : QPalette::Base)
                : adjusted.backgroundBrush.color();
            adjusted.backgroundBrush = mixed(base, adjusted.palette.color(QPalette::Highlight), amount);
        }
        const auto* style = adjusted.widget ? adjusted.widget->style() : QApplication::style();
        style->drawControl(QStyle::CE_ItemViewItem, &adjusted, painter, adjusted.widget);
        return;
    }

    const int nameInset = extraNameInset(index);
    if (nameInset == 0) {
        QStyledItemDelegate::paint(painter, option, index);
        return;
    }
    auto adjusted = option;
    const int inset = qMin(option.rect.width(), nameInset);
    if (option.direction == Qt::RightToLeft) {
        adjusted.rect.adjust(0, 0, -inset, 0);
    } else {
        adjusted.rect.adjust(inset, 0, 0, 0);
    }
    QStyledItemDelegate::paint(painter, adjusted, index);
}

QSize SensorItemDelegate::sizeHint(const QStyleOptionViewItem& option, const QModelIndex& index) const
{
    auto size = QStyledItemDelegate::sizeHint(option, index);
    size.setHeight(m_rowHeight);
    size.rwidth() += extraNameInset(index);
    return size;
}

void SensorItemDelegate::addFavoriteDecoration(QStyleOptionViewItem& option) const
{
    const auto& coloredStar = m_coloredIcons[static_cast<std::size_t>(ColoredIcon::Favorite)];
    const auto& star = m_iconSet == SensorIconSet::Colored && !coloredStar.isNull() ? coloredStar : m_standardStar;
    const QSize glyphSize(m_iconExtent, m_iconExtent);
    option.features |= QStyleOptionViewItem::HasDecoration;
    if (option.icon.isNull()) {
        option.icon = star;
        option.decorationSize = glyphSize;
        return;
    }

    // One style decoration reserves space for the two glyphs and lets Qt elide the remaining text.
    const bool rightToLeft = option.direction == Qt::RightToLeft;
    auto& cache = m_favoriteDecorations[rightToLeft ? 1 : 0];
    const auto key = option.icon.cacheKey();
    const auto offset = m_iconExtent + favoriteIconGap;
    const QSize combinedSize(m_iconExtent + offset, m_iconExtent);
    auto combined = cache.constFind(key);
    if (combined == cache.cend()) {
        QIcon decoration;
        for (const int scale : {1, 2, 3, 4}) {
            for (const auto mode : {QIcon::Normal, QIcon::Active, QIcon::Selected, QIcon::Disabled}) {
                QPixmap pixmap(combinedSize * scale);
                pixmap.setDevicePixelRatio(scale);
                pixmap.fill(Qt::transparent);
                QPainter painter(&pixmap);
                painter.drawPixmap(QPoint(rightToLeft ? offset : 0, 0), option.icon.pixmap(glyphSize, scale, mode));
                painter.drawPixmap(QPoint(rightToLeft ? 0 : offset, 0), star.pixmap(glyphSize, scale, mode));
                painter.end();
                decoration.addPixmap(pixmap, mode);
            }
        }
        combined = cache.insert(key, std::move(decoration));
    }
    option.icon = combined.value();
    option.decorationSize = combinedSize;
}

QColor SensorItemDelegate::rowBackground(const QStyleOptionViewItem& option, const QModelIndex& index) const
{
    if (m_rowHover && !option.state.testFlag(QStyle::State_Selected) && m_hovered.isValid()
        && index.row() == m_hovered.row() && index.parent() == m_hovered.parent()) {
        return m_theme ? m_theme->hoveredRow : mixed(option.palette.color(QPalette::Base),
                                                     option.palette.color(QPalette::Highlight), 16);
    }
    if (!index.data(SensorTreeModel::ComponentRole).toBool() || sourceIndex(index).parent().isValid()) {
        return {};
    }
    if (!m_theme) {
        return mixed(option.palette.color(QPalette::Base), option.palette.color(QPalette::Mid), 18);
    }

    return m_theme->component;
}

bool SensorItemDelegate::helpEvent(QHelpEvent* event, QAbstractItemView* view,
    const QStyleOptionViewItem& option, const QModelIndex& index)
{
    if (!event || !view || option.direction != Qt::RightToLeft || event->type() != QEvent::ToolTip)
        return QStyledItemDelegate::helpEvent(event, view, option, index);
    const auto text = index.data(Qt::ToolTipRole).toString();
    if (text.isEmpty()) return false;
    // Keep model/diagnostic text unchanged; isolate mixed runs only for display.
    QString rendered;
    static const QRegularExpression parts(QStringLiteral("<[^>]*>|[^<]+"));
    auto matches = parts.globalMatch(text);
    while (matches.hasNext()) {
        const auto part = matches.next().captured();
        rendered += part.startsWith(u'<') ? part
            : directionSafeText(QTextDocumentFragment::fromHtml(part).toPlainText(), Qt::RightToLeft).toHtmlEscaped();
    }
    QToolTip::showText(event->globalPos(), rendered, view, option.rect);
    return true;
}

void SensorItemDelegate::initStyleOption(QStyleOptionViewItem* option, const QModelIndex& index) const
{
    QStyledItemDelegate::initStyleOption(option, index);
    const bool groupHeading = index.data(SensorTreeModel::ComponentRole).toBool();
    const bool sectionHeading = groupHeading && sourceIndex(index).parent().isValid();
    option->font.setWeight(groupHeading && !sectionHeading ? QFont::Bold : QFont::Medium);
    if (sectionHeading && index.column() == SensorTreeModel::Sensor) {
        option->text = option->text.toUpper();
    }
    option->text = directionSafeText(option->text, option->direction, index.column() != SensorTreeModel::Sensor);
    const auto background = rowBackground(*option, index);
    if (background.isValid()) {
        option->backgroundBrush = background;
    }
    const auto state = static_cast<SensorStatus>(index.data(SensorTreeModel::StatusRole).toInt());
    if (state == SensorStatus::Stale || state == SensorStatus::Unavailable) {
        option->font.setItalic(state == SensorStatus::Stale);
        option->palette.setColor(QPalette::Text, option->palette.color(QPalette::Disabled, QPalette::Text));
    } else if (state == SensorStatus::Error && !sectionHeading) {
        option->font.setBold(true); // The displayed !/error text is the primary state indicator.
    }
    if (!m_rowHover) {
        option->state.setFlag(QStyle::State_MouseOver, false);
    }
    if (!m_sensorIcons || (groupHeading && !sectionHeading)) {
        option->icon = QIcon{};
        option->features.setFlag(QStyleOptionViewItem::HasDecoration, false);
    } else if (index.column() == SensorTreeModel::Sensor) {
        const auto icon = sensorIconFor(sourceIndex(index), m_iconPalette, m_iconExtent, m_iconSet);
        if (!icon.isNull()) {
            option->icon = icon;
            option->features |= QStyleOptionViewItem::HasDecoration;
        }
    }

    if (index.column() == SensorTreeModel::Sensor && !groupHeading
        && index.data(SensorTreeModel::FavoriteRole).toBool()) {
        addFavoriteDecoration(*option);
    }

    const bool current = index.column() == SensorTreeModel::Current;
    const bool historical = index.column() == SensorTreeModel::Minimum || index.column() == SensorTreeModel::Maximum;
    const int warningLevel = index.data(SensorTreeModel::WarningLevelRole).toInt();
    const auto name = index.siblingAtColumn(SensorTreeModel::Sensor);
    if (m_theme && !option->state.testFlag(QStyle::State_Selected) && state == SensorStatus::Fresh
        && warningLevel <= static_cast<int>(WarningLevel::Normal) && !index.data(Qt::ForegroundRole).isValid()
        && name.data(SensorTreeModel::ExperimentalRole).toBool()) {
        bool numeric = index.data(SensorTreeModel::DiagnosticValueRole).isValid();
        if (!numeric && index.column() != SensorTreeModel::Sensor && !option->text.isEmpty() && option->text != u"—") {
            const auto row = sourceIndex(name);
            const auto* model = dynamic_cast<const SensorTreeModel*>(row.model());
            const auto* reading = model ? model->currentReading(row) : nullptr;
            const auto* storage = reading ? reading->storageValue() : nullptr;
            numeric = reading && (reading->value || reading->memoryBytes()
                || (storage && std::holds_alternative<quint64>(storage->value)));
        }
        if (index.column() == SensorTreeModel::Sensor || numeric)
            option->palette.setColor(QPalette::Text, mixed(option->palette.color(QPalette::Text), m_theme->mutedText, 42));
    }
    if (current || historical) {
        constexpr int first = static_cast<int>(WarningLevel::Warning);
        const auto icon = static_cast<std::size_t>(warningLevel - first);
        const bool hasWarning = icon < (historical ? m_historicalWarningIcons.size() : m_warningIcons.size());
        const auto& coloredError = m_coloredIcons[static_cast<std::size_t>(ColoredIcon::Error)];
        if (m_iconSet == SensorIconSet::Colored && !coloredError.isNull()
            && (hasWarning || (current && state == SensorStatus::Error))) {
            option->icon = coloredError;
        } else if (hasWarning) {
            option->icon = historical ? m_historicalWarningIcons[icon] : m_warningIcons[icon];
        } else {
            return;
        }
        option->decorationSize = QSize(m_iconExtent, m_iconExtent);
        option->features |= QStyleOptionViewItem::HasDecoration;
    }
}
}
