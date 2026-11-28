#pragma once

#include <QObject>
#include <QPointer>
#include <QTimer>
#include <QString>
#include <chrono>
#include <functional>
#include <memory>

class QWidget;
class QScreen;
class QSplashScreen;

namespace lhm {
// Owns startup presentation only; it never constructs or restarts sensor sources.
class StartupPresentation final : public QObject {
public:
    static constexpr std::chrono::milliseconds minimumDuration{5000};
    static bool allowed(bool enabled, bool detachedData, bool minimized, bool diagnostic,
                        const QString& platform);
    explicit StartupPresentation(bool enabled, QScreen* screen = nullptr,
        std::chrono::milliseconds duration = minimumDuration,
        const QString& image = QStringLiteral(":/startup/app-preview.png"));
    ~StartupPresentation() override;
    void initialize(std::function<void()> initializeWindow);
    void present(QWidget& window, std::function<void()> afterShow = {});
    [[nodiscard]] QSplashScreen* splash() const;
protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
private:
    void showOverlay();
    void dismiss();
    std::unique_ptr<QSplashScreen> m_splash;
    QTimer m_timer;
    QPointer<QWidget> m_window;
    bool m_overlayQueued = false;
};
void initializeApplicationIcon();
}
