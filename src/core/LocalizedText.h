#pragma once

#include <QCoreApplication>
#include <QString>

namespace lhm {
// Qt source text and its arguments for labels that outlive a language switch.
struct LocalizedText {
    QByteArray context;
    QByteArray source;
    QString argument = {};
    int count = -1;
    QByteArray argumentSource = {};

    [[nodiscard]] bool isEmpty() const { return source.isEmpty(); }

    [[nodiscard]] QString translated() const
    {
        if (isEmpty()) {
            return {};
        }
        const auto text = QCoreApplication::translate(context.constData(), source.constData(), nullptr, count);
        if (!argumentSource.isEmpty()) {
            return text.arg(QCoreApplication::translate(context.constData(), argumentSource.constData()));
        }
        return argument.isNull() ? text : text.arg(argument);
    }

    friend bool operator==(const LocalizedText&, const LocalizedText&) = default;
};
}

Q_DECLARE_METATYPE(lhm::LocalizedText)
