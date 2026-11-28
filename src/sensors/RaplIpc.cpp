#include "RaplIpc.h"

#include <QtEndian>

#include <bit>
#include <cmath>
#include <cstring>
#include <limits>

namespace lhm::rapl::ipc {
namespace {
constexpr quint16 version = 1;
constexpr QByteArrayView snapshotRequest("LHRQ\x01\x00\x01\x00", requestSize);
constexpr QByteArrayView replyMagic("LHRS");
constexpr qsizetype headerSize = 40;
constexpr qsizetype recordSize = 56;

static_assert(headerSize + maxRecords * recordSize == maxReplySize);
static_assert(sizeof(double) == sizeof(quint64) && std::numeric_limits<double>::is_iec559);
static_assert(sizeof(int) == sizeof(qint32));
// Pin the native values that are also wire codes.
static_assert(int(Scope::Package) == 0 && int(Scope::Core) == 3);
static_assert(int(Access::Available) == 0 && int(Access::Missing) == 1
              && int(Access::Denied) == 2 && int(Access::Error) == 3);

bool validHeader(const Batch& batch, qsizetype count)
{
    return !batch.session.isNull() && batch.sequence > 0
        && batch.status >= Status::Ok && batch.status <= Status::IoError
        && count <= maxRecords && (batch.status == Status::Ok || count == 0);
}

bool validDomain(const Domain& domain)
{
    return domain.package >= 0
        && ((domain.scope == Scope::Package && domain.die == -1 && domain.core == -1)
            || (domain.scope == Scope::Core && domain.die >= 0 && domain.core >= 0));
}

bool validCounter(const Counter& counter)
{
    if (counter.access == Access::Available)
        return counter.runningNs <= counter.enabledNs;

    return counter.access >= Access::Missing && counter.access <= Access::Error
        && counter.value == 0 && counter.enabledNs == 0 && counter.runningNs == 0;
}

bool validRecord(const Record& record, const Record* previous)
{
    return validDomain(record.domain) && validCounter(record.counter)
        && std::isfinite(record.joulesPerCount) && record.joulesPerCount > 0
        && record.monotonicNs > 0 && record.monotonicNs <= quint64(std::numeric_limits<qint64>::max())
        && (!previous || previous->domain < record.domain);
}

void writeRecord(char* data, const Record& record)
{
    data[0] = static_cast<char>(record.domain.scope);
    data[1] = static_cast<char>(record.counter.access);
    qToLittleEndian<qint32>(record.domain.package, data + 4);
    qToLittleEndian<qint32>(record.domain.die, data + 8);
    qToLittleEndian<qint32>(record.domain.core, data + 12);
    qToLittleEndian(record.counter.value, data + 16);
    qToLittleEndian(std::bit_cast<quint64>(record.joulesPerCount), data + 24);
    qToLittleEndian(record.monotonicNs, data + 32);
    qToLittleEndian(record.counter.enabledNs, data + 40);
    qToLittleEndian(record.counter.runningNs, data + 48);
}

Record readRecord(const char* data)
{
    return {
        {static_cast<Scope>(qFromLittleEndian<quint8>(data)),
         qFromLittleEndian<qint32>(data + 4), qFromLittleEndian<qint32>(data + 8),
         qFromLittleEndian<qint32>(data + 12)},
        {static_cast<Access>(qFromLittleEndian<quint8>(data + 1)), qFromLittleEndian<quint64>(data + 16),
         qFromLittleEndian<quint64>(data + 40), qFromLittleEndian<quint64>(data + 48)},
        std::bit_cast<double>(qFromLittleEndian<quint64>(data + 24)), qFromLittleEndian<quint64>(data + 32),
    };
}
}

QByteArray request()
{
    return snapshotRequest.toByteArray();
}

QByteArray umcRequest()
{
    // Independent operation and version. The RAPL v1 wire format is unchanged.
    return QByteArray("LHUQ\x01\x00\x01\x00", requestSize);
}

QByteArray umcExtendedRequest()
{
    return QByteArray("LHUQ\x02\x00\x01\x00", requestSize);
}

bool validRequest(QByteArrayView bytes)
{
    return bytes == snapshotRequest;
}

QByteArray encode(const Batch& batch)
{
    const auto count = batch.records.size();
    if (!validHeader(batch, count))
        return {};

    // Zero initialization keeps the reserved bytes canonical.
    QByteArray bytes(headerSize + count * recordSize, '\0');
    auto* data = bytes.data();
    std::memcpy(data, replyMagic.data(), size_t(replyMagic.size()));
    qToLittleEndian(version, data + 4);
    qToLittleEndian<quint16>(static_cast<quint16>(batch.status), data + 6);
    const auto sessionBytes = batch.session.toRfc4122();
    std::memcpy(data + 8, sessionBytes.constData(), 16);
    qToLittleEndian(batch.sequence, data + 24);
    qToLittleEndian<quint32>(static_cast<quint32>(count), data + 32);

    data += headerSize;
    const Record* previous = nullptr;
    for (const auto& record : batch.records) {
        if (!validRecord(record, previous))
            return {};
        writeRecord(data, record);
        data += recordSize;
        previous = &record;
    }
    return bytes;
}

std::optional<Batch> decode(QByteArrayView bytes)
{
    if (bytes.size() < headerSize || bytes.size() > maxReplySize || !bytes.startsWith(replyMagic))
        return {};

    const auto* data = bytes.data();
    const auto count = qFromLittleEndian<quint32>(data + 32);
    if (qFromLittleEndian<quint16>(data + 4) != version || qFromLittleEndian<quint32>(data + 36) != 0
        || count > quint32(maxRecords) || bytes.size() != headerSize + qsizetype(count) * recordSize) {
        return {};
    }

    Batch batch{QUuid::fromRfc4122(bytes.sliced(8, 16)), qFromLittleEndian<quint64>(data + 24),
                static_cast<Status>(qFromLittleEndian<quint16>(data + 6)), {}};
    if (!validHeader(batch, count))
        return {};

    batch.records.reserve(count);
    data += headerSize;
    for (quint32 i = 0; i < count; ++i, data += recordSize) {
        if (qFromLittleEndian<quint16>(data + 2) != 0)
            return {};
        const auto record = readRecord(data);
        if (!validRecord(record, batch.records.isEmpty() ? nullptr : &batch.records.constLast()))
            return {};
        batch.records.append(record);
    }
    return batch;
}
}
