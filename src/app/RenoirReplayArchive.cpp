#include "app/RenoirReplayArchive.h"

#include "sensors/PmFormatCatalog.h"
#include "sensors/RenoirPmTable.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSet>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace lhm {
namespace {
using namespace Qt::StringLiterals;

constexpr qsizetype maximumManifestBytes = 256 * 1024;
constexpr qsizetype maximumFrameBytes = 64 * 1024;
constexpr qsizetype maximumFrames = 256;

std::optional<QByteArray> readRegularFile(int directory, const QString& name, qsizetype limit)
{
    const int fd = ::openat(directory, QFile::encodeName(name).constData(), O_PATH | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return std::nullopt;
    const auto close = qScopeGuard([fd] { ::close(fd); });
    struct stat details {};
    if (::fstat(fd, &details) != 0 || !S_ISREG(details.st_mode)
        || details.st_size < 0 || details.st_size > limit)
        return std::nullopt;

    QFile file(u"/proc/self/fd/%1"_s.arg(fd));
    if (!file.open(QIODevice::ReadOnly))
        return std::nullopt;
    auto bytes = file.read(limit + 1);
    if (file.error() != QFileDevice::NoError || bytes.size() != details.st_size)
        return std::nullopt;
    return bytes;
}
}

std::optional<RenoirReplayArchive> loadRenoirReplayArchive(const QString& directory, QString& error)
{
    error.clear();
    const auto reject = [&error](const QString& reason) -> std::optional<RenoirReplayArchive> {
        error = reason;
        return std::nullopt;
    };
    if (directory.isEmpty())
        return reject(u"Supply an ASUS G713IC capture directory."_s);
    const int fd = ::open(QFile::encodeName(QDir::cleanPath(directory)).constData(),
                          O_PATH | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return reject(u"Could not open the capture directory."_s);
    const auto close = qScopeGuard([fd] { ::close(fd); });

    const auto bytes = readRegularFile(fd, u"manifest.json"_s, maximumManifestBytes);
    if (!bytes)
        return reject(u"Could not read a bounded manifest.json file."_s);
    const auto manifest = QJsonDocument::fromJson(*bytes).object();
    if (manifest.value(u"schemaVersion").toInteger(-1) != 1)
        return reject(u"Expected a version 1 ASUS G713IC capture manifest."_s);

    const auto capture = manifest.value(u"capture").toObject();
    const auto system = capture.value(u"system").toString();
    const auto pmId = capture.value(u"pmId").toObject().value(u"value").toString();
    static const QRegularExpression sha256(u"\\A[0-9a-f]{64}\\z"_s);
    const auto sourceHash = capture.value(u"sha256").toString();
    const auto origin = capture.value(u"sourceOrigin").toString();
    const bool synthetic = origin == u"synthetic"
        && manifest.value(u"provenance").toObject().value(u"kind").toString() == u"synthetic"
        && system == u"Synthetic AMD Renoir PM layout"
        && capture.value(u"application").toString() == u"LHM synthetic-fixtures v1"
        && capture.value(u"operatingSystem").toString() == u"none";
    const bool legacy = capture.value(u"sourceOrigin").isUndefined()
        && manifest.value(u"provenance").toObject().value(u"kind").toString() != u"synthetic"
        && system == u"ASUS ROG Strix G17 G713IC, AMD Ryzen 7 4800H (Renoir), CPUID 00860F01, BIOS G713IC.329"
        && capture.value(u"application").toString().startsWith(u"HWiNFO ")
        && capture.value(u"operatingSystem").toString().startsWith(u"Windows ");
    if ((!synthetic && !legacy)
        || pmId != u"0x00370005" || !sha256.match(sourceHash).hasMatch())
        return reject(u"Expected a synthetic Renoir or ASUS G713IC Windows HWiNFO capture of PM ID 0x00370005."_s);

    const auto copyBytes = capture.value(synthetic ? u"copyBytes" : u"hwinfoCopyBytes").toInteger(-1);
    const auto format = smu::pm::builtinCatalog().resolve(
        {0x17, 0x60, smu::pm::Abi::HwinfoSnapshot, smu::renoirPmTableId}, copyBytes);
    if (copyBytes <= 0 || copyBytes > maximumFrameBytes || !format.format
        || !capture.value(u"exactFormatBytes").isNull())
        return reject(u"The archived copy length is invalid for the Renoir HWiNFO layout."_s);

    const auto entries = manifest.value(u"frames").toArray();
    if (entries.isEmpty() || entries.size() > maximumFrames)
        return reject(u"Capture manifest has no frames or exceeds the replay frame limit."_s);

    static const QRegularExpression frameName(u"\\A[A-Za-z0-9][A-Za-z0-9._-]{0,120}\\.bin\\z"_s);
    QSet<QString> names;
    qint64 previousLine = 0;
    RenoirReplayArchive archive{{}, sourceHash};
    QCryptographicHash syntheticHash(QCryptographicHash::Sha256);
    if (synthetic) {
        archive.sourceOrigin = u"synthetic"_s;
        archive.board = u"Synthetic Renoir"_s;
        archive.bios.clear();
    }
    archive.frames.reserve(entries.size());
    for (qsizetype i = 0; i < entries.size(); ++i) {
        const auto frame = entries.at(i).toObject();
        const auto name = frame.value(u"file").toString();
        const auto hash = frame.value(u"sha256").toString();
        const auto line = frame.value(synthetic ? u"order" : u"dbgLine").toInteger(-1);
        if (frame.value(u"index").toInteger(-1) != i || line <= previousLine
            || !frameName.match(name).hasMatch() || names.contains(name) || !sha256.match(hash).hasMatch())
            return reject(u"Invalid order, identity or SHA-256 for archive frame %1."_s.arg(i));

        auto payload = readRegularFile(fd, name, copyBytes);
        if (!payload || payload->size() != copyBytes)
            return reject(u"Could not read the declared copy length for %1."_s.arg(name));
        if (QCryptographicHash::hash(*payload, QCryptographicHash::Sha256).toHex() != hash.toLatin1())
            return reject(u"SHA-256 mismatch for %1."_s.arg(name));
        if (synthetic)
            syntheticHash.addData(*payload);
        archive.frames.append({name, hash, std::move(*payload)});
        names.insert(name);
        previousLine = line;
    }
    if (synthetic && syntheticHash.result().toHex() != sourceHash.toLatin1())
        return reject(u"SHA-256 mismatch for synthetic capture."_s);
    return archive;
}
}
