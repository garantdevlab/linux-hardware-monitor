#pragma once

#include "ui/SensorTableStyle.h"

#include <QHash>
#include <QIcon>
#include <QPalette>
#include <QPersistentModelIndex>
#include <QStyledItemDelegate>
#include <array>

namespace lhm {
class SensorTreeView;
struct UiTheme;
class SensorItemDelegate final : public QStyledItemDelegate {
public:
    explicit SensorItemDelegate(SensorTreeView* view);
    void setAppearance(const SensorTableMetrics& metrics, const QPalette& palette);
    void setTheme(const UiTheme& theme) { m_theme = &theme; }
    [[nodiscard]] int extraNameInset(const QModelIndex& index) const;
    [[nodiscard]] QColor rowBackground(const QStyleOptionViewItem& option, const QModelIndex& index) const;
    bool setVisualOptions(bool rowHover, bool sensorIcons, SensorIconSet iconSet = SensorIconSet::Standard);
    void setHoveredIndex(const QModelIndex& index);
    void paint(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const override;
    bool helpEvent(QHelpEvent* event, QAbstractItemView* view, const QStyleOptionViewItem& option, const QModelIndex& index) override;
    [[nodiscard]] QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex& index) const override;

protected:
    void initStyleOption(QStyleOptionViewItem* option, const QModelIndex& index) const override;

private:
    void addFavoriteDecoration(QStyleOptionViewItem& option) const;

    SensorTreeView* m_view;
    int m_rowHeight = 18;
    int m_indentation = 12;
    int m_iconExtent = 12;
    bool m_rowHover = true;
    bool m_sensorIcons = true;
    SensorIconSet m_iconSet = SensorIconSet::Standard;
    QPersistentModelIndex m_hovered;
    const UiTheme* m_theme = nullptr;
    QPalette m_iconPalette;
    std::array<QIcon, 17> m_coloredIcons;
    QIcon m_standardStar;
    mutable std::array<QHash<qint64, QIcon>, 2> m_favoriteDecorations;
    std::array<QIcon, 4> m_warningIcons;
    std::array<QIcon, 2> m_historicalWarningIcons;
};
}
