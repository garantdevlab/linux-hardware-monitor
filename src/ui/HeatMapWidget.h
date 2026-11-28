#pragma once

#include "models/HeatMapData.h"

#include <QColor>
#include <QElapsedTimer>
#include <QFontMetrics>
#include <QGradient>
#include <QPointer>
#include <QSet>
#include <QTimer>
#include <QWidget>
#include <array>

namespace lhm {
struct UiTheme;
class HeatMapWidget;

class HeatMapFrameScheduler final : public QObject {
public:
    explicit HeatMapFrameScheduler(QObject* parent);

private:
    friend class HeatMapWidget;
    void setActive(HeatMapWidget* map, bool active);
    void advanceFrame();

    QTimer m_timer;
    QSet<HeatMapWidget*> m_active;
};

class HeatMapWidget final : public QWidget {
    Q_OBJECT

public:
    enum class LabelFormat { Color, Number, NumberAndValue, NameAndValue };
    enum class Legend { Hidden, Compact, Full };

    explicit HeatMapWidget(QWidget* parent = nullptr, HeatMapFrameScheduler* scheduler = nullptr);
    ~HeatMapWidget() override;
    void setData(const HeatMapData& data, bool animate = true);
    void setTheme(const UiTheme& theme, const QColor& accent = {}, const QGradientStops& gradient = {});
    void setSmoothScrolling(bool enabled);
    void setWindowSuspended(bool suspended);
    void setEmptyText(const QString& text);

    [[nodiscard]] qsizetype cellCount() const { return m_cells.size(); }
    [[nodiscard]] std::optional<double> normalizedPosition(qsizetype index) const;
    [[nodiscard]] QColor displayedColor(qsizetype index) const;
    [[nodiscard]] QString valueText(qsizetype index) const;
    [[nodiscard]] QString cellToolTip(qsizetype index) const;
    [[nodiscard]] QRect cellRect(qsizetype index) const;
    [[nodiscard]] LabelFormat labelFormat() const { return m_layout.labels; }
    [[nodiscard]] Legend legend() const { return m_layout.legend; }
    [[nodiscard]] int columns() const { return m_layout.columns; }

protected:
    void paintEvent(QPaintEvent* event) override;
    void hideEvent(QHideEvent* event) override;
    void showEvent(QShowEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void changeEvent(QEvent* event) override;
    bool event(QEvent* event) override;

private:
    friend class HeatMapFrameScheduler;
    struct Cell {
        HeatMapCell reading;
        QColor displayed;
        QColor painted;
        QColor target;
        QColor start;
        std::optional<qint64> startedAt;
        mutable QString text;
        mutable QString compactText;
        mutable QString caption;
    };
    struct PaintMetrics {
        explicit PaintMetrics(const HeatMapWidget& widget);
        QFont valueFont;
        QFont smallFont;
        QFontMetrics bold;
        QFontMetrics small;
        int dashWidth;
    };
    struct LegendText {
        std::array<QString, 5> labels;
        std::array<int, 5> advances;
        int leftWidth;
        int rightWidth;
        int fullWidth;
    };
    struct Grid {
        int columns = 1;
        int rows = 1;
        int gap = 0;
        int height = 0;
        LabelFormat labels = LabelFormat::Color;
        Legend legend = Legend::Hidden;
        friend bool operator==(const Grid&, const Grid&) = default;
    };

    [[nodiscard]] bool canAnimate() const;
    [[nodiscard]] std::optional<double> normalizedPosition(const HeatMapCell& cell) const;
    [[nodiscard]] QColor targetColor(const HeatMapCell& cell) const;
    [[nodiscard]] QColor scaleColor(double fraction) const;
    [[nodiscard]] QFont numberFont() const;
    [[nodiscard]] const QString& shortLabel(const Cell& cell) const;
    [[nodiscard]] QString compactValueText(qsizetype index) const;
    [[nodiscard]] bool hasScale() const;
    [[nodiscard]] QString legendLabel(double fraction) const;
    [[nodiscard]] QString rangeLabel() const;
    [[nodiscard]] QString scaleToolTip() const;
    [[nodiscard]] const PaintMetrics& paintMetrics() const;
    [[nodiscard]] const LegendText& legendText() const;
    [[nodiscard]] int scaleValueWidth(bool compact) const;
    [[nodiscard]] int valueWidth(bool compact) const;
    void rebuildLayout();
    void paintLegend(QPainter& painter) const;
    [[nodiscard]] bool advanceAnimation();
    void finishAnimation();

    Grid m_layout;
    int m_fixedColumns = 0;
    QList<Cell> m_cells;
    QElapsedTimer m_clock;
    QPointer<HeatMapFrameScheduler> m_scheduler;
    QColor m_neutral;
    QColor m_text;
    QColor m_cellInk;
    double m_whiteInkCutoff = 0.0;
    QString m_emptyText;
    QString m_unit = QStringLiteral("%");
    long double m_minimum = 0.0;
    long double m_maximum = 100.0;
    std::optional<int> m_decimalPlaces;
    int m_cellLabelWidth = 0;
    int m_valueWidth = 0;
    int m_compactValueWidth = 0;
    bool m_scaleConfirmed = true;
    bool m_adaptiveScale = false;
    QColor m_accent;
    QGradientStops m_gradient;
    bool m_dark = true;
    bool m_smooth = false;
    bool m_suspended = false;
    mutable std::optional<PaintMetrics> m_metrics;
    mutable std::optional<LegendText> m_legendText;
    mutable std::array<std::optional<int>, 2> m_scaleValueWidths;
};
}
