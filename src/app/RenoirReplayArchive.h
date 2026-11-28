#pragma once

#include <QByteArray>
#include <QList>
#include <QString>
#include <optional>

namespace lhm {
struct RenoirReplayArchive {
    struct Frame {
        QString file;
        QString sha256;
        QByteArray bytes;
    };

    QList<Frame> frames;
    QString sourceSha256;
    QString sourceOrigin = QStringLiteral("hwinfo_windows_archive");
    QString board = QStringLiteral("ASUS G713IC");
    QString bios = QStringLiteral("G713IC.329");
};

[[nodiscard]] std::optional<RenoirReplayArchive> loadRenoirReplayArchive(const QString& directory, QString& error);
}
