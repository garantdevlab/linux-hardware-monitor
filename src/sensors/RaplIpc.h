#pragma once

#include "RaplTypes.h"

#include <QByteArray>
#include <QByteArrayView>
#include <QList>
#include <QUuid>

#include <chrono>
#include <optional>

namespace lhm::rapl::ipc {
enum class Status {
    Ok = 0,
    Unavailable = 1,
    Denied = 2,
    Busy = 3,
    ProtocolError = 4,
    TimedOut = 5,
    IoError = 6,
};

struct Record {
    Domain domain;
    Counter counter; // errorNumber is local metadata and decodes as zero.
    double joulesPerCount;
    quint64 monotonicNs;
};

struct Batch {
    QUuid session;
    quint64 sequence;
    Status status;
    QList<Record> records;
};

inline constexpr qsizetype requestSize = 8;
inline constexpr qsizetype maxRecords = 512;
inline constexpr qsizetype maxReplySize = 40 + maxRecords * 56;
inline constexpr auto systemSocket = "/run/lhm-rapl/rapl.sock";
inline constexpr auto sampleInterval = std::chrono::milliseconds{500};

QByteArray request();
QByteArray umcRequest();
QByteArray umcExtendedRequest();
bool validRequest(QByteArrayView bytes);
QByteArray encode(const Batch& batch);
std::optional<Batch> decode(QByteArrayView bytes);
}
