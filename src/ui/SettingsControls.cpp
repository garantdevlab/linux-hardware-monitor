#include "ui/SettingsControls.h"
#include "ui/StatusIcons.h"
#include "ui/UiTheme.h"

#include <QAbstractItemView>
#include <QDialogButtonBox>
#include <QLabel>
#include <QStyleFactory>
#include <QStylePainter>
#include <QWheelEvent>
#include <cmath>

namespace lhm {
namespace {
QColor controlAccent(const UiTheme& theme)
{
    auto accent = relativeLuminance(theme.selection) <= 0.18 ? theme.selection : theme.link;
    while (relativeLuminance(accent) > 0.18) {
        accent = accent.darker(115);
    }
    return accent;
}
}

SettingsComboBox::SettingsComboBox(QWidget* parent)
    : QComboBox(parent), m_popupFill(palette().color(QPalette::Base)), m_popupBorder(palette().color(QPalette::Mid)),
      m_chevron(statusSvgIcon(QStringLiteral("chevron_down.svg"), palette().color(QPalette::Text),
                             palette().color(QPalette::Disabled, QPalette::Text), QSize(16, 16)))
{
    auto* popup = view()->window();
    popup->setAttribute(Qt::WA_TranslucentBackground);
    // Reserve the painted border and account for Qt's one-pixel list overlap.
    const int inset = popupContentPadding + 2;
    // Qt counts the popup widget's margins when sizing its item list.
    popup->layout()->setContentsMargins(0, 0, 0, 0);
    popup->setContentsMargins(inset, inset, inset, inset);
    popup->installEventFilter(this);
    view()->installEventFilter(this);
}

void SettingsComboBox::setTheme(const UiTheme& theme)
{
    auto* popup = view()->window();
    popup->setPalette(theme.widgetPalette());
    m_popupFill = theme.row;
    m_popupBorder = theme.border;
    popup->setStyleSheet(QStringLiteral(
        "QListView { background: transparent; color: %1; border: none; outline: none; }"
        "QListView::item { padding: 5px 8px; border-radius: 5px; }"
        "QListView::item:hover { background: %2; }"
        "QListView::item:selected { background: %3; color: %1; }")
        .arg(theme.text.name(), theme.hoveredRow.name(), theme.selection.name()));
    m_chevron = lhm::statusSvgIcon(QStringLiteral("chevron_down.svg"), theme.text, theme.mutedText, QSize(16, 16));
    update();
}

void SettingsComboBox::wheelEvent(QWheelEvent* event)
{
    // The popup view handles its own scrolling. Let the page handle the wheel over the field.
    event->ignore();
}

bool SettingsComboBox::eventFilter(QObject* object, QEvent* event)
{
    if (event->type() == QEvent::Paint && object == view()->window()) {
        auto* popup = view()->window();
        QPainter painter(popup);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setBrush(m_popupFill);
        painter.setPen(m_popupBorder);
        painter.drawRoundedRect(QRectF(popup->rect()).adjusted(0.5, 0.5, -0.5, -0.5), 8, 8);
        return true;
    }
    if (object == view() && (event->type() == QEvent::Show || event->type() == QEvent::Hide)) {
        update();
    }
    return QComboBox::eventFilter(object, event);
}

void SettingsComboBox::paintEvent(QPaintEvent*)
{
    QStyleOptionComboBox option;
    initStyleOption(&option);
    option.subControls &= ~QStyle::SC_ComboBoxArrow;
    QStylePainter painter(this);
    painter.setLayoutDirection(option.direction);
    painter.drawComplexControl(QStyle::CC_ComboBox, option);
    painter.drawControl(QStyle::CE_ComboBoxLabel, option);

    const QRect arrow = QStyle::visualRect(layoutDirection(), rect(), QRect(width() - 24, (height() - 16) / 2, 16, 16));
    painter.translate(arrow.center() + QPointF(0.5, 0.5));
    if (view()->isVisible()) {
        painter.rotate(180);
    }
    m_chevron.paint(&painter, QRect(-8, -8, 16, 16), Qt::AlignCenter,
                    isEnabled() ? QIcon::Normal : QIcon::Disabled);
}

QIcon settingsActionIcon(const QString& name, const QIcon& fallback, const QColor& ink)
{
    const auto source = QIcon::fromTheme(name, fallback);
    QIcon tinted;
    const QSize size(16, 16);
    lhm::addStatusGlyph(tinted, size, QIcon::Normal, QIcon::Off, [&](QPainter& painter) {
        const QRect bounds(QPoint{}, size);
        source.paint(&painter, bounds);
        painter.setCompositionMode(QPainter::CompositionMode_SourceIn);
        painter.fillRect(bounds, ink);
    });
    return tinted;
}

SettingsSection::SettingsSection(QWidget* parent, bool checkable)
    : QFrame(parent), m_checkBox(checkable ? new QCheckBox(this) : nullptr),
      m_heading(m_checkBox ? static_cast<QWidget*>(m_checkBox) : new QLabel(this))
{
    setObjectName(QStringLiteral("settingsSection"));
    if (m_checkBox)
        m_checkBox->setProperty("settingsSectionHeading", true);
    else
        m_heading->setObjectName(QStringLiteral("settingsSectionHeading"));
    m_heading->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
}

void SettingsSection::setTitle(const QString& title)
{
    if (m_checkBox)
        m_checkBox->setText(title);
    else
        static_cast<QLabel*>(m_heading)->setText(title);
    setAccessibleName(title);
}

void installSettingsControlStyle(QWidget& dialog)
{
    // Keep native platform colors from overriding the controls' shared palette.
    if (auto* style = QStyleFactory::create(QStringLiteral("Fusion"))) {
        style->setParent(&dialog);
        dialog.setStyle(style);
        for (auto* widget : dialog.findChildren<QWidget*>())
            widget->setStyle(style);
    }
}

QString settingsControlStyle(const UiTheme& theme)
{
    const bool light = relativeLuminance(theme.window) > 0.5;
    const bool softLight = light && !theme.systemAccent.isValid();
    const auto& pane = softLight ? theme.window : theme.alternateRow;
    const auto& section = softLight ? theme.panel : theme.alternateRow;
    auto checkboxAccent = controlAccent(theme);
    if (light) {
        // Give the light theme a softer fill while keeping the white check legible.
        const auto lighter = QColor::fromRgbF(
            std::lerp(checkboxAccent.redF(), theme.selection.redF(), 0.3F),
            std::lerp(checkboxAccent.greenF(), theme.selection.greenF(), 0.3F),
            std::lerp(checkboxAccent.blueF(), theme.selection.blueF(), 0.3F));
        if (relativeLuminance(lighter) <= 0.183) {
            checkboxAccent = lighter;
        }
    }
    const auto focus = QColor::fromRgbF(
        std::lerp(theme.border.redF(), theme.link.redF(), 0.4F),
        std::lerp(theme.border.greenF(), theme.link.greenF(), 0.4F),
        std::lerp(theme.border.blueF(), theme.link.blueF(), 0.4F));
    return QStringLiteral(
        "QDialog#applicationSettingsDialog, QDialog#savedSensorVerificationsDialog,"
        " QDialog#diagnosticReportSummary, QFileDialog#diagnosticReportFileChooser,"
        " QMessageBox#diagnosticReportSaveError, QMessageBox#hardwareDiagnosticsDialog,"
        " QMessageBox#hardwareDiagnosticsConfirmation, QMessageBox#advancedDiagnosticsChooser,"
        " QDialog#aboutApplicationDialog, QDialog#aboutLicenseDialog,"
        " QMessageBox#raplSetupDialog, QMessageBox#raplSetupOffer { background: %1; }"
        "QFrame#aboutDivider { background: %3; }"
        "QTextBrowser#aboutLicenseText { background: %1; color: %4; border: none; }"
        "QFileDialog { background: %1; color: %4; }"
        "QFileDialog QTreeView, QFileDialog QListView { background: %12; color: %4;"
        " selection-background-color: %7; selection-color: %4; }"
        "QFileDialog QHeaderView::section { background: %9; color: %4; border: 1px solid %3; }"
        "QLabel, QCheckBox, QPushButton, QComboBox, QLineEdit, QPlainTextEdit, QListWidget, QTreeWidget { color: %4; }"
        "QWidget:disabled { color: %10; }"
        "QTabWidget::pane { top: -1px; background: %16; border: 1px solid %3; border-radius: 9px;"
        " border-top-left-radius: 0; }"
        "QTabBar#settingsTabBar { background: %1; }"
        "QTabBar::tab { color: %4; background: %5; border: 1px solid %3;"
        " border-radius: 7px; padding: 7px 13px; margin: 0 4px 3px 0; }"
        "QTabBar::tab:hover { background: %6; }"
        "QTabBar::tab:selected { margin-bottom: 0; border-bottom: 0;"
        " border-bottom-left-radius: 0; border-bottom-right-radius: 0;"
        " background: %16; font-weight: bold; }"
        "QTabBar::tab:selected:focus { border-color: %8; }"
        "QPushButton#settingsPrimaryAction, QPushButton#saveSensorVerification:enabled, QPushButton#runDiagnosticReport:enabled { color: %4; background: %7;"
        " border: 1px solid %14; font-weight: bold; }"
        "QFrame#settingsSection { background: %17; border: 1px solid %3; border-radius: 8px; }"
        "QSplitter#developerPaneSplitter::handle:horizontal { background: %3; margin: 0 2px; }"
        "QSplitter#developerPaneSplitter::handle:horizontal:hover { background: %14; }"
        "QLabel#settingsSectionHeading, QCheckBox[settingsSectionHeading=true] { background: %9; color: %4;"
        " border-top-left-radius: 7px; border-top-right-radius: 7px;"
        " min-height: 18px; padding: 3px 7px; font-weight: bold; }"
        "QCheckBox[settingsSectionHeading=true]:disabled { color: %10; }"
        "QLabel[secondaryText=true], QLabel#favoritesCount { color: %10; }"
        "QLabel#settingsApplyError, QLabel#favoritesError, QLabel#sensorScaleError, QLabel#debugSaveFolderError, QLabel#verificationError { color: %11; }"
        "QLabel#sensorScaleHeading { font-weight: bold; }"
        "QFrame#settingsFooter { border-top: 1px solid %3; }"
        "QDialogButtonBox { button-layout: %13; }"
        "QPushButton { background: %5; border: 1px solid %3;"
        " border-radius: 6px; padding: 4px 10px; }"
        "QDialogButtonBox QPushButton { min-height: 20px; min-width: 60px; }"
        "QPushButton:enabled:hover { background: %6; }"
        "QPushButton:enabled:pressed { background: %2; }"
        "QPushButton:disabled { color: %10; }"
        "QPushButton#settingsPrimaryAction:enabled:hover, QPushButton#saveSensorVerification:enabled:hover,"
        " QPushButton#runDiagnosticReport:enabled:hover { background: %7; }"
        "QComboBox, QLineEdit, QPlainTextEdit, QListWidget, QTreeWidget {"
        " background: %12; border: 1px solid %3; border-radius: 6px; }"
        "QComboBox { padding: 3px 22px 3px 6px; combobox-popup: 0; }"
        "QComboBox::drop-down { width: 22px; border: none; background: transparent; }"
        "QLineEdit, QPlainTextEdit { padding: 3px 6px; }"
        "QProgressBar#telemetryValidationProgress { background: %12; border: 1px solid %3; border-radius: 4px; }"
        "QProgressBar#telemetryValidationProgress::chunk { background: %7; border-radius: 3px; }"
        "QListWidget, QTreeWidget { selection-background-color: %7; selection-color: %4; }"
        "QListWidget::item, QTreeWidget::item { padding: 3px 2px; }"
        "QScrollBar:horizontal { background: %12; border: none; height: 10px; }"
        "QScrollBar::handle:horizontal { background: %9; border: 1px solid %3; border-radius: 4px; }"
        "QScrollBar::handle:horizontal:hover { background: %7; }"
        "QScrollBar::handle:horizontal { min-width: 20px; }"
        "QScrollBar::add-line, QScrollBar::sub-line { width: 0; height: 0; }"
        "QScrollBar::add-page, QScrollBar::sub-page { background: transparent; }"
        "QPushButton:focus, QLineEdit:focus, QPlainTextEdit:focus, QComboBox:focus,"
        " QListWidget:focus, QTreeWidget:focus { border-color: %14; }"
        "QPushButton#settingsPrimaryAction:focus, QPushButton#saveSensorVerification:focus, QPushButton#runDiagnosticReport:focus { border-color: %8; }"
        "QCheckBox { spacing: 7px; outline: none; }"
        "QCheckBox::indicator, QTreeWidget::indicator { width: 18px; height: 18px;"
        " border: 1px solid %14; border-radius: 4px; background: %12; }"
        "QCheckBox::indicator:checked, QTreeWidget::indicator:checked {"
        " background: %15; border-color: %15; image: url(:/status-icons/settings_check.svg); }"
        "QCheckBox::indicator:enabled:hover, QTreeWidget::indicator:enabled:hover,"
        " QCheckBox::indicator:focus { border-color: %8; }"
        "QCheckBox::indicator:disabled { border-color: %3; }")
        .arg(theme.window.name(), theme.alternateRow.name(), theme.border.name(), theme.text.name(),
             theme.control.name(), theme.hoveredRow.name(), theme.selection.name(), theme.mutedText.name(),
             theme.header.name(), theme.mutedText.name(), theme.favorites.critical.name(), theme.row.name(),
             QString::number(QDialogButtonBox::GnomeLayout), focus.name(), checkboxAccent.name(), pane.name(), section.name());
}
}
