#pragma once

#include <QAbstractProxyModel>
#include <QHash>
#include <QPersistentModelIndex>

namespace lhm {
class SensorPanelModel final : public QAbstractProxyModel {
public:
    struct Row {
        QPersistentModelIndex source;
        int parent;
        int extraIndent;
        bool expandable;
        bool expanded;
        bool spacer = false;

        friend bool operator==(const Row&, const Row&) = default;
    };

    enum Role { ExtraIndentRole = Qt::UserRole + 200, ExpandedRole, SpacerRole };

    explicit SensorPanelModel(QAbstractItemModel* source, QObject* parent);

    QModelIndex index(int row, int column, const QModelIndex& parent = {}) const override;
    QModelIndex parent(const QModelIndex& index) const override;
    int rowCount(const QModelIndex& parent = {}) const override;
    int columnCount(const QModelIndex& parent = {}) const override;
    bool hasChildren(const QModelIndex& parent = {}) const override;
    QModelIndex mapToSource(const QModelIndex& index) const override;
    QModelIndex mapFromSource(const QModelIndex& index) const override;
    QVariant data(const QModelIndex& index, int role) const override;
    Qt::ItemFlags flags(const QModelIndex& index) const override;

    bool replaceRows(const QList<Row>& rows);

private:
    struct Node {
        Row row;
        int sibling;
        QList<int> children;
    };

    const QList<int>& children(const QModelIndex& parent) const;
    QModelIndex nodeIndex(int id, int column) const;
    void forwardChange(const QModelIndex& first, const QModelIndex& last, const QList<int>& roles);

    QList<Node> m_nodes;
    QList<int> m_roots;
    QHash<QPersistentModelIndex, int> m_sourceNodes;
};
}
