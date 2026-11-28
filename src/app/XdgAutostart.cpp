#include "app/XdgAutostart.h"

#include <QDir>
#include <QFile>
#include <QHash>
#include <QLockFile>
#include <QSaveFile>
#include <QStandardPaths>
#include <utility>

namespace {
using lhm::LocalizedText;
constexpr auto entryName = "io.garantdevlab.LinuxHardwareMonitor.desktop";
constexpr auto ownerKey = "X-GarantDevLab-Managed";
constexpr auto ownerValue = "LinuxHardwareMonitor";

struct Entry {
    bool present = false;
    bool owned = false;
    QHash<QByteArray, QByteArray> fields;
    LocalizedText error;
};

Entry readEntry(const QString& path)
{
    Entry entry;
    const QFileInfo info(path);
    entry.present = info.exists() || info.isSymLink();
    if (!entry.present) {
        return entry;
    }
    if (!info.isFile() || info.isSymLink()) {
        entry.error = LocalizedText{"XdgAutostart", QT_TRANSLATE_NOOP("XdgAutostart", "The autostart path is occupied by another object.")};
        return entry;
    }
    QFile file(path);
    constexpr qint64 maxEntrySize = 64 * 1024;
    if (!file.open(QIODevice::ReadOnly) || file.size() > maxEntrySize) {
        entry.error = LocalizedText{"XdgAutostart", QT_TRANSLATE_NOOP("XdgAutostart", "Could not read the autostart file.")};
        return entry;
    }
    bool desktopGroup = false;
    const auto lines = file.read(maxEntrySize + 1).split('\n');
    if (file.error() != QFileDevice::NoError || !file.atEnd()) {
        entry.error = LocalizedText{"XdgAutostart", QT_TRANSLATE_NOOP("XdgAutostart", "Could not read the autostart file.")};
        return entry;
    }
    for (const auto& raw : lines) {
        const auto line = raw.trimmed();
        if (line.startsWith('[')) {
            desktopGroup = line == "[Desktop Entry]";
        } else if (desktopGroup && !line.startsWith('#')) {
            const auto equals = line.indexOf('=');
            if (equals > 0) {
                const auto key = line.left(equals).trimmed();
                if (entry.fields.contains(key)) {
                    entry.error = LocalizedText{"XdgAutostart", QT_TRANSLATE_NOOP("XdgAutostart", "The autostart file contains duplicate keys.")};
                    return entry;
                }
                entry.fields.insert(key, line.mid(equals + 1).trimmed());
            }
        }
    }
    entry.owned = entry.fields.value(ownerKey) == ownerValue;
    if (!entry.owned) {
        entry.error = LocalizedText{"XdgAutostart", QT_TRANSLATE_NOOP("XdgAutostart", "Another entry already uses the autostart filename.")};
    }
    return entry;
}

QString desktopString(QString text)
{
    text.replace(QStringLiteral("\\"), QStringLiteral("\\\\"));
    text.replace(QLatin1Char('\t'), QStringLiteral("\\t"));
    text.replace(QLatin1Char('\n'), QStringLiteral("\\n"));
    text.replace(QLatin1Char('\r'), QStringLiteral("\\r"));
    return text;
}

QString executableFromEntry(const QByteArray& encoded)
{
    const auto text = QString::fromUtf8(encoded);
    QString executable;
    for (qsizetype i = 0; i < text.size(); ++i) {
        auto ch = text[i];
        if (ch == QLatin1Char('\\')) {
            if (++i == text.size()) {
                return {};
            }
            switch (text[i].unicode()) {
            case '\\': ch = QLatin1Char('\\'); break;
            case 's': ch = QLatin1Char(' '); break;
            case 't': ch = QLatin1Char('\t'); break;
            case 'n': ch = QLatin1Char('\n'); break;
            case 'r': ch = QLatin1Char('\r'); break;
            default: return {};
            }
        }
        executable += ch;
    }
    return executable;
}

QString command(const QString& path, bool minimized)
{
    const QFileInfo executable(path);
    if (!executable.isAbsolute() || !executable.isFile() || !executable.isExecutable()
        || path.contains(QLatin1Char('='))) {
        return {};
    }

    // Exec quoting is decoded after Desktop Entry string escaping.
    QString quoted = QStringLiteral("\"");
    for (const auto ch : path) {
        if (QStringLiteral("\\\"`$").contains(ch)) {
            quoted += QLatin1Char('\\');
        } else if (ch == QLatin1Char('%')) {
            quoted += ch;
        }
        quoted += ch;
    }
    quoted += QLatin1Char('"');
    quoted = desktopString(quoted);
    if (path.contains(QLatin1Char('%'))) {
        // GLib validates argv[0] before expanding field codes.
        if (!QFileInfo(QStringLiteral("/usr/bin/env")).isExecutable()) {
            return {};
        }
        quoted.prepend(QStringLiteral("/usr/bin/env -- "));
    }
    if (minimized) {
        quoted += QStringLiteral(" --start-minimized");
    }
    return quoted;
}
}

namespace lhm {
XdgAutostart::XdgAutostart(QString executable)
    : m_executable(std::move(executable))
{
    const auto config = QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation);
    if (QDir::isAbsolutePath(config)) {
        m_entryPath = QDir(config).filePath(QStringLiteral("autostart/") + QLatin1StringView(entryName));
    }
}

XdgAutostart::Result XdgAutostart::status() const
{
    if (m_entryPath.isEmpty()) {
        return {false, LocalizedText{"XdgAutostart", QT_TRANSLATE_NOOP("XdgAutostart", "The user XDG directory is unavailable.")}};
    }
    const auto entry = readEntry(m_entryPath);
    if (!entry.error.isEmpty() || !entry.present) {
        return {false, entry.error};
    }
    const auto executable = executableFromEntry(entry.fields.value("TryExec"));
    const auto plain = command(executable, false).toUtf8();
    const auto exec = entry.fields.value("Exec");
    const bool enabled = entry.fields.value("Type") == "Application"
        && entry.fields.value("Hidden") != "true" && entry.fields.value("X-GNOME-Autostart-enabled") != "false"
        && !plain.isEmpty() && (exec == plain || exec == command(executable, true).toUtf8());
    if (!enabled) {
        return {false, LocalizedText{"XdgAutostart", QT_TRANSLATE_NOOP("XdgAutostart", "The autostart entry is disabled or the executable is unavailable.")}};
    }
    return {true, executable == m_executable ? LocalizedText{} : LocalizedText{"XdgAutostart", QT_TRANSLATE_NOOP("XdgAutostart", "Autostart points to a different build. Apply the settings to update the path or disable autostart.")}};
}

XdgAutostart::Result XdgAutostart::failed(const LocalizedText& reason) const
{
    return {status().enabled, reason};
}

XdgAutostart::Result XdgAutostart::setEnabled(bool enabled, bool minimized) const
{
    if (m_entryPath.isEmpty()) {
        return status();
    }
    const auto initial = readEntry(m_entryPath);
    if (!enabled && !initial.owned) {
        return {};
    }
    if (!initial.error.isEmpty()) {
        return failed(initial.error);
    }
    const auto exec = enabled ? command(m_executable, minimized) : QString{};
    if (enabled && exec.isEmpty()) {
        return failed(LocalizedText{"XdgAutostart", QT_TRANSLATE_NOOP("XdgAutostart", "The executable is unavailable or its path is incompatible with the desktop entry.")});
    }
    const auto dir = QFileInfo(m_entryPath).absolutePath();
    if (enabled && !QDir().mkpath(dir)) {
        return failed(LocalizedText{"XdgAutostart", QT_TRANSLATE_NOOP("XdgAutostart", "Could not create the user autostart directory.")});
    }
    QLockFile lock(m_entryPath + QStringLiteral(".lock"));
    if (!lock.tryLock(0)) {
        return failed(LocalizedText{"XdgAutostart", QT_TRANSLATE_NOOP("XdgAutostart", "The autostart directory is not writable or is in use by another instance.")});
    }
    const auto current = readEntry(m_entryPath);
    if (!current.error.isEmpty()) {
        return failed(current.error);
    }
    if (!enabled) {
        if (current.owned && !QFile::remove(m_entryPath)) {
            return failed(LocalizedText{"XdgAutostart", QT_TRANSLATE_NOOP("XdgAutostart", "Could not remove the application's autostart entry.")});
        }
        return {};
    }
    auto tryExec = desktopString(m_executable);
    tryExec.replace(QLatin1Char(' '), QStringLiteral("\\s"));
    if (current.fields.value("Exec") == exec.toUtf8() && current.fields.value("TryExec") == tryExec.toUtf8()
        && status().enabled) {
        return {true, {}};
    }

    const QByteArray desktop = QByteArray("[Desktop Entry]\nType=Application\nName=Linux Hardware Monitor\n")
        + ownerKey + '=' + ownerValue + "\nExec=" + exec.toUtf8()
        + "\nTryExec=" + tryExec.toUtf8() + "\nTerminal=false\n";
    QSaveFile output(m_entryPath);
    if (!output.open(QIODevice::WriteOnly) || output.write(desktop) != desktop.size() || !output.commit()) {
        return failed(LocalizedText{"XdgAutostart", QT_TRANSLATE_NOOP("XdgAutostart", "Could not write the application's autostart file.")});
    }
    return status();
}
}
