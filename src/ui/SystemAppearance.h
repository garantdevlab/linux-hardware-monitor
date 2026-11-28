#pragma once

#include <QColor>
#include <QDBusVariant>
#include <QObject>

namespace lhm {
struct UiTheme;

class SystemAppearance final : public QObject {
    Q_OBJECT

public:
    explicit SystemAppearance(QObject* parent);
    [[nodiscard]] UiTheme theme() const;

signals:
    void changed();

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private slots:
    void portalSettingChanged(const QString& group, const QString& key, const QDBusVariant& value);

private:
    void readPortal();

    bool m_adwaitaFrame = false;
    unsigned m_request = 0;
    Qt::ColorScheme m_scheme = Qt::ColorScheme::Unknown;
    QColor m_accent;
};
}
