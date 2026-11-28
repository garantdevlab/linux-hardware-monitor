#pragma once

#include <QByteArrayView>
#include <QHash>
#include <QList>
#include <QString>

#include <optional>

namespace lhm::smu::pm {
// This key describes the origin and layout of bytes already in memory.
enum class Abi { VermeerPmBytes, HwinfoSnapshot };

struct Key {
    int family;
    int model;
    Abi abi;
    quint32 id;

    friend bool operator==(const Key&, const Key&) = default;
};

inline constexpr Key vermeerKey{25, 33, Abi::VermeerPmBytes, 0x00380805};

enum class Qualification { Confirmed, Plausible, Hypothesis, Unpopulated };

struct Field {
    qsizetype offset;
    qsizetype count;
    qsizetype stride;
    QString unit;
    Qualification qualification;
    std::optional<double> minimum;
    std::optional<double> maximum;
    bool minInclusive;
    bool rejectSubnormal;
    double scale;
};

struct Format {
    Key key;
    quint32 formatRevision;
    qsizetype minimumBytes;
    std::optional<qsizetype> exactBytes;
    QHash<QString, Field> fields;

    [[nodiscard]] const Field* field(QStringView name) const;
};

enum class Status { Matched, UnknownFormat, AmbiguousFormat, SizeMismatch, InvalidCatalog };

struct Resolution {
    Status status;
    const Format* format = nullptr;
};

class Catalog {
public:
    [[nodiscard]] static Catalog fromJson(const QList<QByteArray>& documents);
    [[nodiscard]] bool isValid() const { return !m_formats.isEmpty(); }
    [[nodiscard]] Resolution resolve(Key key) const;
    [[nodiscard]] Resolution resolve(Key key, qsizetype size) const;

private:
    QList<Format> m_formats;
};

[[nodiscard]] const Catalog& builtinCatalog();

class FrameReader {
public:
    FrameReader(const Format& format, QByteArrayView bytes) : m_format(format), m_bytes(bytes) {}

    [[nodiscard]] std::optional<double> value(QStringView name, qsizetype index = 0);
    [[nodiscard]] bool valid() const { return m_valid; }

private:
    const Format& m_format;
    const QByteArrayView m_bytes;
    bool m_valid = true;
};
}
