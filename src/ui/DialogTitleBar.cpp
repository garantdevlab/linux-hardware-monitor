#include "ui/DialogTitleBar.h"
#include "ui/LoadPalette.h"
#include "ui/UiTheme.h"
#include "ui/TextDirection.h"

#include <QCoreApplication>
#include <QDialog>
#include <QHBoxLayout>
#include <QMouseEvent>
#include <QPainter>
#include <QStyle>
#include <QToolButton>
#include <QWindow>

namespace lhm {
namespace {
constexpr int titleBarHeight = 40;
constexpr int resizeMargin = 4;
constexpr int buttonSize = 24;

enum class Control { Minimize, Maximize, Close };

class DialogDimmer final : public QWidget {
public:
    DialogDimmer(QWidget& owner, QDialog& dialog, bool settings) : QWidget(&owner),
        m_dialog(&dialog), m_opacity(settings ? 125 : 158)
    {
        setObjectName(settings ? QStringLiteral("settingsDimmer") : QStringLiteral("settingsChildDimmer"));
        setAttribute(Qt::WA_TransparentForMouseEvents);
        setFocusPolicy(Qt::NoFocus);
        setGeometry(owner.rect());
        hide();
        owner.installEventFilter(this);
        dialog.installEventFilter(this);
        connect(&dialog, &QObject::destroyed, this, [this] {
            hide();
            deleteLater();
        });
    }

protected:
    bool eventFilter(QObject* object, QEvent* event) override
    {
        if (object == parentWidget() && event->type() == QEvent::Resize)
            setGeometry(parentWidget()->rect());
        if (object == m_dialog) {
            if (event->type() == QEvent::Show) {
                raise();
                show();
            } else if (event->type() == QEvent::Hide) {
                hide();
            }
        }
        return QWidget::eventFilter(object, event);
    }

    void paintEvent(QPaintEvent*) override
    {
        QPainter painter(this);
        painter.fillRect(rect(), QColor(0, 0, 0, m_opacity));
    }

private:
    const QDialog* m_dialog;
    const int m_opacity;
};

QColor titleInk(const QPalette& palette)
{
    const auto background = relativeLuminance(palette.color(QPalette::Window));
    const auto ink = palette.color(QPalette::WindowText);
    const auto foreground = relativeLuminance(ink);
    if ((qMax(background, foreground) + 0.05) / (qMin(background, foreground) + 0.05) >= 4.5)
        return ink;
    return background > 0.18 ? QColor(Qt::black) : QColor(Qt::white);
}

class TitleButton final : public QToolButton {
public:
    TitleButton(Control control, QDialog& dialog, QWidget* parent)
        : QToolButton(parent), m_control(control), m_dialog(dialog)
    {
        setFixedSize(buttonSize, buttonSize);
        setFocusPolicy(Qt::NoFocus);
        setAutoRaise(true);
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter painter(this);
        const auto colors = m_dialog.palette();
        const auto background = colors.color(QPalette::Window);
        const auto ink = titleInk(colors);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(Qt::NoPen);
        painter.setBrush(interpolateColor(background, ink, underMouse() || isDown() ? 0.23F : 0.12F));
        painter.drawEllipse(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5));
        painter.translate(QRectF(rect()).center());
        auto pen = QPen(isEnabled() ? ink : interpolateColor(background, ink, 0.45F),
            1.5, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
        painter.setPen(pen);
        painter.setBrush(Qt::NoBrush);
        switch (m_control) {
        case Control::Close:
            painter.drawLine(QPointF(-3, -3), QPointF(3, 3));
            painter.drawLine(QPointF(-3, 3), QPointF(3, -3));
            break;
        case Control::Minimize:
            painter.drawLine(QPointF(-3, 2), QPointF(3, 2));
            break;
        case Control::Maximize:
            if (m_dialog.isMaximized()) {
                painter.drawPolyline(QPolygonF{{-1, -2}, {-1, -4}, {4, -4}, {4, 1}, {2, 1}});
                painter.drawRect(QRectF(-4, -1, 6, 5));
            } else {
                painter.drawRect(QRectF(-3, -3, 6, 6));
            }
            break;
        }
    }

private:
    const Control m_control;
    const QDialog& m_dialog;
};

class DialogTitleBar final : public QWidget {
public:
    DialogTitleBar(QDialog& dialog, bool windowControls, QAbstractButton* closeGate, bool plainButtons)
        : QWidget(&dialog), m_dialog(dialog), m_windowControls(windowControls), m_closeGate(closeGate),
          m_plainButtons(plainButtons)
    {
        setObjectName(QStringLiteral("dialogTitleBar"));
        auto* layout = new QHBoxLayout(this);
        layout->setContentsMargins(12, 0, 12, 0);
        layout->setSpacing(12);
        layout->addStretch();
        const auto add = [&](Control control, const char* name, const QString& caption) {
            auto* button = new TitleButton(control, dialog, this);
            button->setObjectName(QString::fromLatin1(name));
            button->setAccessibleName(caption);
            button->setToolTip(caption);
            layout->addWidget(button);
            return button;
        };
        if (windowControls) {
            auto* minimize = add(Control::Minimize, "dialogMinimize",
                QCoreApplication::translate("QMdiSubWindow", "Minimize"));
            m_firstControl = minimize;
            connect(minimize, &QToolButton::clicked, &dialog, &QDialog::showMinimized);
            m_maximize = add(Control::Maximize, "dialogMaximize",
                QCoreApplication::translate("QMdiSubWindow", "Maximize"));
            connect(m_maximize, &QToolButton::clicked, this, &DialogTitleBar::toggleMaximized);
        }
        m_close = add(Control::Close, "dialogClose",
            QCoreApplication::translate("lhm::DiagnosticReportDialog", "Close"));
        if (!m_firstControl)
            m_firstControl = m_close;
        connect(m_close, &QToolButton::clicked, &dialog, &QDialog::reject);
        if (m_closeGate) {
            m_close->setEnabled(m_closeGate->isEnabled());
            m_closeGate->installEventFilter(this);
        }
        connect(&dialog, &QDialog::windowTitleChanged, this, [this] { update(); });
        dialog.installEventFilter(this);
        reposition();
    }

protected:
    bool eventFilter(QObject* object, QEvent* event) override
    {
        if (object == &m_dialog) {
            if (event->type() == QEvent::Paint) {
                paintSurface();
                return true;
            }
            if (event->type() == QEvent::LanguageChange) {
                for (const auto& item : {std::pair{"dialogMinimize", "Minimize"}, std::pair{"dialogMaximize", "Maximize"}}) {
                    if (auto* button = findChild<QToolButton*>(QLatin1StringView(item.first))) {
                        const auto text = QCoreApplication::translate("QMdiSubWindow", item.second);
                        button->setToolTip(text);
                        button->setAccessibleName(text);
                    }
                }
                const auto closeText = QCoreApplication::translate("lhm::DiagnosticReportDialog", "Close");
                m_close->setToolTip(closeText);
                m_close->setAccessibleName(closeText);
                update();
            }
            if (m_plainButtons && (event->type() == QEvent::Show || event->type() == QEvent::LayoutRequest
                                   || event->type() == QEvent::LanguageChange))
                simplifyButtons();
            if (event->type() == QEvent::Show) {
                reposition();
                raise();
            } else if (event->type() == QEvent::Resize)
                reposition();
            else if (event->type() == QEvent::WindowStateChange && m_maximize)
                m_maximize->update();
            else if (event->type() == QEvent::PaletteChange) {
                update();
                for (auto* button : findChildren<QToolButton*>())
                    button->update();
            } else if (event->type() == QEvent::MouseButtonPress && resizeWindow(static_cast<QMouseEvent*>(event)))
                return true;
        } else if (object == m_closeGate && event->type() == QEvent::EnabledChange) {
            m_close->setEnabled(m_closeGate->isEnabled());
        }
        return QWidget::eventFilter(object, event);
    }

    void paintEvent(QPaintEvent*) override
    {
        QPainter painter(this);
        auto font = m_dialog.font();
        font.setBold(true);
        painter.setFont(font);
        const auto colors = m_dialog.palette();
        const auto ink = titleInk(colors);
        painter.setPen(ink);
        const auto side = qMax(12, isRightToLeft() ? m_firstControl->geometry().right() + 7
                                                 : width() - m_firstControl->x() + 6);
        const auto left = painter.fontMetrics().horizontalAdvance(m_dialog.windowTitle()) <= width() - 2 * side
            ? side : 12;
        const auto area = QStyle::visualRect(layoutDirection(), rect(),
            QRect(left, 0, qMax(0, width() - side - left), titleBarHeight));
        painter.drawText(area, Qt::AlignCenter | Qt::TextSingleLine,
            directionSafeText(painter.fontMetrics().elidedText(m_dialog.windowTitle(), Qt::ElideRight, area.width()), layoutDirection()));
        painter.setPen(interpolateColor(colors.color(QPalette::Window), ink, 0.18F));
        painter.drawLine(0, height() - 1, width() - 1, height() - 1);
    }

    void mousePressEvent(QMouseEvent* event) override
    {
        if (!resizeWindow(event) && event->button() == Qt::LeftButton && m_dialog.windowHandle())
            m_dialog.windowHandle()->startSystemMove();
    }

    void mouseDoubleClickEvent(QMouseEvent* event) override
    {
        if (m_windowControls && event->button() == Qt::LeftButton)
            toggleMaximized();
    }

private:
    void paintSurface()
    {
        const auto background = m_dialog.palette().color(QPalette::Window);
        QPainter painter(&m_dialog);
        if (m_dialog.isMaximized() || m_dialog.isFullScreen()) {
            painter.fillRect(m_dialog.rect(), background);
            return;
        }
        constexpr int radius = 12;
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(Qt::NoPen);
        painter.setBrush(background);
        painter.drawRoundedRect(QRectF(m_dialog.rect()), radius, radius);
    }

    void simplifyButtons()
    {
        for (auto* button : m_dialog.findChildren<QAbstractButton*>()) {
            if (button->window() != &m_dialog)
                continue;
            if (!button->icon().isNull())
                button->setIcon({});
            auto caption = button->text();
            for (qsizetype offset = caption.indexOf(u'&'); offset >= 0; offset = caption.indexOf(u'&', offset)) {
                if (offset + 1 < caption.size() && caption[offset + 1] == u'&')
                    offset += 2;
                else
                    caption.remove(offset, 1);
            }
            if (caption != button->text())
                button->setText(caption);
        }
    }

    void reposition()
    {
        setGeometry(0, 0, m_dialog.width(), titleBarHeight);
    }

    void toggleMaximized()
    {
        if (m_dialog.isMaximized())
            m_dialog.showNormal();
        else
            m_dialog.showMaximized();
    }

    bool resizeWindow(QMouseEvent* event)
    {
        auto* window = m_dialog.windowHandle();
        if (!window || event->button() != Qt::LeftButton || m_dialog.isMaximized())
            return false;
        const auto point = m_dialog.mapFromGlobal(event->globalPosition()).toPoint();
        Qt::Edges edges;
        if (point.x() < resizeMargin)
            edges |= Qt::LeftEdge;
        else if (point.x() >= m_dialog.width() - resizeMargin)
            edges |= Qt::RightEdge;
        if (point.y() < resizeMargin)
            edges |= Qt::TopEdge;
        else if (point.y() >= m_dialog.height() - resizeMargin)
            edges |= Qt::BottomEdge;
        return edges && window->startSystemResize(edges);
    }

    QDialog& m_dialog;
    const bool m_windowControls;
    QAbstractButton* const m_closeGate;
    const bool m_plainButtons;
    TitleButton* m_firstControl = nullptr;
    TitleButton* m_maximize = nullptr;
    TitleButton* m_close = nullptr;
};
void installTitleBar(QDialog& dialog, bool windowControls, QAbstractButton* closeGate, bool settingsModal)
{
    auto* parent = dialog.parentWidget();
    bool settingsChild = false;
    for (auto* owner = parent; owner; owner = owner->parentWidget()) {
        if (owner->objectName() == QStringLiteral("applicationSettingsDialog")) {
            settingsChild = true;
            break;
        }
    }
    dialog.setWindowFlags(Qt::Dialog | Qt::FramelessWindowHint);
    dialog.setAttribute(Qt::WA_TranslucentBackground);
    dialog.setContentsMargins(resizeMargin, titleBarHeight, resizeMargin, resizeMargin);
    new DialogTitleBar(dialog, windowControls, closeGate, settingsChild && !settingsModal);
    if (parent && (windowControls || settingsChild || settingsModal))
        new DialogDimmer(*parent->window(), dialog, windowControls || settingsModal);
}
}

void installDialogTitleBar(QDialog& dialog, bool windowControls, QAbstractButton* closeGate)
{
    installTitleBar(dialog, windowControls, closeGate, false);
}

void installSettingsModalTitleBar(QDialog& dialog)
{
    installTitleBar(dialog, false, nullptr, true);
}
}
