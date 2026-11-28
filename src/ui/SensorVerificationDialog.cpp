#include "ui/SensorVerificationDialog.h"

#include "app/DiagnosticInventory.h"
#include "ui/DialogTitleBar.h"
#include "ui/SettingsControls.h"
#include "ui/UiTheme.h"

#include <QComboBox>
#include <QDialogButtonBox>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QGridLayout>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QResizeEvent>
#include <QStringConverter>
#include <cmath>
#include <limits>

namespace lhm {
namespace {
using namespace Qt::StringLiterals;

class ReadingSourceLabel final : public QLabel {
public:
    using QLabel::QLabel;

protected:
    void resizeEvent(QResizeEvent* event) override
    {
        QLabel::resizeEvent(event);
        // The grid can first measure the dialog at a wider preferred width.
        // Keep the wrapped source visible at the width actually allocated.
        setMinimumHeight(heightForWidth(event->size().width()));
    }
};

void configurePlainLabel(QLabel& label)
{
    label.setTextFormat(Qt::PlainText);
    label.setWordWrap(true);
    label.setTextInteractionFlags(Qt::TextSelectableByMouse);
}

QLabel* plainLabel(QWidget* parent)
{
    auto* label = new QLabel(parent);
    configurePlainLabel(*label);
    return label;
}

void describe(QWidget& target, const QString& title, const QString& description)
{
    auto body = description.toHtmlEscaped();
    body.replace(u'\n', u"<br>"_s);
    target.setToolTip(u"<qt><b>%1</b><br>%2</qt>"_s.arg(title.toHtmlEscaped(), body));
}

void addComparisonField(QFormLayout& form, QWidget& field, const QString& title, const QString& description)
{
    auto* label = new QLabel(title, form.parentWidget());
    label->setBuddy(&field);
    describe(*label, title, description);
    form.addRow(label, &field);
    form.setAlignment(label, Qt::AlignLeft | Qt::AlignVCenter);
}

QLineEdit* lineEdit(QWidget* parent, QString name)
{
    auto* edit = new QLineEdit(parent);
    edit->setObjectName(std::move(name));
    edit->setMaxLength(512);
    return edit;
}

QString readingText(const QJsonValue& value, const QLocale& locale)
{
    if (value.isDouble()) {
        constexpr auto minimum = std::numeric_limits<qint64>::min();
        const auto integer = value.toInteger(minimum);
        if (integer != minimum)
            return locale.toString(integer);
        return locale.toString(value.toDouble(), 'g', QLocale::FloatingPointShortest);
    }
    if (value.isBool())
        return QString::number(value.toBool());
    if (value.isString())
        return value.toString();
    const auto object = value.toObject();
    if (object.contains(u"uint64"_s))
        return locale.toString(object.value(u"uint64"_s).toString().toULongLong());
    if (object.contains(u"bank_260"_s)) {
        return u"0x260: %1 / 0x264: %2"_s.arg(locale.toString(object.value(u"bank_260"_s).toInt()),
                                             locale.toString(object.value(u"bank_264"_s).toInt()));
    }
    return {};
}
}

SensorVerificationDialog::SensorVerificationDialog(QWidget& parent, const QString& sensorName,
    VerificationCapture current, bool experimental, bool boardInput, std::optional<SensorVerification> previous,
    ReadCurrent readCurrent, Commit commit)
    : QDialog(&parent), m_capture(previous ? previous->capture : current), m_commit(std::move(commit))
{
    setObjectName(u"sensorVerificationDialog"_s);
    setAttribute(Qt::WA_WindowPropagation);
    setWindowTitle(previous ? tr("Edit verification") : tr("Verify sensor"));
    setMinimumWidth(490);
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 12, 0, 0);
    layout->setSpacing(10);
    auto* content = new QVBoxLayout;
    content->setContentsMargins(12, 0, 12, 0);
    content->setSpacing(8);
    layout->addLayout(content);
    auto* snapshot = new SettingsSection(this);
    snapshot->setTitle(tr("LHM reading"));
    auto* snapshotForm = snapshot->createBodyLayout<QGridLayout>();
    snapshotForm->setColumnStretch(1, 1);
    const auto addReadingField = [snapshot, snapshotForm](const QString& title, QLabel* value) {
        const auto row = snapshotForm->rowCount();
        auto* label = new QLabel(title, snapshot);
        snapshotForm->addWidget(label, row, 0, Qt::AlignTop);
        snapshotForm->addWidget(value, row, 1);
    };
    auto* channel = plainLabel(snapshot);
    channel->setText(sensorName);
    addReadingField(tr("Sensor"), channel);
    m_reading = plainLabel(snapshot);
    m_reading->setLayoutDirection(Qt::LeftToRight);
    m_reading->setObjectName(u"verificationReading"_s);
    addReadingField(tr("Value"), m_reading);
    m_timestamp = plainLabel(snapshot);
    addReadingField(tr("Measured at"), m_timestamp);
    m_status = plainLabel(snapshot);
    m_status->setObjectName(u"verificationReadingStatus"_s);
    addReadingField(tr("Reading status"), m_status);
    m_source = new ReadingSourceLabel(snapshot);
    m_source->setLayoutDirection(Qt::LeftToRight);
    configurePlainLabel(*m_source);
    addReadingField(tr("Reading source"), m_source);
    m_currency = plainLabel(snapshot);
    m_currency->setObjectName(u"verificationCurrency"_s);
    snapshotForm->addWidget(m_currency, snapshotForm->rowCount(), 0, 1, 2);
    auto* recheck = new QPushButton(tr("Verify current reading"), snapshot);
    recheck->setObjectName(u"recaptureSensorVerification"_s);
    recheck->setAutoDefault(false);
    recheck->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
    describe(*recheck, recheck->text(), tr("Replaces the reading in the dialog with the latest available LHM reading.\nThen select the comparison result again."));
    recheck->setVisible(bool(readCurrent));
    snapshotForm->addWidget(recheck, snapshotForm->rowCount(), 0, 1, 2, Qt::AlignLeft);
    content->addWidget(snapshot);

    m_comparisonSection = new SettingsSection(this, true);
    m_comparisonSection->setTitle(tr("Compare value"));
    m_comparisonSection->setVisible(experimental);
    m_comparison = m_comparisonSection->checkBox();
    m_comparison->setObjectName(u"verificationComparison"_s);
    auto* comparison = m_comparisonSection->createBodyLayout<QFormLayout>();
    comparison->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    m_result = new SettingsComboBox(comparison->parentWidget());
    m_result->setObjectName(u"verificationResult"_s);
    m_result->addItems({tr("Select result"), tr("Matches the reference"), tr("Differs from the reference")});
    addComparisonField(*comparison, *m_result, tr("Result"), tr("Indicate whether the LHM reading matched the reference value."));
    m_referenceSource = lineEdit(comparison->parentWidget(), u"verificationReferenceSource"_s);
    addComparisonField(*comparison, *m_referenceSource, tr("Reference source"),
        tr("Specify where the reference value came from, for example\nanother application, the BIOS, or a measuring instrument."));
    m_referenceValue = lineEdit(comparison->parentWidget(), u"verificationReferenceValue"_s);
    m_referenceValue->setLayoutDirection(Qt::LeftToRight);
    addComparisonField(*comparison, *m_referenceValue, tr("Reference value"), tr("Enter the value from the reference source."));
    m_referenceUnit = lineEdit(comparison->parentWidget(), u"verificationReferenceUnit"_s);
    m_referenceUnit->setLayoutDirection(Qt::LeftToRight);
    addComparisonField(*comparison, *m_referenceUnit, tr("Reference unit"), tr("Specify the unit in which the reference value was obtained."));
    content->addWidget(m_comparisonSection);

    auto* assignmentSection = new SettingsSection(this, true);
    assignmentSection->setTitle(tr("Confirm board input assignment"));
    assignmentSection->setVisible(boardInput);
    m_assignment = assignmentSection->checkBox();
    m_assignment->setObjectName(u"verificationAssignment"_s);
    auto* assignment = assignmentSection->createBodyLayout<QFormLayout>();
    assignment->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    m_inputLabel = lineEdit(assignment->parentWidget(), u"verificationInputLabel"_s);
    assignment->addRow(tr("Input label"), m_inputLabel);
    m_inputSource = lineEdit(assignment->parentWidget(), u"verificationInputSource"_s);
    assignment->addRow(tr("Confirmation source"), m_inputSource);
    content->addWidget(assignmentSection);

    m_comment = new QPlainTextEdit(this);
    m_comment->setObjectName(u"verificationComment"_s);
    m_comment->setMaximumHeight(65);
    auto* commentLabel = plainLabel(this);
    commentLabel->setText(tr("Comment (optional)"));
    commentLabel->setWordWrap(false);
    commentLabel->setBuddy(m_comment);
    describe(*commentLabel, commentLabel->text(), tr("Describe the test conditions or add an explanation of the result."));
    content->addWidget(commentLabel, 0, Qt::AlignLeft);
    content->addWidget(m_comment);
    auto* logRow = new QHBoxLayout;
    auto* browse = new QPushButton(tr("Attach log…"), this);
    browse->setObjectName(u"attachVerificationLog"_s);
    browse->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
    describe(*browse, browse->text(),
        tr("Attaches a text log to the verification.\nYou can choose whether to include it in the diagnostic report when exporting."));
    m_removeLog = new QPushButton(tr("Remove log"), this);
    for (auto* button : {browse, m_removeLog}) {
        button->setAutoDefault(false);
        logRow->addWidget(button);
    }
    m_logLabel = plainLabel(this);
    logRow->addWidget(m_logLabel, 1);
    content->addLayout(logRow);
    m_error = plainLabel(this);
    m_error->setObjectName(u"verificationError"_s);
    m_error->hide();
    content->addWidget(m_error);

    auto* footer = new QFrame(this);
    footer->setObjectName(u"settingsFooter"_s);
    auto* footerLayout = new QVBoxLayout(footer);
    footerLayout->setContentsMargins(12, 10, 12, 12);
    m_buttons = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Cancel, footer);
    m_save = m_buttons->button(QDialogButtonBox::Save);
    m_save->setObjectName(u"saveSensorVerification"_s);
    footerLayout->addWidget(m_buttons);
    layout->addWidget(footer);
    connect(m_buttons, &QDialogButtonBox::accepted, this, &SensorVerificationDialog::save);
    connect(m_buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(browse, &QPushButton::clicked, this, &SensorVerificationDialog::attachLog);
    connect(m_removeLog, &QPushButton::clicked, this, [this] {
        m_log.clear();
        m_logName.clear();
        m_logLabel->clear();
        m_removeLog->hide();
        m_error->hide();
    });

    const auto defaultUnit = [](const VerificationCapture& capture) {
        return capture.unit.isEmpty() ? u"1"_s : capture.unit;
    };
    m_referenceUnit->setText(defaultUnit(m_capture));
    m_comparison->setChecked(experimental && (previous ? previous->comparison.has_value() : m_capture.canCompare()));
    m_assignment->setChecked(boardInput && (previous ? previous->assignment.has_value() : !experimental));
    if (previous) {
        auto* remove = m_buttons->addButton(tr("Delete verification…"), QDialogButtonBox::DestructiveRole);
        connect(remove, &QPushButton::clicked, this, [this] {
            QMessageBox confirm(QMessageBox::Question, windowTitle(), tr("Delete this saved verification?"),
                                QMessageBox::Yes | QMessageBox::No, this);
            confirm.setPalette(palette());
            if (confirm.exec() != QMessageBox::Yes)
                return;
            if (m_commit(std::nullopt)) {
                accept();
            } else {
                m_error->setText(tr("Could not update the saved verification. Reopen it and try again."));
                m_error->show();
            }
        });
        if (const auto& value = previous->comparison) {
            m_result->setCurrentIndex(value->result == VerificationComparison::Result::Matches ? 1 : 2);
            m_referenceSource->setText(value->source);
            m_referenceValue->setText(readingText(value->value, locale()));
            m_referenceUnit->setText(value->unit);
        }
        if (const auto& input = previous->assignment) {
            m_inputLabel->setText(input->label);
            m_inputSource->setText(input->source);
        }
        m_comment->setPlainText(previous->comment);
        m_log = previous->log;
        m_logName = previous->logName;
    }
    m_logLabel->setText(m_logName);
    m_removeLog->setVisible(!m_log.isEmpty());
    if (readCurrent) {
        connect(recheck, &QPushButton::clicked, this, [this, readCurrent, defaultUnit, experimental] {
            if (auto updated = readCurrent()) {
                m_capture = std::move(*updated);
                m_comparison->setChecked(experimental && m_capture.canCompare());
                m_result->setCurrentIndex(0);
                m_referenceValue->clear();
                m_referenceUnit->setText(defaultUnit(m_capture));
                updateSnapshot(VerificationCurrency::Current);
                m_error->hide();
            } else {
                m_error->setText(tr("The sensor is no longer in the current catalog."));
                m_error->show();
            }
        });
    }
    connect(m_comparison, &QCheckBox::toggled, this, &SensorVerificationDialog::updateSave);
    connect(m_assignment, &QCheckBox::toggled, this, &SensorVerificationDialog::updateSave);
    connect(m_result, &QComboBox::currentIndexChanged, this, &SensorVerificationDialog::updateSave);
    for (auto* field : {m_referenceSource, m_referenceValue, m_referenceUnit, m_inputLabel, m_inputSource})
        connect(field, &QLineEdit::textChanged, this, &SensorVerificationDialog::updateSave);
    installSettingsControlStyle(*this);
    installSettingsModalTitleBar(*this);
    updateSnapshot(previous ? verificationCurrency(m_capture, current) : VerificationCurrency::Current);
    (m_comparison->isEnabled() && m_comparison->isChecked() ? static_cast<QWidget*>(m_result) : m_comment)->setFocus();
}

void SensorVerificationDialog::setTheme(const UiTheme& theme)
{
    setPalette(theme.widgetPalette());
    setStyleSheet(settingsControlStyle(theme));
    m_result->setTheme(theme);
    m_save->setIcon(settingsActionIcon(u"object-select-symbolic"_s, style()->standardIcon(QStyle::SP_DialogOkButton), theme.text));
    m_buttons->button(QDialogButtonBox::Cancel)->setIcon(
        settingsActionIcon(u"window-close-symbolic"_s, style()->standardIcon(QStyle::SP_DialogCancelButton), theme.text));
}

QString SensorVerificationDialog::currencyText(VerificationCurrency currency)
{
    switch (currency) {
    case VerificationCurrency::Current: return {};
    case VerificationCurrency::NeedsReverification: return tr("Needs re-verification");
    case VerificationCurrency::SourceUnavailable: return tr("Current reading method unavailable");
    }
    Q_UNREACHABLE();
}

void SensorVerificationDialog::updateSnapshot(VerificationCurrency currency)
{
    auto value = readingText(m_capture.value, locale());
    if (!value.isEmpty() && !m_capture.unit.isEmpty())
        value += u' ' + m_capture.unit;
    m_reading->setText(value.isEmpty() ? tr("Unavailable") : value);
    const auto measured = m_capture.sampledAt.toLocalTime();
    m_timestamp->setText(measured.isValid()
        ? locale().toString(measured.date(), QLocale::ShortFormat) + u' '
            + locale().toString(measured.time(), u"HH:mm:ss.zzz"_s) : tr("Unknown"));
    QString status;
    switch (m_capture.status) {
    case SensorStatus::Fresh: status = tr("Fresh"); break;
    case SensorStatus::Stale: status = tr("Stale"); break;
    case SensorStatus::Unavailable: status = tr("Unavailable"); break;
    case SensorStatus::Error: status = tr("Read error"); break;
    }
    if (m_capture.status == SensorStatus::Fresh && !m_capture.canCompare())
        status = tr("Fresh · unavailable for value comparison");
    m_status->setText(status);
    QStringList source;
    for (const auto& key : {u"id"_s, u"attribute"_s, u"method_id"_s, u"method_version"_s}) {
        const auto text = m_capture.source.value(key).toString();
        if (!text.isEmpty())
            source.append(text);
    }
    m_source->setText(source.join(u" · "_s));
    if (isVisible())
        m_source->setMinimumHeight(m_source->heightForWidth(m_source->width()));
    m_currency->setText(currencyText(currency));
    m_currency->setVisible(!m_currency->text().isEmpty());
    m_comparisonSection->setEnabled(m_capture.canCompare());
    updateSave();
}

QJsonValue SensorVerificationDialog::referenceValue() const
{
    const auto text = m_referenceValue->text().trimmed();
    bool ok = false;
    const auto nonnegative = locale().toULongLong(text, &ok);
    if (ok)
        return diagnostics::unsignedValue(nonnegative);
    const auto number = locale().toDouble(text, &ok);
    return ok && std::isfinite(number) ? QJsonValue(number) : QJsonValue(QJsonValue::Null);
}

void SensorVerificationDialog::updateSave()
{
    const bool compare = m_comparison->isEnabled() && m_comparison->isChecked() && m_comparison->isVisibleTo(this);
    const bool assign = m_assignment->isChecked() && m_assignment->isVisibleTo(this);
    m_save->setEnabled((compare || assign)
        && (!compare || (m_result->currentIndex() > 0 && !m_referenceSource->text().trimmed().isEmpty()
            && !referenceValue().isNull() && !m_referenceUnit->text().trimmed().isEmpty()))
        && (!assign || (!m_inputLabel->text().trimmed().isEmpty() && !m_inputSource->text().trimmed().isEmpty())));
}

void SensorVerificationDialog::attachLog()
{
    QFileDialog chooser(this, tr("Attach text log"));
    chooser.setFileMode(QFileDialog::ExistingFile);
    chooser.setPalette(palette());
    if (chooser.exec() != QDialog::Accepted)
        return;
    const auto path = chooser.selectedFiles().value(0);
    if (path.isEmpty())
        return;
    QFile file(path);
    QStringDecoder decoder(QStringDecoder::Utf8, QStringConverter::Flag::Stateless);
    if (file.open(QIODevice::ReadOnly)) {
        const auto bytes = file.read(verificationLogLimit + 1);
        const QString log = decoder.decode(bytes);
        if (file.error() == QFileDevice::NoError && !log.isEmpty() && !log.contains(QChar::Null)
            && bytes.size() <= verificationLogLimit && !decoder.hasError()) {
            m_log = log;
            m_logName = QFileInfo(path).fileName();
            m_logLabel->setText(m_logName);
            m_removeLog->show();
            m_error->hide();
            return;
        }
    }
    m_error->setText(tr("Choose a non-empty UTF-8 text log up to 1 MiB."));
    m_error->show();
}

void SensorVerificationDialog::save()
{
    if (!m_save->isEnabled())
        return;
    SensorVerification mark{m_capture, {}, {}, m_comment->toPlainText().trimmed(), m_log, m_logName};
    if (m_comparison->isEnabled() && m_comparison->isChecked() && m_comparison->isVisibleTo(this)) {
        using enum VerificationComparison::Result;
        mark.comparison = VerificationComparison{m_result->currentIndex() == 1 ? Matches : Differs,
            m_referenceSource->text().trimmed(), referenceValue(), m_referenceUnit->text().trimmed()};
    }
    if (m_assignment->isChecked() && m_assignment->isVisibleTo(this))
        mark.assignment = VerificationAssignment{m_inputLabel->text().trimmed(), m_inputSource->text().trimmed()};
    if (m_commit(mark)) {
        accept();
    } else {
        m_error->setText(tr("Could not update the saved verification. Reopen it and try again."));
        m_error->show();
    }
}
}
