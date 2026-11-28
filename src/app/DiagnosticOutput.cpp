#include "app/DiagnosticOutput.h"

#include "core/ApplicationSettings.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSet>
#include <QStandardPaths>
#include <QTemporaryFile>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>

namespace lhm {
using namespace Qt::StringLiterals;

namespace {
QString safeModel(QString value, qsizetype limit)
{
    static const QRegularExpression allowed(u"^[A-Za-z0-9][A-Za-z0-9 ._(),@+-]*$"_s);
    static const QRegularExpression separator(u"[^A-Za-z0-9]+"_s);
    static const QSet<QString> placeholders{u"DEFAULT-STRING"_s, u"SYSTEM-MANUFACTURER"_s,
        u"SYSTEM-PRODUCT-NAME"_s, u"SYSTEM-VERSION"_s, u"BASE-BOARD-MANUFACTURER"_s,
        u"BASE-BOARD-PRODUCT-NAME"_s, u"BASE-BOARD-VERSION"_s, u"TO-BE-FILLED-BY-O-E-M"_s,
        u"TO-BE-FILLED-BY-OEM"_s, u"NOT-SPECIFIED"_s, u"NOT-APPLICABLE"_s,
        u"UNKNOWN"_s, u"NONE"_s, u"OEM"_s, u"NA"_s, u"N-A"_s};
    value = value.trimmed();
    if (!allowed.match(value).hasMatch())
        return {};
    value = value.toUpper().replace(separator, u"-"_s);
    if (value.endsWith(u'-'))
        value.chop(1);
    if (placeholders.contains(value))
        return {};
    value.truncate(limit);
    if (value.endsWith(u'-'))
        value.chop(1);
    return value;
}

QString candidate(const QDir& directory, const QString& stem, const QString& extension, int sequence)
{
    const auto suffix = sequence > 1 ? u"-%1"_s.arg(sequence, 2, 10, u'0') : QString{};
    return directory.absoluteFilePath(stem + suffix + extension);
}
}

DiagnosticPurpose diagnosticPurpose(DiagnosticSessionMode mode)
{
    switch (mode) {
    case DiagnosticSessionMode::Ordinary: return DiagnosticPurpose::SensorLog;
    case DiagnosticSessionMode::CpuAutotest: return DiagnosticPurpose::CpuTest;
    case DiagnosticSessionMode::TelemetryValidation: return DiagnosticPurpose::LoadResume;
    }
    Q_UNREACHABLE_RETURN(DiagnosticPurpose::SensorLog);
}

DiagnosticPurpose diagnosticPurpose(HardwareDiagnosticAction mode)
{
    using enum HardwareDiagnosticAction;
    switch (mode) {
    case Collect: return DiagnosticPurpose::Extended;
    case CollectPmTable: return DiagnosticPurpose::PmTable;
    case MemoryTimings: return DiagnosticPurpose::Umc;
    case ConnectPmTable: return DiagnosticPurpose::PmExperimental;
    case StartPinnaclePower:
    case StopPinnaclePower: return DiagnosticPurpose::CpuPower;
    case BoardSensors: return DiagnosticPurpose::BoardSensors;
    }
    Q_UNREACHABLE_RETURN(DiagnosticPurpose::Extended);
}

QString diagnosticHardwarePrefix(const QJsonObject& platform)
{
    const auto value = [&](const QString& key) {
        const auto field = platform.value(key).toObject();
        return field.value(u"availability"_s).toString() == u"available" ? field.value(u"value"_s) : QJsonValue{};
    };
    const auto boardLabel = [&](const QString& key, const QString& vendorKey) {
        auto model = safeModel(value(key).toString(), 256);
        const auto vendor = safeModel(value(vendorKey).toString(), 256);
        if (!vendor.isEmpty() && model.startsWith(vendor + u'-'))
            model.remove(0, vendor.size() + 1);
        static const QRegularExpression branding(u"^(?:(?:ASUSTEK|ASUS|GIGABYTE|MICRO-STAR-INTERNATIONAL|MSI|ASROCK|LENOVO|DELL|HP|ROG-STRIX|TUF-GAMING|ROG|STRIX)-)+"_s);
        static const QRegularExpression marketingSuffix(u"(?:-GAMING)+$"_s);
        model.remove(branding);
        model.remove(marketingSuffix);
        // Some firmware returns the short system model twice.
        const auto tokens = model.split(u'-');
        if (tokens.size() == 2 && tokens[0] == tokens[1])
            model = tokens[0];
        return safeModel(model, 52);
    };
    auto board = boardLabel(u"board_name"_s, u"board_vendor"_s);
    const auto system = boardLabel(u"product_name"_s, u"sys_vendor"_s);
    const auto chassis = value(u"chassis_type"_s).toString().toInt();
    const bool portable = chassis == 8 || chassis == 9 || chassis == 10 || chassis == 14
        || chassis == 30 || chassis == 31 || chassis == 32;
    if (!system.isEmpty() && (board.isEmpty() || (portable && !system.contains(board))))
        board = system;
    QString processor;
    for (const auto& entry : value(u"cpu_models"_s).toArray()) {
        auto model = entry.toString().section(u'@', 0, 0);
        static const QRegularExpression branding(
            u"^(?:(?:AMD|Intel)(?:\\(R\\))? )?(?:(?:Ryzen|Core)(?:\\(TM\\))?(?: (?:Ultra|Threadripper|PRO|AI|[3579]|MAX))* )?"_s,
            QRegularExpression::CaseInsensitiveOption);
        static const QRegularExpression marketing(u"\\s+(?:[0-9]+-Core\\b|CPU\\b|Processor\\b|with\\b).*$"_s,
            QRegularExpression::CaseInsensitiveOption);
        model.remove(branding);
        model.remove(marketing);
        processor = safeModel(model, 24);
        if (!processor.isEmpty())
            break;
    }
    if (board.isEmpty())
        return processor.isEmpty() ? u"LHM"_s : processor;
    return processor.isEmpty() ? board : board + u'-' + processor;
}

QString diagnosticFileStem(const QString& prefix, DiagnosticPurpose purpose, bool partial, const QDateTime& created)
{
    QStringView label;
    using enum DiagnosticPurpose;
    switch (purpose) {
    case Report: label = u"report"; break;
    case Extended: label = u"extended-diag"; break;
    case SensorLog: label = u"sensor-log"; break;
    case CpuTest: label = u"cpu-test"; break;
    case Umc: label = u"umc"; break;
    case PmTable: label = u"pm-table"; break;
    case PmExperimental: label = u"pm-experimental"; break;
    case CpuPower: label = u"cpu-power"; break;
    case BoardSensors: label = u"board-sensors"; break;
    case LoadResume: label = u"load-resume"; break;
    }
    const auto safePrefix = safeModel(prefix, 77);
    return (safePrefix.isEmpty() ? u"LHM"_s : safePrefix) + u'_' + label
        + (partial ? u"-partial_"_s : u"_"_s) + created.toLocalTime().toString(u"yyyy-MM-dd_hh-mm-ss"_s);
}

QString availableDiagnosticFile(const QDir& directory, const QString& stem, const QString& extension)
{
    for (int sequence = 1; ; ++sequence) {
        const auto path = candidate(directory, stem, extension, sequence);
        const QFileInfo info(path);
        if (!info.exists() && !info.isSymLink())
            return path;
    }
}

QString publishDiagnosticFile(QTemporaryFile& file, const QDir& directory,
                              const QString& stem, const QString& extension, QString& error)
{
    const auto source = QFile::encodeName(file.fileName());
    for (int sequence = 1; ; ++sequence) {
        const auto path = candidate(directory, stem, extension, sequence);
        const auto target = QFile::encodeName(path);
        // Claim the name and publish the complete file in one operation.
        if (::renameat2(AT_FDCWD, source.constData(), AT_FDCWD, target.constData(), RENAME_NOREPLACE) == 0)
            return path;
        if (errno != EEXIST) {
            error = QString::fromLocal8Bit(std::strerror(errno));
            return {};
        }
    }
}

QString diagnosticOutputDirectory(const DiagnosticSettings& settings)
{
    if (QDir::isAbsolutePath(settings.outputDirectory))
        return QDir::cleanPath(settings.outputDirectory);
    const auto documents = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
    const QDir root(documents.isEmpty() ? QDir::homePath() : documents);
    return root.absoluteFilePath(u"Linux Hardware Monitor"_s);
}

QString diagnosticOutputError(const QString& directory, const QString& reason)
{
    return QCoreApplication::translate("DiagnosticOutput",
        "Could not save diagnostic results in %1.\n%2\nChoose another folder in Diagnostics.").arg(directory, reason);
}

QString prepareDiagnosticOutputDirectory(const QString& directory)
{
    if (!QDir::isAbsolutePath(directory))
        return diagnosticOutputError(directory,
            QCoreApplication::translate("DiagnosticOutput", "The folder path must be absolute."));
    if (!QDir().mkpath(directory))
        return diagnosticOutputError(directory,
            QCoreApplication::translate("DiagnosticOutput", "Could not create or access the folder."));
    QTemporaryFile probe(QDir(directory).filePath(u".lhm-write-check.XXXXXX"_s));
    if (!probe.open() || probe.write("\n", 1) != 1 || !probe.flush())
        return diagnosticOutputError(directory, probe.errorString());
    return {};
}
}
