#pragma once

#include <QCheckBox>
#include <QComboBox>
#include <QFrame>
#include <QVBoxLayout>

namespace lhm {
struct UiTheme;

void installSettingsControlStyle(QWidget& dialog);
[[nodiscard]] QString settingsControlStyle(const UiTheme& theme);
[[nodiscard]] QIcon settingsActionIcon(const QString& name, const QIcon& fallback, const QColor& ink);

class SettingsComboBox final : public QComboBox {
public:
    explicit SettingsComboBox(QWidget* parent);
    void setTheme(const UiTheme& theme);

protected:
    void wheelEvent(QWheelEvent* event) override;
    bool eventFilter(QObject* object, QEvent* event) override;
    void paintEvent(QPaintEvent* event) override;

private:
    QColor m_popupFill;
    QColor m_popupBorder;
    QIcon m_chevron;
};

class SettingsSection final : public QFrame {
public:
    explicit SettingsSection(QWidget* parent, bool checkable = false);
    void setTitle(const QString& title);
    [[nodiscard]] QCheckBox* checkBox() const { return m_checkBox; }

    template<typename Layout>
    Layout* createBodyLayout()
    {
        auto* section = new QVBoxLayout(this);
        section->setContentsMargins(0, 0, 0, 0);
        section->setSpacing(8);
        section->addWidget(m_heading);
        auto* body = new Layout;
        body->setContentsMargins(10, 0, 10, 10);
        body->setSpacing(5);
        if (m_checkBox) {
            auto* fields = new QWidget(this);
            fields->setLayout(body);
            fields->setEnabled(m_checkBox->isChecked());
            connect(m_checkBox, &QCheckBox::toggled, fields, &QWidget::setEnabled);
            section->addWidget(fields, 1);
        } else {
            section->addLayout(body, 1);
        }
        return body;
    }

private:
    QCheckBox* m_checkBox;
    QWidget* m_heading;
};
}
