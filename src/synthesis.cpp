#include "synthesis.h"
#include "engine.h"
#include "jobs.h"
#include "ui.h"
#include "scriptlines.h"
#include "workspacepaths.h"

#include <QAudioOutput>
#include <QCheckBox>
#include <QComboBox>
#include <QCryptographicHash>
#include <QDesktopServices>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QGridLayout>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QMap>
#include <QMediaPlayer>
#include <QMenu>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPromise>
#include <QPushButton>
#include <QSaveFile>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QSqlError>
#include <QSqlQuery>
#include <QStorageInfo>
#include <QTemporaryFile>
#include <QUuid>
#include <QtConcurrentRun>
#include <memory>
#include <stdexcept>
#include <utility>

namespace ez {
namespace {

const auto languages = synthesisLanguages();
const QStringList splits{QStringLiteral("不切"), QStringLiteral("凑四句一切"), QStringLiteral("凑50字一切"),
    QStringLiteral("按中文句号。切"), QStringLiteral("按英文句号.切"), QStringLiteral("按标点符号切")};
constexpr auto defaultSplit = 1;
constexpr auto defaultTopK = 15;
constexpr auto defaultTopP = 1.0;
constexpr auto defaultTemperature = 1.0;
constexpr auto voiceSettingsRole = Qt::UserRole + 1;

QString supportedLanguage(const QString &language)
{
    return languages.contains(language) ? language : languages.constFirst();
}

QStringList synthesisLines(const QString &text)
{
    QStringList lines;
    for (const auto &line : text.split('\n', Qt::SkipEmptyParts)) {
        const auto trimmed = line.trimmed();
        if (!trimmed.isEmpty())
            lines.append(trimmed);
    }
    return lines;
}

void execute(QSqlQuery &query)
{
    if (!query.exec())
        throw std::runtime_error(query.lastError().text().toStdString());
}

struct PendingVoiceFiles {
    QStringList paths;

    ~PendingVoiceFiles()
    {
        for (const auto &path : paths)
            QFile::remove(path);
    }
};

QString storeFile(const QString &path, const QString &directory, QPromise<QJsonObject> &promise,
                  PendingVoiceFiles &pending)
{
    QFile source(checkedPath(path));
    if (!source.open(QIODevice::ReadOnly) || source.size() <= 0)
        throw std::runtime_error(QStringLiteral("无法读取文件：%1").arg(path).toStdString());
    const auto parent = checkedPath(directory);
    if (!QDir().mkpath(parent))
        throw std::runtime_error(QStringLiteral("无法创建素材目录").toStdString());

    QTemporaryFile temporary(parent + "/.import-XXXXXX");
    if (!temporary.open())
        throw std::runtime_error(temporary.errorString().toStdString());
    QCryptographicHash digest(QCryptographicHash::Sha256);
    for (;;) {
        if (promise.isCanceled())
            return {};
        const auto block = source.read(1024 * 1024);
        if (source.error() != QFileDevice::NoError)
            throw std::runtime_error(source.errorString().toStdString());
        if (block.isEmpty())
            break;
        digest.addData(block);
        if (temporary.write(block) != block.size())
            throw std::runtime_error(temporary.errorString().toStdString());
    }
    const auto target = checkedPath(parent + "/" + QString::fromLatin1(digest.result().toHex())
        + "." + QFileInfo(path).suffix().toLower());
    if (!temporary.flush())
        throw std::runtime_error(temporary.errorString().toStdString());
    const QFileInfo existing(target);
    if (existing.exists()) {
        if (!existing.isFile() || existing.size() != temporary.size())
            throw std::runtime_error(QStringLiteral("素材库中已有同名条目，无法保存文件：%1")
                .arg(QDir::toNativeSeparators(target)).toStdString());
    } else {
        if (!temporary.rename(target))
            throw std::runtime_error(temporary.errorString().toStdString());
        temporary.setAutoRemove(false);
        pending.paths.append(target);
    }
    return target;
}

void validateVoiceFile(const QString &path, const QStringList &extensions, const QString &label)
{
    if (path.isEmpty() || !extensions.contains(QFileInfo(path).suffix().toLower()))
        throw std::runtime_error(QStringLiteral("请选择有效的%1（%2）。").arg(label, extensions.join(" / ")).toStdString());
    QFile file(checkedPath(path));
    if (!QFileInfo(file).isFile() || !file.open(QIODevice::ReadOnly) || file.size() <= 0)
        throw std::runtime_error(QStringLiteral("无法读取%1：%2").arg(label, QDir::toNativeSeparators(path)).toStdString());
    if (QFileInfo(file).suffix().compare("wav", Qt::CaseInsensitive) == 0) {
        const auto header = file.read(12);
        if (header.mid(8) != "WAVE" || (header.left(4) != "RIFF" && header.left(4) != "RF64"
            && header.left(4) != "RIFX" && header.left(4) != "BW64"))
            throw std::runtime_error(QStringLiteral("参考音频的 WAV 文件头无效，请重新选择。").toStdString());
    }
}

class VoiceImportDialog final : public QDialog {
public:
    using QDialog::QDialog;
    std::function<void()> cancelImport;

    void reject() override
    {
        if (cancelImport)
            cancelImport();
        else
            QDialog::reject();
    }
};

QLineEdit *fileRow(QFormLayout *form, const QString &title, const QString &filter,
                   const QString &initial, QWidget *parent)
{
    auto *row = new QHBoxLayout;
    auto *path = new QLineEdit(initial, parent);
    auto *select = new QPushButton(QStringLiteral("选择文件"), parent);
    row->addWidget(path, 1);
    row->addWidget(select);
    form->addRow(title, row);
    QObject::connect(select, &QPushButton::clicked, parent, [parent, title, filter, path] {
        const auto chosen = QFileDialog::getOpenFileName(parent, title, {}, filter);
        if (!chosen.isEmpty())
            path->setText(chosen);
    });
    return path;
}

}

SynthesisPanel::SynthesisPanel(QString root, TaskScheduler &scheduler, std::function<QString()> launcher,
                               QWidget *parent)
    : QWidget(parent), root_(std::move(root)), scheduler_(scheduler), launcher_(std::move(launcher))
{
    QSqlQuery query;
    query.prepare("CREATE TABLE IF NOT EXISTS voices ("
                  "id TEXT PRIMARY KEY, name TEXT NOT NULL, settings BLOB NOT NULL)");
    execute(query);

    auto *layout = new QVBoxLayout(this);
    auto *header = ui::pageHeader(layout, this, QStringLiteral("语音合成"));
    auto *import = new QPushButton(QStringLiteral("导入声音"), this);
    header->addWidget(import);
    auto *voiceCard = new QWidget(this);
    voiceCard->setObjectName("toolbar");
    auto *selectors = new QGridLayout(voiceCard);
    selectors->setContentsMargins(14, 10, 14, 12);
    selectors->setHorizontalSpacing(12);
    selectors->setVerticalSpacing(5);
    const auto voiceField = [selectors, voiceCard](int column, const QString &title, QWidget *control) {
        auto *label = new QLabel(title, voiceCard);
        label->setObjectName("fieldLabel");
        label->setBuddy(control);
        selectors->addWidget(label, 0, column);
        selectors->addWidget(control, 1, column);
    };
    family_ = new QComboBox(voiceCard);
    family_->setPlaceholderText(QStringLiteral("无可选家族"));
    family_->setAccessibleName(QStringLiteral("合成模型家族"));
    voiceField(0, QStringLiteral("模型家族"), family_);
    voices_ = new QComboBox(voiceCard);
    voices_->setPlaceholderText(QStringLiteral("先导入一个声音"));
    voices_->setAccessibleName(QStringLiteral("声音预设"));
    ui::fitComboBox(voices_, 12);
    voiceField(1, QStringLiteral("声音预设"), voices_);
    selectors->setColumnStretch(1, 1);
    language_ = new QComboBox(voiceCard);
    language_->addItems(languages);
    language_->setAccessibleName(QStringLiteral("台词语言"));
    voiceField(2, QStringLiteral("台词语言"), language_);
    connect(voices_, &QComboBox::currentIndexChanged, this, [this] {
        rememberedVoice_ = voices_->currentData().toString();
        applyVoiceDefaults();
        refreshVoiceCompatibility();
    });
    connect(family_, &QComboBox::currentTextChanged, this, [this](const QString &family) {
        rememberedFamily_ = family;
        rememberedVoice_.clear();
        refreshEngineSelection();
    });
    layout->addWidget(voiceCard);
    auto *compatibility = new QHBoxLayout;
    compatibilityStatus_ = ui::hint({}, this);
    compatibility->addWidget(compatibilityStatus_, 1);
    compatibilityActions_ = new ui::EngineCompatibilityActions(this, [this] { emit engineDetailsRequested(); },
        [this] { emit engineRecheckRequested(); }, [this] { emit engineSwitchRequested(); },
        [this] { emit engineAdaptationRequested(); });
    compatibility->addWidget(compatibilityActions_, 0, Qt::AlignVCenter);
    layout->addLayout(compatibility);

    auto *editorTools = new QHBoxLayout;
    editorTools->addWidget(ui::sectionTitle(QStringLiteral("台词"), this), 1);
    auto *script = new QPushButton(QStringLiteral("台词表"), this);
    script->setObjectName("quiet");
    script->setProperty("menuButton", true);
    auto *scriptMenu = new QMenu(script);
    auto *openScript = scriptMenu->addAction(QStringLiteral("打开台词表"));
    auto *toScript = scriptMenu->addAction(QStringLiteral("文本转为台词表"));
    script->setMenu(scriptMenu);
    editorTools->addWidget(script);
    advanced_ = new QPushButton(QStringLiteral("高级参数"), this);
    advanced_->setObjectName("quiet");
    advanced_->setCheckable(true);
    editorTools->addWidget(advanced_);
    layout->addLayout(editorTools);
    text_ = new QPlainTextEdit(this);
    text_->setObjectName("scriptEditor");
    text_->setAccessibleName(QStringLiteral("合成台词"));
    text_->setPlaceholderText(QStringLiteral("输入要合成的台词…"));
    layout->addWidget(text_, 1);
    batch_ = new QCheckBox(QStringLiteral("按行生成"), this);
    batch_->setToolTip(QStringLiteral("为每一行台词生成一条音频。"));
    auto *lineCount = ui::hint({}, this);
    lineCount->setObjectName("batchLineCount");
    lineCount->setWordWrap(false);
    auto *advancedPanel = new QWidget(this);
    advancedPanel->setObjectName("card");
    auto *advancedLayout = new QGridLayout(advancedPanel);
    advancedLayout->setContentsMargins(11, 8, 11, 8);
    advancedLayout->setHorizontalSpacing(12);
    advancedLayout->setVerticalSpacing(8);
    const auto field = [advancedLayout, advancedPanel](int row, int column, const QString &name, QWidget *control) {
        auto *label = new QLabel(name, advancedPanel);
        label->setObjectName("fieldLabel");
        label->setBuddy(control);
        control->setAccessibleName(name);
        advancedLayout->addWidget(label, row, 2 * column);
        advancedLayout->addWidget(control, row, 2 * column + 1);
        advancedLayout->setColumnStretch(2 * column + 1, 1);
    };
    split_ = new QComboBox(advancedPanel);
    split_->addItems(splits);
    split_->setCurrentIndex(defaultSplit);
    field(0, 0, QStringLiteral("切句"), split_);
    speed_ = new QDoubleSpinBox(advancedPanel);
    speed_->setRange(0.60, 1.65);
    speed_->setSingleStep(0.05);
    speed_->setValue(1);
    field(0, 1, QStringLiteral("语速"), speed_);
    seed_ = new QLineEdit(advancedPanel);
    seed_->setPlaceholderText(QStringLiteral("留空为随机"));
    seed_->setMaxLength(10);
    field(0, 2, QStringLiteral("种子"), seed_);
    topK_ = new QSpinBox(advancedPanel);
    topK_->setRange(1, 100);
    topK_->setValue(defaultTopK);
    topK_->setToolTip(QStringLiteral("每步采样最多考虑的候选数。"));
    field(1, 0, QStringLiteral("Top K"), topK_);
    topP_ = new QDoubleSpinBox(advancedPanel);
    topP_->setRange(0.0, 1.0);
    topP_->setSingleStep(0.05);
    topP_->setValue(defaultTopP);
    topP_->setToolTip(QStringLiteral("控制每步采样考虑的候选累计概率。"));
    field(1, 1, QStringLiteral("Top P"), topP_);
    temperature_ = new QDoubleSpinBox(advancedPanel);
    temperature_->setRange(0.05, 1.0);
    temperature_->setSingleStep(0.05);
    temperature_->setValue(defaultTemperature);
    temperature_->setToolTip(QStringLiteral("较低温度倾向于选择概率较高的候选。"));
    field(1, 2, QStringLiteral("温度"), temperature_);
    saveDefaults_ = new QPushButton(QStringLiteral("保存为此声音的默认参数"), advancedPanel);
    saveDefaults_->setEnabled(false);
    saveDefaults_->setToolTip(QStringLiteral("保存当前台词语言、切句、语速、种子与采样参数。"));
    advancedLayout->addWidget(saveDefaults_, 2, 0, 1, 6, Qt::AlignRight);
    connect(saveDefaults_, &QPushButton::clicked, this, &SynthesisPanel::saveVoiceDefaults);
    layout->insertWidget(layout->indexOf(text_), advancedPanel);
    advancedPanel->hide();
    connect(advanced_, &QPushButton::toggled, advancedPanel, &QWidget::setVisible);
    connect(advanced_, &QPushButton::toggled, this, [this](bool open) {
        advanced_->setText(open ? QStringLiteral("收起高级参数") : QStringLiteral("高级参数"));
    });

    auto *actions = new QHBoxLayout;
    lineCount_ = lineCount;
    generate_ = new QPushButton(QStringLiteral("生成语音"), this);
    generate_->setObjectName("primary");
    updateGenerateButton();
    connect(batch_, &QCheckBox::toggled, this, &SynthesisPanel::updateGenerateButton);
    connect(text_, &QPlainTextEdit::textChanged, this, &SynthesisPanel::updateGenerateButton);
    play_ = new QPushButton(QStringLiteral("播放"), this);
    export_ = new QPushButton(QStringLiteral("另存 WAV"), this);
    folder_ = new QPushButton(QStringLiteral("所在目录"), this);
    play_->setEnabled(false);
    export_->setEnabled(false);
    folder_->setEnabled(false);
    actions->addWidget(generate_);
    actions->addSpacing(6);
    actions->addWidget(batch_);
    actions->addWidget(lineCount);
    const auto showScript = [this](const QStringList &lines) {
        try {
            editScriptLines(this, scheduler_, launcher_(), voices_->currentData().toString(), lines,
                [this](const QString &audio) { playAudio(audio); });
        } catch (const std::exception &error) {
            status_->setText(QString::fromUtf8(error.what()));
        }
    };
    connect(openScript, &QAction::triggered, this, [showScript] { showScript({}); });
    connect(toScript, &QAction::triggered, this, [this, showScript] { showScript(synthesisLines(text_->toPlainText())); });
    actions->addStretch(1);
    outputActions_ = new QWidget(this);
    auto *output = new QHBoxLayout(outputActions_);
    output->setContentsMargins(0, 0, 0, 0);
    output->addWidget(play_);
    output->addWidget(export_);
    output->addWidget(folder_);
    outputActions_->hide();
    actions->addWidget(outputActions_);
    layout->addLayout(actions);

    auto *batchControls = new QHBoxLayout;
    batchSummary_ = ui::hint({}, this);
    batchSummary_->setObjectName("stageHint");
    viewBatch_ = new QPushButton(QStringLiteral("查看本批任务"), this);
    batchControls->addWidget(batchSummary_, 1);
    batchControls->addWidget(viewBatch_);
    layout->addLayout(batchControls);
    batchSummary_->hide();
    viewBatch_->hide();
    connect(viewBatch_, &QPushButton::clicked, this, [this] { emit viewBatchRequested(submittedBatch_); });

    status_ = ui::hint({}, this);
    status_->setObjectName("synthesisStatus");
    layout->addWidget(status_);
    player_ = new QMediaPlayer(this);
    player_->setAudioOutput(new QAudioOutput(player_));
    connect(import, &QPushButton::clicked, this, [this] { importVoice(); });
    connect(generate_, &QPushButton::clicked, this, &SynthesisPanel::generate);
    connect(language_, &QComboBox::currentTextChanged, this, &SynthesisPanel::refreshVoiceCompatibility);
    connect(&scheduler_.compatibility(), &CompatibilityRegistry::changed, this, &SynthesisPanel::refreshEngineSelection);
    connect(&scheduler_, &TaskScheduler::completed, this, &SynthesisPanel::receiveAudio);
    connect(&scheduler_, &TaskScheduler::changed, this, &SynthesisPanel::refreshSubmission);
    connect(play_, &QPushButton::clicked, this, [this] {
        if (player_->playbackState() == QMediaPlayer::PlayingState)
            player_->pause();
        else
            player_->play();
    });
    connect(folder_, &QPushButton::clicked, this, [this] {
        try {
            const auto parent = QFileInfo(checkedPath(audio_)).absolutePath();
            if (!QFileInfo(parent).isDir() || !QDesktopServices::openUrl(QUrl::fromLocalFile(parent)))
                status_->setText(QStringLiteral("无法打开音频所在目录"));
        } catch (const std::exception &error) {
            status_->setText(QString::fromUtf8(error.what()));
        }
    });
    connect(player_, &QMediaPlayer::playbackStateChanged, this, [this](QMediaPlayer::PlaybackState state) {
        play_->setText(state == QMediaPlayer::PlayingState ? QStringLiteral("暂停") : QStringLiteral("播放"));
    });
    connect(export_, &QPushButton::clicked, this, [this] {
        if (exporter_.isRunning())
            return;
        const auto audio = audio_;
        auto target = QFileDialog::getSaveFileName(this, QStringLiteral("另存 WAV"),
                                                  QFileInfo(audio).fileName(), "WAV (*.wav)");
        if (target.isEmpty())
            return;
        if (!target.endsWith(".wav", Qt::CaseInsensitive))
            target += ".wav";
        export_->setText(QStringLiteral("正在另存…"));
        export_->setEnabled(false);
        exporter_.setFuture(QtConcurrent::run([audio, target](QPromise<QString> &promise) {
            try {
                QFile source(checkedPath(audio));
                QSaveFile output(checkedPath(target));
                if (source.fileName().compare(output.fileName(), Qt::CaseInsensitive) == 0)
                    throw std::runtime_error(QStringLiteral("请选择其他路径，当前 WAV 已在该位置").toStdString());
                if (!source.open(QIODevice::ReadOnly) || !output.open(QIODevice::WriteOnly))
                    throw std::runtime_error(QStringLiteral("无法读取音频或写入目标文件").toStdString());
                while (!promise.isCanceled() && !source.atEnd()) {
                    const auto chunk = source.read(1024 * 1024);
                    if (source.error() != QFileDevice::NoError || output.write(chunk) != chunk.size())
                        throw std::runtime_error(QStringLiteral("写入中断，请检查磁盘空间").toStdString());
                }
                source.close();
                if (!promise.isCanceled()) {
                    if (!output.commit())
                        throw std::runtime_error(output.errorString().toStdString());
                    promise.addResult(QStringLiteral("WAV 已保存到 %1").arg(QDir::toNativeSeparators(target)));
                }
            } catch (const std::exception &error) {
                promise.addResult(QString::fromUtf8(error.what()));
            }
        }));
    });
    connect(&exporter_, &QFutureWatcher<QString>::finished, this, [this] {
        export_->setText(QStringLiteral("另存 WAV"));
        export_->setEnabled(!audio_.isEmpty());
        if (!exporter_.isCanceled())
            status_->setText(exporter_.result());
    });
    refreshVoices();
}

SynthesisPanel::~SynthesisPanel()
{
    importer_.waitForFinished();
    exporter_.cancel();
    exporter_.waitForFinished();
}

void SynthesisPanel::playAudio(const QString &path)
{
    audio_ = checkedPath(path);
    if (!QFileInfo(audio_).isFile())
        throw std::runtime_error(QStringLiteral("历史音频文件已移动或删除").toStdString());
    player_->setSource(QUrl::fromLocalFile(audio_));
    outputActions_->show();
    play_->setEnabled(true);
    play_->setToolTip({});
    export_->setEnabled(!exporter_.isRunning());
    folder_->setEnabled(true);
    player_->play();
}

void SynthesisPanel::loadRequest(const QJsonObject &request)
{
    const auto voice = request.value("voice_id").toString();
    if (!voice.isEmpty())
        refreshVoices(voice);
    text_->setPlainText(request.value("text").toString());
    language_->setCurrentText(supportedLanguage(request.value("language").toString()));
    applySynthesisOptions(request);
    if (split_->currentIndex() != defaultSplit || speed_->value() != 1 || !seed_->text().isEmpty()
        || topK_->value() != defaultTopK || topP_->value() != defaultTopP || temperature_->value() != defaultTemperature)
        advanced_->setChecked(true);
    batch_->setChecked(false);
}

void SynthesisPanel::applySynthesisOptions(const QJsonObject &options)
{
    speed_->setValue(options.value("speed").toDouble(1));
    const auto split = split_->findText(options.value("split").toString());
    split_->setCurrentIndex(split < 0 ? defaultSplit : split);
    topK_->setValue(options.value("top_k").toInt(defaultTopK));
    topP_->setValue(options.value("top_p").toDouble(defaultTopP));
    temperature_->setValue(options.value("temperature").toDouble(defaultTemperature));
    const auto seed = options.value("seed").toInteger(-1);
    seed_->setText(seed < 0 ? QString() : QString::number(seed));
}

void SynthesisPanel::applyVoiceDefaults()
{
    const auto settings = voices_->currentData(voiceSettingsRole).toJsonObject();
    language_->setCurrentText(supportedLanguage(settings.value("default_language").toString()));
    applySynthesisOptions(settings);
    saveDefaults_->setEnabled(!voices_->currentData().toString().isEmpty());
}

void SynthesisPanel::refreshVoices(const QString &selected)
{
    const auto previous = voices_->currentData().toString();
    if (!selected.isEmpty())
        rememberedVoice_ = selected;
    QSqlQuery query("SELECT id,name,settings FROM voices ORDER BY name");
    if (query.lastError().isValid())
        throw std::runtime_error(query.lastError().text().toStdString());
    const auto launcher = launcher_();
    const auto installation = scheduler_.compatibility().inspect(launcher);
    const auto families = installation.families({"synthesize"});
    struct Preset {
        QString id;
        QString name;
        QJsonObject settings;
    };
    QList<Preset> presets;
    while (query.next()) {
        const auto id = query.value(0).toString();
        auto settings = readWorkspaceRecord(query.value(2).toByteArray());
        if (id == rememberedVoice_)
            rememberedFamily_ = settings.value("family").toString();
        presets.append({id, query.value(1).toString(), std::move(settings)});
    }
    const QSignalBlocker familyBlock(family_);
    family_->clear();
    family_->addItems(families);
    const auto preferred = family_->findText(rememberedFamily_);
    int familyIndex = preferred;
    if (familyIndex < 0 && rememberedVoice_.isEmpty()) {
        for (const auto &preset : presets) {
            familyIndex = family_->findText(preset.settings.value("family").toString());
            if (familyIndex >= 0)
                break;
        }
        if (familyIndex < 0 && !families.isEmpty())
            familyIndex = 0;
    }
    family_->setCurrentIndex(familyIndex);
    const QSignalBlocker block(voices_);
    voices_->clear();
    for (const auto &[id, name, settings] : presets) {
        if (settings.value("family") != family_->currentText())
            continue;
        voices_->addItem(name, id);
        voices_->setItemData(voices_->count() - 1, settings, voiceSettingsRole);
    }
    const int index = voices_->findData(rememberedVoice_);
    voices_->setCurrentIndex(index >= 0 ? index : (voices_->count() ? 0 : -1));
    if (voices_->currentIndex() >= 0)
        rememberedVoice_ = voices_->currentData().toString();
    if (previous != voices_->currentData().toString())
        applyVoiceDefaults();
    refreshVoiceCompatibility();
}

void SynthesisPanel::refreshEngineSelection()
{
    try {
        refreshVoices();
    } catch (const std::exception &error) {
        status_->setText(QString::fromUtf8(error.what()));
    }
}

void SynthesisPanel::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    refreshEngineSelection();
}

void SynthesisPanel::refreshVoiceCompatibility()
{
    const auto installation = scheduler_.compatibility().inspect(launcher_());
    auto combined = voices_->currentData(voiceSettingsRole).toJsonObject();
    auto action = CompatibilityAction::None;
    QString verified;
    voiceIssue_.clear();
    if (!combined.isEmpty()) {
        const auto language = language_->currentText();
        const auto family = combined.value("family").toString();
        combined["language"] = language;
        voiceIssue_ = scheduler_.voiceIssue(installation, combined);
        const auto check = installation.check("synthesize", family, language);
        if (!voiceIssue_.isEmpty())
            action = check.action == CompatibilityAction::None ? CompatibilityAction::Recheck : check.action;
        else if (installation.locallyVerified("synthesize", family, language))
            verified = QStringLiteral("本机已验证 · %1 · %2").arg(family, language);
    } else if (family_->currentIndex() < 0) {
        const auto family = rememberedFamily_.isEmpty() ? adapterFamilies().constFirst() : rememberedFamily_;
        const auto check = installation.check("synthesize", family, language_->currentText());
        voiceIssue_ = check.message;
        action = check.action;
        if (!rememberedVoice_.isEmpty() && !voiceIssue_.isEmpty())
            voiceIssue_ = QStringLiteral("所选声音属于 %1。%2").arg(family, voiceIssue_);
    }
    compatibilityStatus_->setText(voiceIssue_.isEmpty() ? verified : voiceIssue_);
    compatibilityStatus_->setVisible(!compatibilityStatus_->text().isEmpty());
    compatibilityActions_->showAction(action);
    updateGenerateButton();
}

void SynthesisPanel::updateGenerateButton()
{
    const bool batch = batch_->isChecked();
    const auto count = batch ? synthesisLines(text_->toPlainText()).size() : 0;
    lineCount_->setVisible(batch);
    lineCount_->setText(QStringLiteral("%1 条台词，空行会跳过").arg(count));
    generate_->setText(batch ? QStringLiteral("提交批量任务") : QStringLiteral("生成语音"));
    generate_->setEnabled(voices_->currentIndex() >= 0 && voiceIssue_.isEmpty()
                          && (batch ? count > 0 : !text_->toPlainText().trimmed().isEmpty()));
}

QJsonObject SynthesisPanel::selectedVoiceSettings() const
{
    QSqlQuery query;
    query.prepare("SELECT settings FROM voices WHERE id=?");
    query.addBindValue(voices_->currentData().toString());
    execute(query);
    if (!query.next())
        throw std::runtime_error(QStringLiteral("声音预设已不存在").toStdString());
    return readWorkspaceRecord(query.value(0).toByteArray());
}

QJsonObject SynthesisPanel::synthesisOptions() const
{
    const auto seedText = seed_->text().trimmed();
    bool valid = false;
    const auto seed = seedText.toLongLong(&valid);
    if (!seedText.isEmpty() && (!valid || seed < 0 || seed > 4294967295LL))
        throw std::runtime_error(QStringLiteral("随机种子应为 0 至 4294967295").toStdString());
    return {{"speed", speed_->value()}, {"split", split_->currentText()}, {"top_k", topK_->value()},
        {"top_p", topP_->value()}, {"temperature", temperature_->value()}, {"seed", seedText.isEmpty() ? -1LL : seed}};
}

void SynthesisPanel::saveVoiceDefaults()
{
    try {
        auto settings = selectedVoiceSettings();
        const auto options = synthesisOptions();
        for (auto option = options.constBegin(); option != options.constEnd(); ++option)
            settings.insert(option.key(), option.value());
        settings["default_language"] = language_->currentText();
        QSqlQuery query;
        query.prepare("UPDATE voices SET settings=? WHERE id=?");
        query.addBindValue(QJsonDocument(storedWorkspacePaths(settings)).toJson(QJsonDocument::Compact));
        query.addBindValue(voices_->currentData().toString());
        execute(query);
        refreshVoices();
        status_->setText(QStringLiteral("已保存当前声音的默认参数。"));
    } catch (const std::exception &error) {
        status_->setText(QString::fromUtf8(error.what()));
    }
}

void SynthesisPanel::importVoice(QJsonObject defaults)
{
    if (importing_) {
        status_->setText(QStringLiteral("正在导入声音，请稍候"));
        return;
    }
    VoiceImportDialog dialog(this);
    const bool fromTraining = defaults.contains("id");
    const auto launcher = launcher_();
    dialog.setWindowTitle(fromTraining ? QStringLiteral("保存训练声音") : QStringLiteral("导入声音"));
    dialog.resize(650, 430);
    auto *layout = new QVBoxLayout(&dialog);
    auto *fields = new QWidget(&dialog);
    auto *form = new QFormLayout(fields);
    form->setContentsMargins(0, 0, 0, 0);
    layout->addWidget(fields);
    form->addRow(ui::hint(fromTraining
        ? QStringLiteral("核对声音名称和参考片段后保存。")
        : QStringLiteral("选择配套权重，再添加参考录音和对应原文。"), &dialog));
    auto *name = new QLineEdit(defaults.value("name").toString(), &dialog);
    auto *family = new QComboBox(&dialog);
    const auto installation = scheduler_.compatibility().inspect(launcher);
    family->addItems(installation.families({"synthesize"}));
    const auto originalFamily = defaults.value("family").toString();
    if (!originalFamily.isEmpty() && family->findText(originalFamily) < 0 && defaults.contains("id"))
        family->addItem(originalFamily);
    if (!originalFamily.isEmpty())
        family->setCurrentIndex(family->findText(originalFamily));
    form->addRow(QStringLiteral("声音名称"), name);
    form->addRow(QStringLiteral("模型家族"), family);
    auto *familyHint = ui::hint({}, &dialog);
    form->addRow(familyHint);
    const auto showFamilyIssue = [family, familyHint, installation, originalFamily] {
        auto selected = family->currentText();
        if (selected.isEmpty())
            selected = originalFamily.isEmpty() ? adapterFamilies().constFirst() : originalFamily;
        const auto issue = installation.issue("synthesize", selected);
        familyHint->setText(issue);
        familyHint->setVisible(!issue.isEmpty());
    };
    showFamilyIssue();
    connect(family, &QComboBox::currentTextChanged, &dialog, showFamilyIssue);
    auto *gpt = fileRow(form, QStringLiteral("GPT 权重"), "GPT (*.ckpt)", defaults.value("gpt").toString(), &dialog);
    auto *sovits = fileRow(form, QStringLiteral("SoVITS 权重"), "SoVITS (*.pth)", defaults.value("sovits").toString(), &dialog);
    auto *ref = fileRow(form, QStringLiteral("参考音频"), "Audio (*.wav *.flac *.mp3)",
                        defaults.value("reference").toString(), &dialog);
    auto *preview = new QPushButton(QStringLiteral("试听参考音频"), &dialog);
    form->addRow(preview);
    auto *referencePlayer = new QMediaPlayer(&dialog);
    referencePlayer->setAudioOutput(new QAudioOutput(referencePlayer));
    connect(preview, &QPushButton::clicked, &dialog, [referencePlayer, ref, &dialog] {
        if (referencePlayer->playbackState() == QMediaPlayer::PlayingState) {
            referencePlayer->stop();
            return;
        }
        try {
            const auto source = checkedPath(ref->text());
            if (!QFileInfo(source).isFile())
                throw std::runtime_error(QStringLiteral("请选择有效的参考音频").toStdString());
            referencePlayer->setSource(QUrl::fromLocalFile(source));
            referencePlayer->play();
        } catch (const std::exception &error) {
            QMessageBox::warning(&dialog, QStringLiteral("无法试听"), QString::fromUtf8(error.what()));
        }
    });
    auto *prompt = new QPlainTextEdit(defaults.value("prompt").toString(), &dialog);
    prompt->setPlaceholderText(QStringLiteral("填写参考音频中实际说出的内容，推荐 3 至 10 秒的清晰录音"));
    form->addRow(QStringLiteral("参考文本"), prompt);
    auto *lang = new QComboBox(&dialog);
    lang->addItems(languages);
    if (defaults.contains("prompt_language"))
        lang->setCurrentText(defaults.value("prompt_language").toString());
    form->addRow(QStringLiteral("参考语言"), lang);
    auto *target = new QComboBox(&dialog);
    target->addItems(languages);
    target->setCurrentText(supportedLanguage(defaults.value("default_language")
        .toString(defaults.value("prompt_language").toString())));
    form->addRow(QStringLiteral("默认台词语言"), target);
    auto *feedback = ui::hint({}, &dialog);
    feedback->hide();
    layout->addWidget(feedback);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    auto *save = buttons->button(QDialogButtonBox::Ok);
    auto *cancel = buttons->button(QDialogButtonBox::Cancel);
    save->setText(QStringLiteral("保存声音"));
    cancel->setText(QStringLiteral("取消"));
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);

    const auto showFeedback = [feedback](const QString &message) {
        feedback->setText(message);
        feedback->show();
    };
    bool cancelRequested = false;
    std::shared_ptr<PendingVoiceFiles> pending;
    connect(&importer_, &QFutureWatcher<QJsonObject>::finished, &dialog, [&, this] {
        importing_ = false;
        dialog.cancelImport = {};
        if (cancelRequested || importer_.isCanceled()) {
            pending.reset();
            dialog.reject();
            return;
        }
        const auto id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        try {
            const auto result = importer_.result();
            if (result.contains("error"))
                throw std::runtime_error(result.value("error").toString().toStdString());
            QSqlQuery query;
            query.prepare("INSERT INTO voices(id,name,settings) VALUES(?,?,?)");
            query.addBindValue(id);
            query.addBindValue(result.value("name").toString());
            query.addBindValue(QJsonDocument(storedWorkspacePaths(result)).toJson(QJsonDocument::Compact));
            execute(query);
        } catch (const std::exception &error) {
            pending.reset();
            fields->setEnabled(true);
            save->setEnabled(true);
            cancel->setEnabled(true);
            showFeedback(QStringLiteral("保存失败 · %1").arg(QString::fromUtf8(error.what())));
            return;
        }
        pending->paths.clear();
        pending.reset();
        dialog.accept();
        try {
            refreshVoices(id);
            status_->setText(QStringLiteral("声音已保存。"));
        } catch (const std::exception &error) {
            status_->setText(QStringLiteral("声音已保存，列表刷新失败 · %1").arg(QString::fromUtf8(error.what())));
        }
    });
    connect(buttons, &QDialogButtonBox::accepted, &dialog, [&, this] {
        if (importing_)
            return;
        QJsonObject values{{"name", name->text().trimmed()}, {"family", family->currentText()},
            {"gpt", gpt->text().trimmed()}, {"sovits", sovits->text().trimmed()}, {"reference", ref->text().trimmed()},
            {"prompt", prompt->toPlainText().trimmed()}, {"prompt_language", lang->currentText()},
            {"default_language", target->currentText()}};
        QWidget *invalid = name;
        try {
            if (values.value("name").toString().isEmpty())
                throw std::runtime_error(QStringLiteral("请填写声音名称。").toStdString());
            invalid = family;
            if (!adapterFamilies().contains(family->currentText()))
                throw std::runtime_error(QStringLiteral("请选择模型家族。").toStdString());
            invalid = gpt;
            validateVoiceFile(values.value("gpt").toString(), {"ckpt"}, QStringLiteral("GPT 权重"));
            invalid = sovits;
            validateVoiceFile(values.value("sovits").toString(), {"pth"}, QStringLiteral("SoVITS 权重"));
            invalid = ref;
            validateVoiceFile(values.value("reference").toString(), {"wav", "flac", "mp3"}, QStringLiteral("参考音频"));
            invalid = prompt;
            if (values.value("prompt").toString().isEmpty())
                throw std::runtime_error(QStringLiteral("请填写参考音频中实际说出的文字。").toStdString());
        } catch (const std::exception &error) {
            showFeedback(QString::fromUtf8(error.what()));
            invalid->setFocus();
            return;
        }
        if (fromTraining && values.value("family") == defaults.value("family")
            && values.value("gpt") == defaults.value("gpt") && values.value("sovits") == defaults.value("sovits"))
            values["project_id"] = defaults.value("id");

        referencePlayer->stop();
        fields->setEnabled(false);
        save->setEnabled(false);
        showFeedback(QStringLiteral("正在复制和校验声音文件…"));
        importing_ = true;
        pending = std::make_shared<PendingVoiceFiles>();
        dialog.cancelImport = [&, this] {
            cancelRequested = true;
            cancel->setEnabled(false);
            showFeedback(QStringLiteral("正在取消保存…"));
            importer_.cancel();
        };
        importer_.setFuture(QtConcurrent::run([root = root_, values, pending](QPromise<QJsonObject> &promise) mutable {
            const auto files = std::move(pending);
            try {
                qint64 bytes = 0;
                for (const auto &key : {"gpt", "sovits", "reference"})
                    bytes += QFileInfo(checkedPath(values.value(key).toString())).size();
                const auto available = QStorageInfo(root).bytesAvailable();
                if (available >= 0 && available < bytes)
                    throw std::runtime_error(QStringLiteral("素材库磁盘空间不足").toStdString());
                for (const auto &key : {"gpt", "sovits", "reference"})
                    values[QString::fromLatin1(key) + "_name"] = QFileInfo(values.value(key).toString()).fileName();
                const auto models = root + "/assets/models/" + values.value("family").toString();
                values["gpt"] = storeFile(values.value("gpt").toString(), models + "/GPT", promise, *files);
                if (promise.isCanceled())
                    return;
                values["sovits"] = storeFile(values.value("sovits").toString(), models + "/SoVITS", promise, *files);
                if (promise.isCanceled())
                    return;
                values["reference"] = storeFile(values.value("reference").toString(), root + "/assets/audio", promise, *files);
                promise.addResult(values);
            } catch (const std::exception &error) {
                promise.addResult(QJsonObject{{"error", QString::fromUtf8(error.what())}});
            }
        }));
    });
    dialog.exec();
}

void SynthesisPanel::generate()
{
    try {
        refreshVoices();
        if (!voiceIssue_.isEmpty()) {
            status_->setText(voiceIssue_);
            return;
        }
        const auto launcher = launcher_();
        const auto voice = voices_->currentData().toString();
        if (launcher.isEmpty()) {
            status_->setText(QStringLiteral("请在「设置」中添加并选择引擎"));
            return;
        }
        if (voice.isEmpty() || text_->toPlainText().trimmed().isEmpty()) {
            status_->setText(QStringLiteral("请先选择声音，再输入台词"));
            return;
        }
        auto request = selectedVoiceSettings();
        const auto options = synthesisOptions();
        for (auto option = options.constBegin(); option != options.constEnd(); ++option)
            request.insert(option.key(), option.value());
        request["operation"] = "synthesize";
        request["voice_id"] = voice;
        request["language"] = language_->currentText();
        if (batch_->isChecked()) {
            QList<QJsonObject> requests;
            for (const auto &line : synthesisLines(text_->toPlainText())) {
                request["text"] = line;
                requests.append(request);
            }
            submittedBatch_ = scheduler_.enqueueSynthesisBatch(launcher, requests);
            submittedJob_.clear();
            status_->clear();
        } else {
            request["text"] = text_->toPlainText().trimmed();
            submittedJob_ = scheduler_.enqueue(launcher, request);
            submittedBatch_.clear();
        }
        resetAudio();
        refreshSubmission();
    } catch (const std::exception &error) {
        status_->setText(QString::fromUtf8(error.what()));
    }
}

void SynthesisPanel::resetAudio()
{
    audio_.clear();
    player_->setSource({});
    play_->setEnabled(false);
    play_->setToolTip({});
    export_->setEnabled(false);
    folder_->setEnabled(false);
    outputActions_->hide();
    status_->setToolTip({});
}

void SynthesisPanel::refreshSubmission()
{
    const bool batch = !submittedBatch_.isEmpty();
    batchSummary_->setVisible(batch);
    viewBatch_->setVisible(batch);
    if (!batch && submittedJob_.isEmpty())
        return;
    QSqlQuery query;
    if (!batch) {
        query.prepare("SELECT state,message FROM jobs WHERE id=?");
        query.addBindValue(submittedJob_);
        if (!query.exec() || !query.next())
            return;
        const auto state = query.value(0).toString();
        if (state == "queued")
            status_->setText(QStringLiteral("已加入队列，等待引擎或前面的任务。"));
        else if (state == "running")
            status_->clear();
        else if (state == "failed")
            status_->setText(query.value(1).toString());
        else if (state == "cancelled")
            status_->setText(QStringLiteral("任务已取消。"));
        return;
    }

    query.prepare("SELECT state,message FROM jobs WHERE json_extract(CAST(request AS TEXT),'$.batch_id')=? ORDER BY rowid");
    query.addBindValue(submittedBatch_);
    if (!query.exec())
        return;
    QMap<QString, int> counts;
    QString failure;
    int total = 0;
    while (query.next()) {
        const auto state = query.value(0).toString();
        ++counts[state];
        ++total;
        if (state == "failed" && failure.isEmpty())
            failure = query.value(1).toString();
    }
    const int failed = counts.value("failed");
    const int interrupted = counts.value("interrupted");
    const auto summary = QStringLiteral("本批 %1 条 · 成功 %2 · 失败 %3 · 排队 %4 · 运行 %5 · 已取消 %6")
        .arg(total).arg(counts.value("succeeded")).arg(failed)
        .arg(counts.value("queued")).arg(counts.value("running")).arg(counts.value("cancelled"));
    batchSummary_->setText(interrupted > 0 ? summary + QStringLiteral(" · 中断 %1").arg(interrupted) : summary);
    if (!failure.isEmpty()) {
        status_->setText(failure.section('\n', 0, 1));
        status_->setToolTip(failure);
    }
}

void SynthesisPanel::receiveAudio(const QString &id, const QJsonObject &result)
{
    if (!result.contains("audio"))
        return;
    QSqlQuery query;
    query.prepare("SELECT request FROM jobs WHERE id=?");
    query.addBindValue(id);
    if (!query.exec() || !query.next())
        return;
    const auto request = readWorkspaceRecord(query.value(0).toByteArray());
    const bool batch = !submittedBatch_.isEmpty();
    const bool visibleResult = batch ? request.value("batch_id").toString() == submittedBatch_
        : submittedJob_.isEmpty() || id == submittedJob_;
    if (visibleResult) {
        audio_ = result.value("audio").toString();
        player_->setSource(QUrl::fromLocalFile(audio_));
        play_->setEnabled(true);
        play_->setToolTip(batch ? QStringLiteral("播放本批最近生成的成品 · 第 %1 条")
            .arg(request.value("batch_index").toInt()) : QString());
        export_->setEnabled(!exporter_.isRunning());
        folder_->setEnabled(true);
        outputActions_->show();
        if (!batch)
            status_->setText(QStringLiteral("语音已生成 · %1 秒").arg(result.value("duration").toDouble(), 0, 'f', 2));
    }
}

}
