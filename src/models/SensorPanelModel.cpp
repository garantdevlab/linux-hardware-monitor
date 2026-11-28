#include "models/SensorPanelModel.h"

#include <algorithm>

namespace lhm {
SensorPanelModel::SensorPanelModel(QAbstractItemModel* source, QObject* parent)
    : QAbstractProxyModel(parent)
{
    setSourceModel(source);
    connect(source, &QObject::destroyed, this, [this] { replaceRows({}); });
    connect(source, &QAbstractItemModel::dataChanged, this, &SensorPanelModel::forwardChange);
    connect(source, &QAbstractItemModel::headerDataChanged, this, &QAbstractItemModel::headerDataChanged);
}

const QList<int>& SensorPanelModel::children(const QModelIndex& parent) const
{
    return parent.isValid() ? m_nodes[static_cast<int>(parent.internalId())].children : m_roots;
}

QModelIndex SensorPanelModel::nodeIndex(int id, int column) const
{
    return createIndex(m_nodes[id].sibling, column, static_cast<quintptr>(id));
}

QModelIndex SensorPanelModel::index(int row, int column, const QModelIndex& parent) const
{
    if (!hasIndex(row, column, parent)) {
        return {};
    }
    return nodeIndex(children(parent)[row], column);
}

QModelIndex SensorPanelModel::parent(const QModelIndex& index) const
{
    if (!index.isValid()) {
        return {};
    }
    const int id = m_nodes[static_cast<int>(index.internalId())].row.parent;
    return id < 0 ? QModelIndex{} : nodeIndex(id, 0);
}

int SensorPanelModel::rowCount(const QModelIndex& parent) const
{
    if (parent.isValid() && (parent.model() != this || parent.column() != 0)) {
        return 0;
    }
    return static_cast<int>(children(parent).size());
}

int SensorPanelModel::columnCount(const QModelIndex&) const
{
    return sourceModel() ? sourceModel()->columnCount() : 0;
}

bool SensorPanelModel::hasChildren(const QModelIndex& parent) const
{
    if (!parent.isValid()) {
        return !m_roots.isEmpty();
    }
    // A group's visible children may be on another pane or await expansion.
    return parent.model() == this && parent.column() == 0
        && m_nodes[static_cast<int>(parent.internalId())].row.expandable;
}

QModelIndex SensorPanelModel::mapToSource(const QModelIndex& index) const
{
    if (!index.isValid() || index.model() != this) {
        return {};
    }
    const QModelIndex source = m_nodes[static_cast<int>(index.internalId())].row.source;
    return source.siblingAtColumn(index.column());
}

QModelIndex SensorPanelModel::mapFromSource(const QModelIndex& index) const
{
    if (!index.isValid() || index.model() != sourceModel()) {
        return {};
    }
    const auto found = m_sourceNodes.constFind(index.siblingAtColumn(0));
    return found == m_sourceNodes.cend() ? QModelIndex{} : nodeIndex(found.value(), index.column());
}

QVariant SensorPanelModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid()) {
        return {};
    }
    const auto& row = m_nodes[static_cast<int>(index.internalId())].row;
    if (role == SpacerRole) {
        return row.spacer;
    }
    if (row.spacer) {
        return {};
    }
    if (role == ExtraIndentRole) {
        return row.extraIndent;
    }
    if (role == ExpandedRole) {
        return row.expanded;
    }
    return QAbstractProxyModel::data(index, role);
}

Qt::ItemFlags SensorPanelModel::flags(const QModelIndex& index) const
{
    if (index.isValid() && m_nodes[static_cast<int>(index.internalId())].row.spacer) {
        return Qt::NoItemFlags;
    }
    return QAbstractProxyModel::flags(index);
}

bool SensorPanelModel::replaceRows(const QList<Row>& rows)
{
    if (m_nodes.size() == rows.size() && std::equal(m_nodes.cbegin(), m_nodes.cend(), rows.cbegin(),
            [](const Node& node, const Row& row) { return node.row == row; })) {
        return false;
    }

    beginResetModel();
    m_nodes.clear();
    m_roots.clear();
    m_sourceNodes.clear();
    m_nodes.reserve(rows.size());
    for (const auto& row : rows) {
        auto& siblings = row.parent < 0 ? m_roots : m_nodes[row.parent].children;
        const int id = static_cast<int>(m_nodes.size());
        const int sibling = static_cast<int>(siblings.size());
        siblings.append(id);
        m_nodes.append({row, sibling, {}});
        if (!row.spacer) {
            m_sourceNodes.insert(row.source, id);
        }
    }
    endResetModel();
    return true;
}

void SensorPanelModel::forwardChange(const QModelIndex& first, const QModelIndex& last, const QList<int>& roles)
{
    if (m_nodes.isEmpty()) {
        return;
    }
    int runFirst = -1;
    int runLast = -1;
    const auto publish = [&] {
        if (runFirst >= 0) {
            emit dataChanged(nodeIndex(runFirst, first.column()), nodeIndex(runLast, last.column()), roles);
        }
    };
    for (int row = first.row(); row <= last.row(); ++row) {
        const auto mapped = mapFromSource(first.sibling(row, first.column()));
        if (!mapped.isValid()) {
            continue;
        }
        const auto id = static_cast<int>(mapped.internalId());
        const auto& node = m_nodes[id];
        if (runLast < 0 || node.row.parent != m_nodes[runLast].row.parent
            || node.sibling != m_nodes[runLast].sibling + 1) {
            publish();
            runFirst = id;
        }
        runLast = id;
    }
    publish();
}
}
