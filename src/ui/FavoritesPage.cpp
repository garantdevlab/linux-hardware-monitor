#include "ui/FavoritesPage.h"
#include "models/SensorTreeModel.h"

#include <QEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QSignalBlocker>
#include <QVBoxLayout>
#include <algorithm>
#include <utility>

namespace {
QString sensorLabel(const lhm::FavoriteSensor& sensor)
{
    const auto& name = sensor.name.isEmpty() ? sensor.id.channel : sensor.name;
    const auto& component = sensor.component.isEmpty() ? sensor.id.component : sensor.component;
    return component.isEmpty() ? name : QStringLiteral("%1 · %2").arg(name, component);
}

void appendSensor(QListWidget& list, const lhm::SensorId& id, const QString& text)
{
    auto* item = new QListWidgetItem(text, &list);
    item->setData(Qt::UserRole, QVariant::fromValue(id));
    item->setToolTip(QStringLiteral("%1\n%2 · %3 · %4 · %5")
                         .arg(text, id.source, id.component, id.channel, id.quantity));
}
}

namespace lhm {
FavoritesPage::FavoritesPage(const FavoriteSensors& current, QWidget* parent)
    : QWidget(parent), m_draft(current)
{
    setObjectName(QStringLiteral("favoritesPage"));

    auto* layout = new QVBoxLayout(this);
    auto* lists = new QHBoxLayout;
    layout->addLayout(lists, 1);

    auto* catalog = new QVBoxLayout;
    lists->addLayout(catalog, 1);
    m_catalogLabel = new QLabel(this);
    catalog->addWidget(m_catalogLabel);
    m_search = new QLineEdit(this);
    m_search->setObjectName(QStringLiteral("favoritesSearch"));
    m_search->setClearButtonEnabled(true);
    m_catalogLabel->setBuddy(m_search);
    catalog->addWidget(m_search);
    m_available = new QListWidget(this);
    m_available->setObjectName(QStringLiteral("favoritesCatalog"));
    m_available->setMinimumWidth(200);
    m_available->setUniformItemSizes(true);
    catalog->addWidget(m_available, 1);
    m_add = new QPushButton(this);
    m_add->setObjectName(QStringLiteral("favoritesAdd"));
    catalog->addWidget(m_add);

    auto* selected = new QVBoxLayout;
    lists->addLayout(selected, 1);
    m_selectedLabel = new QLabel(this);
    selected->addWidget(m_selectedLabel);
    m_count = new QLabel(this);
    m_count->setObjectName(QStringLiteral("favoritesCount"));
    selected->addWidget(m_count);
    m_selected = new QListWidget(this);
    m_selected->setObjectName(QStringLiteral("favoritesSelected"));
    m_selected->setUniformItemSizes(true);
    m_selectedLabel->setBuddy(m_selected);
    selected->addWidget(m_selected, 1);

    auto* ordering = new QHBoxLayout;
    selected->addLayout(ordering);
    m_remove = new QPushButton(this);
    m_remove->setObjectName(QStringLiteral("favoritesRemove"));
    ordering->addWidget(m_remove);
    m_up = new QPushButton(this);
    m_up->setObjectName(QStringLiteral("favoritesUp"));
    ordering->addWidget(m_up);
    m_down = new QPushButton(this);
    m_down->setObjectName(QStringLiteral("favoritesDown"));
    ordering->addWidget(m_down);
    for (auto* button : {m_add, m_remove, m_up, m_down}) {
        button->setAutoDefault(false);
    }

    m_error = new QLabel(this);
    m_error->setObjectName(QStringLiteral("favoritesError"));
    m_error->setTextFormat(Qt::PlainText);
    m_error->setWordWrap(true);
    m_error->hide();
    layout->addWidget(m_error);
    connect(m_search, &QLineEdit::textChanged, this, &FavoritesPage::refreshCatalog);
    connect(m_available, &QListWidget::currentItemChanged, this, &FavoritesPage::updateActions);
    connect(m_selected, &QListWidget::currentItemChanged, this, &FavoritesPage::updateActions);
    connect(m_add, &QPushButton::clicked, this, &FavoritesPage::addSelected);
    connect(m_remove, &QPushButton::clicked, this, &FavoritesPage::removeSelected);
    connect(m_up, &QPushButton::clicked, this, [this] { moveSelected(-1); });
    connect(m_down, &QPushButton::clicked, this, [this] { moveSelected(1); });
    retranslate();
}

void FavoritesPage::changeEvent(QEvent* event)
{
    QWidget::changeEvent(event);
    if (event->type() == QEvent::LanguageChange && m_down) {
        retranslate();
    }
}

void FavoritesPage::retranslate()
{
    m_catalogLabel->setText(tr("Available sensors"));
    m_search->setPlaceholderText(tr("Search by sensor or component"));
    m_selectedLabel->setText(tr("Selected sensors"));
    m_add->setText(tr("Add"));
    m_remove->setText(tr("Remove"));
    m_up->setText(tr("Move up"));
    m_down->setText(tr("Move down"));
    refreshSelected(m_selected->currentRow());
}

void FavoritesPage::setError(const QString& message)
{
    m_error->setText(message);
    m_error->setVisible(!message.isEmpty());
}

void FavoritesPage::setCatalog(FavoriteSensors catalog)
{
    if (m_catalog == catalog) {
        return;
    }
    m_catalog = std::move(catalog);
    for (auto& sensor : m_draft) {
        const auto current = std::ranges::find(m_catalog, sensor.id, &FavoriteSensor::id);
        if (current != m_catalog.end()) {
            sensor = *current;
        }
    }
    refreshCatalog();
    refreshSelected(m_selected->currentRow());
}

void FavoritesPage::setDraft(FavoriteSensors favorites)
{
    m_draft = std::move(favorites);
    setError({});
    refreshSelected(0);
}

void FavoritesPage::refreshCatalog()
{
    const auto* previous = m_available->currentItem();
    const auto selected = previous ? previous->data(Qt::UserRole).value<SensorId>() : SensorId{};
    const auto query = m_search->text().trimmed();
    const QSignalBlocker blocker(m_available);
    m_available->clear();
    for (const auto& sensor : m_catalog) {
        const auto text = sensorLabel(sensor);
        if (!text.contains(query, Qt::CaseInsensitive)) {
            continue;
        }
        appendSensor(*m_available, sensor.id, text);
        if (sensor.id == selected) {
            m_available->setCurrentRow(m_available->count() - 1);
        }
    }
    if (!m_available->currentItem() && m_available->count() > 0) {
        m_available->setCurrentRow(0);
    }
    updateActions();
}

void FavoritesPage::refreshSelected(int row)
{
    const QSignalBlocker blocker(m_selected);
    m_selected->clear();
    for (const auto& sensor : m_draft) {
        const auto current = std::ranges::find(m_catalog, sensor.id, &FavoriteSensor::id);
        const auto text = current == m_catalog.end()
            ? tr("%1 (sensor not found)").arg(sensorLabel(sensor))
            : sensorLabel(*current);
        appendSensor(*m_selected, sensor.id, text);
    }
    if (m_selected->count() > 0) {
        m_selected->setCurrentRow(std::clamp(row, 0, m_selected->count() - 1));
    }
    m_count->setText(tr("%1/%2").arg(m_draft.size()).arg(favoriteSensorLimit));
    updateActions();
}

void FavoritesPage::updateActions()
{
    const auto* available = m_available->currentItem();
    m_add->setEnabled(available && std::ranges::find(m_draft, available->data(Qt::UserRole).value<SensorId>(),
                                                   &FavoriteSensor::id) == m_draft.end());
    const int row = m_selected->currentRow();
    m_remove->setEnabled(row >= 0);
    m_up->setEnabled(row > 0);
    m_down->setEnabled(row >= 0 && row + 1 < m_selected->count());
}

void FavoritesPage::addSelected()
{
    const auto* item = m_available->currentItem();
    if (!item) {
        return;
    }
    const auto sensor = std::ranges::find(m_catalog, item->data(Qt::UserRole).value<SensorId>(), &FavoriteSensor::id);
    if (sensor == m_catalog.end()) {
        return;
    }
    if (!addFavorite(m_draft, *sensor)) {
        setError(tr("You can select up to %1 sensors. Remove one to add another.").arg(favoriteSensorLimit));
        return;
    }
    setError({});
    refreshSelected(static_cast<int>(m_draft.size()) - 1);
    emit favoritesEdited();
}

void FavoritesPage::removeSelected()
{
    const int row = m_selected->currentRow();
    if (row >= 0) {
        m_draft.removeAt(row);
        setError({});
        refreshSelected(row);
        emit favoritesEdited();
    }
}

void FavoritesPage::moveSelected(int offset)
{
    const int row = m_selected->currentRow();
    const int target = row + offset;
    if (row >= 0 && target >= 0 && target < m_draft.size()) {
        m_draft.move(row, target);
        setError({});
        refreshSelected(target);
        emit favoritesEdited();
    }
}
}
