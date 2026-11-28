#include "app/StartupPresentation.h"

#include <QApplication>
#include <QColorSpace>
#include <QCursor>
#include <QEvent>
#include <QIcon>
#include <QImage>
#include <QMouseEvent>
#include <QPainter>
#include <QScreen>
#include <QSplashScreen>
#include <QWindow>

static void initializeStartupResources()
{
    Q_INIT_RESOURCE(lhm_startup);
}

namespace {
void ensureResources()
{
    static const bool initialized = [] { initializeStartupResources(); return true; }();
    Q_UNUSED(initialized);
}
class StartupScreen final : public QSplashScreen {
public:
    StartupScreen(QScreen* screen, const QPixmap& pixmap, std::function<void()> painted)
        : QSplashScreen(screen, pixmap, Qt::FramelessWindowHint), m_painted(std::move(painted)) {}
protected:
    bool event(QEvent* event) override
    {
        // QSplashScreen's Show handler pumps a nested mapping wait (up to 1s).
        // Normal QWidget show dispatch lets Wayland map both surfaces asynchronously.
        if (event->type() == QEvent::Show)
            return QWidget::event(event);
        return QSplashScreen::event(event);
    }
    void paintEvent(QPaintEvent* event) override
    {
        QSplashScreen::paintEvent(event);
        if (m_painted) {
            auto once = std::move(m_painted);
            once();
        }
    }
    void mousePressEvent(QMouseEvent* event) override { event->accept(); }
private:
    std::function<void()> m_painted;
};
}

namespace lhm {
void initializeApplicationIcon()
{
    ensureResources();
    QIcon icon;
    for (const int size : {16, 24, 32, 48, 64, 128, 256, 512})
        icon.addFile(QStringLiteral(":/app-icons/linux-hardware-monitor-%1.png").arg(size), QSize(size, size));
    QApplication::setWindowIcon(icon);
}

bool StartupPresentation::allowed(bool enabled, bool detachedData, bool minimized, bool diagnostic,
                                  const QString& platform)
{
    return enabled && !detachedData && !minimized && !diagnostic
        && (platform.startsWith(QLatin1StringView("wayland")) || platform == QLatin1StringView("xcb"));
}

StartupPresentation::StartupPresentation(bool enabled, QScreen* screen, std::chrono::milliseconds duration,
                                         const QString& image)
{
    ensureResources();
    m_timer.setSingleShot(true);
    m_timer.setTimerType(Qt::PreciseTimer);
    connect(&m_timer, &QTimer::timeout, this, [this] { dismiss(); });
    if (!enabled)
        return;
    QImage source(image);
    if (source.isNull())
        return;
    if (!screen)
        screen = QGuiApplication::screenAt(QCursor::pos());
    if (!screen)
        screen = QGuiApplication::primaryScreen();
    if (!screen)
        return;
    const qreal ratio = screen->devicePixelRatio();
    const QSize pixels(qRound(640 * ratio), qRound(480 * ratio));
    QImage canvas(pixels, QImage::Format_ARGB32_Premultiplied);
    canvas.setColorSpace(QColorSpace::SRgb);
    canvas.fill(source.pixelColor(0, 0));
    {
        QPainter painter(&canvas);
        const auto scaled = source.scaled(pixels, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        painter.drawImage(QPoint((pixels.width() - scaled.width()) / 2,
                                 (pixels.height() - scaled.height()) / 2), scaled);
    }
    auto pixmap = QPixmap::fromImage(canvas);
    pixmap.setDevicePixelRatio(ratio);
    m_splash = std::make_unique<StartupScreen>(screen, pixmap, [this, duration] {
        m_timer.start(duration);
    });
    m_splash->setObjectName(QStringLiteral("startupSplash"));
    m_splash->setAttribute(Qt::WA_QuitOnClose, false);
    m_splash->setAttribute(Qt::WA_ShowWithoutActivating);
    m_splash->setWindowFlag(Qt::WindowDoesNotAcceptFocus);
    m_splash->setWindowFlag(Qt::WindowTransparentForInput);
    const auto area = screen->availableGeometry();
    m_splash->move(area.center() - QPoint(320, 240));
}
StartupPresentation::~StartupPresentation() { dismiss(); }
QSplashScreen* StartupPresentation::splash() const { return m_splash.get(); }
void StartupPresentation::initialize(std::function<void()> initializeWindow)
{
    initializeWindow();
}
void StartupPresentation::present(QWidget& window, std::function<void()> afterShow)
{
    m_window = &window;
    if (m_splash) {
        window.installEventFilter(this);
        connect(&window, &QObject::destroyed, this, [this] { dismiss(); });
    }
    window.show();
    if (m_splash)
        window.update();
    if (afterShow)
        afterShow();
}
bool StartupPresentation::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == m_window) {
        if (event->type() == QEvent::Hide
            || (event->type() == QEvent::WindowStateChange && m_window->isMinimized())) {
            dismiss();
        } else if (event->type() == QEvent::Paint && m_splash && !m_splash->isVisible() && !m_overlayQueued) {
            m_overlayQueued = true;
            // Return from the parent's paint/flush first: xdg_toplevel.set_parent
            // requires an already mapped parent, rather than a synchronous wait.
            QTimer::singleShot(0, this, [this] { showOverlay(); });
        }
    }
    return QObject::eventFilter(watched, event);
}
void StartupPresentation::showOverlay()
{
    m_overlayQueued = false;
    if (!m_splash || !m_window || !m_window->isVisible() || m_window->isMinimized())
        return;
    auto* parent = m_window->windowHandle();
    if (!parent || !parent->isExposed())
        return;
    m_splash->winId();
    m_splash->windowHandle()->setTransientParent(parent);
    m_splash->show();
}
void StartupPresentation::dismiss()
{
    m_timer.stop();
    if (m_window)
        m_window->removeEventFilter(this);
    m_window.clear();
    if (m_splash) {
        m_splash->hide();
        m_splash.reset();
    }
}
}
