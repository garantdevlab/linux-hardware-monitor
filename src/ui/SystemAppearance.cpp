#include "ui/SystemAppearance.h"
#include "ui/UiTheme.h"

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusServiceWatcher>
#include <QEvent>
#include <QGuiApplication>
#include <QStyleHints>

namespace {
using namespace Qt::StringLiterals;
const auto service = u"org.freedesktop.portal.Desktop"_s;
const auto path = u"/org/freedesktop/portal/desktop"_s;
const auto settings = u"org.freedesktop.portal.Settings"_s;
const auto appearance = u"org.freedesktop.appearance"_s;
const auto schemeKey = u"color-scheme"_s;
const auto accentKey = u"accent-color"_s;

QColor portalAccent(const QVariant& value)
{
    const auto rgb = value.value<QDBusArgument>();
    if (rgb.currentSignature() != u"(ddd)") {
        return {};
    }
    double r = 0, g = 0, b = 0;
    rgb.beginStructure();
    rgb >> r >> g >> b;
    rgb.endStructure();
    return r >= 0 && r <= 1 && g >= 0 && g <= 1 && b >= 0 && b <= 1
        ? QColor(qRound(r * 255), qRound(g * 255), qRound(b * 255)) : QColor{};
}
}

namespace lhm {
SystemAppearance::SystemAppearance(QObject* parent) : QObject(parent)
{
    qGuiApp->installEventFilter(this);
    connect(QGuiApplication::styleHints(), &QStyleHints::colorSchemeChanged,
            this, &SystemAppearance::changed, Qt::QueuedConnection);
    if (!QGuiApplication::platformName().startsWith(u"wayland")) {
        return;
    }
    const auto desktop = qEnvironmentVariable("XDG_CURRENT_DESKTOP").split(u':');
    const auto decoration = qEnvironmentVariable("QT_WAYLAND_DECORATION");
    m_adwaitaFrame = !qEnvironmentVariableIntValue("QT_WAYLAND_DISABLE_WINDOWDECORATION")
        && (decoration == u"adwaita" || (decoration.isEmpty() && desktop.contains(u"GNOME"_s, Qt::CaseInsensitive)));

    auto bus = QDBusConnection::sessionBus();
    bus.connect(service, path, settings, u"SettingChanged"_s,
                this, SLOT(portalSettingChanged(QString,QString,QDBusVariant)));
    auto* owner = new QDBusServiceWatcher(service, bus, QDBusServiceWatcher::WatchForOwnerChange, this);
    connect(owner, &QDBusServiceWatcher::serviceOwnerChanged, this, [this] {
        ++m_request;
        m_scheme = Qt::ColorScheme::Unknown;
        m_accent = {};
        Q_EMIT changed();
        readPortal();
    });
    readPortal();
}

bool SystemAppearance::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == qGuiApp && event->type() == QEvent::ApplicationPaletteChange) {
        QMetaObject::invokeMethod(this, &SystemAppearance::changed, Qt::QueuedConnection);
    }
    return QObject::eventFilter(watched, event);
}

UiTheme SystemAppearance::theme() const
{
    const auto scheme = m_scheme != Qt::ColorScheme::Unknown ? m_scheme : QGuiApplication::styleHints()->colorScheme();
    return UiTheme::fromSystem(QGuiApplication::palette(), scheme, m_accent, m_adwaitaFrame);
}

void SystemAppearance::portalSettingChanged(const QString& group, const QString& key, const QDBusVariant&)
{
    if (group == appearance && (key == schemeKey || key == accentKey)) {
        readPortal();
    }
}

void SystemAppearance::readPortal()
{
    auto message = QDBusMessage::createMethodCall(service, path, settings, u"ReadAll"_s);
    message.setArguments({QStringList{appearance}});
    const auto request = ++m_request;
    auto* watcher = new QDBusPendingCallWatcher(QDBusConnection::sessionBus().asyncCall(message, 1500), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, request](QDBusPendingCallWatcher* completed) {
        const QDBusPendingReply<QMap<QString, QVariantMap>> reply = *completed;
        completed->deleteLater();
        if (request != m_request) {
            return;
        }
        const auto values = reply.isValid() ? reply.value().value(appearance) : QVariantMap{};
        const auto scheme = values.value(schemeKey);
        const auto preference = scheme.metaType() == QMetaType::fromType<uint>() ? scheme.toUInt() : 0;
        const auto nextScheme = preference == 1 ? Qt::ColorScheme::Dark
            : preference == 2 ? Qt::ColorScheme::Light : Qt::ColorScheme::Unknown;
        const auto nextAccent = portalAccent(values.value(accentKey));
        if (nextScheme != m_scheme || nextAccent != m_accent) {
            m_scheme = nextScheme;
            m_accent = nextAccent;
            Q_EMIT changed();
        }
    });
}
}
