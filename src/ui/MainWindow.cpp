#include "ui/MainWindow.h"
#include "app/DiagnosticOutput.h"
#include "app/DiagnosticInventory.h"
#include "app/DiagnosticReport.h"
#include "app/DiagnosticRun.h"
#include "ui/DiagnosticReportDialog.h"
#include "ui/DialogTitleBar.h"
#include "ui/SettingsControls.h"
#include "ui/DiagnosticSession.h"
#include "ui/TelemetryValidationPage.h"
#include "ui/TelemetryValidationRun.h"
#include "ui/HardwareDiagnosticsDialog.h"
#include "app/SettingsStore.h"
#include "app/DefaultMonitoring.h"
#include "app/TranslationManager.h"
#include "app/DataSession.h"
#include "ui/ElidedLabel.h"
#include "ui/FavoritesMonitorPage.h"
#include "ui/RaplSetupDialog.h"
#include "ui/SensorPanelLayout.h"
#include "ui/SensorOverlayScrollBar.h"
#include "ui/SensorTreeView.h"
#include "ui/SensorVerificationDialog.h"
#include "ui/SystemAppearance.h"
#include "ui/SettingsDialog.h"
#include "ui/StatusIcons.h"
#include "models/SensorModelCoordinator.h"
#include "models/SensorTreeModel.h"
#include "models/HeatMapData.h"
#include "sensors/SensorSourceManager.h"

#include <QDir>
#include <QActionGroup>
#include <QAbstractProxyModel>
#include <QApplication>
#include <QBoxLayout>
#include <QCloseEvent>
#include <QGuiApplication>
#include <QEvent>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QLayout>
#include <QMenu>
#include <QMessageBox>
#include <QPainter>
#include <QPointer>
#include <QPromise>
#include <QPushButton>
#include <QRandomGenerator>
#include <QScreen>
#include <QScopeGuard>
#include <QScopedValueRollback>
#include <QSizePolicy>
#include <QStatusBar>
#include <QStackedWidget>
#include <QToolBar>
#include <QToolButton>
#include <QToolTip>
#include <QTreeView>
#include <QVariantAnimation>
#include <QWindow>
#include <QtConcurrentRun>
#include <algorithm>
#include <array>
#include <exception>
#include <memory>
#include <numeric>
#include <utility>

namespace {
constexpr int statusButtonHeight = 28;
constexpr int statusIconExtent = 18;
constexpr int statusTopInset = 1;
constexpr int statusBottomInset = 8;
constexpr int statusSectionGap = 9;
constexpr int statusModeWidth = 68;

class SensorContextMenu final : public QMenu {
public:
    explicit SensorContextMenu(QWidget* parent) : QMenu(parent)
    {
        setWindowFlag(Qt::NoDropShadowWindowHint);
        setAttribute(Qt::WA_TranslucentBackground);
        setAttribute(Qt::WA_WindowPropagation);
    }

protected:
    void paintEvent(QPaintEvent* event) override
    {
        QPainter painter(this);
        lhm::paintContextMenuShadow(painter, rect());
        painter.end();
        QMenu::paintEvent(event);
    }
};

QIcon settingsIcon(const QColor& ink, const QSize& size)
{
    const auto symbolic = QIcon::fromTheme(QStringLiteral("preferences-system-symbolic"));
    if (!symbolic.isNull()) {
        QIcon tinted;
        for (const auto scale : {1.0, 2.0}) {
            auto glyph = symbolic.pixmap(size, scale);
            QPainter painter(&glyph);
            painter.setCompositionMode(QPainter::CompositionMode_SourceIn);
            painter.fillRect(QRect(QPoint{}, glyph.deviceIndependentSize().toSize()),
                             ink);
            painter.end();
            tinted.addPixmap(glyph);
        }
        return tinted;
    }

    QIcon icon;
    lhm::addStatusGlyph(icon, size, QIcon::Normal, QIcon::Off, [&](QPainter& painter) {
        painter.scale(size.width() / 20.0, size.height() / 20.0);
        painter.setPen(QPen(ink, 2, Qt::SolidLine, Qt::RoundCap));
        painter.translate(10, 10);
        painter.drawEllipse(QPointF(0, 0), 5.5, 5.5);
        painter.drawEllipse(QPointF(0, 0), 2, 2);
        for (int tooth = 0; tooth < 8; ++tooth) {
            painter.drawLine(QPointF(0, -8), QPointF(0, -6));
            painter.rotate(45);
        }
    });
    return icon;
}

void refreshSettingsCatalogs(lhm::SettingsDialog& dialog, const lhm::SensorTreeModel& model)
{
    using lhm::SensorTreeModel;
    QList<lhm::SettingsDialog::AppearanceGroup> groups;
    QList<lhm::SettingsDialog::ThresholdSensor> sensors;
    QList<lhm::SettingsDialog::ScaleSensor> scaleSensors;
    const auto visit = [&](auto&& self, const QModelIndex& parent, const QString& parentId,
                           const QString& component) -> void {
        for (int row = 0; row < model.rowCount(parent); ++row) {
            const auto index = model.index(row, 0, parent);
            const auto key = index.data(SensorTreeModel::GroupIdRole).toString();
            const auto name = index.data(key.isEmpty() ? Qt::DisplayRole : Qt::EditRole).toString();
            if (!key.isEmpty()) {
                groups.append({key, parentId, name});
            }
            const auto id = index.data(SensorTreeModel::SensorIdRole).value<lhm::SensorId>();
            if (lhm::validUserSensorId(id)) {
                auto sensorComponent = component.isEmpty() ? id.component : component;
                if (id.quantity == u"cpu-idle" || id.quantity == u"effective-frequency"
                    || id.quantity == u"busy-frequency") {
                    sensorComponent += QStringLiteral(" · ") + parent.data().toString();
                }
                const auto catalogUnit = index.data(SensorTreeModel::SensorUnitRole);
                if (!catalogUnit.toString().isEmpty()) {
                    sensors.append({id, sensorComponent, name, catalogUnit.toString()});
                }
                if (model.numericHistorySupport(index).value_or(false) || model.sensorScale(index, false)) {
                    const auto* reading = model.currentReading(index);
                    auto unit = catalogUnit.isValid() ? catalogUnit.toString() : reading ? reading->unit : QString{};
                    scaleSensors.append({{id, sensorComponent, name, std::move(unit)}, index});
                }
            } else if (const auto summary = index.data(SensorTreeModel::GroupSummaryIdRole).value<lhm::SensorId>();
                       lhm::validUserSensorId(summary)) {
                if (const auto* reading = model.currentReading(index); reading && !reading->unit.isEmpty()) {
                    scaleSensors.append({{summary, component, name, reading->unit}, index});
                }
            }
            if (model.hasChildren(index)) {
                self(self, index, key.isEmpty() ? parentId : key, component.isEmpty() ? name : component);
            }
        }
    };
    visit(visit, {}, {}, {});
    dialog.setGroupCatalog(std::move(groups));
    dialog.setThresholdCatalog(std::move(sensors));
    dialog.setScaleCatalog(std::move(scaleSensors));
}

lhm::FavoriteSensor favoriteSensor(const QModelIndex& index, lhm::SensorId id)
{
    auto component = index.parent();
    while (component.parent().isValid()) {
        component = component.parent();
    }
    auto context = component.data(Qt::DisplayRole).toString();
    if (context.isEmpty()) {
        context = id.component;
    }
    return {std::move(id), index.data(Qt::DisplayRole).toString(), std::move(context)};
}

bool sameFavoriteOrder(const lhm::FavoriteSensors& lhs, const lhm::FavoriteSensors& rhs)
{
    return std::ranges::equal(lhs, rhs, {}, &lhm::FavoriteSensor::id, &lhm::FavoriteSensor::id);
}

void assignFavoriteAccents(lhm::FavoriteColorSettings& colors, const lhm::FavoriteSensors& favorites,
                           QRandomGenerator& random)
{
    const auto removed = [&favorites](const QHash<lhm::SensorId, int>::iterator& accent) {
        return std::ranges::find(favorites, accent.key(), &lhm::FavoriteSensor::id) == favorites.end();
    };
    colors.accents.removeIf(removed);
    colors.manualAccents.removeIf(removed);
    if (!colors.enabled || colors.accents.size() == favorites.size()) {
        return;
    }

    std::array<int, lhm::favoriteAccentCount> palette;
    std::iota(palette.begin(), palette.end(), 0);
    std::shuffle(palette.begin(), palette.end(), random);
    std::array<int, lhm::favoriteAccentCount> usage{};
    for (const int accent : colors.accents) {
        ++usage.at(static_cast<std::size_t>(accent));
    }
    for (const auto& favorite : favorites) {
        if (colors.accents.contains(favorite.id)) {
            continue;
        }
        const int accent = *std::ranges::min_element(palette, {}, [&usage](int index) {
            return usage.at(static_cast<std::size_t>(index));
        });
        colors.accents.insert(favorite.id, accent);
        ++usage.at(static_cast<std::size_t>(accent));
    }
}
}

namespace lhm {
class CompactStatusBar final : public QStatusBar {
public:
    using QStatusBar::QStatusBar;

protected:
    bool event(QEvent* event) override
    {
        const bool handled = QStatusBar::event(event);
        if (event->type() != QEvent::LayoutRequest && event->type() != QEvent::Show) {
            return handled;
        }

        // QStatusBar rebuilds its vertical spacers when the item height changes.
        // With a size grip, the vertical layout is inside a horizontal one.
        auto* outer = layout();
        auto* rows = qobject_cast<QVBoxLayout*>(outer);
        if (!rows && outer && outer->count() > 0) {
            rows = qobject_cast<QVBoxLayout*>(outer->itemAt(0)->layout());
        }
        if (rows && rows->count() == 3 && rows->itemAt(1)->layout()) {
            auto* top = rows->itemAt(0)->spacerItem();
            auto* bottom = rows->itemAt(2)->spacerItem();
            if (top && bottom && (top->sizeHint().height() != statusTopInset
                                   || bottom->sizeHint().height() != statusBottomInset)) {
                top->changeSize(0, statusTopInset, QSizePolicy::Minimum, QSizePolicy::Fixed);
                bottom->changeSize(0, statusBottomInset, QSizePolicy::Minimum, QSizePolicy::Fixed);
                rows->invalidate();
                outer->activate();
            }
        }
        return handled;
    }
};

class StatusControls final : public QToolBar {
public:
    explicit StatusControls(QWidget* parent) : QToolBar(parent), m_selection(this)
    {
        m_selection.setDuration(160);
        m_selection.setEasingCurve(QEasingCurve::OutCubic);
        connect(&m_selection, &QVariantAnimation::valueChanged, this, [this](const QVariant& value) {
            m_position = value.toReal();
            update();
        });
    }

    void setModeActions(QAction* sensors, QAction* monitor)
    {
        m_sensors = sensors;
        m_monitor = monitor;
    }

    void setMode(bool monitor)
    {
        const qreal target = monitor ? 1.0 : 0.0;
        if (!isVisible()) {
            m_selection.stop();
            m_position = target;
            update();
        } else if (m_selection.state() == QAbstractAnimation::Running && m_selection.endValue() == target) {
            return;
        } else {
            m_selection.stop();
            if (m_position != target) {
                m_selection.setStartValue(m_position);
                m_selection.setEndValue(target);
                m_selection.start();
            }
        }
    }

    void setModeColors(const UiTheme& theme, const QColor& selection)
    {
        m_track = theme.control;
        m_border = theme.border;
        m_fill = selection;
        m_selectionBorder = theme.link;
        update();
    }

protected:
    void paintEvent(QPaintEvent* event) override
    {
        QToolBar::paintEvent(event);
        if (!m_sensors || !m_monitor) {
            return;
        }
        const QRectF left = actionGeometry(m_sensors);
        const QRectF right = actionGeometry(m_monitor);
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setBrush(m_track);
        painter.setPen(m_border);
        painter.drawRoundedRect(left.united(right).adjusted(0.5, 0.5, -0.5, -0.5), 6, 6);
        painter.setBrush(m_fill);
        painter.setPen(m_selectionBorder);
        const auto selected = left.translated((right.x() - left.x()) * m_position, 0);
        painter.drawRoundedRect(selected.adjusted(0.5, 0.5, -0.5, -0.5), 6, 6);
    }

private:
    QAction* m_sensors = nullptr;
    QAction* m_monitor = nullptr;
    QVariantAnimation m_selection;
    qreal m_position = 0.0;
    QColor m_track;
    QColor m_border;
    QColor m_fill;
    QColor m_selectionBorder;
};

MainWindow::MainWindow(QWidget* parent, bool detachedData, SettingsStore* store, int dataRows,
                       TranslationManager* translations)
    : QMainWindow(parent), m_store(store), m_detachedData(detachedData), m_dataRows(dataRows),
      m_translations(translations),
      m_autostart(QCoreApplication::applicationFilePath())
{
    SensorOverlayScrollBar::installForApplication();
    resize(980, 600);
    if (m_store) {
        const auto error = m_store->beginDefaultMonitoring(m_detachedData);
        m_defaultMonitoringPending = error.isEmpty()
            && m_store->defaultMonitoringState(m_detachedData) == DefaultMonitoringState::Pending;
        if (!error.isEmpty()) qWarning().noquote() << error.translated();
        m_settings = m_store->loadSettings();
        m_favorites = m_store->loadFavorites(m_detachedData);
        m_favoriteLayout = m_store->loadFavoriteLayout(m_detachedData);
        m_favoriteColors = m_store->loadFavoriteColors(m_favorites, m_detachedData);
        if (!m_detachedData) {
            LocalizedText initializationError;
            if (m_store->takeDefaultAutostart(initializationError)) {
                const auto result = m_autostart.setEnabled(true, m_settings.startup.startMinimized);
                if (!result.error.isEmpty()) qWarning().noquote() << result.error.translated();
                if (result.enabled) {
                    const auto saved = m_store->saveAutostart(true);
                    if (!saved.isEmpty()) qWarning().noquote() << saved.translated();
                }
            }
            if (!initializationError.isEmpty()) qWarning().noquote() << initializationError.translated();
        }
        m_settings.startup.autostart = m_autostart.status().enabled;
    } else if (m_translations) {
        m_settings.language = m_translations->language();
    }
    // Fill missing assignments deterministically and persist them with the next settings write.
    const auto loadedColors = m_favoriteColors;
    QRandomGenerator repairRandom(0);
    assignFavoriteAccents(m_favoriteColors, m_favorites, repairRandom);
    m_favoriteColorsNeedSave = m_favoriteColors != loadedColors;
    m_favoriteHistory.setFavorites(m_favorites);

    if (m_translations) {
        m_translations->setLanguage(m_settings.language);
    }
    m_statusTimer.setSingleShot(true);
    connect(&m_statusTimer, &QTimer::timeout, this, [this] {
        m_statusOverride = {};
        refreshMonitoringStatus();
    });
    m_model = new SensorTreeModel(this);
    m_sources = new SensorSourceManager(this);
    m_coordinator = new SensorModelCoordinator(*m_sources, *m_model);
    connect(m_sources, &SensorSourceManager::initialSamplingCompleted, this,
            &MainWindow::scheduleDefaultMonitoring);
    connect(m_coordinator, &SensorModelCoordinator::readingsAccepted, this,
            [this](const QList<AcceptedSensorReading>& readings) {
        auto tracked = readings;
        for (const auto& favorite : m_favorites) {
            if (favorite.id.source != u"group-summary")
                continue;
            const auto row = m_favoriteRows.value(favorite.id);
            const auto* summary = row.data(SensorTreeModel::GroupSummaryIdRole).value<SensorId>() == favorite.id
                ? m_model->currentReading(row) : nullptr;
            const bool fresh = summary && summary->isFresh() && summary->sampledAt;
            tracked.append({favorite.id, summary ? *summary : SensorReading{}, 0,
                           fresh ? AcceptedReadingKind::Live : AcceptedReadingKind::Availability});
        }
        m_favoriteHistory.observe(tracked);
        if (m_favoritesMonitor) {
            m_favoritesMonitor->historyChanged(tracked);
        }
    });
    connect(m_coordinator, &SensorModelCoordinator::statisticsReset, this, [this](auto at) {
        m_favoriteHistory.resetStatistics(at);
        if (m_favoritesMonitor) {
            m_favoritesMonitor->historyReset();
        }
    });
    connect(m_sources, &SensorSourceManager::sourceStateChanged, this, [this](const SensorSourceStateChange& change) {
        if (m_monitoringStatus.applyState(change)) {
            refreshMonitoringStatus();
        }
    });
    connect(m_sources, &SensorSourceManager::sensorsDiscovered, this, [this](const SensorDiscovery& discovery) {
        if (m_sources->isCurrent(discovery)) {
            m_monitoringStatus.discover(discovery);
            refreshMonitoringStatus();
        }
    });
    const auto applyBatch = [this](const SensorReadingBatch& batch) {
        if (m_sources->isCurrent(batch.source)) {
            m_monitoringStatus.applyBatch(batch);
            refreshMonitoringStatus();
        }
    };
    connect(m_sources, &SensorSourceManager::readingsReady, this, applyBatch);
    connect(m_sources, &SensorSourceManager::readingsExpired, this, applyBatch);
    connect(m_sources, &SensorSourceManager::sourceError, this, [this](const SensorSourceError& error) {
        if (m_sources->isCurrent(error.source)) {
            m_monitoringStatus.applyError(error);
            refreshMonitoringStatus();
        }
    });
    if (detachedData && dataSessionHooks().initialize) {
        dataSessionHooks().initialize(*m_model, dataRows);
    }
    m_pages = new QStackedWidget(this);
    m_pages->setObjectName(QStringLiteral("mainWindowPages"));
    m_panels = new SensorPanelLayout(m_model, m_pages);
    m_favoritesMonitor = new FavoritesMonitorPage(*m_model, m_pages);
    m_favoritesMonitor->setChartHistory(&m_favoriteHistory);
    if (m_store) {
        m_favoritesMonitor->setFavoriteChartSettings(m_store->loadFavoriteChartSettings(m_detachedData));
    }
    m_favoritesMonitor->setFavoriteLayout(m_favoriteLayout);
    m_favoritesMonitor->setFavoriteColors(m_favoriteColors);
    m_pages->addWidget(m_panels);
    m_pages->addWidget(m_favoritesMonitor);
    setCentralWidget(m_pages);
    connect(m_favoritesMonitor, &FavoritesMonitorPage::chooseFavoritesRequested, this, [this] {
        openSettings(SettingsTarget::Monitoring);
    });
    connect(m_favoritesMonitor, &FavoritesMonitorPage::favoriteTileLayoutRequested,
            this, &MainWindow::commitFavoriteLayout);
    connect(m_favoritesMonitor, &FavoritesMonitorPage::favoriteVisualizationRequested,
            this, &MainWindow::commitFavoriteLayout);
    connect(m_favoritesMonitor, &FavoritesMonitorPage::favoriteAccentRequested, this, &MainWindow::commitFavoriteAccent);
    connect(m_favoritesMonitor, &FavoritesMonitorPage::configureLimitsRequested, this, [this](const SensorId& id) {
        if (SensorTreeModel::supportsUserThresholds(m_favoriteRows.value(id)) || m_settings.userThresholds.contains(id)) {
            openSettings(SettingsTarget::Thresholds, id);
        }
    });
    connect(m_favoritesMonitor, &FavoritesMonitorPage::configureScaleRequested, this, [this](const SensorId& id) {
        openSettings(SettingsTarget::ScaleRange, id);
    });
    connect(m_favoritesMonitor, &FavoritesMonitorPage::removeFavoriteRequested, this, [this](const SensorId& id) {
        const auto favorite = std::ranges::find(m_favorites, id, &FavoriteSensor::id);
        if (favorite != m_favorites.end()) {
            toggleFavorite(*favorite);
        }
    });
    m_sensorFocusConnection = connect(qApp, &QApplication::focusChanged, this, [this](QWidget*, QWidget* current) {
        if (!m_switchingPage) {
            m_panels->rememberFocus(current);
        }
    });

    for (int i = 0; i < m_panels->count(); ++i) {
        auto* view = static_cast<SensorTreeView*>(m_panels->widget(i));
        view->setContextMenuPolicy(Qt::CustomContextMenu);
        connect(view, &QTreeView::customContextMenuRequested, this, [this, view](const QPoint& position) {
            const auto sensor = view->indexAt(position).siblingAtColumn(SensorTreeModel::Sensor);
            const auto* projection = static_cast<const QAbstractProxyModel*>(view->model());
            const auto sourceRow = projection->mapToSource(sensor);
            const auto isTracked = [this](const SensorId& id) {
                return std::ranges::find(m_favorites, id, &FavoriteSensor::id) != m_favorites.end();
            };
            auto sensorId = sourceRow.data(SensorTreeModel::SensorIdRole).value<SensorId>();
            const auto summaryId = sourceRow.data(SensorTreeModel::GroupSummaryIdRole).value<SensorId>();
            if (!validUserSensorId(sensorId) && validUserSensorId(summaryId)
                && (sourceRow.siblingAtColumn(SensorTreeModel::Current).data(SensorTreeModel::DiagnosticValueRole).isValid()
                    || isTracked(summaryId))) {
                sensorId = summaryId;
            }
            auto groupRow = sourceRow;
            if (!canTrackCpuGroup(*m_model, groupRow)) {
                // A continued group can start with its children in this pane.
                groupRow = sourceRow.parent();
                while (groupRow.isValid() && !canTrackCpuGroup(*m_model, groupRow))
                    groupRow = groupRow.parent();
                if (projection->mapFromSource(groupRow).isValid())
                    groupRow = {};
            }
            if (!validUserSensorId(sensorId) && !groupRow.isValid()) {
                return;
            }
            auto* menu = new SensorContextMenu(view);
            const auto& theme = *m_theme;
            menu->setFont(font());
            menu->setStyleSheet(theme.contextMenuFrameStyle(u"QMenu") + QStringLiteral(
                "QMenu { color: %1; padding: %4px; }"
                "QMenu::item { background: transparent; border: 1px solid transparent;"
                " border-radius: 5px; padding: 5px 8px; }"
                "QMenu::item:selected { background: %2; }"
                "QMenu::item:disabled { color: %3; }")
                .arg(theme.text.name(), theme.contextMenuHoverColor().name(), theme.mutedText.name(),
                     QString::number(popupContentPadding)));
            connect(menu, &QMenu::aboutToHide, menu, &QObject::deleteLater);
            if (SensorTreeModel::supportsUserThresholds(sensor)) {
                auto* action = menu->addAction(tr("Configure warnings…"));
                action->setObjectName(QStringLiteral("configureSensorWarnings"));
                connect(action, &QAction::triggered, this, [this, sensorId] {
                    openSettings(SettingsTarget::Thresholds, sensorId);
                });
            }
            if (validUserSensorId(sensorId)) {
                const auto entry = favoriteSensor(sourceRow, sensorId);
                const bool selected = isTracked(sensorId);
                auto* favorite = menu->addAction(selected ? tr("Stop tracking") : tr("Track"));
                favorite->setObjectName(QStringLiteral("toggleSensorFavorite"));
                connect(favorite, &QAction::triggered, this, [this, entry, summaryId, selected,
                                                              row = QPersistentModelIndex(sourceRow)] {
                    if (!selected && entry.id == summaryId) {
                        if (row.data(SensorTreeModel::GroupSummaryIdRole).value<SensorId>() != entry.id
                            || !QModelIndex(row).siblingAtColumn(SensorTreeModel::Current)
                                    .data(SensorTreeModel::DiagnosticValueRole).isValid())
                            return;
                        m_favoriteRows.insert(entry.id, row);
                    }
                    toggleFavorite(entry);
                });
            }
            if (groupRow.isValid()) {
                const auto entry = favoriteSensor(groupRow, cpuGroupFavoriteId(groupRow));
                const bool selected = isTracked(entry.id);
                if (!menu->actions().isEmpty())
                    menu->addSeparator();
                auto* favorite = menu->addAction(selected ? tr("Remove group from monitoring") : tr("Add group to monitoring"));
                favorite->setObjectName(QStringLiteral("toggleGroupFavorite"));
                menu->setToolTipsVisible(true);
                favorite->setToolTip(selected ? tr("Remove this group's heat map from Monitoring.")
                                             : tr("Show this group as a heat map in Monitoring."));
                connect(favorite, &QAction::triggered, this, [this, entry, selected, row = QPersistentModelIndex(groupRow)] {
                    const bool tracked = std::ranges::find(m_favorites, entry.id, &FavoriteSensor::id) != m_favorites.end();
                    if (tracked != selected)
                        return;
                    QString initialMetric;
                    if (!selected) {
                        if (cpuGroupFavoriteId(row) != entry.id || !canTrackCpuGroup(*m_model, row))
                            return;
                        const auto metrics = cpuGroupHeatMapMetrics(*m_model, row);
                        if (metrics.isEmpty())
                            return;
                        if (m_favoriteLayout.heatMapSources.value(entry.id).metric.isEmpty())
                            initialMetric = metrics.front().key;
                        m_favoriteRows.insert(entry.id, row);
                    }
                    toggleFavorite(entry);
                    if (!initialMetric.isEmpty() && std::ranges::find(m_favorites, entry.id, &FavoriteSensor::id) != m_favorites.end()) {
                        auto layout = m_favoriteLayout;
                        layout.heatMapSources.insert(entry.id, {HeatMapSourceKind::CpuGroup, entry.id, initialMetric});
                        commitFavoriteLayout(std::move(layout));
                    }
                });
            }
            addVerificationActions(*menu, sourceRow);
            menu->popup(view->viewport()->mapToGlobal(position));
        });
    }

    setupStatusControls();

    connect(m_model, &QAbstractItemModel::rowsInserted, this, &MainWindow::scheduleFavoriteCatalogRefresh);
    connect(m_model, &QAbstractItemModel::rowsRemoved, this, &MainWindow::scheduleFavoriteCatalogRefresh);
    connect(m_model, &QAbstractItemModel::rowsMoved, this, &MainWindow::scheduleFavoriteCatalogRefresh);
    connect(m_model, &QAbstractItemModel::layoutChanged, this, &MainWindow::scheduleFavoriteCatalogRefresh);
    connect(m_model, &QAbstractItemModel::modelReset, this, &MainWindow::scheduleFavoriteCatalogRefresh);
    connect(m_model, &QAbstractItemModel::dataChanged, this,
            [this](const QModelIndex& first, const QModelIndex&, const QList<int>& roles) {
        if (first.column() == SensorTreeModel::Sensor
            && (roles.isEmpty() || roles.contains(SensorTreeModel::SensorIdRole)
                || roles.contains(SensorTreeModel::CpuSensorLocationRole) || roles.contains(SensorTreeModel::GroupSummaryIdRole)
                || ((roles.contains(Qt::DisplayRole) || roles.contains(SensorTreeModel::TranslationSourceRole))
                    && findChild<SettingsDialog*>()))) {
            scheduleFavoriteCatalogRefresh();
        }
    });
    refreshFavoriteCatalog();

    m_systemAppearance = new SystemAppearance(this);
    connect(m_systemAppearance, &SystemAppearance::changed, this, [this] {
        if (m_settings.interface.theme == InterfaceTheme::System) {
            applyTheme();
        }
    });
    retranslateUi();
    applySettings(m_settings);
    if (m_store) {
        restoreWindowLayout(m_store->loadLayout(m_detachedData));
    }
    showWindowMode(m_store ? m_store->loadMainWindowMode(m_detachedData) : MainWindowMode::Sensors);
}

MainWindow::~MainWindow()
{
    disconnect(m_sensorFocusConnection);
}

bool MainWindow::startDiagnosticSession(DiagnosticSessionMode mode, const QString& outputDirectory, QString* failure)
{
    if (m_diagnosticSession) {
        if (m_diagnosticSession->busy())
            return false;
        m_diagnosticSession->deleteLater();
        m_diagnosticSession->hide();
        m_diagnosticSession = nullptr;
        m_statusText->show();
    }
    auto* session = new DiagnosticSession(mode, *m_sources, *m_coordinator, [this] {
        return captureDiagnosticSnapshot(*m_model, *m_panels, m_monitoringStatus,
            m_settings.experimentalSensorsEnabled, m_sources, verificationReportEntries());
    }, m_statusText->parentWidget(), {}, outputDirectory.isEmpty() ? diagnosticOutputDirectory(m_settings.diagnostics) : outputDirectory);
    auto* statusLayout = static_cast<QHBoxLayout*>(m_statusText->parentWidget()->layout());
    statusLayout->insertWidget(0, session, 1);
    connect(session, &DiagnosticStatus::dismissed, m_statusText, &QWidget::show);
    QString error;
    if (!session->start(error)) {
        delete session;
        setMonitoringError({"lhm::MainWindow", QT_TRANSLATE_NOOP("lhm::MainWindow", "Could not start diagnostic recording: %1"), error});
        if (failure)
            *failure = error;
        return false;
    }
    m_diagnosticSession = session;
    m_savedDiagnosticStatus->hide();
    m_statusText->hide();
    connect(session, &DiagnosticSession::sessionFinished, this, [this] {
        if (auto* dialog = findChild<SettingsDialog*>(); dialog && m_store)
            dialog->setDiagnosticSessionOptions(false);
        emit diagnosticSessionFinished();
        if (std::exchange(m_closeAfterDiagnosticSave, false))
            close();
    });
    connect(qApp, &QApplication::aboutToQuit, session, [session] {
        session->finish(QStringLiteral("application_exit"));
    });
    return true;
}

void MainWindow::startTelemetryValidation(SettingsDialog& dialog, const ValidationOptions& options,
                                          const ValidationPreflight& preflight, TurbostatSession* turbostat,
                                          NvmeSmartSession* nvmeSmart)
{
    auto& page = dialog.telemetryValidationPage();
    if (m_diagnosticReportBusy || (m_diagnosticSession && m_diagnosticSession->busy())
        || dialog.findChild<QWidget*>(QStringLiteral("hardwareDiagnosticsDialog"))
        || findChild<QObject*>(QStringLiteral("pinnaclePowerServiceSetup"), Qt::FindDirectChildrenOnly)) {
        page.setResult(tr("Another diagnostic run is active."));
        return;
    }
    QString error;
    if (!startDiagnosticSession(DiagnosticSessionMode::TelemetryValidation, diagnosticOutputDirectory(dialog.diagnosticDraft()), &error)) {
        page.setResult(error.isEmpty() ? tr("Could not start diagnostic recording.") : error);
        return;
    }
    dialog.setDiagnosticSessionOptions(true);
    auto* run = new TelemetryValidationRun(options, preflight, *m_diagnosticSession, *m_sources, *m_coordinator,
        m_monitoringStatus, [this] {
            return captureDiagnosticSnapshot(*m_model, *m_panels, m_monitoringStatus,
                                             m_settings.experimentalSensorsEnabled, m_sources);
        }, turbostat, nvmeSmart, this);
    m_telemetryValidation = run;
    page.setBusy(true);
    connect(run, &TelemetryValidationRun::saved, this, [this](const QString& result) {
        m_telemetryValidation = nullptr;
        if (auto* settings = findChild<SettingsDialog*>()) {
            auto& validation = settings->telemetryValidationPage();
            validation.setBusy(false);
            validation.setProgress(tr("Validation finished"), 100);
            validation.setResult(result);
        }
    });
    connect(run, &TelemetryValidationRun::progressChanged, this, [this](const QString& phase, int percent) {
        if (auto* settings = findChild<SettingsDialog*>())
            settings->telemetryValidationPage().setProgress(phase, percent);
    });
    run->start();
}

void MainWindow::recordDiagnosticSleep(bool sleeping)
{
    if (m_diagnosticSession)
        m_diagnosticSession->prepareForSleep(sleeping);
}

void MainWindow::changeEvent(QEvent* event)
{
    QMainWindow::changeEvent(event);
    if (event->type() == QEvent::LanguageChange && m_model) {
        retranslateUi();
        m_model->retranslate();
        if (auto* dialog = findChild<SettingsDialog*>()) {
            refreshSettingsCatalogs(*dialog, *m_model);
        }
    }
}

void MainWindow::setupStatusControls()
{
    auto* bar = new CompactStatusBar(this);
    setStatusBar(bar);
    auto* statusArea = new QWidget(bar);
    auto* statusLayout = new QHBoxLayout(statusArea);
    statusLayout->setContentsMargins(0, 0, 0, 0);
    statusLayout->setSpacing(0);
    m_statusText = new ElidedLabel(statusArea);
    m_statusText->setObjectName(QStringLiteral("monitoringStatusText"));
    m_statusText->setTextFormat(Qt::PlainText);
    m_statusText->setForegroundRole(QPalette::WindowText);
    m_statusText->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Preferred);
    m_statusText->setMinimumWidth(36);
    m_statusText->setContentsMargins(4, 0, 4, 0);
    statusLayout->addWidget(m_statusText, 1, Qt::AlignLeft);
    m_savedDiagnosticStatus = new DiagnosticStatus(statusArea);
    statusLayout->addWidget(m_savedDiagnosticStatus, 1);
    connect(m_savedDiagnosticStatus, &DiagnosticStatus::dismissed, m_statusText, &QWidget::show);
    bar->addPermanentWidget(statusArea, 1);
    connect(bar, &QStatusBar::messageChanged, m_statusText, [this](const QString& message) {
        m_statusText->setText(message);
        m_statusText->setToolTip(message.isEmpty() ? QString{} : QStringLiteral("<qt>%1</qt>").arg(message.toHtmlEscaped()));
    });

    auto* toolbar = m_statusControls = new StatusControls(bar);
    toolbar->setObjectName(QStringLiteral("panelToolbar"));
    toolbar->setMovable(false);
    toolbar->setFloatable(false);
    toolbar->setIconSize(QSize(statusIconExtent, statusIconExtent));
    toolbar->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Preferred);
    toolbar->setFixedHeight(statusButtonHeight);

    const auto addControl = [toolbar](const char* name, bool checkable, int width = 30) {
        auto* action = toolbar->addAction(QString{});
        action->setObjectName(QString::fromLatin1(name));
        action->setCheckable(checkable);
        auto* button = static_cast<QToolButton*>(toolbar->widgetForAction(action));
        button->setFocusPolicy(Qt::StrongFocus);
        button->setFixedHeight(statusButtonHeight);
        if (width > 0) {
            button->setFixedWidth(width);
        }
        return action;
    };

    auto* modes = m_panelActions = new QActionGroup(toolbar);
    for (int count = 1; count <= maximumSensorPanels; ++count) {
        const auto name = QStringLiteral("panelMode%1").arg(count);
        auto* action = addControl(qPrintable(name), true, 29);
        action->setText(QString::number(count));
        auto* button = static_cast<QToolButton*>(toolbar->widgetForAction(action));
        button->setToolButtonStyle(Qt::ToolButtonTextOnly);
        button->setFocusPolicy(Qt::TabFocus);
        action->setData(count);
        modes->addAction(action);
        action->setChecked(count == m_settings.interface.panelCount);
    }
    connect(modes, &QActionGroup::triggered, this, [this](QAction* action) {
        auto settings = m_settings;
        settings.interface.panelCount = action->data().toInt();
        if (m_store) {
            const auto error = m_store->savePanelCount(settings.interface.panelCount);
            if (!error.isEmpty()) {
                action->setChecked(false);
                for (auto* mode : action->actionGroup()->actions()) {
                    mode->setChecked(mode->data().toInt() == m_settings.interface.panelCount);
                }
                m_statusOverride = error;
                m_statusTimer.start(5000);
                refreshMonitoringStatus();
                qWarning().noquote() << error.translated();
                return;
            }
        }
        applySettings(settings);
    });
    connect(m_panels, &SensorPanelLayout::panelCountChanged, this, [this, modes](int count) {
        m_settings.interface.panelCount = count;
        for (auto* action : modes->actions()) {
            action->setChecked(action->data().toInt() == count);
        }
    });

    m_autoLayoutButton = new QPushButton(toolbar);
    m_autoLayoutButton->setObjectName(QStringLiteral("favoritesAutoLayout"));
    m_autoLayoutButton->setCheckable(true);
    m_autoLayoutButton->setFixedHeight(statusButtonHeight);
    m_autoLayoutButton->setFocusPolicy(Qt::TabFocus);
    m_autoLayoutAction = toolbar->addWidget(m_autoLayoutButton);
    connect(m_autoLayoutButton, &QPushButton::clicked, m_favoritesMonitor, &FavoritesMonitorPage::requestTileAutoLayout);
    m_autoSeparator = toolbar->addSeparator();
    m_autoSeparator->setObjectName(QStringLiteral("favoritesAutoSeparator"));

    const auto addIconGap = [toolbar] {
        auto* gap = new QWidget(toolbar);
        gap->setFixedWidth(statusSectionGap);
        return toolbar->addWidget(gap);
    };
    auto* layouts = new QActionGroup(toolbar);
    m_gridMode = addControl("favoritesLayoutGrid", true);
    m_gridTilesGap = addIconGap();
    m_tilesMode = addControl("favoritesLayoutTiles", true);
    for (auto* action : {m_gridMode, m_tilesMode}) {
        toolbar->widgetForAction(action)->setObjectName(action->objectName());
    }
    layouts->addAction(m_gridMode);
    layouts->addAction(m_tilesMode);
    connect(layouts, &QActionGroup::triggered, this, [this](QAction* action) {
        auto layout = m_favoriteLayout;
        layout.mode = action == m_gridMode ? FavoriteLayoutMode::Grid : FavoriteLayoutMode::Tiles;
        commitFavoriteLayout(std::move(layout));
    });


    toolbar->addSeparator();
    auto* windowModes = new QActionGroup(toolbar);
    m_showSensors = addControl("showSensors", true, statusModeWidth);
    m_showFavorites = addControl("showFavoritesMonitoring", true, statusModeWidth);
    windowModes->addAction(m_showSensors);
    windowModes->addAction(m_showFavorites);
    toolbar->widgetForAction(m_showSensors)->setObjectName(QStringLiteral("statusSensorsSegment"));
    toolbar->widgetForAction(m_showFavorites)->setObjectName(QStringLiteral("statusMonitorSegment"));
    toolbar->setModeActions(m_showSensors, m_showFavorites);
    connect(m_showSensors, &QAction::triggered, this, [this] { switchWindowMode(MainWindowMode::Sensors); });
    connect(m_showFavorites, &QAction::triggered, this, [this] { switchWindowMode(MainWindowMode::Favorites); });

    toolbar->addSeparator();
    m_settingsAction = addControl("openApplicationSettings", false);
    // Keep the active table pane as the selection anchor when opening settings by mouse.
    toolbar->widgetForAction(m_settingsAction)->setFocusPolicy(Qt::TabFocus);
    connect(m_settingsAction, &QAction::triggered, this, [this] { openSettings(); });
    bar->addPermanentWidget(toolbar);
    syncFavoriteControls();
}

void MainWindow::syncFavoriteControls()
{
    const bool monitor = m_windowMode == MainWindowMode::Favorites;
    const bool tiles = m_favoriteLayout.mode == FavoriteLayoutMode::Tiles;
    m_gridMode->setChecked(!tiles);
    m_tilesMode->setChecked(tiles);
    m_autoLayoutButton->setChecked(m_favoriteLayout.tileAutoLayout);
    for (auto* action : {m_gridMode, m_gridTilesGap, m_tilesMode}) {
        action->setVisible(monitor);
    }
    m_autoSeparator->setVisible(monitor && tiles);
    m_autoLayoutAction->setVisible(monitor && tiles);
    updateStatusControlsMinimum();
}

void MainWindow::updateStatusControlsMinimum()
{
    m_statusControls->setMinimumWidth(m_statusControls->sizeHint().width());
    // Let the status bar finish laying out actions whose visibility or size changed.
    QMetaObject::invokeMethod(this, [this] {
        auto* barLayout = statusBar()->layout();
        barLayout->invalidate();
        setMinimumWidth(barLayout->minimumSize().width());
    }, Qt::QueuedConnection);
}

void MainWindow::retranslateUi()
{
    auto title = QStringLiteral("Linux Hardware Monitor");
    const auto version = QApplication::applicationVersion();
    if (!version.isEmpty()) {
        title.append(u' ').append(version);
    }
    const auto decorateTitle = m_detachedData ? dataSessionHooks().title : nullptr;
    setWindowTitle(decorateTitle ? decorateTitle(title) : title);
    const auto labelControl = [this](QAction* action, const QString& name, const QString& tooltip) {
        action->setText(name);
        action->setToolTip(tooltip);
        m_statusControls->widgetForAction(action)->setAccessibleName(name);
    };
    labelControl(m_showSensors, tr("Sensors"), tr("Sensors"));
    labelControl(m_showFavorites, tr("Monitoring"), tr("Monitoring"));
    labelControl(m_settingsAction, tr("Settings"), tr("Settings"));
    labelControl(m_gridMode, tr("Grid"), tr("Adaptive grid"));
    labelControl(m_tilesMode, tr("Tiles"), tr("Adaptive tiles"));
    m_autoLayoutButton->setText(tr("Auto"));
    m_autoLayoutButton->setToolTip(tr("Arrange tiles to fill the available space"));
    m_autoLayoutButton->setAccessibleName(m_autoLayoutButton->text());
    for (auto* action : m_panelActions->actions()) {
        const auto label = tr("Panel count: %1").arg(action->data().toInt());
        action->setToolTip(label);
        m_statusControls->widgetForAction(action)->setAccessibleName(label);
    }
    updateStatusControlsMinimum();
    refreshMonitoringStatus();
}

void MainWindow::switchWindowMode(MainWindowMode mode)
{
    if (mode == m_windowMode) {
        return;
    }
    if (m_store) {
        const auto error = m_store->saveMainWindowMode(mode, m_detachedData);
        if (!error.isEmpty()) {
            showWindowMode(m_windowMode);
            m_statusOverride = error;
            m_statusTimer.start(5000);
            refreshMonitoringStatus();
            qWarning().noquote() << error.translated();
            return;
        }
    }
    showWindowMode(mode);
}

void MainWindow::showWindowMode(MainWindowMode mode)
{
    const bool sensors = mode == MainWindowMode::Sensors;
    const bool modeChanged = m_windowMode != mode;
    m_windowMode = mode;
    m_showSensors->setChecked(sensors);
    m_showFavorites->setChecked(!sensors);
    m_statusControls->setMode(!sensors);
    m_panelActions->setVisible(sensors);
    syncFavoriteControls();
    const QScopedValueRollback switching(m_switchingPage, true);
    if (!sensors && !m_favoriteCardsMaterialized) {
        m_favoriteCardsMaterialized = true;
        m_favoritesMonitor->setFavorites(m_favorites, m_favoriteRows);
    }
    m_pages->setCurrentIndex(sensors ? 0 : 1);
    if (modeChanged) {
        applyStatusBarTheme();
    }
    if (sensors && modeChanged) {
        m_panels->restoreFocus();
    }
}

void MainWindow::scheduleFavoriteCatalogRefresh()
{
    if (std::exchange(m_favoriteCatalogPending, true)) {
        return;
    }
    QMetaObject::invokeMethod(this, [this] {
        m_favoriteCatalogPending = false;
        refreshFavoriteCatalog();
    }, Qt::QueuedConnection);
}

void MainWindow::refreshFavoriteCatalog()
{
    auto* dialog = findChild<SettingsDialog*>();
    FavoriteSensors catalog;
    QHash<SensorId, FavoriteSensor*> selected;
    for (auto& entry : m_favorites) {
        selected.insert(entry.id, &entry);
    }
    m_favoriteRows.clear();
    const auto visit = [&](auto&& self, const QModelIndex& parent) -> void {
        for (int row = 0; row < m_model->rowCount(parent); ++row) {
            const auto index = m_model->index(row, SensorTreeModel::Sensor, parent);
            bool marked = false;
            const auto add = [&](const SensorId& id) {
                auto* favorite = selected.value(id);
                marked |= favorite != nullptr;
                if (!validUserSensorId(id) || m_favoriteRows.contains(id))
                    return;
                m_favoriteRows.insert(id, index);
                if (favorite) {
                    *favorite = favoriteSensor(index, id);
                }
                if (dialog) {
                    catalog.append(favorite ? *favorite : favoriteSensor(index, id));
                }
            };
            add(index.data(SensorTreeModel::SensorIdRole).value<SensorId>());
            const auto summary = index.data(SensorTreeModel::GroupSummaryIdRole).value<SensorId>();
            if (selected.contains(summary) || (dialog && validUserSensorId(summary)
                && index.siblingAtColumn(SensorTreeModel::Current).data(SensorTreeModel::DiagnosticValueRole).isValid()))
                add(summary);
            const auto group = cpuGroupFavoriteId(index);
            if (selected.contains(group) || (dialog && canTrackCpuGroup(*m_model, index)))
                add(group);
            updateFavoriteMarker(index, marked);
            if (m_model->hasChildren(index)) {
                self(self, index);
            }
        }
    };
    visit(visit, {});
    if (dialog) {
        dialog->setFavoriteCatalog(std::move(catalog));
    }
    if (m_favoriteCardsMaterialized) {
        m_favoritesMonitor->setFavorites(m_favorites, m_favoriteRows);
    }
}

void MainWindow::updateFavoriteMarker(const QModelIndex& index, bool favorite)
{
    if (index.isValid() && index.data(SensorTreeModel::FavoriteRole).toBool() != favorite) {
        m_model->setData(index, favorite ? QVariant(true) : QVariant{}, SensorTreeModel::FavoriteRole);
    }
}

void MainWindow::refreshFavoriteLabels(FavoriteSensors& favorites) const
{
    for (auto& entry : favorites) {
        const auto index = m_favoriteRows.value(entry.id);
        if (index.isValid()) {
            entry = favoriteSensor(index, entry.id);
        }
    }
}

void MainWindow::scheduleDefaultMonitoring()
{
    if (!m_defaultMonitoringPending || m_defaultMonitoringQueued)
        return;
    m_defaultMonitoringQueued = true;
    QMetaObject::invokeMethod(this, [this] {
        m_defaultMonitoringQueued = false;
        initializeDefaultMonitoring();
    }, Qt::QueuedConnection);
}

void MainWindow::initializeDefaultMonitoring()
{
    if (!m_defaultMonitoringPending || !m_store || !m_sources->initialSamplingComplete())
        return;
    if (m_store->defaultMonitoringState(m_detachedData) != DefaultMonitoringState::Pending) {
        m_defaultMonitoringPending = false;
        return;
    }
    // Do not replace a monitoring draft while the settings editor is open.
    if (const auto* draft = findChild<SettingsDialog*>(); draft && draft->isVisible())
        return;
    const auto plan = defaultMonitoringPlan(*m_model, detectDefaultMonitoringContext());
    auto colors = m_favoriteColors;
    QRandomGenerator stableColors(0);
    assignFavoriteAccents(colors, plan.favorites, stableColors);
    const auto saved = m_store->initializeDefaultMonitoring(plan.favorites, plan.layout, colors, m_detachedData);
    if (!saved.error.isEmpty()) {
        setMonitoringError(saved.error);
        return;
    }
    m_defaultMonitoringPending = false;
    if (!saved.applied)
        return;
    m_favoriteLayout = plan.layout;
    m_favoritesMonitor->setFavoriteLayout(m_favoriteLayout);
    applyFavoriteColors(std::move(colors));
    applyFavorites(plan.favorites);
    refreshFavoriteCatalog();
    syncFavoriteControls();
}

LocalizedText MainWindow::commitFavorites(FavoriteSensors favorites)
{
    if (sameFavoriteOrder(favorites, m_favorites) && !m_defaultMonitoringPending) {
        return {};
    }
    refreshFavoriteLabels(favorites);
    auto colors = m_favoriteColors;
    assignFavoriteAccents(colors, favorites, *QRandomGenerator::global());
    if (m_store) {
        if (const auto error = m_store->saveFavorites(favorites, m_detachedData,
                                                       m_favoriteColorsNeedSave || colors != m_favoriteColors ? &colors : nullptr);
            !error.isEmpty()) {
            qWarning().noquote() << error.translated();
            return error;
        }
        m_favoriteColorsNeedSave = false;
    }
    m_defaultMonitoringPending = false;
    applyFavoriteColors(std::move(colors));
    applyFavorites(std::move(favorites));
    return {};
}

void MainWindow::commitFavoriteLayout(FavoriteLayoutSettings layout)
{
    if (layout == m_favoriteLayout && !m_defaultMonitoringPending) {
        return;
    }
    // Restore the persisted state if the settings write fails.
    const auto sync = qScopeGuard([this] { syncFavoriteControls(); });
    if (m_store) {
        if (const auto error = m_store->saveFavoriteLayout(layout, m_detachedData); !error.isEmpty()) {
            m_statusOverride = error;
            m_statusTimer.start(5000);
            refreshMonitoringStatus();
            qWarning().noquote() << error.translated();
            return;
        }
    }
    m_defaultMonitoringPending = false;
    m_favoriteLayout = std::move(layout);
    m_favoritesMonitor->setFavoriteLayout(m_favoriteLayout);
}

void MainWindow::applyFavoriteColors(FavoriteColorSettings colors)
{
    if (colors != m_favoriteColors) {
        m_favoriteColors = std::move(colors);
        m_favoritesMonitor->setFavoriteColors(m_favoriteColors);
    }
}

void MainWindow::commitFavoriteAccent(const SensorId& id, int accent)
{
    if (accent < 0 || accent >= favoriteAccentCount
        || std::ranges::find(m_favorites, id, &FavoriteSensor::id) == m_favorites.end()) {
        return;
    }
    auto colors = m_favoriteColors;
    auto& accents = colors.manualAccents;
    if (accents.value(id, -1) == accent) {
        return;
    }
    accents.insert(id, accent);
    if (m_store) {
        if (const auto error = m_store->saveFavoriteColors(colors, m_detachedData); !error.isEmpty()) {
            m_statusOverride = error;
            m_statusTimer.start(5000);
            refreshMonitoringStatus();
            qWarning().noquote() << error.translated();
            return;
        }
        m_favoriteColorsNeedSave = false;
    }
    applyFavoriteColors(std::move(colors));
}

void MainWindow::applyFavorites(FavoriteSensors favorites)
{
    const auto previous = std::exchange(m_favorites, std::move(favorites));
    m_favoriteHistory.setFavorites(m_favorites);
    const auto mark = [this](const SensorId& id) {
        const auto index = m_favoriteRows.value(id);
        if (index.isValid()) {
            updateFavoriteMarker(index, std::ranges::any_of(m_favorites, [&](const auto& entry) {
                return m_favoriteRows.value(entry.id) == index;
            }));
        }
    };
    for (const auto& entry : previous) {
        if (std::ranges::find(m_favorites, entry.id, &FavoriteSensor::id) == m_favorites.end()) {
            mark(entry.id);
        }
    }
    for (const auto& entry : m_favorites) {
        mark(entry.id);
    }
    if (m_favoriteCardsMaterialized) {
        m_favoritesMonitor->setFavorites(m_favorites, m_favoriteRows);
    }
    emit favoritesChanged();
}

void MainWindow::toggleFavorite(const FavoriteSensor& sensor)
{
    auto draft = m_favorites;
    const auto selected = std::ranges::find(draft, sensor.id, &FavoriteSensor::id);
    LocalizedText error;
    if (selected != draft.end()) {
        draft.erase(selected);
        error = commitFavorites(std::move(draft));
    } else if (addFavorite(draft, sensor)) {
        error = commitFavorites(std::move(draft));
    } else {
        error = {"lhm::MainWindow", QT_TRANSLATE_NOOP("lhm::MainWindow", "Favorites already contain %1 sensors. Remove one to add another."),
                 QString::number(favoriteSensorLimit)};
    }
    if (!error.isEmpty()) {
        m_statusOverride = error;
        m_statusTimer.start(5000);
        refreshMonitoringStatus();
    }
}

DiagnosticRoots MainWindow::diagnosticRoots() const
{
    const auto fixture = qEnvironmentVariable("SENSORS_SYSFS_ROOT");
    if (m_detachedData) {
        return {QString{}, QString{}, QString{}};
    }
    if (!fixture.isEmpty() && QDir::cleanPath(fixture) != u"/sys") {
        return {fixture, QDir(fixture).filePath(QStringLiteral("proc")),
                QDir(fixture).filePath(QStringLiteral("run/udev/data"))};
    }
    return {};
}

void MainWindow::checkRaplSetupOnStartup()
{
    const auto roots = diagnosticRoots();
    if (!m_store || roots.sys != u"/sys") {
        return;
    }
    offerRaplSetup(*this, *m_store, [this, roots] {
        const auto snapshot = captureDiagnosticSnapshot(*m_model, *m_panels, m_monitoringStatus,
                                                        m_settings.experimentalSensorsEnabled, m_sources);
        startRaplSetup(*this, [snapshot, roots] { return buildDiagnosticReport(*snapshot, roots).json; });
    });
}

bool MainWindow::exportDiagnosticReport(const QString& path) const
{
    const auto snapshot = captureDiagnosticSnapshot(*m_model, *m_panels, m_monitoringStatus,
        m_settings.experimentalSensorsEnabled, m_sources, verificationReportEntries());
    return buildDiagnosticReport(*snapshot, diagnosticRoots()).save(path);
}

QJsonArray MainWindow::verificationReportEntries() const
{
    const SensorVerificationStore store(SettingsStore::sensorVerificationPath(m_detachedData));
    const auto marks = store.load();
    if (!marks || marks->isEmpty())
        return {};
    return exportSensorVerifications(*marks, *m_model, diagnostics::collectDiagnosticPlatformIdentity(diagnosticRoots()));
}

void MainWindow::addVerificationActions(QMenu& menu, const QModelIndex& row)
{
    const bool experimental = row.data(SensorTreeModel::ExperimentalRole).toBool();
    const bool boardInput = row.data(SensorTreeModel::BoardInputRole).toBool();
    const auto id = row.data(SensorTreeModel::SensorIdRole).value<SensorId>();
    if (!m_settings.diagnostics.debugMode || (!experimental && !boardInput) || !validUserSensorId(id))
        return;
    const SensorVerificationStore store(SettingsStore::sensorVerificationPath(m_detachedData));
    const auto marks = store.load();
    if (!menu.actions().isEmpty())
        menu.addSeparator();
    if (!marks) {
        menu.addAction(tr("Could not read saved verifications"))->setEnabled(false);
        return;
    }
    const auto match = std::ranges::find_if(*marks, [&](const auto& mark) { return mark.capture.id == id; });
    const auto previous = match == marks->end() ? std::nullopt : std::optional{*match};
    if (previous) {
        const auto platform = diagnostics::collectDiagnosticPlatformIdentity(diagnosticRoots());
        const auto current = captureSensorVerification(*m_model, row, platform);
        const auto status = SensorVerificationDialog::currencyText(verificationCurrency(previous->capture, current));
        if (!status.isEmpty())
            menu.addAction(status)->setEnabled(false);
    }
    auto* edit = menu.addAction(previous ? tr("Edit verification…")
        : experimental ? tr("Mark as verified…") : tr("Confirm input assignment…"));
    edit->setObjectName(QStringLiteral("editSensorVerification"));
    connect(edit, &QAction::triggered, this, [this, row = QPersistentModelIndex(row), id, previous] {
        if (m_settings.diagnostics.debugMode && row.data(SensorTreeModel::SensorIdRole).value<SensorId>() == id)
            openSensorVerification(*this, row, previous);
    });
    if (previous) {
        auto* remove = menu.addAction(tr("Delete verification…"));
        remove->setObjectName(QStringLiteral("deleteSensorVerification"));
        connect(remove, &QAction::triggered, this, [this, store, previous] {
            if (!m_settings.diagnostics.debugMode)
                return;
            const auto title = tr("Sensor verification");
            QMessageBox confirm(QMessageBox::Question, title, tr("Delete this saved verification?"),
                                QMessageBox::Yes | QMessageBox::No, this);
            confirm.setPalette(palette());
            if (confirm.exec() == QMessageBox::Yes && !store.update(previous, std::nullopt)) {
                QMessageBox error(QMessageBox::Warning, title, tr("Could not update the saved verification. Reopen it and try again."),
                                  QMessageBox::Ok, this);
                error.setPalette(palette());
                error.exec();
            }
        });
    }
}

void MainWindow::openSensorVerification(QWidget& parent, const QPersistentModelIndex& row,
                                        std::optional<SensorVerification> previous)
{
    const bool experimental = row.data(SensorTreeModel::ExperimentalRole).toBool();
    const bool boardInput = row.data(SensorTreeModel::BoardInputRole).toBool();
    const auto id = previous ? previous->capture.id : row.data(SensorTreeModel::SensorIdRole).value<SensorId>();
    if (!previous && (!validUserSensorId(id) || (!experimental && !boardInput)))
        return;
    const auto platform = diagnostics::collectDiagnosticPlatformIdentity(diagnosticRoots());
    auto current = captureSensorVerification(*m_model, row, platform);
    SensorVerificationDialog::ReadCurrent readCurrent;
    if (experimental || boardInput) {
        readCurrent = [this, row, id, platform]() -> std::optional<VerificationCapture> {
            if (row.data(SensorTreeModel::SensorIdRole).value<SensorId>() != id)
                return std::nullopt;
            return captureSensorVerification(*m_model, row, platform);
        };
    }
    const SensorVerificationStore store(SettingsStore::sensorVerificationPath(m_detachedData));
    const auto name = row.isValid() ? row.data().toString() : id.component + QStringLiteral(" · ") + id.channel;
    auto* dialog = new SensorVerificationDialog(parent, name, std::move(current),
        experimental || (previous && previous->comparison), boardInput || (previous && previous->assignment),
        previous, std::move(readCurrent), [store, previous](const auto& replacement) { return store.update(previous, replacement); });
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setTheme(*m_theme);
    dialog->open();
}

void MainWindow::openSavedVerifications(SettingsDialog& parent)
{
    if (!parent.diagnosticDraft().debugMode)
        return;
    const SensorVerificationStore store(SettingsStore::sensorVerificationPath(m_detachedData));
    auto marks = store.load();
    const bool canSelect = marks && !marks->isEmpty();
    auto* dialog = new QDialog(&parent);
    dialog->setObjectName(QStringLiteral("savedSensorVerificationsDialog"));
    dialog->setWindowTitle(tr("Saved sensor verifications"));
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setAttribute(Qt::WA_WindowPropagation);
    dialog->setMinimumWidth(340);

    auto* layout = new QVBoxLayout(dialog);
    layout->setContentsMargins(0, 12, 0, 0);
    layout->setSpacing(10);
    auto* form = new QFormLayout;
    form->setContentsMargins(12, 0, 12, 0);
    layout->addLayout(form);
    SettingsComboBox* selection = nullptr;
    if (canSelect) {
        selection = new SettingsComboBox(dialog);
        selection->setMinimumContentsLength(25);
        selection->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        for (const auto& mark : *marks) {
            const auto& id = mark.capture.id;
            selection->addItem(QStringLiteral("%1 · %2 · %3 · %4").arg(id.source, id.component, id.channel, id.quantity));
        }
        form->addRow(tr("Sensor"), selection);
    } else {
        auto* message = new QLabel(marks ? tr("No sensor verifications have been saved.")
                                        : tr("Could not read saved verifications"), dialog);
        message->setTextFormat(Qt::PlainText);
        message->setWordWrap(true);
        form->addRow(message);
    }

    auto* footer = new QFrame(dialog);
    footer->setObjectName(QStringLiteral("settingsFooter"));
    auto* footerLayout = new QVBoxLayout(footer);
    footerLayout->setContentsMargins(12, 10, 12, 12);
    auto* buttons = new QDialogButtonBox(canSelect ? QDialogButtonBox::Ok | QDialogButtonBox::Cancel
                                                  : QDialogButtonBox::StandardButtons(QDialogButtonBox::Close), footer);
    footerLayout->addWidget(buttons);
    layout->addWidget(footer);
    connect(buttons, &QDialogButtonBox::accepted, dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
    if (selection) {
        connect(dialog, &QDialog::accepted, &parent, [this, &parent, selection, marks = std::move(*marks)] {
            const auto& mark = marks.at(selection->currentIndex());
            refreshFavoriteCatalog();
            openSensorVerification(parent, m_favoriteRows.value(mark.capture.id), mark);
        });
    }
    installSettingsControlStyle(*dialog);
    installDialogTitleBar(*dialog);
    if (selection)
        selection->setTheme(*m_theme);
    dialog->open();
}

void MainWindow::showDiagnosticSaved(const QString& path, const QString& message)
{
    if (m_diagnosticSession && m_diagnosticSession->busy())
        return;
    if (m_diagnosticSession)
        m_diagnosticSession->hide();
    m_savedDiagnosticStatus->setSavedResult(QFileInfo(path).absolutePath(), message);
    m_statusText->hide();
    m_savedDiagnosticStatus->show();
}

void MainWindow::openDiagnosticReport(SettingsDialog& parent, bool extended)
{
    for (auto* existing : parent.findChildren<DiagnosticReportDialog*>(Qt::FindDirectChildrenOnly)) {
        if (existing->isVisible()) {
            existing->raise();
            existing->activateWindow();
            return;
        }
    }
    const auto draft = parent.diagnosticDraft();
    auto* report = new DiagnosticReportDialog(&parent, diagnosticOutputDirectory(draft), extended);
    report->setAttribute(Qt::WA_DeleteOnClose);
    report->setStartAvailable(!m_diagnosticReportBusy);
    connect(report, &DiagnosticReportDialog::runRequested, this, [this, report] { startDiagnosticReport(*report); });
    connect(report, &DiagnosticReportDialog::reportSaved, this, [this](const QString& path) {
        showDiagnosticSaved(path, tr("Diagnostic report saved · %1").arg(QFileInfo(path).fileName()));
    });
    connect(this, &MainWindow::diagnosticReportBusyChanged, report,
            [report](bool busy) { report->setStartAvailable(!busy); });
    report->open();
    if (!extended && !m_diagnosticReportBusy)
        report->beginRun();
}

void MainWindow::startDiagnosticReport(DiagnosticReportDialog& dialog)
{
    if (m_diagnosticReportBusy || m_telemetryValidation) {
        dialog.showCollectionError();
        return;
    }
    std::shared_ptr<const DiagnosticSnapshot> snapshot;
    try {
        snapshot = captureDiagnosticSnapshot(*m_model, *m_panels, m_monitoringStatus,
            m_settings.experimentalSensorsEnabled, m_sources, verificationReportEntries());
    } catch (const std::exception&) {
        dialog.showCollectionError();
        return;
    }
    m_diagnosticReportBusy = true;
    emit diagnosticReportBusyChanged(true);

    const auto roots = diagnosticRoots();
    struct RunEvent {
        DiagnosticRunStage stage;
        std::shared_ptr<DiagnosticRunResult> completion;
    };
    auto* watcher = new QFutureWatcher<RunEvent>(this);
    const auto cancel = [watcher] { watcher->cancel(); };
    connect(&dialog, &QObject::destroyed, watcher, cancel);
    connect(&dialog, &QDialog::finished, watcher, cancel);
    connect(this, &QObject::destroyed, watcher, cancel);
    connect(this, &MainWindow::diagnosticRunCancelRequested, watcher, cancel);
    connect(qApp, &QCoreApplication::aboutToQuit, watcher, cancel);
    connect(watcher, &QFutureWatcherBase::resultReadyAt, &dialog, [watcher, &dialog](int index) {
        if (!watcher->isCanceled()) {
            const auto event = watcher->resultAt(index);
            if (!event.completion) {
                dialog.setRunStage(event.stage);
            }
        }
    });
    connect(watcher, &QFutureWatcherBase::finished, this,
            [this, watcher, report = QPointer<DiagnosticReportDialog>(&dialog)] {
        watcher->deleteLater();
        m_diagnosticReportBusy = false;
        emit diagnosticReportBusyChanged(false);
        if (!report || !report->isVisible() || watcher->isCanceled()) {
            return;
        }
        try {
            const auto result = watcher->resultAt(watcher->future().resultCount() - 1).completion;
            if (result && result->report) {
                report->showReport(std::move(*result->report));
            } else if (!result || result->status == DiagnosticRunStatus::BaselineFailed) {
                report->showCollectionError();
            }
        } catch (const std::exception&) {
            report->showCollectionError();
        }
    });
    watcher->setFuture(QtConcurrent::run([snapshot, roots, extended = dialog.extended()](QPromise<RunEvent>& promise) {
        const auto cancelled = [&promise] { return promise.isCanceled(); };
        const auto build = [&] { return buildDiagnosticReport(*snapshot, roots, cancelled); };
        auto result = extended
            ? runDiagnosticReport(build, roots, cancelled,
                [&](DiagnosticRunStage stage) { promise.addResult(RunEvent{stage, {}}); })
            : DiagnosticRunResult{DiagnosticRunStatus::Completed, build()};
        if (!promise.isCanceled()) {
            promise.addResult(RunEvent{DiagnosticRunStage::Finalize, std::make_shared<DiagnosticRunResult>(std::move(result))});
        }
    }));
}

void MainWindow::setMonitoringError(LocalizedText error)
{
    m_monitoringError = std::move(error);
    refreshMonitoringStatus();
}

void MainWindow::refreshMonitoringStatus()
{
    auto* bar = statusBar();
    if (m_detachedData) {
        const auto describe = dataSessionHooks().summary;
        const auto summary = describe ? describe(m_dataRows) : QString{};
        bar->showMessage(m_statusOverride.isEmpty() ? summary : m_statusOverride.translated());
        const auto describeDetails = dataSessionHooks().details;
        const auto details = describeDetails ? describeDetails() : QString{};
        m_statusText->setToolTip(details.isEmpty() ? bar->currentMessage()
            : QStringLiteral("<qt>%1<br>%2</qt>").arg(bar->currentMessage().toHtmlEscaped(), details.toHtmlEscaped()));
        return;
    }
    const auto summary = m_monitoringStatus.summary(m_settings.monitoring.mainInterval, !m_monitoringError.isEmpty());
    auto details = m_monitoringStatus.details();
    if (!m_monitoringError.isEmpty()) {
        details += QStringLiteral("<br>") + m_monitoringError.translated().toHtmlEscaped();
    }
    const auto message = m_statusOverride.isEmpty() ? summary : m_statusOverride.translated();
    if (message != summary) {
        details += QStringLiteral("<br>") + message.toHtmlEscaped();
    }
    details = QStringLiteral("<qt>%1</qt>").arg(details);
    bar->showMessage(message);
    if (details != m_statusText->toolTip()) {
        m_statusText->setToolTip(details);
    }
}

void MainWindow::applyTheme()
{
    const auto next = m_settings.interface.theme == InterfaceTheme::System
        ? m_systemAppearance->theme() : UiTheme::resolve(m_settings.interface.theme);
    if (m_theme && *m_theme == next) {
        return;
    }
    m_theme = next;
    const auto& theme = *m_theme;
    const auto colors = theme.widgetPalette();
    setPalette(colors);
    QToolTip::setPalette(colors);
    if (auto* dialog = findChild<SettingsDialog*>()) {
        dialog->setTheme(theme);
    }
    for (auto* dialog : findChildren<SensorVerificationDialog*>())
        dialog->setTheme(theme);
    const bool lightBlue = m_settings.interface.theme == InterfaceTheme::SoftBlueLight;
    const auto& iconInk = lightBlue ? theme.link : theme.text;
    const auto& selection = lightBlue ? theme.hoveredRow : theme.selection;
    const auto& hover = lightBlue ? theme.control : theme.hoveredRow;
    const auto focus = lightBlue ? theme.component : theme.selection.lighter(122);
    m_statusControls->setModeColors(theme, selection);
    m_statusControls->setStyleSheet(QStringLiteral(
        "QToolBar { border: 0; background: transparent; spacing: 0; padding: 0; }"
        "QToolBar::separator { width: 1px; margin: 0 %9px; background: %1; }"
        "QToolButton { border: 0; border-radius: 5px; padding: 0; color: %2; background: transparent; }"
        "QToolButton:enabled:hover { background: %6; }"
        "QToolButton:checked, QToolButton:checked:hover { background: %4; }"
        "QToolButton:focus, QToolButton:checked:focus { background: %8; }"
        "QToolButton:disabled { color: %7; }"
        "QToolButton#favoritesLayoutGrid, QToolButton#favoritesLayoutTiles { background: transparent; }"
        "QToolButton#favoritesLayoutGrid:enabled:hover, QToolButton#favoritesLayoutTiles:enabled:hover { background: %6; }"
        "QToolButton#favoritesLayoutGrid:checked, QToolButton#favoritesLayoutTiles:checked { background: %4; }"
        "QToolButton#favoritesLayoutGrid:checked:hover, QToolButton#favoritesLayoutTiles:checked:hover { background: %4; }"
        "QPushButton#favoritesAutoLayout { border: 1px solid %1; border-radius: 7px;"
        " padding: 0 10px; color: %2; background: %3; }"
        "QPushButton#favoritesAutoLayout:enabled:hover { background: %6; }"
        "QPushButton#favoritesAutoLayout:checked, QPushButton#favoritesAutoLayout:checked:hover { background: %4; border-color: %5; }"
        "QToolButton#statusSensorsSegment, QToolButton#statusMonitorSegment { background: transparent; border-radius: 6px; }"
        "QToolButton#statusSensorsSegment:!checked:hover, QToolButton#statusMonitorSegment:!checked:hover {"
        " background: rgba(127, 127, 127, 30); }")
        .arg(theme.border.name(), theme.text.name(), theme.control.name(), selection.name(),
             theme.link.name(), hover.name(), theme.mutedText.name(), focus.name(),
             QString::number(statusSectionGap)));
    applyStatusBarTheme();
    m_gridMode->setIcon(statusSvgIcon(QStringLiteral("ui_grid.svg"), iconInk, theme.mutedText));
    m_tilesMode->setIcon(statusSvgIcon(QStringLiteral("ui_tiles.svg"), iconInk, theme.mutedText));
    m_showSensors->setIcon(statusSvgIcon(QStringLiteral("ui_sensors.svg"), iconInk, theme.mutedText));
    m_showFavorites->setIcon(statusSvgIcon(QStringLiteral("ui_monitor.svg"), iconInk, theme.mutedText));
    m_settingsAction->setIcon(settingsIcon(iconInk, m_statusControls->iconSize()));
    updateStatusControlsMinimum();
    auto sensorPagePalette = colors;
    sensorPagePalette.setColor(QPalette::Window, theme.sensorPage);
    m_panels->setPalette(sensorPagePalette);
    for (int i = 0; i < m_panels->count(); ++i) {
        static_cast<SensorTreeView*>(m_panels->widget(i))->setTheme(theme);
    }
    m_favoritesMonitor->setTheme(theme);
}

void MainWindow::applyStatusBarTheme()
{
    const auto& theme = *m_theme;
    const auto& background = m_windowMode == MainWindowMode::Favorites ? theme.favorites.page : theme.sensorPage;
    statusBar()->setStyleSheet(QStringLiteral(
        "QStatusBar { background: %1; border: 0; } QStatusBar::item { border: 0; }"
        "QLabel#monitoringStatusText, QLabel#diagnosticStatusText { color: %2; }"
        "QStatusBar QPushButton { background: %3; color: %2; border: 1px solid %4; border-radius: 5px; padding: 2px 7px; }"
        "QStatusBar QPushButton:hover { background: %5; }")
        .arg(background.name(), theme.text.name(), theme.control.name(), theme.border.name(), theme.hoveredRow.name()));
}

bool MainWindow::applySettings(const ApplicationSettings& settings)
{
    if (!settings.isValid()) {
        return false;
    }
    m_settings = settings;
    applyTheme();
    m_coordinator->setUserThresholds(m_settings.userThresholds);
    m_favoritesMonitor->setThresholdRules(m_settings.userThresholds);
    m_sources->applySettings(m_settings);
    m_model->setMemoryVolumeUnit(m_settings.interface.memoryVolumeUnit);
    m_panels->applyInterfaceSettings(m_settings.interface);
    m_favoritesMonitor->applyInterfaceSettings(m_settings.interface);
    if (m_translations && !m_translations->setLanguage(m_settings.language)) {
        qWarning().noquote() << tr("Could not load the selected interface language. English is used instead.");
    }
    refreshMonitoringStatus();
    emit monitoringIntervalApplied(m_settings.monitoring.mainInterval);
    return true;
}

QList<LocalizedText> MainWindow::commitSettings(ApplicationSettings settings, FavoriteSensors favorites,
    bool colorsEnabled, const QHash<SensorId, SensorScaleCandidate>& scales,
    const FavoriteLayoutSettings* factoryLayout, bool pendingMonitoring, bool* autostartAttempted)
{
    if (autostartAttempted)
        *autostartAttempted = false;
    if (!settings.isValid()) {
        return {{"SettingsStore", QT_TRANSLATE_NOOP("SettingsStore", "Invalid settings values.")}};
    }
    // Applying a pending settings draft confirms its current monitoring selection,
    // including an intentionally empty list, before delayed defaults can replace it.
    const bool saveFavorites = factoryLayout || m_defaultMonitoringPending || !sameFavoriteOrder(favorites, m_favorites);
    const bool saveScales = scales != m_favoriteLayout.manualScales;
    if (saveFavorites) {
        refreshFavoriteLabels(favorites);
    }
    auto colors = factoryLayout ? FavoriteColorSettings{} : m_favoriteColors;
    colors.enabled = colorsEnabled;
    assignFavoriteAccents(colors, favorites, *QRandomGenerator::global());
    QList<LocalizedText> errors;
    if (m_store) {
        const bool requested = settings.startup.autostart;
        const bool enabled = m_autostart.status().enabled;
        settings.startup.autostart = enabled;
        const bool saveThresholds = settings.userThresholds != m_settings.userThresholds;
        auto resetLayout = factoryLayout ? *factoryLayout : FavoriteLayoutSettings{};
        resetLayout.manualScales = scales;
        const auto saved = factoryLayout
            ? m_store->restoreDefaults(settings, favorites, resetLayout, colors, m_detachedData, pendingMonitoring)
            : m_store->saveSettings(settings, saveThresholds,
                                                     saveFavorites ? &favorites : nullptr, m_detachedData,
                                                     m_favoriteColorsNeedSave || colors != m_favoriteColors ? &colors : nullptr,
                                                     saveScales ? &scales : nullptr);
        if (!saved.isEmpty()) {
            m_settings.startup.autostart = enabled;
            return {saved};
        }
        m_favoriteColorsNeedSave = false;
        if (autostartAttempted)
            *autostartAttempted = true;
        const auto result = m_autostart.setEnabled(requested, settings.startup.startMinimized);
        settings.startup.autostart = result.enabled;
        if (!result.error.isEmpty()) {
            errors.append(result.error);
        }
        if (result.enabled != enabled) {
            const auto error = m_store->saveAutostart(result.enabled);
            if (!error.isEmpty()) {
                errors.append(error);
            }
        }
    }
    if (saveFavorites) m_defaultMonitoringPending = false;
    applySettings(settings);
    if (factoryLayout) {
        // Drop runtime state as well as persisted preferences. The verification
        // store and previously exported files are deliberately independent.
        applyFavorites({});
        m_favoriteLayout = *factoryLayout;
        m_favoriteLayout.manualScales = scales;
        m_favoritesMonitor->setFavoriteLayout(m_favoriteLayout);
        m_favoritesMonitor->setFavoriteChartSettings({});
        m_coordinator->resetStatistics();
        m_favoritesMonitor->historyReset();
        m_panels->resetLayout();
        setWindowState(Qt::WindowNoState);
        resize(QSize(980, 600).boundedTo(screen()->availableGeometry().size()));
        showWindowMode(MainWindowMode::Sensors);
        m_statusOverride = {};
        m_statusTimer.stop();
        m_defaultMonitoringPending = pendingMonitoring;
    } else if (saveScales) {
        m_favoriteLayout.manualScales = scales;
        m_favoritesMonitor->setFavoriteLayout(m_favoriteLayout);
    }
    applyFavoriteColors(std::move(colors));
    if (saveFavorites) {
        applyFavorites(std::move(favorites));
    }
    if (factoryLayout) {
        refreshFavoriteCatalog();
        syncFavoriteControls();
    }
    return errors;
}

void MainWindow::restoreWindowLayout(const WindowLayout& saved)
{
    const auto normal = saved.normalGeometry;
    constexpr int maxCoordinate = 1000000;
    const bool valid = normal.left() >= -maxCoordinate && normal.top() >= -maxCoordinate
        && normal.right() <= maxCoordinate && normal.bottom() <= maxCoordinate && normal.isValid();
    const bool restorePosition = valid && m_settings.startup.restoreWindowPosition
        && !QGuiApplication::platformName().startsWith(QLatin1StringView("wayland"));
    auto* target = restorePosition ? QGuiApplication::screenAt(normal.center()) : screen();
    if (!target) {
        target = QGuiApplication::primaryScreen();
    }
    if (target) {
        const auto available = target->availableGeometry();
        const auto requestedSize = valid ? normal.size() : size();
        const auto restoredSize = requestedSize.expandedTo(minimumSizeHint()).boundedTo(available.size());
        resize(restoredSize);
        if (restorePosition) {
            const auto position = available.intersects(normal) ? normal.topLeft()
                : available.center() - QPoint(restoredSize.width() / 2, restoredSize.height() / 2);
            move(std::clamp(position.x(), available.left(), available.right() - restoredSize.width() + 1),
                 std::clamp(position.y(), available.top(), available.bottom() - restoredSize.height() + 1));
        }
    }
    layout()->activate();
    m_panels->restoreLayout(saved.panels);
    if (saved.maximized) {
        setWindowState(windowState() | Qt::WindowMaximized);
    }
}

void MainWindow::showEvent(QShowEvent* event)
{
    QMainWindow::showEvent(event);
    m_sources->start();
    auto* handle = windowHandle();
    if (!m_store || m_trackingScreen || !handle) {
        return;
    }
    m_trackingScreen = true;
    const auto watchScreen = [this](QScreen* output) {
        disconnect(m_screenAreaChanged);
        if (output) {
            m_screenAreaChanged = connect(output, &QScreen::availableGeometryChanged, this, &MainWindow::fitVisibleSize);
            fitVisibleSize(output->availableGeometry());
        }
    };
    connect(handle, &QWindow::screenChanged, this, watchScreen);
    connect(handle, &QWindow::windowStateChanged, this, [this] {
        if (auto* output = screen()) {
            fitVisibleSize(output->availableGeometry());
        }
    });
    watchScreen(handle->screen());
}

void MainWindow::fitVisibleSize(const QRect& available)
{
    if (isMaximized() || isMinimized() || isFullScreen()) {
        return;
    }
    const auto frame = windowHandle()->frameMargins();
    const auto usable = available.size() - QSize(frame.left() + frame.right(), frame.top() + frame.bottom());
    if (usable.isValid() && size().boundedTo(usable) != size()) {
        resize(size().boundedTo(usable));
    }
}

void MainWindow::closeEvent(QCloseEvent* event)
{
    if (m_diagnosticSession && m_diagnosticSession->busy()) {
        event->ignore();
        m_closeAfterDiagnosticSave = true;
        if (m_telemetryValidation)
            m_telemetryValidation->stop(QStringLiteral("application_exit"));
        else
            m_diagnosticSession->finish(QStringLiteral("application_exit"));
        return;
    }
    QMainWindow::closeEvent(event);
    if (!event->isAccepted()) {
        return;
    }
    emit diagnosticRunCancelRequested();
    m_sources->stop();
    if (m_store) {
        const WindowLayout layout{normalGeometry(), isMaximized(), m_panels->layoutState()};
        const auto error = m_store->saveLayout(layout, m_detachedData);
        if (!error.isEmpty()) {
            qWarning().noquote() << error.translated();
        }
    }
}

void MainWindow::openSettings(SettingsTarget target, const SensorId& sensor)
{
    const auto focusSettingsTarget = [&](SettingsDialog& dialog) {
        switch (target) {
        case SettingsTarget::Default: break;
        case SettingsTarget::Thresholds: dialog.focusThresholdSensor(sensor); break;
        case SettingsTarget::ScaleRange: dialog.focusScaleSensor(sensor); break;
        case SettingsTarget::Monitoring: dialog.focusMonitoring(); break;
        }
    };
    if (auto* existing = findChild<SettingsDialog*>()) {
        focusSettingsTarget(*existing);
        return;
    }
    const auto state = m_store ? m_autostart.status() : XdgAutostart::Result{};
    if (m_store) {
        m_settings.startup.autostart = state.enabled;
    }
    auto* dialog = new SettingsDialog(m_settings, m_store != nullptr, !m_detachedData, this, m_favorites,
                                      m_favoriteColors.enabled);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setAttribute(Qt::WA_WindowPropagation);
    dialog->setTheme(*m_theme);
    connect(dialog, &QDialog::finished, this, [this] { scheduleDefaultMonitoring(); });
    connect(dialog, &SettingsDialog::factoryDefaultsRequested, this, [this, dialog] {
        DefaultMonitoringPlan plan;
        const bool deferred = !m_detachedData && !m_sources->initialSamplingComplete();
        if (!deferred)
            plan = defaultMonitoringPlan(*m_model, detectDefaultMonitoringContext());
        else {
            plan.layout.mode = FavoriteLayoutMode::Tiles;
            plan.layout.tileAutoLayout = true;
        }
        dialog->setFactoryDefaultMonitoring(std::move(plan.favorites), std::move(plan.layout), deferred);
    });
    connect(dialog, &SettingsDialog::savedSensorVerificationsRequested, this, [this, dialog] {
        openSavedVerifications(*dialog);
    });
    if (m_store && !m_detachedData) {
        dialog->setDiagnosticSessionOptions(m_diagnosticSession && m_diagnosticSession->busy());
        connect(dialog, &SettingsDialog::diagnosticSessionRestartRequested, this, [this, dialog](DiagnosticSessionMode mode) {
            if (m_diagnosticSession && m_diagnosticSession->busy())
                return;
            const auto directory = diagnosticOutputDirectory(dialog->diagnosticDraft());
            if (const auto error = prepareDiagnosticOutputDirectory(directory); !error.isEmpty()) {
                dialog->showApplyError({{"lhm::MainWindow",
                    QT_TRANSLATE_NOOP("lhm::MainWindow", "Could not start diagnostic recording: %1"), error}},
                    m_settings.startup.autostart);
                return;
            }
            const auto error = m_store->armDiagnosticSession(mode, directory);
            if (!error.isEmpty()) {
                dialog->showApplyError({error}, m_settings.startup.autostart);
                return;
            }
            dialog->close();
            emit diagnosticRestartRequested();
        });
        const auto roots = diagnosticRoots();
        const bool live = roots.sys == u"/sys";
        auto& validation = dialog->telemetryValidationPage();
        validation.setBusy(m_telemetryValidation);
        connect(&validation, &TelemetryValidationPage::startRequested, this,
            [this, dialog](const auto& options, const auto& preflight, auto* turbostat, auto* nvmeSmart) {
                startTelemetryValidation(*dialog, options, preflight, turbostat, nvmeSmart);
            });
        connect(&validation, &TelemetryValidationPage::stopRequested, this, [this] {
            if (m_telemetryValidation)
                m_telemetryValidation->stop(QStringLiteral("user_stopped"));
        });
        dialog->setHardwareDiagnosticPlatform(live);
        connect(dialog, &SettingsDialog::hardwareDiagnosticsRequested, this, [this, dialog, live](HardwareDiagnosticAction action) {
            if (!live)
                return;
            if (m_telemetryValidation) {
                dialog->setHardwareDiagnosticResult(action, tr("A telemetry validation run is active."));
                return;
            }
            startHardwareDiagnostics(*dialog, *m_coordinator, action, [this] {
                return captureDiagnosticSnapshot(*m_model, *m_panels, m_monitoringStatus,
                                                 m_settings.experimentalSensorsEnabled, m_sources);
            }, [this, dialog = QPointer<SettingsDialog>(dialog), action](const QString& result, const QString& archive) {
                if (dialog)
                    dialog->setHardwareDiagnosticResult(action, result);
                if (!archive.isEmpty())
                    showDiagnosticSaved(archive, result);
            }, diagnosticOutputDirectory(dialog->diagnosticDraft()));
        });
    }
    dialog->setScaleSettings(*m_model, m_favoriteLayout.manualScales);
    const auto refreshCatalogs = [this, dialog] { refreshSettingsCatalogs(*dialog, *m_model); };
    refreshCatalogs();
    refreshFavoriteCatalog();
    const auto refreshPending = std::make_shared<bool>(false);
    const auto scheduleCatalogRefresh = [dialog, refreshCatalogs, refreshPending] {
        if (!std::exchange(*refreshPending, true)) {
            QMetaObject::invokeMethod(dialog, [refreshCatalogs, refreshPending] {
                *refreshPending = false;
                refreshCatalogs();
            }, Qt::QueuedConnection);
        }
    };
    connect(m_model, &QAbstractItemModel::rowsInserted, dialog, scheduleCatalogRefresh);
    connect(m_model, &QAbstractItemModel::rowsRemoved, dialog, scheduleCatalogRefresh);
    connect(m_model, &QAbstractItemModel::rowsMoved, dialog, scheduleCatalogRefresh);
    connect(m_model, &QAbstractItemModel::modelReset, dialog, scheduleCatalogRefresh);
    connect(m_model, &QAbstractItemModel::dataChanged, dialog,
            [scheduleCatalogRefresh](const QModelIndex& first, const QModelIndex& last, const QList<int>& roles) {
        if (first.column() != SensorTreeModel::Sensor) {
            return;
        }
        if (roles.contains(SensorTreeModel::GroupIdRole) || roles.contains(SensorTreeModel::SensorIdRole)
            || roles.contains(SensorTreeModel::SensorUnitRole)) {
            scheduleCatalogRefresh();
            return;
        }
        if (roles.contains(SensorTreeModel::SmartSnapshotAgeRole)
            || (!roles.isEmpty() && !roles.contains(Qt::DisplayRole) && !roles.contains(SensorTreeModel::TranslationSourceRole))) {
            return;
        }
        for (int row = first.row(); row <= last.row(); ++row) {
            const auto index = first.siblingAtRow(row);
            if (index.data(SensorTreeModel::GroupIdRole).isValid() || index.data(SensorTreeModel::SensorUnitRole).isValid()) {
                scheduleCatalogRefresh();
                break;
            }
        }
    });
    dialog->showApplyError({state.error}, m_settings.startup.autostart);
    connect(dialog, &SettingsDialog::resetStatisticsRequested, m_coordinator, &SensorModelCoordinator::resetStatistics);
    connect(dialog, &SettingsDialog::diagnosticReportRequested, this, [this, dialog] { openDiagnosticReport(*dialog); });
    connect(dialog, &SettingsDialog::advancedDiagnosticReportRequested, this, [this, dialog] { openDiagnosticReport(*dialog, true); });
    dialog->setRaplSetupAvailable(diagnosticRoots().sys == u"/sys");
    connect(dialog, &SettingsDialog::raplSetupRequested, this, [this, dialog] {
        const auto roots = diagnosticRoots();
        if (roots.sys == u"/sys") {
            const auto snapshot = captureDiagnosticSnapshot(*m_model, *m_panels, m_monitoringStatus,
                                                            m_settings.experimentalSensorsEnabled, m_sources);
            startRaplSetup(*dialog, [snapshot, roots] { return buildDiagnosticReport(*snapshot, roots).json; });
        }
    });
    connect(dialog, &SettingsDialog::settingsApplied, this, [this, dialog](const auto& settings) {
        if (dialog->factoryResetDraft() && dialog->factoryMonitoringDeferred()) {
            if (!dialog->factoryMonitoringEdited() && m_sources->initialSamplingComplete()) {
                auto plan = defaultMonitoringPlan(*m_model, detectDefaultMonitoringContext());
                dialog->setFactoryDefaultMonitoring(std::move(plan.favorites), std::move(plan.layout));
            } else if (dialog->factoryMonitoringEdited() || !dialog->manualScalesDraft().isEmpty()) {
                dialog->setFactoryDefaultMonitoring(dialog->favoritesDraft(), dialog->factoryLayoutDraft());
            }
        }
        const bool pending = dialog->factoryResetDraft() && dialog->factoryMonitoringDeferred()
            && !m_detachedData && !dialog->factoryMonitoringEdited() && dialog->favoritesDraft().isEmpty()
            && dialog->manualScalesDraft().isEmpty();
        bool autostartAttempted = false;
        const auto errors = commitSettings(settings, dialog->favoritesDraft(), dialog->favoriteColorsDraft(),
            dialog->manualScalesDraft(), dialog->factoryResetDraft() ? &dialog->factoryLayoutDraft() : nullptr,
            pending, &autostartAttempted);
        // Storage failure precedes the desktop action: keep the requested draft
        // so a retry applies the same settings. After a desktop action, reflect its actual result.
        dialog->showApplyError(errors,
            autostartAttempted ? m_settings.startup.autostart : settings.startup.autostart,
            m_settings.userThresholds == settings.userThresholds);
        for (const auto& error : errors) {
            qWarning().noquote() << error.translated();
        }
    });
    dialog->open();
    focusSettingsTarget(*dialog);
}
}
