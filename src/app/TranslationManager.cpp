#include "app/TranslationManager.h"

#include <QCoreApplication>
#include <QGuiApplication>
#include <QResource>
#include <QTranslator>
#include <utility>

static void initializeTranslations()
{
    // Qt-owned dialogs follow the selected application language and its
    // embedded qtbase catalog, rather than the desktop portal's system language.
    QCoreApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
    Q_INIT_RESOURCE(lhm_translations);
}

namespace lhm {
TranslationManager::TranslationManager(QString directory)
    : m_directory(std::move(directory))
{
    if (qobject_cast<QGuiApplication*>(QCoreApplication::instance()))
        m_previousDirection = QGuiApplication::layoutDirection();
    static const bool initialized = [] {
        initializeTranslations();
        return true;
    }();
    Q_UNUSED(initialized);
    setLanguage(UiLanguage::English);
}

TranslationManager::~TranslationManager()
{
    if (m_translator) {
        QCoreApplication::removeTranslator(m_translator.get());
    }
    if (qobject_cast<QGuiApplication*>(QCoreApplication::instance()))
        QGuiApplication::setLayoutDirection(m_previousDirection);
}

QStringView TranslationManager::code(UiLanguage language)
{
    const auto option = std::ranges::find(languages, language, &LanguageOption::language);
    return option == languages.end() ? languages.front().code : option->code;
}

UiLanguage TranslationManager::fromCode(QStringView code)
{
    const auto option = std::ranges::find(languages, code, &LanguageOption::code);
    return option == languages.end() ? UiLanguage::English : option->language;
}

bool TranslationManager::setLanguage(UiLanguage requested)
{
    if (requested == m_language && m_translator) {
        return true;
    }
    const auto load = [](const QString& directory, UiLanguage language) {
        auto translator = std::make_unique<QTranslator>();
        const auto path = directory + QStringLiteral("/lhm_") + code(language) + QStringLiteral(".qm");
        if (translator->load(path, {}, QStringLiteral("."), QStringLiteral(".qm"))
            && QCoreApplication::installTranslator(translator.get())) {
            return translator;
        }
        return std::unique_ptr<QTranslator>{};
    };

    const bool supported = requested >= UiLanguage::English && requested <= UiLanguage::Arabic;
    auto next = supported ? load(m_directory, requested) : nullptr;
    const auto effective = next ? requested : UiLanguage::English;
    if (!next) {
        // Keep English numerus forms even when an alternate catalog directory is incomplete.
        next = load(QStringLiteral(":/i18n"), UiLanguage::English);
    }
    if (m_translator) {
        QCoreApplication::removeTranslator(m_translator.get());
    }
    m_translator = std::move(next);
    if (qobject_cast<QGuiApplication*>(QCoreApplication::instance()))
        QGuiApplication::setLayoutDirection(effective == UiLanguage::Arabic ? Qt::RightToLeft : Qt::LeftToRight);
    if (m_language != effective) {
        m_language = effective;
        emit languageChanged();
    }
    return requested == effective;
}
}
