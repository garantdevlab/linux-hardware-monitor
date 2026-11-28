#pragma once

#include <QColor>
#include <QTimer>
#include <QVariantAnimation>
#include <QWidget>

class QAbstractScrollArea;
class QScrollBar;

namespace lhm {
struct UiTheme;

class SensorOverlayScrollBar final : public QWidget {
public:
    static constexpr int zoneWidth = 9;

    explicit SensorOverlayScrollBar(QAbstractScrollArea& view, QScrollBar* host = nullptr);
    static void installForApplication();
    void setTheme(const UiTheme& theme);
    void placeBeside(const QRect& viewport, bool enabled);

protected:
    bool event(QEvent* event) override;
    bool eventFilter(QObject* object, QEvent* event) override;
    void enterEvent(QEnterEvent* event) override;
    void leaveEvent(QEvent* event) override;
    void hideEvent(QHideEvent* event) override;
    void paintEvent(QPaintEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;

private:
    [[nodiscard]] QRect track() const;
    [[nodiscard]] QRect thumb() const;
    void updateVisibility();
    void updateExpansion();
    void finishDrag();

    QAbstractScrollArea& m_view;
    QScrollBar& m_scroll;
    QColor m_idle;
    QColor m_active;
    QVariantAnimation m_expansion;
    QTimer m_scrollPulse;
    int m_grabOffset = 0;
    bool m_enabled = false;
    bool m_hovered = false;
};
}
