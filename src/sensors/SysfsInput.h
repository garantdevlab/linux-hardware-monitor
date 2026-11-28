#pragma once

#include "core/SensorTypes.h"

#include <QByteArrayView>
#include <QFile>
#include <QStringList>
#include <algorithm>
#include <cerrno>
#include <charconv>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace lhm::sysfsInput {
constexpr qsizetype attributeLimit = 64 * 1024;

struct Input {
    SensorStatus status;
    QByteArray data = {};
    int errorNumber = 0;
};

inline SensorStatus openFailure()
{
    return errno == ENOENT || errno == ENOTDIR ? SensorStatus::Unavailable : SensorStatus::Error;
}

inline Input readFile(const QString& path, qsizetype limit = attributeLimit, int directory = AT_FDCWD)
{
    const auto encoded = QFile::encodeName(path);
    const int fd = ::openat(directory, encoded.constData(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0) {
        return {openFailure(), {}, errno};
    }
    struct stat info{};
    QFile file;
    if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)
        || !file.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) {
        ::close(fd);
        return {SensorStatus::Error};
    }
    if (limit < 0) {
        return {SensorStatus::Error};
    }
    constexpr qsizetype chunkSize = 8192;
    char chunk[chunkSize];
    QByteArray bytes;
    for (;;) {
        // Read at most one extra byte to distinguish EOF at the limit from overflow.
        const auto remaining = limit - bytes.size();
        errno = 0;
        const auto count = file.read(chunk, std::min(remaining, chunkSize - 1) + 1);
        const int failure = errno;
        if (count < 0 || file.error() != QFileDevice::NoError) {
            return {SensorStatus::Error, {}, failure};
        }
        if (count > remaining) {
            return {SensorStatus::Error};
        }
        if (count == 0) {
            return {SensorStatus::Fresh, std::move(bytes)};
        }
        // Metadata can be zero or inaccurate on virtual files. Use it only for a bounded reserve.
        if (bytes.isEmpty() && count == chunkSize && info.st_size > count) {
            bytes.reserve(std::min<qint64>({info.st_size, limit, 2 * chunkSize}));
        }
        bytes.append(chunk, count);
    }
}

class PolicyDirectory {
public:
    explicit PolicyDirectory(const QString& path, int parent = AT_FDCWD)
        : m_fd(::openat(parent, QFile::encodeName(path).constData(), O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW))
    {
        if (m_fd < 0) {
            m_errorNumber = errno;
            status = openFailure();
            return;
        }
        struct stat info{};
        if (::fstat(m_fd, &info) == 0) {
            identity = {static_cast<quint64>(info.st_dev), static_cast<quint64>(info.st_ino)};
            status = SensorStatus::Fresh;
        }
    }

    ~PolicyDirectory()
    {
        if (m_fd >= 0) {
            ::close(m_fd);
        }
    }

    PolicyDirectory(const PolicyDirectory&) = delete;
    PolicyDirectory& operator=(const PolicyDirectory&) = delete;

    PolicyDirectory child(const QString& name) const
    {
        return identity ? PolicyDirectory(name, m_fd) : PolicyDirectory(status, m_errorNumber);
    }

    std::optional<QStringList> entries(std::optional<qsizetype> limit = std::nullopt) const
    {
        if (!identity) {
            return std::nullopt;
        }
        const int fd = ::openat(m_fd, ".", O_RDONLY | O_CLOEXEC | O_DIRECTORY);
        if (fd < 0) {
            return std::nullopt;
        }
        DIR* directory = ::fdopendir(fd);
        if (!directory) {
            ::close(fd);
            return std::nullopt;
        }
        QStringList names;
        int failure;
        for (;;) {
            errno = 0;
            const auto* entry = ::readdir(directory);
            if (!entry) {
                failure = errno;
                break;
            }
            const QByteArrayView name(entry->d_name);
            if (name != "." && name != "..") {
                if (limit && names.size() == *limit) {
                    failure = EOVERFLOW;
                    break;
                }
                names.append(QFile::decodeName(QByteArray(name.data(), name.size())));
            }
        }
        ::closedir(directory);
        return failure == 0 ? std::optional{std::move(names)} : std::nullopt;
    }

    Input read(const QString& name, qsizetype limit = attributeLimit) const
    {
        return identity ? readFile(name, limit, m_fd) : Input{status, {}, m_errorNumber};
    }

    [[nodiscard]] int errorNumber() const { return m_errorNumber; }

    std::optional<std::pair<quint64, quint64>> identity;
    SensorStatus status = SensorStatus::Error;

private:
    PolicyDirectory(SensorStatus failure, int error) : status(failure), m_fd(-1), m_errorNumber(error) {}
    const int m_fd;
    int m_errorNumber = 0;
};

template<class Integer>
std::optional<Integer> unsignedNumber(QByteArrayView input)
{
    input = input.trimmed();
    if (input.isEmpty() || input.front() < '0' || input.front() > '9') {
        return std::nullopt;
    }
    Integer number{};
    const auto end = input.data() + input.size();
    const auto result = std::from_chars(input.data(), end, number);
    if (result.ec != std::errc{} || result.ptr != end) {
        return std::nullopt;
    }
    return number;
}

inline std::optional<int> numbered(QByteArrayView text, QByteArrayView prefix)
{
    if (!text.startsWith(prefix)) {
        return std::nullopt;
    }
    const auto suffix = text.sliced(prefix.size());
    const auto value = unsignedNumber<int>(suffix);
    return value && QByteArray::number(*value) == suffix ? value : std::nullopt;
}

}
