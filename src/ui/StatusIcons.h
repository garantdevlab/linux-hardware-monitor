#pragma once

#include <QIcon>
#include <QPainter>
#include <QSvgRenderer>

namespace lhm {
template<typename Draw>
void addStatusGlyph(QIcon& icon, const QSize& size, QIcon::Mode mode, QIcon::State state, Draw draw)
{
    for (const int scale : {1, 2}) {
        QPixmap glyph(size * scale);
        glyph.setDevicePixelRatio(scale);
        glyph.fill(Qt::transparent);
        QPainter painter(&glyph);
        painter.setRenderHint(QPainter::Antialiasing);
        draw(painter);
        painter.end();
        icon.addPixmap(glyph, mode, state);
    }
}

inline QIcon statusSvgIcon(const QString& name, const QColor& ink, const QColor& disabledInk,
                           QSize size = QSize(18, 18))
{
    QSvgRenderer renderer(QStringLiteral(":/status-icons/") + name);
    QIcon icon;
    const QRect bounds(QPoint{}, size);
    for (const auto mode : {QIcon::Normal, QIcon::Disabled}) {
        const auto& color = mode == QIcon::Disabled ? disabledInk : ink;
        addStatusGlyph(icon, size, mode, QIcon::Off, [&](QPainter& painter) {
            renderer.render(&painter, bounds);
            painter.setCompositionMode(QPainter::CompositionMode_SourceIn);
            painter.fillRect(bounds, color);
        });
    }
    return icon;
}
}
