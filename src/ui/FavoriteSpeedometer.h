#pragma once

#include <QGradient>

#include "core/SpeedometerScale.h"

#include <QElapsedTimer>
#include <QPixmap>
#include <QTimer>
#include <QWidget>

namespace lhm {
struct UiTheme;

class FavoriteSpeedometer final : public QWidget {
    Q_OBJECT

public:
    explicit FavoriteSpeedometer(QWidget* parent = nullptr);

    [[nodiscard]] QSize minimumSizeHint() const override;
    [[nodiscard]] bool hasScale() const { return m_scale.has_value(); }
    [[nodiscard]] std::optional<double> displayedPosition() const { return m_position; }
    void setTheme(const UiTheme& theme, const QColor& accent, const QColor& fillAccent = {},
                  const QGradientStops& gradient = {}, const QColor& trackColor = {});
    // Returns whether the labels or the availability of the scale changed.
    bool setScale(std::optional<SpeedometerScale> scale, QStringView unit);
    void setSmoothScrolling(bool enabled);
    void setWindowSuspended(bool suspended);

protected:
    void changeEvent(QEvent* event) override;
    void paintEvent(QPaintEvent*) override;
    void resizeEvent(QResizeEvent* event) override;
    void hideEvent(QHideEvent* event) override;

private:
    [[nodiscard]] QString tickLabel(double value) const;
    [[nodiscard]] bool canUpdate() const;
    void updateAccessibleRange();
    void rebuildScaleMarks();
    void advanceAnimation();
    void finishAnimation();

    std::optional<SpeedometerScale> m_scale;
    QString m_unit;
    std::optional<double> m_position;
    QTimer m_frameTimer;
    QElapsedTimer m_animationClock;
    double m_animationStart = 0;
    QPixmap m_scaleMarks;
    QPointF m_center;
    QRectF m_arc;
    qreal m_radius = 0;
    qreal m_thickness = 0;
    bool m_smooth = false;
    bool m_windowSuspended = false;
    QColor m_track;
    QColor m_ticks;
    QColor m_label;
    QColor m_hub;
    QColor m_start;
    QGradientStops m_gradient;
    QColor m_accent;
    bool m_dark = true;
    QColor m_end;
};
}
