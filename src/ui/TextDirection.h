#pragma once

#include <QRegularExpression>
#include <QString>

namespace lhm {
// Presentation only: never store these controls in SensorId, settings, commands
// or diagnostic data. Numeric cells are complete left-to-right runs; names can
// contain Arabic labels around Latin hardware models and technical identifiers.
inline QString directionSafeText(const QString& text, Qt::LayoutDirection direction, bool numeric = false)
{
    if (direction != Qt::RightToLeft || text.isEmpty()) return text;
    if (numeric) {
        auto lines = text.split(u'\n');
        for (auto& line : lines) line = QChar(0x2066) + line + QChar(0x2069);
        return lines.join(u'\n');
    }
    static const QRegularExpression latinRun(QStringLiteral("[+−-]?(?:[A-Za-z\\p{N}][A-Za-z\\p{N} _.,٫٬/:%+−\\\\()#@=×–°µ-]*[A-Za-z\\p{N}%°µ)]|[A-Za-z\\p{N}])"));
    QString result;
    qsizetype offset = 0;
    auto matches = latinRun.globalMatch(text);
    while (matches.hasNext()) {
        const auto match = matches.next();
        result += QStringView(text).sliced(offset, match.capturedStart() - offset);
        result += QChar(0x2066) + match.captured() + QChar(0x2069);
        offset = match.capturedEnd();
    }
    result += QStringView(text).sliced(offset);
    return result;
}
}
