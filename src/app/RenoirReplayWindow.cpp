#include "app/RenoirReplayWindow.h"
#include "app/Application.h"

#include "app/DiagnosticReport.h"
#include "app/RenoirReplayArchive.h"
#include "models/SensorModelCoordinator.h"
#include "models/SensorTreeModel.h"
#include "sensors/RenoirPmReplaySource.h"
#include "sensors/RenoirPmTable.h"
#include "sensors/SensorSourceManager.h"
#include "ui/MonitoringStatus.h"
#include "ui/SensorPanelLayout.h"
#include "ui/SensorTreeView.h"
#include "ui/UiTheme.h"

#include <QApplication>
#include <QFileDialog>
#include <QJsonArray>
#include <QJsonObject>
#include <QLabel>
#include <QMainWindow>
#include <QMessageBox>
#include <QPushButton>
#include <QStatusBar>
#include <QTimer>
#include <memory>
#include <utility>

namespace lhm {
namespace {
using namespace Qt::StringLiterals;
using namespace std::chrono_literals;

QString readingState(SensorStatus status)
{
    switch (status) {
    case SensorStatus::Fresh: return u"fresh"_s;
    case SensorStatus::Stale: return u"stale"_s;
    case SensorStatus::Unavailable: return u"unavailable"_s;
    case SensorStatus::Error: return u"error"_s;
    }
    Q_UNREACHABLE_RETURN({});
}

QJsonArray modelRows(const SensorTreeModel& model)
{
    QJsonArray rows;
    QModelIndexList parents{QModelIndex{}};
    while (!parents.isEmpty()) {
        const auto parent = parents.takeFirst();
        for (int row = 0; row < model.rowCount(parent); ++row) {
            const auto index = model.index(row, SensorTreeModel::Sensor, parent);
            if (model.hasChildren(index)) {
                parents.append(index);
                continue;
            }
            const auto* reading = model.currentReading(index);
            if (!reading)
                continue;
            const auto id = index.data(SensorTreeModel::SensorIdRole).value<SensorId>();
            rows.append(QJsonObject{
                {u"sensor_id"_s, QJsonArray{id.source, id.component, id.channel, id.quantity}},
                {u"name"_s, index.data(Qt::DisplayRole).toString()},
                {u"unit"_s, reading->unit},
                {u"status"_s, readingState(reading->status)},
                {u"reason"_s, MonitoringStatus::reasonCode(reading->availabilityReason)},
                {u"value"_s, reading->value ? QJsonValue(*reading->value) : QJsonValue(QJsonValue::Null)}});
        }
    }
    return rows;
}

QString replayText(const char* source)
{
    return QCoreApplication::translate("RenoirPmReplay", source);
}

bool saveReport(const QString& path, const RenoirReplayArchive& archive, const QJsonArray& frames)
{
    const QJsonObject report{
        {u"schema_version"_s, 1}, {u"mode"_s, u"archive_replay"_s},
        {u"application_version"_s, applicationBuildVersion()},
        {u"source"_s, telemetry::renoirPmReplaySourceId.toString()}, {u"source_origin"_s, archive.sourceOrigin},
        {u"source_sha256"_s, archive.sourceSha256}, {u"abi"_s, u"hwinfo_snapshot"_s},
        {u"pm_id"_s, u"0x00370005"_s}, {u"live_transport"_s, u"NO_SAFE_ROUTE"_s},
        {u"board"_s, archive.board}, {u"bios"_s, archive.bios.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(archive.bios)},
        {u"time_basis"_s, u"replay_delivery"_s}, {u"exact_format_bytes"_s, QJsonValue(QJsonValue::Null)},
        {u"frames"_s, frames}};
    const DiagnosticReport output{.json = QJsonDocument(report).toJson(), .issues = {}};
    return output.save(path);
}
}

int runRenoirReplay(QApplication& application, const RenoirReplayArchive& archive, const QString& reportPath)
{
    if (archive.frames.isEmpty())
        return 1;

    QList<RenoirPmReplayFrame> input;
    input.reserve(archive.frames.size());
    for (const auto& frame : archive.frames) {
        input.append({smu::renoirPmTableId, 1, static_cast<quint64>(input.size() + 1), frame.bytes});
    }

    SensorTreeModel model;
    SensorSourceManager manager;
    SensorModelCoordinator coordinator(manager, model);
    const auto interval = reportPath.isEmpty() ? 700ms : 60ms;
    if (!manager.registerSource(std::make_unique<RenoirPmReplaySource>(std::move(input), interval))) {
        qCritical("Could not register the archive replay source.");
        return 1;
    }

    const auto theme = UiTheme::resolve(InterfaceTheme::System);
    QMainWindow window;
    window.setObjectName(u"renoirPmReplayWindow"_s);
    const auto caption = replayText(QT_TRANSLATE_NOOP("RenoirPmReplay", "Archive replay"));
    window.setWindowTitle(u"Linux Hardware Monitor %1 — %2"_s.arg(applicationBuildVersion(), caption));
    auto* table = new SensorPanelLayout(&model, &window);
    for (int panel = 0; panel < table->count(); ++panel)
        static_cast<SensorTreeView*>(table->widget(panel))->setTheme(theme);
    window.setCentralWidget(table);
    window.resize(840, 580);

    auto* progress = new QLabel(caption, &window);
    progress->setObjectName(u"renoirPmReplayProgress"_s);
    window.statusBar()->addWidget(progress, 1);
    auto* save = new QPushButton(replayText(QT_TRANSLATE_NOOP("RenoirPmReplay", "Save report…")), &window);
    save->setEnabled(false);
    window.statusBar()->addPermanentWidget(save);

    QJsonArray frames;
    QObject::connect(save, &QPushButton::clicked, &window, [&] {
        const auto path = QFileDialog::getSaveFileName(&window,
            replayText(QT_TRANSLATE_NOOP("RenoirPmReplay", "Save archive replay report")),
            u"lhm-renoir-archive-replay.json"_s, u"JSON (*.json)"_s);
        if (!path.isEmpty() && !saveReport(path, archive, frames))
            QMessageBox::warning(&window, caption,
                replayText(QT_TRANSLATE_NOOP("RenoirPmReplay", "Could not save the archive replay report.")));
    });

    QObject::connect(&manager, &SensorSourceManager::readingsReady, &window, [&](const SensorReadingBatch& batch) {
        if (batch.samples.isEmpty() || !batch.telemetry || !batch.telemetry->renoirPmReplay)
            return;
        const auto& observation = *batch.telemetry->renoirPmReplay;
        const auto expected = static_cast<quint64>(frames.size() + 1);
        if (observation.state != telemetry::RenoirPmReplayState::Fresh
            || observation.pmId != smu::renoirPmTableId || observation.sequence != expected
            || expected > static_cast<quint64>(archive.frames.size())) {
            qCritical("Unexpected archive frame delivered to the model.");
            application.exit(1);
            return;
        }
        const auto rows = modelRows(model);
        if (rows.size() != batch.samples.size()) {
            qCritical("Archive replay readings did not reach the sensor model.");
            application.exit(1);
            return;
        }
        const auto& frame = archive.frames.at(frames.size());
        frames.append(QJsonObject{
            {u"file"_s, frame.file}, {u"sha256"_s, frame.sha256}, {u"payload_bytes"_s, frame.bytes.size()},
            {u"generation"_s, QString::number(observation.generation)},
            {u"sequence"_s, QString::number(observation.sequence)}, {u"rows"_s, rows}});
        progress->setText(replayText(QT_TRANSLATE_NOOP("RenoirPmReplay", "Archive replay · Frame %1 of %2"))
            .arg(frames.size()).arg(archive.frames.size()));
        if (frames.size() != archive.frames.size())
            return;
        save->setEnabled(true);
        if (!reportPath.isEmpty()) {
            const bool written = saveReport(reportPath, archive, frames);
            if (!written)
                qCritical("Could not save the archive replay report.");
            application.exit(written ? 0 : 1);
        }
    });
    QObject::connect(&manager, &SensorSourceManager::sourceError, &window, [&](const SensorSourceError& error) {
        qCritical().noquote() << error.message;
        application.exit(1);
    });

    QTimer timeout;
    if (reportPath.isEmpty()) {
        window.show();
    } else {
        timeout.setSingleShot(true);
        QObject::connect(&timeout, &QTimer::timeout, &window, [&] {
            qCritical("Archive replay report did not receive all frames.");
            application.exit(1);
        });
        timeout.start(5s + interval * archive.frames.size() * 3);
    }
    manager.start();
    const auto result = application.exec();
    manager.stop();
    return result;
}
}
