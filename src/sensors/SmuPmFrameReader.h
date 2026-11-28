#pragma once

#include "core/SensorTypes.h"
#include "sensors/PmFormatCatalog.h"
#include "sensors/SmuPmTable.h"
#include "sensors/TelemetryContracts.h"

#include <QByteArray>
#include <QJsonValue>
#include <QSet>
#include <array>
#include <tuple>

namespace lhm::smu {
[[nodiscard]] std::optional<double> decodeFchBaseClock(const QJsonValue& value);
struct PmPublication {
    QString bootId;
    quint64 sequence;
    qint64 monotonicNs;
    int suspendCount;
    std::optional<qint64> requestNs = std::nullopt;
};

struct PmFrame {
    using CoreMapping = std::array<std::optional<int>, std::tuple_size_v<decltype(PmTable::cores)>>;

    SensorStatus status;
    const char* detail;
    std::optional<PmTable> table = std::nullopt;
    CoreMapping mapping{};
    std::optional<double> baseClockMHz = std::nullopt;
    QDateTime receivedAt{};
    std::chrono::steady_clock::time_point sampledAt{};
    std::optional<telemetry::RsmuFrameObservation> observation = std::nullopt;
    std::optional<PmPublication> publication = std::nullopt;
    QByteArray rawPayload{};
    std::optional<pm::Status> formatStatus = std::nullopt;
    const char* failure = nullptr; // Stable diagnostic code.
    std::optional<qsizetype> readBoundBytes = std::nullopt; // Application capture bound.
};

class PmFrameReader {
public:
    enum class PayloadRetention { None, Observe, Capture };
    static constexpr QLatin1StringView DefaultPath{"/run/lhm-rsmu-diagnostic/frame.json"};
    static constexpr qsizetype MaximumPayloadBytes = 4096;

    PmFrameReader(QString framePath, QString sysRoot, QString procRoot, const pm::Catalog& catalog = pm::builtinCatalog());

    // nullopt means that this reader has already consumed the same publication.
    [[nodiscard]] std::optional<PmFrame> read(bool retainRaw = false)
    {
        return read(retainRaw ? PayloadRetention::Capture : PayloadRetention::None);
    }
    [[nodiscard]] std::optional<PmFrame> read(PayloadRetention retention);

private:
    struct Cursor {
        QString session;
        int suspendCount;
        quint64 sequence;
        qint64 monotonicNs;
        bool terminal;
        telemetry::Abi abi;
        std::optional<quint32> observedPmId;
        QByteArray document;
    };

    const QString m_framePath;
    const QString m_sysRoot;
    const QString m_procRoot;
    const pm::Catalog m_catalog;
    std::optional<Cursor> m_cursor;
    QSet<QString> m_seenSessions;
    qint64 m_latestTimestamp = 0;
};
}
