#pragma once

#include "core/ApplicationSettings.h"

#include <QObject>
#include <QStringView>
#include <memory>

class QTranslator;

namespace lhm {
class TranslationManager final : public QObject {
    Q_OBJECT

public:
    struct LanguageOption {
        UiLanguage language;
        QStringView code;
        QStringView nativeName;
    };

    inline static constexpr std::array languages{
        LanguageOption{UiLanguage::English, u"en", u"English"},
        LanguageOption{UiLanguage::Russian, u"ru", u"Русский"},
        LanguageOption{UiLanguage::German, u"de", u"Deutsch"},
        LanguageOption{UiLanguage::French, u"fr", u"Français"},
        LanguageOption{UiLanguage::Spanish, u"es", u"Español"},
        LanguageOption{UiLanguage::SimplifiedChinese, u"zh_CN", u"简体中文"},
        LanguageOption{UiLanguage::Arabic, u"ar", u"العربية"}
    };

    explicit TranslationManager(QString directory = QStringLiteral(":/i18n"));
    ~TranslationManager() override;

    [[nodiscard]] static QStringView code(UiLanguage language);
    [[nodiscard]] static UiLanguage fromCode(QStringView code);
    [[nodiscard]] UiLanguage language() const { return m_language; }
    bool setLanguage(UiLanguage language);

signals:
    void languageChanged();

private:
    QString m_directory;
    std::unique_ptr<QTranslator> m_translator;
    UiLanguage m_language = UiLanguage::English;
    Qt::LayoutDirection m_previousDirection = Qt::LeftToRight;
};
}
