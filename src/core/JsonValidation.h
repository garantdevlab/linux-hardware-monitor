#pragma once

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>
#include <initializer_list>

namespace lhm::jsonValidation {
using namespace Qt::StringLiterals;

inline bool members(const QJsonObject& object, std::initializer_list<QStringView> allowed, QString& error)
{
    for (auto it = object.constBegin(); it != object.constEnd(); ++it) {
        if (std::ranges::find(allowed, QStringView(it.key())) == allowed.end()) {
            static const QRegularExpression safeName(u"\\A[a-zA-Z0-9_]{1,64}\\z"_s);
            error = safeName.match(it.key()).hasMatch() ? u"unknown member '%1'"_s.arg(it.key())
                                                        : u"unknown member with an invalid name"_s;
            return false;
        }
    }
    return true;
}

inline bool integer(const QJsonValue& value, int minimum, int maximum)
{
    const int number = value.toInt(-1);
    return number >= minimum && number <= maximum;
}

inline bool hasDuplicateMembers(const QByteArray& json)
{
    // Qt retains the last value of duplicate names. Inspect the validated JSON
    // before reading object members, including equivalent escaped names.
    QList<QSet<QString>> objects;
    for (qsizetype i = 0; i < json.size(); ++i) {
        if (json[i] == '{') {
            objects.append(QSet<QString>());
        } else if (json[i] == '}') {
            objects.removeLast();
        } else if (json[i] == '"') {
            const qsizetype start = i++;
            while (json[i] != '"')
                i += json[i] == '\\' ? 2 : 1;
            qsizetype next = i + 1;
            while (next < json.size() && (json[next] == ' ' || json[next] == '\t' || json[next] == '\r' || json[next] == '\n'))
                ++next;
            if (next >= json.size() || json[next] != ':')
                continue;
            const auto token = json.sliced(start, i - start + 1);
            const auto name = token.contains('\\')
                ? QJsonDocument::fromJson('[' + token + ']').array().first().toString()
                : QString::fromUtf8(token.constData() + 1, token.size() - 2);
            if (objects.last().contains(name))
                return true;
            objects.last().insert(name);
        }
    }
    return false;
}
}
