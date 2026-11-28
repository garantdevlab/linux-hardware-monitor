#include "sensors/AtaSmartPolling.h"
#include "sensors/AtaSmartClient.h"
#include "sensors/StorageInventory.h"
#include "sensors/SysfsInput.h"

#include <algorithm>
#include <bit>
#include <iterator>
#include <sys/sysmacros.h>

namespace lhm {
namespace storage {
const ata::Rule* ataRule(const Disk& disk)
{
    if (disk.nvme || disk.blocks.size() != 1 || disk.serial.isEmpty()) {
        return nullptr;
    }
    return ata::findRule(disk.component.name.toStdString(), disk.revision.toStdString());
}

namespace {
bool matchesDevice(const Disk& disk, const ata::Record& record)
{
    if (QString::fromStdString(record.model) != disk.component.name
        || QString::fromStdString(record.serial) != disk.serial
        || QString::fromStdString(record.revision) != disk.revision
        || record.diskSequence == 0
        || record.logicalSectorBytes < 512 || !std::has_single_bit(record.logicalSectorBytes)) {
        return false;
    }

    const sysfsInput::PolicyDirectory directory(disk.blocks.first().path);
    const auto device = QByteArray::number(record.major) + ':' + QByteArray::number(record.minor);
    const auto sequence = [&] {
        return sysfsInput::unsignedNumber<std::uint64_t>(directory.read(QStringLiteral("diskseq")).data);
    };
    return directory.read(QStringLiteral("dev")).data.trimmed() == device
        && sequence() == record.diskSequence
        && sysfsInput::unsignedNumber<std::uint32_t>(
            directory.read(QStringLiteral("queue/logical_block_size")).data) == record.logicalSectorBytes
        && sequence() == record.diskSequence;
}
}

AtaRecordMatch matchAtaRecord(const Disk& disk, const ata::Reply& reply)
{
    if (reply.status != ata::Status::Ok || disk.blocks.size() != 1) {
        return {};
    }
    const auto number = disk.blocks.first().number;
    const auto sameBlock = [number](const ata::Record& record) {
        return record.major == major(number) && record.minor == minor(number);
    };
    const auto match = std::ranges::find_if(reply.records, sameBlock);
    if (match == reply.records.end()) {
        return {};
    }
    if (std::find_if(std::next(match), reply.records.end(), sameBlock) != reply.records.end()
        || !matchesDevice(disk, *match)) {
        return {.identityFailed = true};
    }
    return {&*match};
}
}

AtaSmartPolling::AtaSmartPolling(Read read, Now now)
    : m_read(read ? std::move(read) : ata::readSystem), m_now(std::move(now))
{}

ata::Reply AtaSmartPolling::poll()
{
    const auto now = m_now();
    const bool full = !m_lastFull || now - *m_lastFull >= std::chrono::minutes{1};
    if (!full && m_legacyHelper) {
        return {.status = ata::Status::Unavailable, .requestAttempted = false};
    }
    const auto reply = m_read(full ? ata::PollMode::Full : ata::PollMode::Temperature);
    if (reply.status == ata::Status::Ok) {
        m_legacyHelper = !reply.supportsTemperature;
    }
    if (full) {
        m_lastFull = now;
        const std::lock_guard lock(m_mutex);
        m_volumes = reply;
    }
    return reply;
}

std::optional<ata::Reply> AtaSmartPolling::volumes() const
{
    const std::lock_guard lock(m_mutex);
    return m_volumes;
}
}
