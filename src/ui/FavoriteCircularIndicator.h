#pragma once

#include "core/CircularIndicatorData.h"

#include <QColor>
#include <QGradient>
#include <QPainterPath>
#include <QVariantAnimation>
#include <QWidget>
#include <array>

namespace lhm {
struct UiTheme;

class FavoriteCircularIndicator final : public QWidget {
    Q_OBJECT

public:
    explicit FavoriteCircularIndicator(QWidget* parent = nullptr);
    void setTheme(const UiTheme& theme, const QColor& accent = {}, const QColor& solid = {},
                  const QGradientStops& gradient = {}, const QColor& trackColor = {});
    void setSmoothScrolling(bool enabled);
    void setWindowSuspended(bool suspended);
    // Returns whether data availability changed.
    bool setData(std::optional<CircularIndicatorData> data);
    void setCenterLabelVisible(bool visible);
    [[nodiscard]] bool hasData() const { return m_data.has_value(); }
    [[nodiscard]] bool centerTextFits(int extent) const;

protected:
    void changeEvent(QEvent* event) override;
    void hideEvent(QHideEvent* event) override;
    void paintEvent(QPaintEvent*) override;

private:
    static constexpr int sectorCount = 30;

    struct CenterLabel {
        QFont digitsFont;
        QRectF digitsInk;
        QFont unitFont;
        QRectF unitInk;
        qreal digitsY = 0;
        qreal unitY = 0;
        int digitSize = 0;
    };
    struct LabelFit {
        int diameter = 0;
        CenterLabel label;
    };

    void updateLabel();
    void rebuildSectors(int diameter);
    [[nodiscard]] CenterLabel fitLabel(int diameter) const;
    [[nodiscard]] const CenterLabel& fittedLabel(int diameter) const;

    std::optional<CircularIndicatorData> m_data;
    QString m_label;
    QString m_number;
    QString m_unit;
    QColor m_text;
    QColor m_track;
    QColor m_accent;
    std::array<QColor, sectorCount> m_sectorColors;
    QColor m_solid;
    QGradientStops m_gradient;
    QVariantAnimation m_animation;
    double m_displayedFill = 0;
    bool m_smooth = false;
    bool m_suspended = false;
    bool m_dark = true;
    bool m_centerLabelVisible = true;
    int m_sectorDiameter = 0;
    std::array<QPainterPath, sectorCount> m_sectors;
    // The layout can try both statistics placements before painting the selected size.
    mutable std::array<LabelFit, 3> m_labelFits;
    mutable std::size_t m_nextLabelFit = 0;
};
}
