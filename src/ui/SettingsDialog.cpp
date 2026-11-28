#include "ui/SettingsDialog.h"
#include "ui/DialogTitleBar.h"
#include "app/Application.h"
#include "app/DiagnosticOutput.h"

#include <QMessageBox>
#include "ui/DiagnosticReportDialog.h"
#include "ui/FavoritesPage.h"
#include "ui/RaplSetupDialog.h"
#include "ui/TelemetryValidationPage.h"
#include "ui/SensorOverlayScrollBar.h"
#include "ui/SettingsControls.h"
#include "ui/UiTheme.h"
#include "app/TranslationManager.h"
#include "models/SensorTreeModel.h"

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QFileDialog>
#include <QFocusEvent>
#include <QFontInfo>
#include <QKeyEvent>
#include <QFileInfo>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QHash>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPixmap>
#include <QPushButton>
#include <QProcess>
#include <QFutureWatcher>
#include <QtConcurrentRun>
#include <QRegularExpressionValidator>
#include <QScopedValueRollback>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QSet>
#include <QSignalBlocker>
#include <QSplitter>
#include <QStackedWidget>
#include <QStylePainter>
#include <QStyleOptionButton>
#include <QStyleOptionTab>
#include <QStyledItemDelegate>
#include <QTabBar>
#include <QTabWidget>
#include <QTextBrowser>
#include <QTextDocument>
#include <QToolButton>
#include <QTreeWidget>
#include <QTreeWidgetItemIterator>
#include <QUrl>
#include <QVBoxLayout>
#include <QWheelEvent>
#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

static void initializeAboutNoticeResources()
{
    Q_INIT_RESOURCE(lhm_about_notices);
}

namespace {
class SettingsTabBar final : public QTabBar {
public:
    explicit SettingsTabBar(QWidget* parent) : QTabBar(parent)
    {
        setObjectName(QStringLiteral("settingsTabBar"));
        setDrawBase(false);
        setUsesScrollButtons(false);
        setElideMode(Qt::ElideNone);
        // QTabBar's pixel scrolling also counts the widths of its hidden buttons.
        for (auto* button : findChildren<QToolButton*>(Qt::FindDirectChildrenOnly))
            button->setFixedWidth(0);
    }

    QSize minimumSizeHint() const override
    {
        auto size = QTabBar::minimumSizeHint();
        size.setWidth(0);
        return size;
    }

protected:
    void initStyleOption(QStyleOptionTab* option, int tabIndex) const override
    {
        QTabBar::initStyleOption(option, tabIndex);
        if (!m_keyboardFocusVisible)
            option->state.setFlag(QStyle::State_HasFocus, false);
    }

    void focusInEvent(QFocusEvent* event) override
    {
        const auto reason = event->reason();
        setKeyboardFocusVisible(reason == Qt::TabFocusReason || reason == Qt::BacktabFocusReason
                                || reason == Qt::ShortcutFocusReason);
        QTabBar::focusInEvent(event);
    }

    void keyPressEvent(QKeyEvent* event) override
    {
        if (event->key() == Qt::Key_Left || event->key() == Qt::Key_Right)
            setKeyboardFocusVisible(true);
        QTabBar::keyPressEvent(event);
    }

    void mousePressEvent(QMouseEvent* event) override
    {
        setKeyboardFocusVisible(false);
        if (event->button() != Qt::LeftButton) {
            QTabBar::mousePressEvent(event);
            return;
        }
        m_pressPosition = event->position();
        m_lastX = m_pressPosition.toPoint().x();
        m_pressed = true;
        setCursor(Qt::ClosedHandCursor);
        event->accept();
    }

    void mouseMoveEvent(QMouseEvent* event) override
    {
        if (!m_pressed || !event->buttons().testFlag(Qt::LeftButton)) {
            QTabBar::mouseMoveEvent(event);
            return;
        }
        const int x = event->position().toPoint().x();
        if (m_dragging || std::abs(x - m_pressPosition.toPoint().x()) >= QApplication::startDragDistance()) {
            m_dragging = true;
            const QPoint delta(x - m_lastX, 0);
            m_lastX = x;
            // Use the same pixel scrolling as for a horizontal touchpad gesture.
            QWheelEvent scroll(event->position(), event->globalPosition(), delta, delta, Qt::NoButton,
                               Qt::NoModifier, Qt::ScrollUpdate, false, Qt::MouseEventSynthesizedByApplication,
                               &m_scrollDevice);
            QTabBar::wheelEvent(&scroll);
        }
        event->accept();
    }

    void mouseReleaseEvent(QMouseEvent* event) override
    {
        if (!m_pressed || event->button() != Qt::LeftButton) {
            QTabBar::mouseReleaseEvent(event);
            return;
        }
        const int pressedTab = tabAt(m_pressPosition.toPoint());
        const bool clicked = !m_dragging && pressedTab >= 0 && pressedTab == tabAt(event->position().toPoint());
        endDrag();
        if (clicked) {
            QMouseEvent press(QEvent::MouseButtonPress, event->position(), event->globalPosition(),
                              Qt::LeftButton, Qt::LeftButton, event->modifiers(), event->pointingDevice());
            QTabBar::mousePressEvent(&press);
            QTabBar::mouseReleaseEvent(event);
        }
        event->accept();
    }

    bool event(QEvent* event) override
    {
        if (m_pressed && (event->type() == QEvent::UngrabMouse || event->type() == QEvent::WindowDeactivate))
            endDrag();
        return QTabBar::event(event);
    }

private:
    void setKeyboardFocusVisible(bool visible)
    {
        if (std::exchange(m_keyboardFocusVisible, visible) != visible)
            update();
    }

    void endDrag()
    {
        m_pressed = false;
        m_dragging = false;
        unsetCursor();
    }

    const QPointingDevice m_scrollDevice{QStringLiteral("Settings tab drag"), -1,
        QInputDevice::DeviceType::TouchPad, QPointingDevice::PointerType::Finger,
        QInputDevice::Capability::Position | QInputDevice::Capability::PixelScroll, 1, 0};
    QPointF m_pressPosition;
    int m_lastX = 0;
    bool m_pressed = false;
    bool m_dragging = false;
    bool m_keyboardFocusVisible = false;
};

class SettingsTabWidget final : public QTabWidget {
public:
    explicit SettingsTabWidget(QWidget* parent) : QTabWidget(parent)
    {
        setTabBar(new SettingsTabBar(this));
    }
};

class DiagnosticActionButton final : public QPushButton {
public:
    explicit DiagnosticActionButton(QWidget* parent) : QPushButton(parent)
    {
        setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
    }

    QSize minimumSizeHint() const override
    {
        auto size = sizeHint();
        size.setWidth(qMin(size.width(), 96));
        return size;
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QStyleOptionButton option;
        initStyleOption(&option);
        const auto contents = style()->subElementRect(QStyle::SE_PushButtonContents, &option, this);
        option.text = fontMetrics().elidedText(text(), Qt::ElideRight, contents.width());
        QStylePainter painter(this);
        painter.drawControl(QStyle::CE_PushButton, option);
    }
};

class DiagnosticCommandDelegate final : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;
    static constexpr int indentedRole = Qt::UserRole + 2;

    void paint(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const override
    {
        QStyledItemDelegate::paint(painter, inset(option, index), index);
    }

    QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex& index) const override
    {
        return QStyledItemDelegate::sizeHint(inset(option, index), index);
    }

private:
    static QStyleOptionViewItem inset(QStyleOptionViewItem option, const QModelIndex& index)
    {
        if (index.data(indentedRole).toBool()) {
            if (option.direction == Qt::RightToLeft)
                option.rect.adjust(0, 0, -10, 0);
            else
                option.rect.adjust(10, 0, 0, 0);
        }
        return option;
    }
};

class SettingsScrollArea final : public QScrollArea {
public:
    explicit SettingsScrollArea(QWidget* parent) : QScrollArea(parent), m_scrollBar(new lhm::SensorOverlayScrollBar(*this))
    {
        setFrameShape(QFrame::NoFrame);
        setWidgetResizable(true);
        setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        setViewportMargins(0, 0, lhm::SensorOverlayScrollBar::zoneWidth, 0);
        viewport()->setAutoFillBackground(false);
    }

    void setTheme(const lhm::UiTheme& theme) { m_scrollBar->setTheme(theme); }

protected:
    bool viewportEvent(QEvent* event) override
    {
        const bool handled = QScrollArea::viewportEvent(event);
        if (event->type() == QEvent::Resize) {
            m_scrollBar->placeBeside(viewport()->geometry(), true);
        }
        return handled;
    }

private:
    lhm::SensorOverlayScrollBar* m_scrollBar;
};

QLabel* explanation(const QString& text, QWidget* parent)
{
    auto* label = new QLabel(text, parent);
    label->setWordWrap(true);
    label->setProperty("secondaryText", true);
    return label;
}

void addField(QFormLayout& form, QWidget* field)
{
    auto* label = new QLabel(form.parentWidget());
    label->setBuddy(field);
    form.addRow(label, field);
}

constexpr auto thresholdBounds = std::array{
    &lhm::UserSensorThreshold::warningLow, &lhm::UserSensorThreshold::warningHigh,
    &lhm::UserSensorThreshold::criticalLow, &lhm::UserSensorThreshold::criticalHigh};

enum ThresholdItemRole { ThresholdId = Qt::UserRole, ThresholdUnit };
enum ScaleItemRole { ScaleId = Qt::UserRole, ScaleUnit, ScaleRow };

bool matchesSensorSearch(const lhm::SettingsDialog::ThresholdSensor& sensor, const QString& label,
                         const QStringList& terms)
{
    const QStringList searchableParts{label, sensor.unit, sensor.id.source, sensor.id.component,
                                      sensor.id.channel, sensor.id.quantity};
    const auto searchable = searchableParts.join(u' ');
    return std::ranges::all_of(terms, [&](const auto& term) { return searchable.contains(term, Qt::CaseInsensitive); });
}
}

namespace lhm {
SettingsDialog::SettingsDialog(const ApplicationSettings& settings, bool autostartAvailable,
                               bool allowStatisticsReset, QWidget* parent, const FavoriteSensors& favorites,
                               bool favoriteColorsEnabled)
    : QDialog(parent)
{
    setObjectName(QStringLiteral("applicationSettingsDialog"));
    SensorOverlayScrollBar::installForApplication();

    auto* layout = new QVBoxLayout(this);
    auto* tabs = m_tabs = new SettingsTabWidget(this);
    layout->setContentsMargins(0, 12, 0, 0);
    layout->setSpacing(10);
    auto* contentLayout = new QHBoxLayout;
    contentLayout->setContentsMargins(12, 0, 12, 0);
    contentLayout->addWidget(tabs);
    layout->addLayout(contentLayout, 1);

    m_generalPage = new SettingsScrollArea(tabs);
    m_generalPage->setObjectName(QStringLiteral("generalPage"));
    auto* general = new QWidget;
    m_generalPage->setWidget(general);
    general->setAutoFillBackground(false);
    auto* generalLayout = new QVBoxLayout(general);
    generalLayout->setContentsMargins(12, 12, 12, 12);
    generalLayout->setSpacing(8);
    m_autostart = new QCheckBox(general);
    m_autostart->setObjectName(QStringLiteral("autostart"));
    m_autostart->setEnabled(autostartAvailable);
    m_startMinimized = new QCheckBox(general);
    m_startMinimized->setObjectName(QStringLiteral("startMinimized"));
    m_restoreWindowPosition = new QCheckBox(general);
    m_restoreWindowPosition->setObjectName(QStringLiteral("restoreWindowPosition"));
    m_showSplashScreen = new QCheckBox(general);
    m_showSplashScreen->setObjectName(QStringLiteral("showSplashScreen"));
    generalLayout->addWidget(m_autostart);
    generalLayout->addWidget(m_startMinimized);
    generalLayout->addWidget(m_restoreWindowPosition);
    generalLayout->addWidget(m_showSplashScreen);
    m_autostartHelp = explanation({}, general);
    generalLayout->addWidget(m_autostartHelp);
    auto* languageRow = new QFormLayout;
    m_language = new SettingsComboBox(general);
    m_language->setObjectName(QStringLiteral("interfaceLanguage"));
    m_languageLabel = new QLabel(general);
    m_languageLabel->setBuddy(m_language);
    for (const auto& option : TranslationManager::languages) {
        m_language->addItem(option.nativeName.toString(), static_cast<int>(option.language));
    }
    languageRow->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    languageRow->addRow(m_languageLabel, m_language);
    generalLayout->addLayout(languageRow);

    m_experimentalSensors = new QCheckBox(general);
    m_experimentalSensors->setObjectName(QStringLiteral("experimentalSensorsEnabled"));
    generalLayout->addWidget(m_experimentalSensors);
    m_experimentalSensorsHelp = explanation({}, general);
    m_experimentalSensorsHelp->setObjectName(QStringLiteral("experimentalSensorsHelp"));
    generalLayout->addWidget(m_experimentalSensorsHelp);

    m_pollingGroup = new SettingsSection(general);
    auto* pollingLayout = m_pollingLayout = m_pollingGroup->createBodyLayout<QFormLayout>();
    m_mainInterval = new SettingsComboBox(m_pollingGroup);
    m_mainInterval->setObjectName(QStringLiteral("mainInterval"));
    m_mainInterval->setLayoutDirection(Qt::LeftToRight);
    for (const auto interval : MonitoringSettings::mainIntervals) {
        m_mainInterval->addItem({}, static_cast<int>(interval.count()));
    }
    pollingLayout->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    addField(*pollingLayout, m_mainInterval);
    m_pollingHelp = explanation({}, m_pollingGroup);
    pollingLayout->addRow(m_pollingHelp);
    if (allowStatisticsReset) {
        m_resetStatistics = new QPushButton(m_pollingGroup);
        m_resetStatistics->setObjectName(QStringLiteral("resetSessionStatistics"));
        m_resetStatistics->setAutoDefault(false);
        m_resetStatistics->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
        pollingLayout->addRow(m_resetStatistics);
        connect(m_resetStatistics, &QPushButton::clicked, this, &SettingsDialog::resetStatisticsRequested);
    }
    generalLayout->addWidget(m_pollingGroup);
    m_connectRapl = new QPushButton(general);
    m_connectRapl->setObjectName(QStringLiteral("connectRaplHelper"));
    m_connectRapl->setAutoDefault(false);
    generalLayout->addWidget(m_connectRapl, 0, Qt::AlignLeft);
    connect(m_connectRapl, &QPushButton::clicked, this, &SettingsDialog::raplSetupRequested);
    generalLayout->addStretch();
    m_about = new QPushButton(general);
    m_about->setObjectName(QStringLiteral("aboutApplication"));
    m_about->setAutoDefault(false);
    generalLayout->addWidget(m_about, 0, Qt::AlignLeft);
    connect(m_about, &QPushButton::clicked, this, &SettingsDialog::showAboutApplication);
    tabs->addTab(m_generalPage, {});

    m_diagnosticsPage = new SettingsScrollArea(tabs);
    m_diagnosticsPage->setObjectName(QStringLiteral("diagnosticsPage"));
    auto* diagnostics = new QWidget;
    m_diagnosticsPage->setWidget(diagnostics);
    diagnostics->setAutoFillBackground(false);
    auto* diagnosticsLayout = new QVBoxLayout(diagnostics);
    diagnosticsLayout->setContentsMargins(12, 12, 12, 12);
    diagnosticsLayout->setSpacing(8);
    diagnosticsLayout->addWidget(setupDebugFolder(diagnostics));
    m_developerToggle = new QCheckBox(diagnostics);
    m_developerToggle->setObjectName(QStringLiteral("toggleDeveloperTools"));
    auto* debugControls = new QHBoxLayout;
    debugControls->addWidget(m_developerToggle);
    debugControls->addStretch();
    m_savedSensorVerifications = new QPushButton(diagnostics);
    m_savedSensorVerifications->setObjectName(QStringLiteral("openSavedSensorVerifications"));
    m_savedSensorVerifications->setAutoDefault(false);
    m_savedSensorVerifications->hide();
    debugControls->addWidget(m_savedSensorVerifications);
    diagnosticsLayout->addLayout(debugControls);
    connect(m_developerToggle, &QCheckBox::toggled, m_savedSensorVerifications, &QWidget::setVisible);
    connect(m_savedSensorVerifications, &QPushButton::clicked, this, &SettingsDialog::savedSensorVerificationsRequested);
    diagnosticsLayout->addWidget(setupDiagnosticCommands(diagnostics), 1);

    m_sensorsPage = new QWidget(tabs);
    m_sensorsPage->setObjectName(QStringLiteral("sensorsPage"));
    auto* sensorsLayout = new QVBoxLayout(m_sensorsPage);
    sensorsLayout->setContentsMargins(12, 12, 12, 12);
    sensorsLayout->setSpacing(8);

    m_sectionsGroup = new SettingsSection(m_sensorsPage);
    auto* sectionsLayout = m_sectionsGroup->createBodyLayout<QVBoxLayout>();
    m_groupTree = new QTreeWidget(m_sectionsGroup);
    m_groupTree->setObjectName(QStringLiteral("groupAppearanceTree"));
    m_groupTree->setColumnCount(1);
    m_groupTree->setMinimumHeight(200);
    m_groupTree->setHeaderHidden(true);
    m_groupTree->setUniformRowHeights(true);
    sectionsLayout->addWidget(m_groupTree);
    auto* moveButtons = new QHBoxLayout;
    m_moveGroupUp = new QPushButton(m_sectionsGroup);
    m_moveGroupDown = new QPushButton(m_sectionsGroup);
    m_moveGroupUp->setObjectName(QStringLiteral("moveGroupUp"));
    m_moveGroupDown->setObjectName(QStringLiteral("moveGroupDown"));
    for (auto* button : {m_moveGroupUp, m_moveGroupDown}) {
        button->setAutoDefault(false);
        moveButtons->addWidget(button);
    }
    moveButtons->addStretch();
    sectionsLayout->addLayout(moveButtons);
    connect(m_groupTree, &QTreeWidget::currentItemChanged, this, &SettingsDialog::refreshMoveButtons);
    connect(m_groupTree, &QTreeWidget::itemChanged, this, [this](QTreeWidgetItem* item, int) {
        const auto key = item->data(0, Qt::UserRole).toString();
        if (item->checkState(0) == Qt::Checked) {
            m_groupAppearance.hiddenGroups.removeAll(key);
        } else if (!m_groupAppearance.hiddenGroups.contains(key)) {
            m_groupAppearance.hiddenGroups.append(key);
        }
    });
    connect(m_moveGroupUp, &QPushButton::clicked, this, [this] { moveGroup(-1); });
    connect(m_moveGroupDown, &QPushButton::clicked, this, [this] { moveGroup(1); });

    sensorsLayout->addWidget(m_sectionsGroup, 1);
    tabs->addTab(m_sensorsPage, {});

    m_warningsPage = new QWidget(tabs);
    m_warningsPage->setObjectName(QStringLiteral("warningsPage"));
    auto* warningsLayout = new QVBoxLayout(m_warningsPage);
    warningsLayout->setContentsMargins(12, 12, 12, 12);
    warningsLayout->setSpacing(8);
    setupThresholdEditor(m_warningsPage);
    warningsLayout->addWidget(m_thresholdGroup);
    tabs->addTab(m_warningsPage, {});

    m_appearancePage = new SettingsScrollArea(tabs);
    m_appearancePage->setObjectName(QStringLiteral("appearancePage"));
    auto* appearanceContent = new QWidget;
    m_appearancePage->setWidget(appearanceContent);
    appearanceContent->setAutoFillBackground(false);
    auto* appearanceLayout = new QVBoxLayout(appearanceContent);
    appearanceLayout->setContentsMargins(12, 12, 12, 12);
    appearanceLayout->setSpacing(8);

    m_styleGroup = new SettingsSection(appearanceContent);
    auto* styleLayout = m_styleLayout = m_styleGroup->createBodyLayout<QFormLayout>();
    m_theme = new SettingsComboBox(m_styleGroup);
    m_theme->setObjectName(QStringLiteral("interfaceTheme"));
    m_theme->addItem(QStringLiteral("Soft Blue Dark"), static_cast<int>(InterfaceTheme::SoftBlueDark));
    m_theme->addItem(QStringLiteral("Soft Blue Light"), static_cast<int>(InterfaceTheme::SoftBlueLight));
    m_theme->addItem({}, static_cast<int>(InterfaceTheme::System));
    addField(*styleLayout, m_theme);
    m_fontPointSize = new SettingsComboBox(m_styleGroup);
    m_fontPointSize->setObjectName(QStringLiteral("fontPointSize"));
    m_fontPointSize->setLayoutDirection(Qt::LeftToRight);
    for (int size = 9; size <= 12; ++size) {
        m_fontPointSize->addItem(QStringLiteral("%1 pt").arg(size), size);
    }
    addField(*styleLayout, m_fontPointSize);
    m_sensorIcons = new QCheckBox(m_styleGroup);
    m_sensorIcons->setObjectName(QStringLiteral("sensorIcons"));
    styleLayout->addRow(m_sensorIcons);
    m_sensorIconSet = new SettingsComboBox(m_styleGroup);
    m_sensorIconSet->setObjectName(QStringLiteral("sensorIconSet"));
    m_sensorIconSet->addItem({}, static_cast<int>(SensorIconSet::Standard));
    m_sensorIconSet->addItem({}, static_cast<int>(SensorIconSet::Colored));
    addField(*styleLayout, m_sensorIconSet);
    appearanceLayout->addWidget(m_styleGroup);

    m_tableGroup = new SettingsSection(appearanceContent);
    auto* tableLayout = m_tableLayout = m_tableGroup->createBodyLayout<QFormLayout>();
    m_panelCount = new SettingsComboBox(m_tableGroup);
    m_panelCount->setObjectName(QStringLiteral("panelCount"));
    for (int count = 1; count <= maximumSensorPanels; ++count) {
        m_panelCount->addItem(QString::number(count), count);
    }
    m_density = new SettingsComboBox(m_tableGroup);
    m_density->setObjectName(QStringLiteral("tableDensity"));
    m_density->addItem({}, static_cast<int>(TableDensity::Compact));
    m_density->addItem({}, static_cast<int>(TableDensity::Standard));
    m_density->addItem({}, static_cast<int>(TableDensity::Spacious));
    m_alternatingRows = new QCheckBox(m_tableGroup);
    m_alternatingRows->setObjectName(QStringLiteral("alternatingRows"));
    m_rowHover = new QCheckBox(m_tableGroup);
    m_rowHover->setObjectName(QStringLiteral("rowHover"));
    addField(*tableLayout, m_panelCount);
    addField(*tableLayout, m_density);
    tableLayout->addRow(m_alternatingRows);
    tableLayout->addRow(m_rowHover);
    auto* columnOptions = new QHBoxLayout;
    constexpr std::array columnOptionsNames{
        "tableColumnMinimum", "tableColumnMaximum", "tableColumnAverage"};
    for (std::size_t i = 0; i < m_tableColumns.size(); ++i) {
        auto* option = m_tableColumns[i] = new QCheckBox(m_tableGroup);
        option->setObjectName(QString::fromLatin1(columnOptionsNames[i]));
        columnOptions->addWidget(option);
    }
    columnOptions->addStretch();
    tableLayout->addRow(columnOptions);
    appearanceLayout->addWidget(m_tableGroup);

    m_valueFormatGroup = new SettingsSection(appearanceContent);
    auto* valueFormatLayout = m_valueFormatLayout = m_valueFormatGroup->createBodyLayout<QFormLayout>();
    m_memoryVolumeUnit = new SettingsComboBox(m_valueFormatGroup);
    m_memoryVolumeUnit->setObjectName(QStringLiteral("memoryVolumeUnit"));
    m_memoryVolumeUnit->addItem({}, static_cast<int>(MemoryVolumeUnit::Megabytes));
    m_memoryVolumeUnit->addItem({}, static_cast<int>(MemoryVolumeUnit::Mebibytes));
    addField(*valueFormatLayout, m_memoryVolumeUnit);
    appearanceLayout->addWidget(m_valueFormatGroup);

    m_visualizationsGroup = new SettingsSection(appearanceContent);
    auto* visualizationsLayout = m_visualizationsGroup->createBodyLayout<QVBoxLayout>();
    m_favoriteColors = new QCheckBox(m_visualizationsGroup);
    m_favoriteColors->setObjectName(QStringLiteral("favoriteColorsEnabled"));
    visualizationsLayout->addWidget(m_favoriteColors);
    visualizationsLayout->addWidget(setupScaleEditor(m_visualizationsGroup));

    appearanceLayout->addWidget(m_visualizationsGroup);
    appearanceLayout->addStretch();
    tabs->addTab(m_appearancePage, {});

    m_favoritesPage = new FavoritesPage(favorites, tabs);
    connect(m_favoritesPage, &FavoritesPage::favoritesEdited, this, [this] {
        m_factoryMonitoringEdited = true;
    });
    tabs->addTab(m_favoritesPage, {});
    tabs->addTab(m_diagnosticsPage, {});

    m_applyError = explanation({}, this);
    m_applyError->setObjectName(QStringLiteral("settingsApplyError"));
    m_applyError->setTextFormat(Qt::PlainText);
    m_applyError->hide();
    m_applyError->setContentsMargins(12, 0, 12, 0);
    layout->addWidget(m_applyError);

    auto* footer = new QFrame(this);
    footer->setObjectName(QStringLiteral("settingsFooter"));
    auto* footerLayout = new QVBoxLayout(footer);
    footerLayout->setContentsMargins(12, 10, 12, 12);

    auto* buttons = m_buttons = new QDialogButtonBox(QDialogButtonBox::RestoreDefaults | QDialogButtonBox::Apply
                                        | QDialogButtonBox::Ok | QDialogButtonBox::Cancel, footer);
    auto* ok = buttons->button(QDialogButtonBox::Ok);
    ok->setObjectName(QStringLiteral("settingsPrimaryAction"));
    ok->setDefault(true);
    connect(buttons, &QDialogButtonBox::accepted, this, &SettingsDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &SettingsDialog::reject);
    connect(buttons->button(QDialogButtonBox::Apply), &QPushButton::clicked, this, &SettingsDialog::applyDraft);
    connect(buttons->button(QDialogButtonBox::RestoreDefaults), &QPushButton::clicked, this, [this] {
        loadDraft(ApplicationSettings{});
        m_favoriteColors->setChecked(false);
        m_scaleDrafts.clear();
        refreshScaleList();
        m_factoryReset = true;
        m_factoryMonitoringEdited = false;
        m_factoryMonitoringDeferred = false;
        m_factoryLayout = {};
        m_favoritesPage->setDraft({});
        emit factoryDefaultsRequested();
    });
    footerLayout->addWidget(buttons);
    layout->addWidget(footer);

    installSettingsControlStyle(*this);
    installDialogTitleBar(*this, true);
    retranslateUi();
    loadDraft(settings);
    m_favoriteColors->setChecked(favoriteColorsEnabled);
    m_appliedThresholds = m_thresholdDrafts;
    updateThresholdButtons();
    resize(sizeHint().expandedTo(QSize(720, 600)).boundedTo(screen()->availableGeometry().size()));
}

SettingsDialog::~SettingsDialog()
{
    // Dismiss the active modal child before the settings window loses its
    // focus and starts destroying widgets during application shutdown.
    for (auto* report : findChildren<DiagnosticReportDialog*>(Qt::FindDirectChildrenOnly)) {
        if (report->isVisible()) {
            report->reject();
        }
    }
}

void SettingsDialog::setTheme(const UiTheme& theme)
{
    setPalette(theme.widgetPalette());
    m_debugListAccent = theme.widgetPalette().color(QPalette::Accent);
    m_developerUtilities->setTheme(theme);
    for (auto* panel : m_standardUtilities)
        panel->setTheme(theme);
    m_telemetryValidation->setTheme(theme);
    static_cast<SettingsScrollArea*>(m_generalPage)->setTheme(theme);
    static_cast<SettingsScrollArea*>(m_diagnosticsPage)->setTheme(theme);
    static_cast<SettingsScrollArea*>(m_appearancePage)->setTheme(theme);
    setStyleSheet(settingsControlStyle(theme));
    for (auto* combo : {m_language, m_mainInterval, m_theme, m_fontPointSize, m_sensorIconSet,
                        m_panelCount, m_density, m_memoryVolumeUnit, m_scaleMode}) {
        static_cast<SettingsComboBox*>(combo)->setTheme(theme);
    }
    for (const auto action : {QDialogButtonBox::Apply, QDialogButtonBox::Cancel, QDialogButtonBox::Ok}) {
        const bool cancel = action == QDialogButtonBox::Cancel;
        auto* button = m_buttons->button(action);
        button->setIcon(settingsActionIcon(
            cancel ? QStringLiteral("window-close-symbolic") : QStringLiteral("object-select-symbolic"),
            style()->standardIcon(cancel ? QStyle::SP_DialogCancelButton : QStyle::SP_DialogOkButton), theme.text));
    }
    // The styled controls and wrapped hints need more height than the
    // constructor's unstyled size hint can reserve.
    refreshDiagnosticCommand();
    adjustHeightToContents();
}

void SettingsDialog::changeEvent(QEvent* event)
{
    QDialog::changeEvent(event);
    if (event->type() == QEvent::LanguageChange && m_buttons) {
        retranslateUi();
        recheckDeveloperOperation();
        adjustHeightToContents();
    }
}

void SettingsDialog::adjustHeightToContents()
{
    const int preferred = qMax(height(), layout()->sizeHint().height());
    resize(width(), qMin(preferred, screen()->availableGeometry().height()));
}

void SettingsDialog::retranslateUi()
{
    setWindowTitle(tr("Settings"));
    m_tabs->setTabText(0, tr("General"));
    m_about->setText(tr("About…"));
    m_tabs->setTabText(m_tabs->indexOf(m_diagnosticsPage), tr("Diagnostics"));
    m_tabs->setTabText(m_tabs->indexOf(m_sensorsPage), tr("Sensors"));
    m_tabs->setTabText(m_tabs->indexOf(m_warningsPage), tr("Warnings"));
    m_tabs->setTabText(m_tabs->indexOf(m_appearancePage), tr("Appearance"));
    m_tabs->setTabText(m_tabs->indexOf(m_favoritesPage), tr("Monitoring"));
    m_styleGroup->setTitle(tr("Styling"));
    m_valueFormatGroup->setTitle(tr("Value format"));
    m_visualizationsGroup->setTitle(tr("Monitoring visualizations"));
    qobject_cast<QLabel*>(m_styleLayout->labelForField(m_theme))->setText(tr("Interface theme"));
    m_favoriteColors->setText(tr("Colored tiles"));
    m_scaleHeading->setText(tr("Scale range"));
    m_scaleSearch->setPlaceholderText(tr("Search sensors"));
    m_scaleSearch->setAccessibleName(m_scaleSearch->placeholderText());
    m_scaleList->setAccessibleName(m_scaleHeading->text());
    qobject_cast<QLabel*>(m_scaleForm->labelForField(m_scaleMode))->setText(tr("Mode"));
    m_scaleAutomaticTitle->setText(tr("Automatic range"));
    m_scaleMode->setItemText(0, tr("Automatic"));
    m_scaleMode->setItemText(1, tr("Manually"));
    m_scaleError->setText(tr("Enter finite numbers with the lower bound smaller than the upper bound."));
    refreshScaleList();
    m_theme->setItemText(m_theme->findData(static_cast<int>(InterfaceTheme::System)), tr("System"));
    m_pollingGroup->setTitle(tr("Polling and statistics"));
    m_tableGroup->setTitle(tr("Table"));
    m_sectionsGroup->setTitle(tr("Sensor sections"));
    m_groupTree->setAccessibleName(m_sectionsGroup->accessibleName());
    m_moveGroupUp->setText(tr("Move up"));
    m_moveGroupDown->setText(tr("Move down"));
    m_autostart->setText(tr("Start with system"));
    m_startMinimized->setText(tr("Start minimized"));
    m_restoreWindowPosition->setText(tr("Restore window position"));
    m_showSplashScreen->setText(tr("Show splash screen on startup"));
    m_languageLabel->setText(tr("Interface language"));
    m_autostartHelp->setText(tr("Autostart uses the current executable. Set up autostart again if you move or remove this build."));
    m_experimentalSensors->setText(tr("Experimental sensors"));
    m_experimentalSensorsHelp->setText(tr(
        "Show additional hardware readings experimentally verified for this configuration. "
        "Some readings may have limited accuracy or support. The mode does not enable unverified hardware operations."));
    m_experimentalSensors->setAccessibleDescription(m_experimentalSensorsHelp->text());
    m_pollingHelp->setText(tr(
        "This interval applies to libsensors, NVIDIA NVML, system telemetry (CPU and memory), disk activity "
        "and SMU in normal mode. SMART, CPU VID and RAPL have their own intervals."));
    if (m_resetStatistics) {
        m_resetStatistics->setText(tr("Reset statistics"));
    }
    m_developerToggle->setText(tr("Debug mode"));
    m_savedSensorVerifications->setText(tr("Saved sensor verifications…"));
    m_developerOperations->setAccessibleName(tr("Diagnostic commands"));
    m_debugFolderLabel->setText(tr("Save folder"));
    m_debugFolderPath->setAccessibleName(m_debugFolderLabel->text());
    m_openDebugFolder->setText(tr("Open"));
    m_openDebugFolder->setAccessibleName(tr("Open save folder"));
    m_changeDebugFolder->setText(tr("Change"));
    m_changeDebugFolder->setAccessibleName(tr("Change save folder"));
    const QStringList operations{tr("Diagnostic report"), tr("Advanced diagnostics"), tr("Sensor recording"),
        tr("CPU autotest"), tr("Debug"), tr("UMC"), tr("PM Table"), tr("Experimental PM Table"),
        tr("Continuous CPU power telemetry"), tr("Motherboard sensors"),
        tr("Telemetry validation under load and after sleep")};
    for (qsizetype index = 0; index < operations.size(); ++index)
        m_developerOperations->item(static_cast<int>(index))->setText(operations[index]);
    m_telemetryValidation->retranslate();
    m_developerUtilities->retranslate();
    for (auto* panel : m_standardUtilities)
        panel->retranslate();
    refreshDiagnosticCommand();
    m_connectRapl->setText(connectRaplCaption());
    m_connectRapl->setToolTip(tr("Shows processor power readings on supported hardware."));
    qobject_cast<QLabel*>(m_pollingLayout->labelForField(m_mainInterval))->setText(tr("Main polling interval"));
    for (int i = 0; i < m_mainInterval->count(); ++i) {
        m_mainInterval->setItemText(i, tr("%1 ms").arg(m_mainInterval->itemData(i).toInt()));
    }
    m_density->setItemText(0, tr("Compact"));
    m_density->setItemText(1, tr("Standard"));
    m_density->setItemText(2, tr("Spacious"));
    m_alternatingRows->setText(tr("Alternating row colors"));
    m_rowHover->setText(tr("Highlight row under the pointer"));
    const std::array columnLabels{
        QCoreApplication::translate("SensorTreeModel", "Minimum"),
        QCoreApplication::translate("SensorTreeModel", "Maximum"),
        QCoreApplication::translate("SensorTreeModel", "Average")};
    for (std::size_t i = 0; i < m_tableColumns.size(); ++i) {
        m_tableColumns[i]->setText(columnLabels[i]);
    }
    m_sensorIcons->setText(tr("Show sensor icons"));
    qobject_cast<QLabel*>(m_styleLayout->labelForField(m_sensorIconSet))->setText(tr("Sensor icons"));
    m_sensorIconSet->setItemText(0, tr("Standard icons"));
    m_sensorIconSet->setItemText(1, tr("Colored icons"));
    qobject_cast<QLabel*>(m_tableLayout->labelForField(m_panelCount))->setText(tr("Panel count"));
    qobject_cast<QLabel*>(m_tableLayout->labelForField(m_density))->setText(tr("Table density"));
    qobject_cast<QLabel*>(m_styleLayout->labelForField(m_fontPointSize))->setText(tr("Table font size"));
    qobject_cast<QLabel*>(m_valueFormatLayout->labelForField(m_memoryVolumeUnit))->setText(tr("Memory and network speed units"));
    m_memoryVolumeUnit->setItemText(0, tr("MB (decimal)"));
    m_memoryVolumeUnit->setItemText(1, tr("MiB (binary)"));
    retranslateThresholdEditor();
    refreshApplyError();
    m_buttons->button(QDialogButtonBox::RestoreDefaults)->setText(tr("Restore defaults"));
    m_buttons->button(QDialogButtonBox::Apply)->setText(tr("Apply"));
    m_buttons->button(QDialogButtonBox::Ok)->setText(tr("OK"));
    m_buttons->button(QDialogButtonBox::Cancel)->setText(tr("Cancel"));
}

void SettingsDialog::setRaplSetupAvailable(bool available)
{
    m_connectRapl->setVisible(available);
}

void SettingsDialog::setDiagnosticSessionOptions(bool running)
{
    m_canRestartForRecording = true;
    m_diagnosticSessionRunning = running;
    refreshDiagnosticCommand();
}

DiagnosticSettings SettingsDialog::diagnosticDraft() const
{
    return {m_developerToggle->isChecked(), m_debugFolderDraft};
}

QWidget* SettingsDialog::setupDebugFolder(QWidget* parent)
{
    auto* row = new QWidget(parent);
    row->setObjectName(QStringLiteral("debugSaveFolderRow"));
    auto* contents = new QVBoxLayout(row);
    contents->setContentsMargins(0, 0, 0, 0);
    auto* fields = new QHBoxLayout;
    contents->addLayout(fields);
    m_debugFolderLabel = new QLabel(row);
    m_debugFolderPath = new QLineEdit(row);
    m_debugFolderPath->setObjectName(QStringLiteral("debugSaveFolderPath"));
    m_debugFolderPath->setLayoutDirection(Qt::LeftToRight);
    m_debugFolderPath->setAlignment(Qt::AlignLeft);
    m_debugFolderPath->setReadOnly(true);
    m_debugFolderLabel->setBuddy(m_debugFolderPath);
    m_openDebugFolder = new QPushButton(row);
    m_openDebugFolder->setObjectName(QStringLiteral("openDebugSaveFolder"));
    m_changeDebugFolder = new QPushButton(row);
    m_changeDebugFolder->setObjectName(QStringLiteral("changeDebugSaveFolder"));
    for (auto* button : {m_openDebugFolder, m_changeDebugFolder})
        button->setAutoDefault(false);
    fields->addWidget(m_debugFolderLabel);
    fields->addWidget(m_debugFolderPath, 1);
    fields->addWidget(m_openDebugFolder);
    fields->addWidget(m_changeDebugFolder);
    m_debugFolderError = explanation({}, row);
    m_debugFolderError->setObjectName(QStringLiteral("debugSaveFolderError"));
    m_debugFolderError->setTextFormat(Qt::PlainText);
    m_debugFolderError->hide();
    contents->addWidget(m_debugFolderError);
    connect(m_openDebugFolder, &QPushButton::clicked, this, [this] {
        const auto path = diagnosticOutputDirectory(diagnosticDraft());
        auto error = prepareDiagnosticOutputDirectory(path);
        if (QFileInfo(path).isDir() && !QDesktopServices::openUrl(QUrl::fromLocalFile(path)) && error.isEmpty())
            error = tr("Could not open folder %1. Choose a different folder.").arg(path);
        m_debugFolderError->setText(error);
        m_debugFolderError->setVisible(!error.isEmpty());
    });
    connect(m_changeDebugFolder, &QPushButton::clicked, this, [this] {
        auto* chooser = new QFileDialog(this, tr("Choose save folder"), diagnosticOutputDirectory(diagnosticDraft()));
        chooser->setObjectName(QStringLiteral("debugSaveFolderChooser"));
        chooser->setOption(QFileDialog::DontUseNativeDialog);
        if (auto* location = chooser->findChild<QComboBox*>(QStringLiteral("lookInCombo")))
            location->setLayoutDirection(Qt::LeftToRight);
        chooser->setAttribute(Qt::WA_DeleteOnClose);
        chooser->setAttribute(Qt::WA_WindowPropagation);
        chooser->setFileMode(QFileDialog::Directory);
        chooser->setOption(QFileDialog::ShowDirsOnly);
        connect(chooser, &QFileDialog::fileSelected, this, [this](const QString& path) {
            if (!QDir::isAbsolutePath(path))
                return;
            m_debugFolderDraft = QDir::cleanPath(path);
            m_debugFolderPath->setText(m_debugFolderDraft);
            const auto error = prepareDiagnosticOutputDirectory(m_debugFolderDraft);
            m_debugFolderError->setText(error);
            m_debugFolderError->setVisible(!error.isEmpty());
        });
        chooser->open();
    });
    return row;
}

QWidget* SettingsDialog::setupDiagnosticCommands(QWidget* parent)
{
    auto* splitter = new QSplitter(Qt::Horizontal, parent);
    splitter->setObjectName(QStringLiteral("developerPaneSplitter"));
    splitter->setChildrenCollapsible(false);
    splitter->setHandleWidth(6);
    m_developerOperations = new QListWidget;
    m_developerOperations->setItemDelegate(new DiagnosticCommandDelegate(m_developerOperations));
    m_developerOperations->setObjectName(QStringLiteral("developerOperations"));
    m_developerOperations->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Expanding);
    m_developerOperations->setMinimumSize(100, 155);
    m_developerOperations->setResizeMode(QListView::Adjust);
    m_developerOperations->setWordWrap(true);
    m_developerOperations->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    for (const auto page : {DiagnosticPage::Report, DiagnosticPage::Advanced, DiagnosticPage::Recording,
                            DiagnosticPage::CpuAutotest}) {
        auto* item = new QListWidgetItem(m_developerOperations);
        item->setData(diagnosticPageRole, static_cast<int>(page));
    }
    auto* group = new QListWidgetItem(m_developerOperations);
    group->setFlags(Qt::NoItemFlags);
    auto groupFont = m_developerOperations->font();
    groupFont.setBold(true);
    group->setFont(groupFont);
    for (const auto action : {HardwareDiagnosticAction::MemoryTimings, HardwareDiagnosticAction::CollectPmTable,
                              HardwareDiagnosticAction::ConnectPmTable, HardwareDiagnosticAction::StartPinnaclePower,
                              HardwareDiagnosticAction::BoardSensors}) {
        auto* item = new QListWidgetItem(m_developerOperations);
        item->setData(Qt::UserRole, QVariant::fromValue(action));
        item->setData(diagnosticPageRole, static_cast<int>(DiagnosticPage::Hardware));
        item->setData(DiagnosticCommandDelegate::indentedRole, true);
    }
    auto* validation = new QListWidgetItem(m_developerOperations);
    validation->setData(diagnosticPageRole, static_cast<int>(DiagnosticPage::Telemetry));
    validation->setData(DiagnosticCommandDelegate::indentedRole, true);
    splitter->addWidget(m_developerOperations);

    m_developerDetails = new QStackedWidget;
    m_developerDetails->setObjectName(QStringLiteral("developerOperationDetails"));
    m_developerDetails->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
    m_developerDetails->setMinimumWidth(120);
    m_developerDetails->setContentsMargins(8, 8, 8, 8);
    splitter->addWidget(m_developerDetails);
    splitter->setStretchFactor(0, 1);
    splitter->setStretchFactor(1, 1);
    splitter->setSizes({1000, 1000});
    const auto addDetailsPage = [this](QWidget* page) {
        auto* scroll = new QScrollArea(m_developerDetails);
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->setWidgetResizable(true);
        scroll->setWidget(page);
        scroll->viewport()->setAutoFillBackground(false);
        page->setAutoFillBackground(false);
        m_developerDetails->addWidget(scroll);
    };
    const std::array actionNames{"collectDiagnosticReport", "advancedHardwareDiagnostics",
                                 "restartAndRecordDiagnosticSession", "restartAndRunCpuAutotest"};
    for (std::size_t index = 0; index < m_standardActions.size(); ++index) {
        auto* page = new QWidget;
        auto* layout = new QVBoxLayout(page);
        layout->setContentsMargins(0, 0, 0, 0);
        m_standardDescriptions[index] = explanation({}, page);
        m_standardDescriptions[index]->setTextFormat(Qt::RichText);
        layout->addWidget(m_standardDescriptions[index]);
        m_standardHints[index] = explanation({}, page);
        m_standardHints[index]->setTextFormat(Qt::PlainText);
        layout->addWidget(m_standardHints[index]);
        auto* button = m_standardActions[index] = new DiagnosticActionButton(page);
        button->setObjectName(QString::fromLatin1(actionNames[index]));
        button->setAutoDefault(false);
        auto* action = new QHBoxLayout;
        action->addWidget(button);
        action->addStretch();
        layout->addLayout(action);
        if (index > 0) {
            auto* utilities = m_standardUtilities[index - 1] = new ValidationUtilityPanel(page,
                QStringLiteral("diagnosticInstallCommand%1").arg(index), QStringLiteral("refreshDiagnosticUtilities%1").arg(index));
            layout->addWidget(utilities);
            connect(utilities, &ValidationUtilityPanel::refreshRequested, this, [this] {
                checkStandardUtilities(diagnosticPage());
            });
        }
        layout->addStretch();
        addDetailsPage(page);
    }
    connect(m_standardActions[0], &QPushButton::clicked, this, &SettingsDialog::diagnosticReportRequested);
    connect(m_standardActions[1], &QPushButton::clicked, this, &SettingsDialog::chooseAdvancedDiagnostics);
    connect(m_standardActions[2], &QPushButton::clicked, this, [this] {
        if (applyDraft())
            emit diagnosticSessionRestartRequested(DiagnosticSessionMode::Ordinary);
    });
    connect(m_standardActions[3], &QPushButton::clicked, this, [this] {
        if (applyDraft())
            emit diagnosticSessionRestartRequested(DiagnosticSessionMode::CpuAutotest);
    });

    auto* hardware = new QWidget;
    auto* details = new QVBoxLayout(hardware);
    details->setContentsMargins(0, 0, 0, 0);
    for (auto** label : {&m_developerDescription, &m_developerApplicability, &m_developerPermissions, &m_developerResult}) {
        *label = explanation({}, hardware);
        (*label)->setTextFormat(Qt::PlainText);
        details->addWidget(*label);
    }
    m_developerDescription->setTextFormat(Qt::RichText);
    auto descriptionPolicy = m_developerDescription->sizePolicy();
    descriptionPolicy.setVerticalPolicy(QSizePolicy::Minimum);
    m_developerDescription->setSizePolicy(descriptionPolicy);
    m_developerResult->setObjectName(QStringLiteral("developerOperationResult"));
    m_developerResult->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_developerRun = new QPushButton(hardware);
    m_developerRun->setObjectName(QStringLiteral("runDeveloperOperation"));
    m_developerRun->setAutoDefault(false);
    details->addWidget(m_developerRun, 0, Qt::AlignLeft);
    m_developerUtilities = new ValidationUtilityPanel(hardware, QStringLiteral("debugOperationInstallCommand"),
                                                      QStringLiteral("refreshDebugOperation"));
    details->addWidget(m_developerUtilities);
    connect(m_developerUtilities, &ValidationUtilityPanel::refreshRequested, this, &SettingsDialog::recheckDeveloperOperation);
    details->addStretch();
    addDetailsPage(hardware);
    m_telemetryValidation = new TelemetryValidationPage(m_developerDetails);
    addDetailsPage(m_telemetryValidation);
    for (int row = debugGroupRow; row < m_developerOperations->count(); ++row)
        m_developerOperations->item(row)->setHidden(true);
    m_developerOperations->setCurrentRow(0);
    connect(m_developerOperations, &QListWidget::currentRowChanged, this, [this] {
        recheckDeveloperOperation();
        const auto page = diagnosticPage();
        if (page == DiagnosticPage::Advanced && !m_checkedAdvancedUtilities)
            checkStandardUtilities(page);
        else if ((page == DiagnosticPage::Recording || page == DiagnosticPage::CpuAutotest) && !m_checkedArchiveUtilities)
            checkStandardUtilities(page);
    });
    connect(m_developerToggle, &QCheckBox::toggled, this, [this](bool enabled) {
        if (!enabled && m_developerOperations->currentRow() >= debugGroupRow)
            m_developerOperations->setCurrentRow(0);
        for (int row = debugGroupRow; row < m_developerOperations->count(); ++row)
            m_developerOperations->item(row)->setHidden(!enabled);
    });
    connect(m_developerRun, &QPushButton::clicked, this, [this] {
        auto action = m_developerOperations->currentIndex().data(Qt::UserRole).value<HardwareDiagnosticAction>();
        m_runningDeveloperOperation = action;
        if (action == HardwareDiagnosticAction::StartPinnaclePower && (m_pinnacleUnitState == QStringLiteral("enabled")
                || m_pinnacleActiveState == QStringLiteral("active")))
            action = HardwareDiagnosticAction::StopPinnaclePower;
        refreshDiagnosticCommand();
        emit hardwareDiagnosticsRequested(action);
    });
    return splitter;
}

void SettingsDialog::setHardwareDiagnosticPlatform(bool host)
{
    m_liveDiagnostics = host;
    m_telemetryValidation->setAvailable(host);
    if (diagnosticPage() == DiagnosticPage::Advanced)
        checkStandardUtilities(DiagnosticPage::Advanced);
    recheckDeveloperOperation();
}

void SettingsDialog::refreshStandardDiagnostics()
{
    const auto describe = [this](DiagnosticPage page, const QString& description, const QStringList& checks,
                                 const QString& hint, const QString& action) {
        const auto index = static_cast<std::size_t>(page);
        auto& label = *m_standardDescriptions[index];
        label.setText(debugDescription(label, m_debugListAccent, description, tr("What this checks"), checks));
        m_standardActions[index]->setText(action);
        m_standardActions[index]->setToolTip(action);
        m_standardHints[index]->setText(hint);
        m_standardHints[index]->setVisible(!hint.isEmpty());
    };
    describe(DiagnosticPage::Report,
        tr("Take a snapshot of current readings and hardware information. Review the result, then save it as JSON."),
        {tr("Read the current sensors and hardware inventory."),
         tr("Include reasons for missing or unavailable readings.")}, {}, tr("Collect report…"));
    describe(DiagnosticPage::Advanced,
        tr("Choose a set of extra checks. Save the results as a JSON report or a hardware archive."),
        {tr("Compare telemetry during short processor and graphics workloads where supported."),
         tr("Read accessible hardware interfaces and record why any checks were skipped.")},
        tr("Workload checks briefly load the processor and a supported graphics adapter. Protected hardware reads may ask for administrator access."),
        tr("Choose checks…"));
    const auto recordingHint = m_diagnosticSessionRunning
        ? tr("A recording is active. Use Finish and save in the main window.")
        : !m_canRestartForRecording ? tr("Recording is available in a normal application session.") : QString{};
    describe(DiagnosticPage::Recording,
        tr("Record how the readings change while you reproduce a problem. The recording is saved as a compressed archive."),
        {tr("Log readings from the sensors currently available."),
         tr("Record source errors and the reasons readings are unavailable.")},
        recordingHint.isEmpty() ? tr("The app restarts to record startup. Reproduce the problem, then choose Finish and save in the main window.") : recordingHint,
        tr("Restart and start recording…"));
    describe(DiagnosticPage::CpuAutotest,
        tr("Record processor readings before, during and after a controlled load. The test saves a compressed archive automatically."),
        {tr("Record readings with the processor idle."), tr("Apply a controlled processor load and record the readings."),
         tr("Remove the load and record how the readings recover.")},
        recordingHint.isEmpty() ? tr("The app restarts and briefly loads the processor. Use Finish and save in the main window to end the test early.") : recordingHint,
        tr("Restart and run CPU autotest…"));
    for (const auto page : {DiagnosticPage::Recording, DiagnosticPage::CpuAutotest})
        m_standardActions[static_cast<std::size_t>(page)]->setEnabled(m_canRestartForRecording && !m_diagnosticSessionRunning);
}

void SettingsDialog::showAboutApplication()
{
    static const bool noticesInitialized = [] {
        initializeAboutNoticeResources();
        return true;
    }();
    Q_UNUSED(noticesInitialized);

    auto* dialog = new QDialog(this);
    dialog->setObjectName(QStringLiteral("aboutApplicationDialog"));
    dialog->setWindowTitle(tr("About"));
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setAttribute(Qt::WA_WindowPropagation);
    dialog->setMinimumWidth(540);
    installDialogTitleBar(*dialog);

    auto* body = new QVBoxLayout(dialog);
    body->setContentsMargins(24, 20, 24, 16);
    body->setSpacing(16);

    auto* hero = new QHBoxLayout;
    hero->setSpacing(20);
    auto* icon = new QLabel(dialog);
    const auto scale = dialog->devicePixelRatioF();
    const auto iconSize = qRound(104 * scale);
    auto iconPixmap = QPixmap(QStringLiteral(":/app-icons/linux-hardware-monitor-256.png"))
        .scaled(iconSize, iconSize, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    iconPixmap.setDevicePixelRatio(scale);
    icon->setPixmap(iconPixmap);
    hero->addWidget(icon, 0, Qt::AlignTop);

    auto* heading = new QVBoxLayout;
    auto* title = new QLabel(QStringLiteral("Linux Hardware Monitor"), dialog);
    auto titleFont = title->font();
    titleFont.setPointSizeF(QFontInfo(titleFont).pointSizeF() * 1.55);
    titleFont.setBold(true);
    title->setFont(titleFont);
    title->setWordWrap(true);
    heading->addWidget(title);
    auto* version = new QLabel(tr("Version %1").arg(applicationBuildVersion()), dialog);
    version->setObjectName(QStringLiteral("aboutApplicationVersion"));
    version->setTextInteractionFlags(Qt::TextSelectableByMouse);
    heading->addWidget(version);
    auto* description = new QLabel(tr("Hardware sensor monitoring and system diagnostics on Linux."), dialog);
    description->setWordWrap(true);
    description->setProperty("secondaryText", true);
    heading->addWidget(description);
    hero->addLayout(heading, 1);
    body->addLayout(hero);

    const auto addDivider = [dialog, body] {
        auto* divider = new QFrame(dialog);
        divider->setObjectName(QStringLiteral("aboutDivider"));
        divider->setFixedHeight(1);
        body->addWidget(divider);
    };
    addDivider();

    const auto linkColor = palette().color(QPalette::Link).name();
    const auto makeLink = [dialog, linkColor](const QString& name, const QString& caption, const QString& target) {
        auto* link = new QLabel(dialog);
        link->setObjectName(name);
        link->setTextFormat(Qt::RichText);
        link->setText(QStringLiteral("<a href=\"%1\" style=\"color: %2\">%3</a>")
            .arg(target.toHtmlEscaped(), linkColor, caption.toHtmlEscaped()));
        link->setTextInteractionFlags(Qt::LinksAccessibleByMouse | Qt::LinksAccessibleByKeyboard);
        link->setWordWrap(true);
        QObject::connect(link, &QLabel::linkActivated, dialog, [dialog, caption](const QString& address) {
            const QUrl url(address);
            if (url.scheme() == QStringLiteral("https")) {
                QDesktopServices::openUrl(url);
                return;
            }

            auto* notice = new QDialog(dialog);
            notice->setObjectName(QStringLiteral("aboutLicenseDialog"));
            notice->setWindowTitle(caption);
            notice->setAttribute(Qt::WA_DeleteOnClose);
            notice->setAttribute(Qt::WA_WindowPropagation);
            installDialogTitleBar(*notice);
            auto* layout = new QVBoxLayout(notice);
            auto* text = new QTextBrowser(notice);
            text->setObjectName(QStringLiteral("aboutLicenseText"));
            text->setOpenExternalLinks(true);
            text->setLayoutDirection(Qt::LeftToRight);
            if (url.path().endsWith(QStringLiteral(".md"))) {
                text->setSource(url, QTextDocument::MarkdownResource);
            } else {
                QFile file(QStringLiteral(":") + url.path());
                if (file.open(QIODevice::ReadOnly))
                    text->setPlainText(QString::fromUtf8(file.readAll()));
            }
            layout->addWidget(text);
            auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, notice);
            QObject::connect(buttons, &QDialogButtonBox::rejected, notice, &QDialog::reject);
            layout->addWidget(buttons);
            notice->resize(600, 460);
            notice->open();
        });
        return link;
    };

    auto* details = new QFormLayout;
    details->setRowWrapPolicy(QFormLayout::WrapLongRows);
    details->setVerticalSpacing(8);
    details->addRow(new QLabel(tr("Tested on Ubuntu 26.04.1 (amd64)"), dialog));
    details->addRow(tr("Application code"), makeLink(QStringLiteral("aboutMitLink"), QStringLiteral("MIT"),
        QStringLiteral("qrc:/about/LICENSE")));
    details->addRow(tr("Icons and splash screen"), makeLink(QStringLiteral("aboutArtworkLicenseLink"), QStringLiteral("CC BY 4.0"),
        QStringLiteral("https://creativecommons.org/licenses/by/4.0/")));
    details->addRow(makeLink(QStringLiteral("aboutThirdPartyNoticesLink"), tr("Third-party licenses and notices"),
        QStringLiteral("qrc:/about/docs/legal/NOTICES.md")));
    body->addLayout(details);
    addDivider();

    auto* footer = new QHBoxLayout;
    footer->addWidget(new QLabel(QStringLiteral("© 2026 Garant DevLab"), dialog));
    footer->addStretch();
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok, dialog);
    connect(buttons, &QDialogButtonBox::accepted, dialog, &QDialog::accept);
    footer->addWidget(buttons);
    body->addLayout(footer);
    dialog->open();
}

void SettingsDialog::chooseAdvancedDiagnostics()
{
    auto* dialog = new QMessageBox(QMessageBox::Question, tr("Advanced diagnostics"),
        tr("Choose what to collect. The workload report briefly loads the processor and a supported graphics adapter. "
           "The hardware archive may ask for administrator access."), QMessageBox::NoButton, this);
    dialog->setObjectName(QStringLiteral("advancedDiagnosticsChooser"));
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setAttribute(Qt::WA_WindowPropagation);
    installDialogTitleBar(*dialog);
    dialog->setTextFormat(Qt::PlainText);
    auto* workload = dialog->addButton(tr("Workload report"), QMessageBox::ActionRole);
    auto* hardware = dialog->addButton(tr("Hardware archive"), QMessageBox::ActionRole);
    auto* cancel = dialog->addButton(tr("Cancel"), QMessageBox::RejectRole);
    hardware->setObjectName(QStringLiteral("runHardwareDiagnosticArchive"));
    hardware->setEnabled(m_hardwareArchiveReady);
    dialog->setInformativeText(m_hardwareArchiveDetail);
    dialog->setDefaultButton(cancel);
    dialog->setEscapeButton(cancel);
    connect(dialog, &QMessageBox::finished, this, [this, dialog, workload, hardware] {
        if (dialog->clickedButton() == workload)
            emit advancedDiagnosticReportRequested();
        else if (dialog->clickedButton() == hardware)
            emit hardwareDiagnosticsRequested(HardwareDiagnosticAction::Collect);
    });
    dialog->open();
}

void SettingsDialog::checkStandardUtilities(DiagnosticPage page)
{
    const bool advanced = page == DiagnosticPage::Advanced;
    const auto first = advanced ? 0u : 1u;
    const auto end = advanced ? 1u : m_standardUtilities.size();
    for (auto index = first; index < end; ++index) {
        m_standardUtilities[index]->setCheckingText(tr("Checking external utilities…"));
        m_standardUtilities[index]->setRefreshEnabled(false);
    }
    if (advanced) {
        m_checkedAdvancedUtilities = true;
        m_hardwareArchiveReady = false;
        m_hardwareArchiveDetail = tr("Checking hardware capabilities…");
    } else {
        m_checkedArchiveUtilities = true;
    }
    using Result = std::pair<ValidationPreflight, HardwareDiagnosticCapability>;
    auto* watcher = new QFutureWatcher<Result>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, advanced, first, end] {
        const auto [preflight, capability] = watcher->result();
        watcher->deleteLater();
        for (auto index = first; index < end; ++index) {
            m_standardUtilities[index]->setPreflight(preflight);
            m_standardUtilities[index]->setRefreshEnabled(true);
        }
        if (!advanced)
            return;
        m_hardwareArchiveReady = capability.canRun;
        m_hardwareArchiveDetail = m_liveDiagnostics ? capability.detail
            : tr("The hardware archive needs access to the running system and its hardware.");
        if (auto* dialog = findChild<QMessageBox*>(QStringLiteral("advancedDiagnosticsChooser"))) {
            dialog->setInformativeText(m_hardwareArchiveDetail);
            dialog->findChild<QPushButton*>(QStringLiteral("runHardwareDiagnosticArchive"))->setEnabled(m_hardwareArchiveReady);
        }
    });
    watcher->setFuture(QtConcurrent::run([advanced, live = m_liveDiagnostics,
                                         directory = QCoreApplication::applicationDirPath()] {
        if (!advanced)
            return Result{validateArchiveUtilities(), {}};
        if (!live)
            return Result{};
        using enum HardwareDiagnosticAction;
        const auto capabilities = inspectHardwareDiagnosticCapabilities(directory);
        const auto capability = capabilities.value(Collect);
        const bool protectedReads = capabilities.value(MemoryTimings).protectedReads
            || capabilities.value(StartPinnaclePower).protectedReads;
        return Result{validateHardwareUtilities(Collect, {capability.canRun, protectedReads,
            capabilities.value(MemoryTimings).kernelModules, false}), capability};
    }));
}

void SettingsDialog::recheckDeveloperOperation()
{
    const auto check = ++m_developerCheck;
    m_developerPreflight = {};
    m_developerCapability = {};
    m_pinnacleActiveState.clear();
    m_pinnacleUnitState.clear();
    const auto operation = m_developerOperations->currentIndex().data(Qt::UserRole);
    m_checkingDeveloperOperation = m_liveDiagnostics && m_developerToggle->isChecked() && operation.isValid();
    refreshDiagnosticCommand();
    if (!m_checkingDeveloperOperation)
        return;

    struct Result {
        HardwareDiagnosticCapability capability;
        ValidationPreflight preflight;
        QString serviceState;
        QString startupState;
    };
    auto* watcher = new QFutureWatcher<Result>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, check] {
        watcher->deleteLater();
        if (check != m_developerCheck)
            return;
        auto result = watcher->result();
        m_developerCapability = std::move(result.capability);
        m_developerPreflight = std::move(result.preflight);
        m_pinnacleActiveState = std::move(result.serviceState);
        m_pinnacleUnitState = std::move(result.startupState);
        m_checkingDeveloperOperation = false;
        refreshDiagnosticCommand();
    });
    watcher->setFuture(QtConcurrent::run([action = operation.value<HardwareDiagnosticAction>(),
                                         applicationDirectory = QCoreApplication::applicationDirPath()]() mutable {
        Result result;
        if (action == HardwareDiagnosticAction::StartPinnaclePower) {
            const auto query = runValidationCommand(QStringLiteral("/usr/bin/systemctl"), {QStringLiteral("--system"),
                QStringLiteral("show"), QStringLiteral("--property=LoadState,ActiveState,UnitFileState"),
                QStringLiteral("lhm-pinnacle-power.service")}, 2500);
            const auto states = query.output.split('\n');
            if (states.contains("LoadState=loaded")) {
                for (const auto& state : states) {
                    if (state.startsWith("ActiveState="))
                        result.serviceState = QString::fromLatin1(state.mid(12));
                    if (state.startsWith("UnitFileState="))
                        result.startupState = QString::fromLatin1(state.mid(14));
                }
            } else if (states.contains("LoadState=not-found")) {
                result.serviceState = QStringLiteral("not-found");
            }
            if (result.serviceState == QStringLiteral("active") || result.startupState == QStringLiteral("enabled"))
                action = HardwareDiagnosticAction::StopPinnaclePower;
        }
        result.capability = inspectHardwareDiagnosticCapabilities(applicationDirectory).value(action);
        const auto& capability = result.capability;
        result.preflight = validateHardwareUtilities(action, {capability.canRun || capability.protectedReads,
            capability.protectedReads, capability.kernelModules, capability.qualifiedBoardInputs});
        return result;
    }));
}

void SettingsDialog::setHardwareDiagnosticResult(HardwareDiagnosticAction action, const QString& result)
{
    if (action == HardwareDiagnosticAction::Collect)
        return;
    const bool power = action == HardwareDiagnosticAction::StartPinnaclePower
        || action == HardwareDiagnosticAction::StopPinnaclePower;
    if (power)
        action = HardwareDiagnosticAction::StartPinnaclePower;
    m_developerResults.insert(action, result);
    m_runningDeveloperOperation.reset();
    if (power && m_developerOperations->currentIndex().data(Qt::UserRole).value<HardwareDiagnosticAction>() == action)
        recheckDeveloperOperation();
    else
        refreshDiagnosticCommand();
}

SettingsDialog::DiagnosticPage SettingsDialog::diagnosticPage() const
{
    return static_cast<DiagnosticPage>(m_developerOperations->currentIndex().data(diagnosticPageRole).toInt());
}

void SettingsDialog::refreshDiagnosticCommand()
{
    const auto page = diagnosticPage();
    const bool changed = m_developerDetails->currentIndex() != static_cast<int>(page);
    m_developerDetails->setCurrentIndex(static_cast<int>(page));
    if (page == DiagnosticPage::Telemetry && changed && m_developerToggle->isChecked())
        m_telemetryValidation->refresh();
    if (page != DiagnosticPage::Hardware) {
        refreshStandardDiagnostics();
        return;
    }
    const auto action = m_developerOperations->currentIndex().data(Qt::UserRole).value<HardwareDiagnosticAction>();
    QString description;
    QStringList checks;
    QString nextStep;
    QString applicability = !m_liveDiagnostics ? tr("Requires access to the running system and its hardware.")
        : m_checkingDeveloperOperation ? tr("Checking hardware capabilities…") : m_developerCapability.detail;
    QString permissions = m_developerCapability.protectedReads
        ? tr("Administrator authorization through Polkit for protected reads.")
        : QString{};
    if (m_developerCapability.kernelModules)
        permissions += u'\n' + tr("A temporary kernel module may be loaded after authorization.");
    QString button = tr("Collect and save archive");
    bool available = m_liveDiagnostics && m_developerCapability.canRun && !m_checkingDeveloperOperation;
    using enum HardwareDiagnosticAction;
    switch (action) {
    case MemoryTimings:
        description = tr("Read the processor's memory controller (UMC) and save an archive you can use to check the memory settings shown in the sensor table.");
        checks = {tr("Capture the active memory timings and clock multiplier.")};
        nextStep = tr("If you have a supported memory reader, start it and check again.");
        break;
    case CollectPmTable:
        description = tr("Save the AMD processor's power-management readings in a diagnostic archive. The PM Table is the source of those readings.");
        checks = {tr("Look for a recent table or a compatible reader already running.")};
        nextStep = tr("If a compatible AMD power reader is available for this computer, start it and check again.");
        break;
    case ConnectPmTable:
        description = tr("Try another way to read the AMD processor's power-management table and save an archive with the result.");
        checks = {tr("Use an existing reader or try a supported temporary driver."),
                  tr("Record which readings were available and why any steps were skipped.")};
        nextStep = tr("Check again after starting a compatible reader or booting a kernel supported by the temporary driver.");
        break;
    case StartPinnaclePower: {
        description = tr("Turn the background service for processor voltage and power readings on or off. The setting also applies after restart.");
        checks = {tr("The service reads the processor's requested voltage (VID) and power-management data (SMU).")};
        permissions = tr("Administrator authorization through Polkit to change the service.");
        const bool enabled = m_pinnacleUnitState == QStringLiteral("enabled");
        const bool active = m_pinnacleActiveState == QStringLiteral("active");
        const bool installed = !m_pinnacleActiveState.isEmpty() && m_pinnacleActiveState != QStringLiteral("not-found");
        const bool disabled = m_pinnacleUnitState == QStringLiteral("disabled");
        button = enabled || active ? tr("Disable") : tr("Enable");
        if (m_liveDiagnostics) {
            const auto status = m_checkingDeveloperOperation ? tr("Checking service status…")
                : installed ? tr("Service state: %1. Startup state: %2.").arg(m_pinnacleActiveState, m_pinnacleUnitState)
                : m_pinnacleActiveState == QStringLiteral("not-found") ? tr("The system service is not installed.")
                : tr("The system service status is unavailable.");
            if (!applicability.isEmpty())
                applicability += u'\n';
            applicability += status;
        }
        available &= installed && (enabled || active || disabled);
        break;
    }
    case BoardSensors:
        description = tr("Save an archive of the motherboard's sensors and hardware information.");
        checks = {tr("Record the fan speeds, temperatures and other readings the system exposes."),
                  tr("Include firmware information with your permission, and test readings under load on supported boards.")};
        if (m_developerCapability.qualifiedBoardInputs) {
            if (!permissions.isEmpty())
                permissions += u'\n';
            permissions += tr("On this board the test may briefly load the processor.");
        }
        break;
    case Collect:
    case StopPinnaclePower:
        Q_UNREACHABLE();
    }
    if (m_liveDiagnostics && !m_checkingDeveloperOperation && !available && !nextStep.isEmpty())
        applicability += u'\n' + nextStep;
    m_developerDescription->setText(debugDescription(*m_developerDescription, m_debugListAccent,
                                                     description, tr("What this checks"), checks));
    m_developerApplicability->setText(applicability);
    m_developerPermissions->setText(permissions);
    m_developerPermissions->setVisible(!permissions.isEmpty());
    if (m_checkingDeveloperOperation)
        m_developerUtilities->setCheckingText(tr("Checking external utilities…"));
    else
        m_developerUtilities->setPreflight(m_developerPreflight);
    m_developerUtilities->setRefreshEnabled(m_liveDiagnostics && !m_checkingDeveloperOperation && !m_runningDeveloperOperation);
    const auto result = m_runningDeveloperOperation == action ? tr("Running…")
        : m_developerResults.value(action, tr("No run yet."));
    m_developerResult->setText(tr("Last result · %1").arg(result));
    m_developerRun->setText(button);
    const bool missingRequirement = std::ranges::any_of(m_developerPreflight.utilities, [](const auto& tool) {
        return tool.blocksAction && tool.state != ValidationUtilityState::Ready;
    });
    m_developerRun->setEnabled(available && !m_runningDeveloperOperation && !missingRequirement);
}

void SettingsDialog::loadDraft(const ApplicationSettings& settings)
{
    m_debugFolderDraft = settings.diagnostics.outputDirectory;
    m_debugFolderPath->setText(diagnosticOutputDirectory(settings.diagnostics));
    m_debugFolderError->hide();
    m_developerToggle->setChecked(settings.diagnostics.debugMode);
    m_language->setCurrentIndex(m_language->findData(static_cast<int>(settings.language)));
    m_theme->setCurrentIndex(m_theme->findData(static_cast<int>(settings.interface.theme)));
    m_autostart->setChecked(settings.startup.autostart);
    m_startMinimized->setChecked(settings.startup.startMinimized);
    m_restoreWindowPosition->setChecked(settings.startup.restoreWindowPosition);
    m_showSplashScreen->setChecked(settings.startup.showSplashScreen);
    m_experimentalSensors->setChecked(settings.experimentalSensorsEnabled);
    m_mainInterval->setCurrentIndex(m_mainInterval->findData(static_cast<int>(settings.monitoring.mainInterval.count())));
    m_slowInterval = settings.monitoring.slowInterval;
    m_panelCount->setCurrentIndex(m_panelCount->findData(settings.interface.panelCount));
    m_density->setCurrentIndex(m_density->findData(static_cast<int>(settings.interface.density)));
    m_fontPointSize->setCurrentIndex(m_fontPointSize->findData(settings.interface.fontPointSize));
    m_memoryVolumeUnit->setCurrentIndex(m_memoryVolumeUnit->findData(static_cast<int>(settings.interface.memoryVolumeUnit)));
    m_alternatingRows->setChecked(settings.interface.alternatingRows);
    m_rowHover->setChecked(settings.interface.rowHover);
    for (std::size_t i = 0; i < m_tableColumns.size(); ++i) {
        m_tableColumns[i]->setChecked(!settings.interface.hiddenTableColumns[i]);
    }
    m_sensorIcons->setChecked(settings.interface.sensorIcons);
    m_sensorIconSet->setCurrentIndex(m_sensorIconSet->findData(static_cast<int>(settings.interface.sensorIconSet)));
    m_groupAppearance = settings.interface.groups;
    refreshGroupList();
    loadThresholdDrafts(settings.userThresholds);
}

void SettingsDialog::setupThresholdEditor(QWidget* parent)
{
    m_thresholdGroup = new SettingsSection(parent);
    auto* groupLayout = m_thresholdGroup->createBodyLayout<QVBoxLayout>();
    m_thresholdSearch = new QLineEdit(m_thresholdGroup);
    m_thresholdSearch->setObjectName(QStringLiteral("userThresholdSearch"));
    m_thresholdSearch->setClearButtonEnabled(true);
    groupLayout->addWidget(m_thresholdSearch);
    m_thresholdConfiguredOnly = new QCheckBox(m_thresholdGroup);
    m_thresholdConfiguredOnly->setObjectName(QStringLiteral("userThresholdConfiguredOnly"));
    groupLayout->addWidget(m_thresholdConfiguredOnly);

    auto* row = new QHBoxLayout;
    groupLayout->addLayout(row);
    m_thresholdList = new QListWidget(m_thresholdGroup);
    m_thresholdList->setObjectName(QStringLiteral("userThresholdSensor"));
    m_thresholdList->setMinimumWidth(160);
    m_thresholdList->setUniformItemSizes(true);
    row->addWidget(m_thresholdList, 1);

    m_thresholdEditor = new QWidget(m_thresholdGroup);
    auto* editorLayout = new QVBoxLayout(m_thresholdEditor);
    editorLayout->setContentsMargins(0, 0, 0, 0);
    m_thresholdSensorLabel = explanation({}, m_thresholdEditor);
    m_thresholdSensorLabel->setTextFormat(Qt::PlainText);
    editorLayout->addWidget(m_thresholdSensorLabel);
    m_thresholdUnit = explanation({}, m_thresholdEditor);
    m_thresholdUnit->setTextFormat(Qt::PlainText);
    editorLayout->addWidget(m_thresholdUnit);
    m_thresholdEnabled = new QCheckBox(m_thresholdEditor);
    m_thresholdEnabled->setObjectName(QStringLiteral("userThresholdEnabled"));
    editorLayout->addWidget(m_thresholdEnabled);
    m_thresholdForm = new QFormLayout;
    editorLayout->addLayout(m_thresholdForm);
    constexpr std::array fieldNames{
        "userThresholdWarningLow", "userThresholdWarningHigh",
        "userThresholdCriticalLow", "userThresholdCriticalHigh"};
    const auto integer = QStringLiteral("(?:[+-]|%1|%2)?\\p{Nd}+")
        .arg(QRegularExpression::escape(m_thresholdLocale.negativeSign()),
             QRegularExpression::escape(m_thresholdLocale.positiveSign()));
    m_integerPercent = new QRegularExpressionValidator(QRegularExpression(integer), m_thresholdEditor);
    for (std::size_t i = 0; i < m_thresholdFields.size(); ++i) {
        auto* field = m_thresholdFields[i] = new QLineEdit(m_thresholdEditor);
        field->setObjectName(QString::fromLatin1(fieldNames[i]));
        addField(*m_thresholdForm, field);
        connect(field, &QLineEdit::textChanged, this, [this, i] { editThreshold(i); });
    }
    m_thresholdHelp = explanation({}, m_thresholdEditor);
    editorLayout->addWidget(m_thresholdHelp);

    auto* buttons = new QHBoxLayout;
    m_thresholdRevert = new QPushButton(m_thresholdEditor);
    m_thresholdRevert->setObjectName(QStringLiteral("userThresholdRevert"));
    m_thresholdRemove = new QPushButton(m_thresholdEditor);
    m_thresholdRemove->setObjectName(QStringLiteral("userThresholdRemove"));
    for (auto* button : {m_thresholdRevert, m_thresholdRemove}) {
        button->setAutoDefault(false);
        buttons->addWidget(button);
    }
    editorLayout->addLayout(buttons);
    editorLayout->addStretch();
    row->addWidget(m_thresholdEditor, 1);

    connect(m_thresholdSearch, &QLineEdit::textChanged, this, [this] { refreshThresholdList(); });
    connect(m_thresholdConfiguredOnly, &QCheckBox::toggled, this, [this] { refreshThresholdList(); });
    connect(m_thresholdList, &QListWidget::currentItemChanged, this, &SettingsDialog::loadThresholdEditor);
    connect(m_thresholdEnabled, &QCheckBox::toggled, this, [this] { editThreshold(); });
    connect(m_thresholdRevert, &QPushButton::clicked, this, &SettingsDialog::revertThreshold);
    connect(m_thresholdRemove, &QPushButton::clicked, this, &SettingsDialog::removeThreshold);
}

void SettingsDialog::retranslateThresholdEditor()
{
    m_thresholdGroup->setTitle(tr("Custom sensor thresholds"));
    m_thresholdSearch->setPlaceholderText(tr("Search sensors"));
    m_thresholdSearch->setAccessibleName(m_thresholdSearch->placeholderText());
    m_thresholdConfiguredOnly->setText(tr("Configured rules only"));
    m_thresholdList->setAccessibleName(tr("Sensors"));
    m_thresholdEnabled->setText(tr("Enable custom limits"));
    m_thresholdHelp->setText(tr("Leave a field blank to skip that limit."));
    m_thresholdRevert->setText(tr("Revert rule"));
    m_thresholdRemove->setText(tr("Remove rule"));
    const std::array labels{tr("Warning low"), tr("Warning high"), tr("Critical low"), tr("Critical high")};
    for (std::size_t i = 0; i < labels.size(); ++i) {
        qobject_cast<QLabel*>(m_thresholdForm->labelForField(m_thresholdFields[i]))->setText(labels[i]);
    }
    refreshThresholdList();
}

void SettingsDialog::setThresholdCatalog(QList<ThresholdSensor> sensors)
{
    if (m_thresholdCatalog != sensors) {
        m_thresholdCatalog = std::move(sensors);
        refreshThresholdList();
    }
}

std::optional<SensorId> SettingsDialog::selectedThreshold() const
{
    const auto* item = m_thresholdList->currentItem();
    return item ? std::optional{item->data(ThresholdId).value<SensorId>()} : std::nullopt;
}

void SettingsDialog::focusThresholdSensor(const SensorId& id)
{
    m_tabs->setCurrentWidget(m_warningsPage);
    const QSignalBlocker block(m_thresholdSearch);
    m_thresholdSearch->clear();
    if (!m_thresholdDrafts.contains(id)) {
        const QSignalBlocker filterBlock(m_thresholdConfiguredOnly);
        m_thresholdConfiguredOnly->setChecked(false);
    }
    refreshThresholdList(id);
    if (const auto* current = m_thresholdList->currentItem()) {
        m_thresholdList->scrollToItem(current);
        m_thresholdList->setFocus();
    } else {
        m_thresholdSearch->setFocus();
    }
}

void SettingsDialog::refreshThresholdList(std::optional<SensorId> selection)
{
    const QSignalBlocker block(m_thresholdList);
    const bool specificSensorRequested = selection.has_value();
    if (!selection) {
        selection = selectedThreshold();
    }
    m_thresholdList->clear();
    const auto search = m_thresholdSearch->text().split(QLatin1Char(' '), Qt::SkipEmptyParts);
    const bool configuredOnly = m_thresholdConfiguredOnly->isChecked();
    QListWidgetItem* selected = nullptr;
    QSet<SensorId> known;
    const auto add = [&](const ThresholdSensor& sensor, bool online) {
        if (known.contains(sensor.id) || (configuredOnly && !m_thresholdDrafts.contains(sensor.id))) {
            return;
        }
        known.insert(sensor.id);
        const auto label = tr("%1 · %2").arg(sensor.name, sensor.component);
        if (!matchesSensorSearch(sensor, label, search)) {
            return;
        }
        auto* item = new QListWidgetItem(online ? label : tr("%1 (not detected)").arg(label), m_thresholdList);
        item->setData(ThresholdId, QVariant::fromValue(sensor.id));
        item->setData(ThresholdUnit, sensor.unit);
        item->setToolTip(QStringLiteral("%1\n%2 · %3 · %4 · %5")
                             .arg(item->text(), sensor.id.source, sensor.id.component, sensor.id.channel, sensor.unit));
        if (selection == sensor.id) {
            selected = item;
        }
    };
    for (const auto& sensor : m_thresholdCatalog) {
        add(sensor, true);
    }
    for (const auto& rules : {&m_thresholdDrafts, &m_appliedThresholds}) {
        for (auto it = rules->cbegin(); it != rules->cend(); ++it) {
            const auto& id = it.key();
            add({id, id.component, id.channel, it->unit}, false);
        }
    }
    m_thresholdList->sortItems();
    if (!selected && !specificSensorRequested) {
        selected = m_thresholdList->item(0);
    }
    m_thresholdList->setCurrentItem(selected);
    loadThresholdEditor();
}

void SettingsDialog::loadThresholdEditor()
{
    const QScopedValueRollback loading(m_loadingThresholdEditor, true);
    const auto id = selectedThreshold();
    const auto threshold = id ? m_thresholdDrafts.value(*id) : ThresholdDraft{};
    const auto* item = m_thresholdList->currentItem();
    m_thresholdEditor->setEnabled(item != nullptr);
    const auto emptySelection = m_thresholdList->count() == 0 ? tr("No matching sensors") : tr("Select a sensor");
    m_thresholdSensorLabel->setText(item ? item->text() : emptySelection);
    const auto detectedUnit = item ? item->data(ThresholdUnit).toString() : QString{};
    const auto unit = threshold.unit.isEmpty() ? detectedUnit : threshold.unit;
    if (unit != detectedUnit) {
        m_thresholdUnit->setText(tr("Rule unit %1 differs from sensor unit %2. Remove the rule to use the sensor unit.")
                                     .arg(unit, detectedUnit));
    } else if (unit == QStringLiteral("B")) {
        m_thresholdUnit->setText(tr("Thresholds use bytes (B)."));
    } else {
        m_thresholdUnit->setText(item ? tr("Threshold unit · %1").arg(unit) : QString{});
    }
    m_thresholdUnit->setVisible(item != nullptr);
    m_thresholdEnabled->setChecked(threshold.enabled);
    auto locale = m_thresholdLocale;
    locale.setNumberOptions(locale.numberOptions() | QLocale::OmitGroupSeparator);
    for (std::size_t i = 0; i < m_thresholdFields.size(); ++i) {
        m_thresholdFields[i]->setValidator(unit == u"%" ? m_integerPercent : nullptr);
        const auto& text = threshold.bounds[i];
        bool ok = false;
        const double value = unit == u"%" ? m_thresholdLocale.toDouble(text, &ok) : 0;
        m_thresholdFields[i]->setText(ok ? locale.toString(value, 'f', 0) : text);
    }
    updateThresholdButtons();
}

void SettingsDialog::updateThresholdButtons()
{
    const auto id = selectedThreshold();
    m_thresholdRemove->setEnabled(id && m_thresholdDrafts.contains(*id));
    m_thresholdRevert->setEnabled(id && m_thresholdDrafts.value(*id) != m_appliedThresholds.value(*id));
}

void SettingsDialog::editThreshold(std::optional<std::size_t> field)
{
    const auto id = selectedThreshold();
    if (!id || m_loadingThresholdEditor) {
        return;
    }
    auto& threshold = m_thresholdDrafts[*id];
    if (threshold.unit.isEmpty()) {
        threshold.unit = m_thresholdList->currentItem()->data(ThresholdUnit).toString();
    }
    threshold.enabled = m_thresholdEnabled->isChecked();
    if (field) {
        threshold.bounds[*field] = m_thresholdFields[*field]->text();
    }
    if (!threshold.enabled && !m_appliedThresholds.contains(*id)
        && std::ranges::all_of(threshold.bounds, [](const auto& text) { return text.trimmed().isEmpty(); })) {
        m_thresholdDrafts.remove(*id);
        if (m_thresholdConfiguredOnly->isChecked()) {
            clearThresholdError();
            refreshThresholdList();
            return;
        }
    }
    clearThresholdError();
    updateThresholdButtons();
}

void SettingsDialog::revertThreshold()
{
    const auto id = selectedThreshold();
    if (!id) {
        return;
    }
    const auto applied = m_appliedThresholds.constFind(*id);
    if (applied == m_appliedThresholds.cend()) {
        m_thresholdDrafts.remove(*id);
    } else {
        m_thresholdDrafts.insert(*id, *applied);
    }
    clearThresholdError();
    refreshThresholdList();
}

void SettingsDialog::removeThreshold()
{
    if (const auto id = selectedThreshold()) {
        m_thresholdDrafts.remove(*id);
        clearThresholdError();
        refreshThresholdList();
    }
}

void SettingsDialog::loadThresholdDrafts(const UserSensorThresholds& rules)
{
    auto locale = m_thresholdLocale;
    locale.setNumberOptions(locale.numberOptions() | QLocale::OmitGroupSeparator);
    m_thresholdDrafts.clear();
    for (auto it = rules.cbegin(); it != rules.cend(); ++it) {
        ThresholdDraft threshold{it->unit, it->enabled, {}};
        for (std::size_t i = 0; i < thresholdBounds.size(); ++i) {
            if (const auto& bound = (*it).*thresholdBounds[i]) {
                threshold.bounds[i] = locale.toString(*bound, 'g', QLocale::FloatingPointShortest);
            }
        }
        m_thresholdDrafts.insert(it.key(), std::move(threshold));
    }
    clearThresholdError();
    refreshThresholdList();
}

std::optional<UserSensorThresholds> SettingsDialog::validatedThresholdDraft()
{
    UserSensorThresholds rules;
    for (auto it = m_thresholdDrafts.cbegin(); it != m_thresholdDrafts.cend(); ++it) {
        UserSensorThreshold rule{it->unit, it->enabled};
        const bool validRule = validUserSensorId(it.key()) && rule.isValid();
        QLineEdit* invalidField = nullptr;
        for (std::size_t i = 0; validRule && i < thresholdBounds.size(); ++i) {
            const auto text = it->bounds[i].trimmed();
            if (!text.isEmpty()) {
                bool ok = false;
                rule.*thresholdBounds[i] = m_thresholdLocale.toDouble(text, &ok);
                if (!ok || !rule.isValid()) {
                    invalidField = m_thresholdFields[i];
                    break;
                }
            }
        }
        if (!validRule || invalidField) {
            focusThresholdSensor(it.key());
            if (invalidField && m_thresholdList->currentItem()) {
                invalidField->setFocus();
            }
            const auto* item = m_thresholdList->currentItem();
            m_thresholdError = {"lhm::SettingsDialog", QT_TR_NOOP(
                "Invalid limits for %1. Use finite numbers, with lower limits below upper limits and critical limits outside warning limits."),
                item ? item->text() : it.key().channel};
            refreshApplyError();
            return std::nullopt;
        }
        rules.insert(it.key(), std::move(rule));
    }
    return rules;
}

void SettingsDialog::clearThresholdError()
{
    if (!m_thresholdError.isEmpty()) {
        m_thresholdError = {};
        refreshApplyError();
    }
}

void SettingsDialog::markThresholdsApplied()
{
    if (m_appliedThresholds != m_thresholdDrafts) {
        m_appliedThresholds = m_thresholdDrafts;
        refreshThresholdList();
    }
}

QWidget* SettingsDialog::setupScaleEditor(QWidget* parent)
{
    auto* panel = new QWidget(parent);
    auto* layout = new QVBoxLayout(panel);
    layout->setContentsMargins(0, 5, 0, 0);
    layout->setSpacing(5);
    m_scaleHeading = new QLabel(panel);
    m_scaleHeading->setObjectName(QStringLiteral("sensorScaleHeading"));
    layout->addWidget(m_scaleHeading);
    m_scaleSearch = new QLineEdit(panel);
    m_scaleSearch->setObjectName(QStringLiteral("sensorScaleSearch"));
    m_scaleSearch->setClearButtonEnabled(true);
    layout->addWidget(m_scaleSearch);

    auto* row = new QHBoxLayout;
    row->setSpacing(8);
    layout->addLayout(row);
    m_scaleList = new QListWidget(panel);
    m_scaleList->setObjectName(QStringLiteral("sensorScaleList"));
    m_scaleList->setUniformItemSizes(true);
    m_scaleList->setMinimumSize(150, 200);
    m_scaleList->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    row->addWidget(m_scaleList, 1);

    m_scaleEditor = new QWidget(panel);
    auto* editorLayout = new QVBoxLayout(m_scaleEditor);
    editorLayout->setContentsMargins(0, 0, 0, 0);
    m_scaleSensorLabel = explanation({}, m_scaleEditor);
    m_scaleSensorLabel->setTextFormat(Qt::PlainText);
    editorLayout->addWidget(m_scaleSensorLabel);
    m_scaleAutomaticTitle = new QLabel(m_scaleEditor);
    editorLayout->addWidget(m_scaleAutomaticTitle);
    m_scaleAutomatic = explanation({}, m_scaleEditor);
    m_scaleAutomatic->setObjectName(QStringLiteral("sensorScaleAutomatic"));
    m_scaleAutomatic->setTextFormat(Qt::PlainText);
    editorLayout->addWidget(m_scaleAutomatic);
    m_scaleForm = new QFormLayout;
    m_scaleForm->setVerticalSpacing(5);
    m_scaleForm->setRowWrapPolicy(QFormLayout::WrapLongRows);
    m_scaleForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    editorLayout->addLayout(m_scaleForm);
    m_scaleMode = new SettingsComboBox(m_scaleEditor);
    m_scaleMode->setObjectName(QStringLiteral("sensorScaleMode"));
    m_scaleMode->addItems({QString{}, QString{}});
    addField(*m_scaleForm, m_scaleMode);
    constexpr std::array boundsNames{"sensorScaleMinimum", "sensorScaleMaximum"};
    for (std::size_t i = 0; i < m_scaleBounds.size(); ++i) {
        auto* field = m_scaleBounds[i] = new QLineEdit(m_scaleEditor);
        field->setObjectName(QString::fromLatin1(boundsNames[i]));
        addField(*m_scaleForm, field);
        connect(field, &QLineEdit::textChanged, this, [this, i](const QString& value) { editScaleBound(i, value); });
        connect(field, &QLineEdit::editingFinished, this, [this, field, i] {
            const auto id = selectedScale();
            const auto draft = id ? m_scaleDrafts.constFind(*id) : m_scaleDrafts.cend();
            if (field->isEnabled() && draft != m_scaleDrafts.cend() && draft->range.unit == u"MHz"
                && !draft->invalidInput[i]) {
                const QSignalBlocker block(field);
                const auto bound = i == 0 ? draft->range.minimum : draft->range.maximum;
                field->setText(scaleBoundText(bound, draft->range.unit));
            }
        });
    }
    m_scaleError = explanation({}, m_scaleEditor);
    m_scaleError->setObjectName(QStringLiteral("sensorScaleError"));
    m_scaleForm->addRow(m_scaleError);
    editorLayout->addStretch();
    row->addWidget(m_scaleEditor, 1);

    connect(m_scaleSearch, &QLineEdit::textChanged, this, [this] { refreshScaleList(); });
    connect(m_scaleList, &QListWidget::currentItemChanged, this, &SettingsDialog::loadScaleEditor);
    connect(m_scaleMode, &QComboBox::currentIndexChanged, this, &SettingsDialog::changeScaleMode);
    connect(m_memoryVolumeUnit, &QComboBox::currentIndexChanged, this, &SettingsDialog::loadScaleEditor);
    return panel;
}

void SettingsDialog::setScaleSettings(SensorTreeModel& model, const QHash<SensorId, SensorScaleCandidate>& scales)
{
    m_scaleModel = &model;
    m_validatedScales = scales;
    m_scaleDrafts.clear();
    for (auto it = scales.cbegin(); it != scales.cend(); ++it) {
        m_scaleDrafts.insert(it.key(), ScaleDraft{it.value(), {}});
    }
    connect(&model, &QAbstractItemModel::dataChanged, this, [this](const QModelIndex& first, const QModelIndex& last) {
        if (m_scaleRow.isValid() && first.parent() == m_scaleRow.parent()
            && first.row() <= m_scaleRow.row() && m_scaleRow.row() <= last.row()) {
            refreshAutomaticScale();
        }
    });
    refreshScaleList();
}

void SettingsDialog::setScaleCatalog(QList<ScaleSensor> sensors)
{
    if (m_scaleCatalog != sensors) {
        m_scaleCatalog = std::move(sensors);
        refreshScaleList();
    }
}

const QHash<SensorId, SensorScaleCandidate>& SettingsDialog::manualScalesDraft() const
{
    return m_validatedScales;
}

std::optional<SensorId> SettingsDialog::selectedScale() const
{
    const auto* item = m_scaleList->currentItem();
    return item ? std::optional{item->data(ScaleId).value<SensorId>()} : std::nullopt;
}

void SettingsDialog::focusScaleSensor(const SensorId& id)
{
    m_tabs->setCurrentWidget(m_appearancePage);
    const QSignalBlocker block(m_scaleSearch);
    m_scaleSearch->clear();
    refreshScaleList(id);
    if (m_scaleList->currentItem()) {
        m_scaleList->setFocus();
    } else {
        m_scaleSearch->setFocus();
    }
    m_appearancePage->ensureWidgetVisible(m_scaleList->parentWidget(), 8, 8);
}

void SettingsDialog::refreshScaleList(std::optional<SensorId> selection)
{
    const QSignalBlocker block(m_scaleList);
    const bool selectRequested = selection.has_value();
    if (!selection) {
        selection = selectedScale();
    }
    m_scaleList->clear();
    const auto terms = m_scaleSearch->text().split(u' ', Qt::SkipEmptyParts);
    QListWidgetItem* selected = nullptr;
    QSet<SensorId> known;
    const auto add = [&](const ThresholdSensor& sensor, const QPersistentModelIndex& row) {
        if (known.contains(sensor.id)) {
            return;
        }
        known.insert(sensor.id);
        const auto label = tr("%1 · %2").arg(sensor.name, sensor.component);
        if (!matchesSensorSearch(sensor, label, terms)) {
            return;
        }
        auto* item = new QListWidgetItem(row.isValid() ? label : tr("%1 (not detected)").arg(label), m_scaleList);
        item->setData(ScaleId, QVariant::fromValue(sensor.id));
        item->setData(ScaleUnit, sensor.unit);
        item->setData(ScaleRow, QVariant::fromValue(row));
        item->setToolTip(QStringLiteral("%1\n%2 · %3 · %4 · %5")
                             .arg(item->text(), sensor.id.source, sensor.id.component, sensor.id.channel, sensor.id.quantity));
        if (selection == sensor.id) {
            selected = item;
        }
    };
    for (const auto& sensor : m_scaleCatalog) {
        if (sensor.row.isValid()) {
            add(sensor.details, sensor.row);
        }
    }
    for (auto it = m_scaleDrafts.cbegin(); it != m_scaleDrafts.cend(); ++it) {
        const auto& id = it.key();
        add({id, id.component, id.channel, it->range.unit}, {});
    }
    for (auto it = m_validatedScales.cbegin(); it != m_validatedScales.cend(); ++it) {
        const auto& id = it.key();
        add({id, id.component, id.channel, it->unit}, {});
    }
    m_scaleList->sortItems();
    m_scaleList->setCurrentItem(selected || selectRequested ? selected : m_scaleList->item(0));
    loadScaleEditor();
    if (selected) {
        m_scaleList->scrollToItem(selected, QAbstractItemView::PositionAtCenter);
    }
}

QString SettingsDialog::scaleBoundText(long double bound, const QString& unit) const
{
    auto inputLocale = locale();
    inputLocale.setNumberOptions(inputLocale.numberOptions() | QLocale::OmitGroupSeparator);
    const auto memoryUnit = static_cast<MemoryVolumeUnit>(m_memoryVolumeUnit->currentData().toInt());
    return std::isfinite(bound) ? formatScaleBound(bound, unit, memoryUnit, inputLocale, QLocale::FloatingPointShortest)
                                : QString{};
}

void SettingsDialog::loadScaleEditor()
{
    const QScopedValueRollback loading(m_loadingScaleEditor, true);
    const auto* item = m_scaleList->currentItem();
    m_scaleRow = item ? item->data(ScaleRow).value<QPersistentModelIndex>() : QPersistentModelIndex{};
    m_scaleEditor->setEnabled(item != nullptr);
    m_scaleSensorLabel->setText(item ? item->text() : QString{});
    m_scaleSensorLabel->setVisible(item != nullptr);
    m_scaleError->hide();

    const auto unit = item ? item->data(ScaleUnit).toString() : QString{};
    const auto memoryUnit = static_cast<MemoryVolumeUnit>(m_memoryVolumeUnit->currentData().toInt());
    const auto displayedUnit = scaleDisplayUnit(unit, memoryUnit);
    const std::array labels{tr("Lower bound"), tr("Upper bound")};
    const auto id = selectedScale();
    const auto draft = id ? m_scaleDrafts.constFind(*id) : m_scaleDrafts.cend();
    const bool manual = draft != m_scaleDrafts.cend() && draft->range.unit == unit;
    m_scaleMode->setCurrentIndex(manual ? 1 : 0);
    for (std::size_t i = 0; i < m_scaleBounds.size(); ++i) {
        auto* field = m_scaleBounds[i];
        const auto label = displayedUnit.isEmpty() ? labels[i] : tr("%1 (%2)").arg(labels[i], displayedUnit);
        qobject_cast<QLabel*>(m_scaleForm->labelForField(field))->setText(label);
        field->setEnabled(manual);
        if (manual) {
            const auto bound = i == 0 ? draft->range.minimum : draft->range.maximum;
            field->setText(draft->invalidInput[i].value_or(scaleBoundText(bound, unit)));
        }
    }
    refreshAutomaticScale();
}

void SettingsDialog::refreshAutomaticScale()
{
    const auto automatic = m_scaleModel && m_scaleRow.isValid() ? m_scaleModel->sensorScale(m_scaleRow, false) : std::nullopt;
    const auto memoryUnit = static_cast<MemoryVolumeUnit>(m_memoryVolumeUnit->currentData().toInt());
    const auto description = describeSensorScale(automatic, memoryUnit, locale());
    if (m_scaleAutomatic->text() != description) {
        m_scaleAutomatic->setText(description);
    }
    if (m_scaleMode->currentIndex() == 0) {
        const QScopedValueRollback loading(m_loadingScaleEditor, true);
        const auto lower = automatic ? scaleBoundText(automatic->minimum, automatic->unit) : QString{};
        const auto upper = automatic ? scaleBoundText(automatic->maximum, automatic->unit) : QString{};
        if (m_scaleBounds[0]->text() != lower) {
            m_scaleBounds[0]->setText(lower);
        }
        if (m_scaleBounds[1]->text() != upper) {
            m_scaleBounds[1]->setText(upper);
        }
    }
}

void SettingsDialog::changeScaleMode(int index)
{
    const auto id = selectedScale();
    if (m_loadingScaleEditor || !id) {
        return;
    }
    if (index == 0) {
        m_scaleDrafts.remove(*id);
    } else {
        const auto automatic = m_scaleModel && m_scaleRow.isValid() ? m_scaleModel->sensorScale(m_scaleRow, false) : std::nullopt;
        const auto unset = std::numeric_limits<double>::quiet_NaN();
        const auto unit = m_scaleList->currentItem()->data(ScaleUnit).toString();
        m_scaleDrafts.insert(*id, ScaleDraft{{automatic ? automatic->minimum : unset,
                                               automatic ? automatic->maximum : unset, unit}, {}});
    }
    loadScaleEditor();
}

void SettingsDialog::editScaleBound(std::size_t bound, const QString& text)
{
    const auto id = selectedScale();
    if (m_loadingScaleEditor || m_scaleMode->currentIndex() != 1 || !id) {
        return;
    }
    auto it = m_scaleDrafts.find(*id);
    if (it == m_scaleDrafts.end()) {
        return;
    }
    const auto memoryUnit = static_cast<MemoryVolumeUnit>(m_memoryVolumeUnit->currentData().toInt());
    bool ok = false;
    const auto input = locale().toDouble(text.trimmed(), &ok);
    const auto native = static_cast<double>(input * scaleDisplayDivisor(it->range.unit, memoryUnit));
    if (ok && std::isfinite(native)) {
        auto& value = bound == 0 ? it->range.minimum : it->range.maximum;
        value = native;
        it->invalidInput[bound].reset();
    } else {
        it->invalidInput[bound] = text;
    }
    m_scaleError->hide();
}

bool SettingsDialog::validateScaleDrafts()
{
    QHash<SensorId, SensorScaleCandidate> scales;
    for (auto it = m_scaleDrafts.cbegin(); it != m_scaleDrafts.cend(); ++it) {
        if (it->invalidInput[0] || it->invalidInput[1] || !validManualSensorScale(it->range)) {
            focusScaleSensor(it.key());
            m_scaleError->show();
            m_scaleEditor->layout()->activate();
            m_appearancePage->ensureWidgetVisible(m_scaleEditor, 8, 8);
            m_scaleBounds[it->invalidInput[1] && !it->invalidInput[0] ? 1 : 0]->setFocus();
            return false;
        }
        scales.insert(it.key(), it->range);
    }
    m_validatedScales = std::move(scales);
    return true;
}

void SettingsDialog::setGroupCatalog(QList<AppearanceGroup> groups)
{
    if (m_groupCatalog != groups) {
        m_groupCatalog = std::move(groups);
        refreshGroupList();
    }
}

void SettingsDialog::refreshGroupList()
{
    const QSignalBlocker blocked(m_groupTree);
    const auto* current = m_groupTree->currentItem();
    const auto selectedId = current ? current->data(0, Qt::UserRole).toString() : QString{};
    const int scroll = m_groupTree->verticalScrollBar()->value();
    QSet<QString> expanded;
    for (QTreeWidgetItemIterator it(m_groupTree); *it; ++it) {
        if ((*it)->isExpanded()) {
            expanded.insert((*it)->data(0, Qt::UserRole).toString());
        }
    }
    m_groupTree->clear();

    QHash<QString, qsizetype> ranks;
    for (qsizetype i = 0; i < m_groupAppearance.order.size(); ++i) {
        ranks.insert(m_groupAppearance.order[i], i);
    }
    QHash<QString, QList<const AppearanceGroup*>> siblings;
    for (const auto& group : m_groupCatalog) {
        siblings[group.parent].append(&group);
    }
    const QSet<QString> hidden(m_groupAppearance.hiddenGroups.cbegin(), m_groupAppearance.hiddenGroups.cend());
    QTreeWidgetItem* selected = nullptr;
    const auto add = [&](auto&& self, QTreeWidgetItem& parent, const QString& parentId) -> void {
        auto children = siblings.value(parentId);
        std::stable_sort(children.begin(), children.end(), [&](const auto* first, const auto* second) {
            return ranks.value(first->id, m_groupAppearance.order.size())
                < ranks.value(second->id, m_groupAppearance.order.size());
        });
        for (const auto* child : children) {
            auto* row = new QTreeWidgetItem(&parent, {child->name});
            row->setData(0, Qt::UserRole, child->id);
            row->setCheckState(0, hidden.contains(child->id) ? Qt::Unchecked : Qt::Checked);
            self(self, *row, child->id);
            row->setExpanded(expanded.contains(child->id));
            if (child->id == selectedId) {
                selected = row;
            }
        }
    };
    add(add, *m_groupTree->invisibleRootItem(), {});
    if (selected) {
        m_groupTree->setCurrentItem(selected);
    }
    m_groupTree->verticalScrollBar()->setValue(scroll);
    refreshMoveButtons();
}

void SettingsDialog::refreshMoveButtons()
{
    auto* item = m_groupTree->currentItem();
    const auto* parent = item && item->parent() ? item->parent() : m_groupTree->invisibleRootItem();
    const int row = item ? parent->indexOfChild(item) : -1;
    m_moveGroupUp->setEnabled(row > 0);
    m_moveGroupDown->setEnabled(row >= 0 && row + 1 < parent->childCount());
}

void SettingsDialog::moveGroup(int offset)
{
    auto* item = m_groupTree->currentItem();
    if (!item) {
        return;
    }
    const auto* parent = item->parent() ? item->parent() : m_groupTree->invisibleRootItem();
    const int row = parent->indexOfChild(item);
    if (row < 0 || row + offset < 0 || row + offset >= parent->childCount()) {
        return;
    }
    const auto keyAt = [&](int index) { return parent->child(index)->data(0, Qt::UserRole).toString(); };
    auto& order = m_groupAppearance.order;
    for (int i = 0; i < parent->childCount(); ++i) {
        const auto key = keyAt(i);
        if (!order.contains(key)) {
            order.append(key);
        }
    }
    order.swapItemsAt(order.indexOf(keyAt(row)), order.indexOf(keyAt(row + offset)));
    refreshGroupList();
}

ApplicationSettings SettingsDialog::draft() const
{
    InterfaceSettings::HiddenTableColumns hiddenColumns{};
    for (std::size_t i = 0; i < m_tableColumns.size(); ++i) {
        hiddenColumns[i] = !m_tableColumns[i]->isChecked();
    }
    ApplicationSettings settings{
        {m_autostart->isChecked(), m_startMinimized->isChecked(), m_restoreWindowPosition->isChecked(),
         m_showSplashScreen->isChecked()},
        {std::chrono::milliseconds{m_mainInterval->currentData().toInt()},
         m_slowInterval},
        {m_panelCount->currentData().toInt(), static_cast<TableDensity>(m_density->currentData().toInt()),
         m_fontPointSize->currentData().toInt(), m_alternatingRows->isChecked(),
         m_rowHover->isChecked(), m_sensorIcons->isChecked(), m_groupAppearance,
         static_cast<MemoryVolumeUnit>(m_memoryVolumeUnit->currentData().toInt()),
         static_cast<InterfaceTheme>(m_theme->currentData().toInt()),
         static_cast<SensorIconSet>(m_sensorIconSet->currentData().toInt()), hiddenColumns},
        static_cast<UiLanguage>(m_language->currentData().toInt())
    };
    settings.experimentalSensorsEnabled = m_experimentalSensors->isChecked();
    settings.diagnostics = diagnosticDraft();
    return settings;
}

void SettingsDialog::setFavoriteCatalog(FavoriteSensors sensors)
{
    m_favoritesPage->setCatalog(std::move(sensors));
}

void SettingsDialog::focusMonitoring()
{
    m_tabs->setCurrentWidget(m_favoritesPage);
}

const FavoriteSensors& SettingsDialog::favoritesDraft() const
{
    return m_favoritesPage->draft();
}

void SettingsDialog::setFactoryDefaultMonitoring(FavoriteSensors favorites, FavoriteLayoutSettings layout, bool deferred)
{
    m_favoritesPage->setDraft(std::move(favorites));
    m_factoryLayout = std::move(layout);
    m_factoryMonitoringDeferred = deferred;
}

bool SettingsDialog::favoriteColorsDraft() const
{
    return m_favoriteColors->isChecked();
}

bool SettingsDialog::applyDraft()
{
    auto rules = validatedThresholdDraft();
    if (!rules || !validateScaleDrafts()) {
        return false;
    }
    auto settings = draft();
    settings.userThresholds = std::move(*rules);
    if (!settings.isValid()) {
        return false;
    }
    showApplyError({}, settings.startup.autostart);
    emit settingsApplied(settings);
    const bool success = m_applyError->text().isEmpty();
    if (success) {
        markThresholdsApplied();
        m_factoryReset = m_factoryMonitoringDeferred && !m_factoryMonitoringEdited;
    }
    return success;
}

void SettingsDialog::showApplyError(const QList<LocalizedText>& errors, bool autostartEnabled, bool thresholdsApplied)
{
    m_autostart->setChecked(autostartEnabled);
    m_errors = errors;
    m_thresholdError = {};
    refreshApplyError();
    if (thresholdsApplied) {
        markThresholdsApplied();
    }
}

void SettingsDialog::refreshApplyError()
{
    QStringList lines;
    for (const auto& error : m_errors) {
        if (!error.isEmpty()) {
            lines.append(error.translated());
        }
    }
    if (!m_thresholdError.isEmpty()) {
        lines.append(m_thresholdError.translated());
    }
    m_applyError->setText(lines.join(QLatin1Char('\n')));
    m_applyError->setVisible(!lines.isEmpty());
}

void SettingsDialog::accept()
{
    if (applyDraft()) {
        QDialog::accept();
    }
}
}
