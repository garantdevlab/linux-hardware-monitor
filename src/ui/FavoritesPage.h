#pragma once

#include "core/FavoriteSensors.h"

#include <QWidget>

class QLabel;
class QLineEdit;
class QListWidget;
class QPushButton;

namespace lhm {
class FavoritesPage final : public QWidget {
    Q_OBJECT

public:
    FavoritesPage(const FavoriteSensors& current, QWidget* parent);
    void setCatalog(FavoriteSensors catalog);
    void setDraft(FavoriteSensors favorites);
    const FavoriteSensors& draft() const { return m_draft; }

signals:
    void favoritesEdited();

protected:
    void changeEvent(QEvent* event) override;

private:
    void retranslate();
    void refreshCatalog();
    void refreshSelected(int row);
    void updateActions();
    void addSelected();
    void removeSelected();
    void moveSelected(int offset);
    void setError(const QString& message);

    FavoriteSensors m_catalog;
    FavoriteSensors m_draft;
    QLabel* m_catalogLabel = nullptr;
    QLabel* m_selectedLabel = nullptr;
    QLabel* m_count = nullptr;
    QLabel* m_error = nullptr;
    QLineEdit* m_search = nullptr;
    QListWidget* m_available = nullptr;
    QListWidget* m_selected = nullptr;
    QPushButton* m_add = nullptr;
    QPushButton* m_remove = nullptr;
    QPushButton* m_up = nullptr;
    QPushButton* m_down = nullptr;
};
}
