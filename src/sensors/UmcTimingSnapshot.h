#pragma once

#include "core/SensorTypes.h"

#include <QByteArray>
#include <QString>
#include <QJsonObject>
#include <array>
#include <optional>
#include <sys/types.h>

namespace lhm {
struct UmcTimingChannel {
    QByteArray raw;
    std::optional<int> cl, tras, trcdrd, trcdwr;
    std::optional<int> trp, trc, commandRate, ratioCode, trfc, trfc2, trfc4;
    std::optional<Ddr4RefreshBanks> trfcBanks, trfc2Banks, trfc4Banks;
    std::optional<int> trrds, trrdl, tfaw, twtrs, twtrl, tcwl, trefi, trtp;
    std::optional<bool> gearDown;
};

struct UmcTimingSnapshot {
    std::array<UmcTimingChannel, 2> channels;
    bool renoir = false;
    QByteArray profile;
    int formatRevision = 0;
    bool pinnacle = false;

    [[nodiscard]] bool agrees() const { return channels[0].raw == channels[1].raw; }
    [[nodiscard]] QString diagnostic() const;
};

inline constexpr qsizetype umcSnapshotLimit = 512;
[[nodiscard]] QByteArray readHostUmcSnapshotFrame();
[[nodiscard]] std::optional<UmcTimingSnapshot> readHostRenoirUmcTimingSnapshot(QByteArray* refusal = nullptr);
[[nodiscard]] std::optional<UmcTimingSnapshot> readHostPinnacleUmcTimingSnapshot(QByteArray* refusal);
[[nodiscard]] QByteArray legacyUmcSnapshotFrame(const QByteArray& frame);
[[nodiscard]] std::optional<UmcTimingSnapshot> parseUmcTimingSnapshot(const QByteArray& data,
    const QByteArray& bootId);
[[nodiscard]] QByteArray umcBootId();
[[nodiscard]] QJsonObject readRenoirUmcAvailability(const QString& runDirectory, uid_t owner,
    const QByteArray& bootId, const QString& kernelRelease);
[[nodiscard]] QJsonObject readHostRenoirUmcAvailability();
[[nodiscard]] QString renoirUmcAvailabilityDescription(const QJsonObject& availability);
// The host entry point fixes the directory, owner and boot ID. Parameters here allow offline fixtures.
[[nodiscard]] std::optional<UmcTimingSnapshot> readUmcTimingSnapshot(const QString& runDirectory,
    uid_t owner, const QByteArray& bootId, bool renoir = false);
}
