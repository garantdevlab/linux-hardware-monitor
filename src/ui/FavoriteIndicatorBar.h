#pragma once

#include <QGradient>

#include <QElapsedTimer>
#include <QPainterPath>
#include <QTimer>
#include <QWidget>
#include <array>
#include <optional>

namespace lhm {
struct UiTheme;

class FavoriteIndicatorBar final : public QWidget {
    Q_OBJECT
    Q_PROPERTY(Qt::Orientation orientation READ orientation)

public:
    explicit FavoriteIndicatorBar(QWidget* parent = nullptr);
    [[nodiscard]] static QSize minimumExtent(Qt::Orientation orientation);
    [[nodiscard]] Qt::Orientation orientation() const { return m_orientation; }
    [[nodiscard]] std::optional<double> fill() const { return m_target; }
    [[nodiscard]] bool hasData() const { return m_target.has_value(); }
    void setOrientation(Qt::Orientation orientation);
    void setHorizontalTrackHeight(int height);
    void setVerticalTrackWidth(int width);
    void setTheme(const UiTheme& theme, const QColor& accent = {}, const QGradientStops& gradient = {},
                  const QColor& trackColor = {});
    void setFill(std::optional<double> fill);
    void setSmoothScrolling(bool enabled);
    void setWindowSuspended(bool suspended);

protected:
    void paintEvent(QPaintEvent* event) override;
    void hideEvent(QHideEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;

private:
    [[nodiscard]] bool canAnimate() const;
    void finishAnimation();
    void advanceAnimation();
    void rebuildSegments();
    void updateDisplayed(double fill);
    void updateSegments(double fill);

    static constexpr int maximumSegments = 40;
    std::array<QRectF, maximumSegments> m_segments;
    std::array<QPainterPath, maximumSegments> m_roundedSegments;
    QRect m_trackBounds;
    int m_segmentCount = 0;
    int m_horizontalTrackHeight = 0;
    int m_verticalTrackWidth = 0;

    Qt::Orientation m_orientation = Qt::Horizontal;
    std::optional<double> m_target;
    double m_displayed = 0;
    double m_start = 0;
    QColor m_track;
    QColor m_accent;
    QGradientStops m_gradient;
    bool m_dark = true;
    bool m_smooth = false;
    bool m_suspended = false;
    QElapsedTimer m_clock;
    QTimer m_timer;
};
}
