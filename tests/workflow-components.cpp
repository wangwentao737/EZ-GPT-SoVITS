#include "recordings.h"
#include "scriptlines.h"
#include "waveexport.h"
#include "engine.h"
#include "compatdraft.h"
#include "compatverification.h"
#include "compatwizard.h"
#include "jobs.h"
#include "projectarchive.h"
#include "resources.h"
#include "settings.h"
#include "synthesis.h"
#include "training.h"
#include "ui.h"
#include "workspacepaths.h"

#include <windows.h>

#include <QAbstractItemView>
#include <QApplication>
#include <QAudioDevice>
#include <QAudioOutput>
#include <QCheckBox>
#include <QComboBox>
#include <QCryptographicHash>
#include <QDataStream>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonArray>
#include <QLabel>
#include <QLineEdit>
#include <QMediaDevices>
#include <QMediaPlayer>
#include <QMessageBox>
#include <QMenu>
#include <QNetworkProxy>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSaveFile>
#include <QScreen>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QStorageInfo>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTest>
#include <QTextStream>
#include <QTimer>
#include <QWizard>
#include <QtEndian>
#include <algorithm>
#include <stdexcept>
#include <thread>

using namespace ez;

namespace {

void check(bool condition, const QString &detail)
{
    if (!condition)
        throw std::runtime_error(detail.toStdString());
}

QPushButton *button(QWidget &widget, const QString &text)
{
    for (auto *control : widget.findChildren<QPushButton *>()) {
        if (control->text() == text)
            return control;
    }
    throw std::runtime_error(QStringLiteral("Missing control %1").arg(text).toStdString());
}

QString writeWave(const QString &path, int rate, int milliseconds, qint16 sample)
{
    check(QDir().mkpath(QFileInfo(path).path()), "Cannot create fixture directory");
    QFile file(path);
    check(file.open(QIODevice::WriteOnly), "Cannot create WAV fixture");
    QDataStream stream(&file);
    stream.setByteOrder(QDataStream::LittleEndian);
    const quint32 frames = rate * milliseconds / 1000;
    const quint32 bytes = frames * 2;
    stream.writeRawData("RIFF", 4);
    stream << quint32(bytes + 36);
    stream.writeRawData("WAVEfmt ", 8);
    stream << quint32(16) << quint16(1) << quint16(1) << quint32(rate) << quint32(rate * 2) << quint16(2) << quint16(16);
    stream.writeRawData("data", 4);
    stream << bytes;
    for (quint32 frame = 0; frame < frames; ++frame)
        stream << sample;
    check(stream.status() == QDataStream::Ok, "Cannot write WAV fixture");
    return path;
}

QString sha(const QString &path)
{
    QFile file(path);
    QCryptographicHash hash(QCryptographicHash::Sha256);
    check(file.open(QIODevice::ReadOnly) && hash.addData(&file), "Cannot hash fixture");
    return QString::fromLatin1(hash.result().toHex());
}

void comboPopupPlacement()
{
    QApplication::setStyle("Fusion");
    ui::applyTheme(ui::Theme::Dark);
    QWidget window;
    window.resize(240, 100);
    QComboBox choice(&window);
    choice.setGeometry(12, 12, 135, 34);
    choice.addItems({QStringLiteral("深色"), QStringLiteral("浅色")});
    window.move(window.screen()->availableGeometry().topLeft() + QPoint(80, 80));
    window.show();
    check(QTest::qWaitForWindowExposed(&window), "Cannot show the popup test window");
    BOOL clientAnimation = FALSE;
    const bool animates = QApplication::platformName() == "windows"
        && SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &clientAnimation, 0) && clientAnimation;

    for (const auto theme : {ui::Theme::Dark, ui::Theme::Light}) {
        ui::applyTheme(theme);
        for (int index = 0; index < choice.count(); ++index) {
            choice.setCurrentIndex(index);
            choice.showPopup();
            const auto *popup = choice.view()->window();
            const auto anchor = choice.mapToGlobal(QPoint(0, choice.height()));
            check(popup->isVisible() && (popup->geometry().topLeft() - anchor).manhattanLength() <= 2,
                "The popup moved away from the bottom edge when its selection or theme changed");
            check(popup->mask().contains(popup->rect().center()) && !popup->mask().contains(QPoint(0, 0)),
                "The combo popup must clip the corners of its actual window");
            if (animates)
                check(popup->windowOpacity() < 1.0, "The combo popup must start fading in on Windows");
            QTest::keyClick(choice.view(), Qt::Key_Escape);
            check(!popup->isVisible() && choice.currentIndex() == index, "Escape must close the list without changing the selection");
            check(popup->windowOpacity() == 1.0, "Closing a popup must clear any unfinished fade");
        }
    }

    const auto screen = window.screen()->availableGeometry();
    window.move(screen.left() + 80, screen.bottom() - 48);
    choice.showPopup();
    const auto *popup = choice.view()->window();
    check(popup->isVisible() && popup->geometry().bottom() <= choice.mapToGlobal(QPoint()).y()
        && screen.contains(popup->geometry()), "The popup must open above the field if the screen has no room below it");
    choice.hidePopup();

    QMenu actions(&window);
    actions.addAction(QStringLiteral("查看任务"));
    actions.popup(screen.topLeft() + QPoint(24, 24));
    check(actions.isVisible() && actions.mask().contains(actions.rect().center())
        && !actions.mask().contains(QPoint(0, 0)), "The action menu must have a rounded window outline");
    if (animates)
        check(actions.windowOpacity() < 1.0 && QTest::qWaitFor([&] { return actions.windowOpacity() == 1.0; }, 500),
            "The action menu must fade to full opacity on Windows");
    QTest::keyClick(&actions, Qt::Key_Escape);
    check(!actions.isVisible(), "Escape must close the action menu");
}

void writeFixture(const QString &path, const QByteArray &contents = "fixture")
{
    check(QDir().mkpath(QFileInfo(path).path()), "Cannot create compatibility fixture directory");
    QFile file(path);
    check(file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size(), "Cannot write compatibility fixture");
}

void engineCompatibility(const QDir &root)
{
    const auto data = root.filePath("compatibility");
    const auto package = data + "/first/GPT-SoVITS";
    const auto sameName = data + "/second/GPT-SoVITS";
    const QString launcher = "/go-webui.bat";
    const QString inference = "/GPT_SoVITS/inference_webui_fast.py";
    const QString speaker = "/GPT_SoVITS/pretrained_models/sv/pretrained_eres2netv2w24s4ep4.ckpt";
    for (const auto &file : QStringList{launcher, "/webui.py", "/config.py", "/runtime/python.exe", inference, speaker,
             "/tools/slice_audio.py", "/GPT_SoVITS/pretrained_models/chinese-hubert-base/config.json",
             "/GPT_SoVITS/pretrained_models/chinese-hubert-base/pytorch_model.bin",
             "/GPT_SoVITS/pretrained_models/chinese-roberta-wwm-ext-large/config.json",
             "/GPT_SoVITS/pretrained_models/chinese-roberta-wwm-ext-large/pytorch_model.bin",
             "/GPT_SoVITS/pretrained_models/chinese-roberta-wwm-ext-large/tokenizer.json"})
        writeFixture(package + file);
    for (const auto &file : QStringList{launcher, "/webui.py", "/config.py", "/runtime/python.exe", inference})
        writeFixture(sameName + file, "Different build");
    writeFixture(data + "/compat-registry-v1.json", "{ broken first-run cache");

    EngineManager engine;
    CompatibilityRegistry registry(data, engine);
    QFile baseline(":/compat/registry-v1.json");
    check(baseline.open(QIODevice::ReadOnly), "Cannot load bundled registry");
    auto updated = QJsonDocument::fromJson(baseline.readAll()).object();
    const auto baselineRevision = updated.value("revision").toInt();
    const auto nextRevision = baselineRevision + 1;
    check(registry.revision() == baselineRevision && registry.inspect(package + launcher).package().isEmpty(),
        "Offline baseline was not used");
    auto packages = updated.value("packages").toArray();
    const QJsonObject entry{{"id", "test-synthesis-only"}, {"name", "Synthesis-only fixture"},
        {"identity_source", "Component test"}, {"adapter", defaultEngineAdapter()},
        {"scripts", QJsonObject{{"go-webui.bat", sha(package + launcher)}, {"webui.py", sha(package + "/webui.py")},
                                 {"GPT_SoVITS/inference_webui_fast.py", sha(package + inference)}}},
        {"capabilities", QJsonArray{
            QJsonObject{{"operation", "slice"}, {"resources", "20261006"}, {"result", "passed"}, {"report", "fixture"},
                        {"scripts", QJsonObject{{"tools/slice_audio.py", sha(package + "/tools/slice_audio.py")}}}},
            QJsonObject{{"operation", "synthesize"}, {"family", "v2"}, {"resources", "20261006"},
                        {"result", "passed"}, {"report", "fixture"}},
            QJsonObject{{"operation", "synthesize"}, {"family", "v2Pro"}, {"resources", "20261006"},
                        {"result", "passed"}, {"report", "fixture"}}}}};
    packages.append(entry);
    updated["revision"] = nextRevision;
    updated["packages"] = packages;
    const auto candidate = QJsonDocument(updated).toJson();
    registry.install(candidate);
    check(registry.revision() == nextRevision && registry.install(candidate).contains(QStringLiteral("已是最新")),
        "Registry revision was not refreshed or recognized on a repeat import");
    const auto unsupportedLegacy = [&](const QString &operation, const QString &family) {
        auto invalidRegistry = updated;
        invalidRegistry["revision"] = nextRevision + 1;
        auto invalidPackages = packages;
        for (qsizetype index = 0; index < invalidPackages.size(); ++index) {
            auto legacy = invalidPackages.at(index).toObject();
            if (legacy.value("adapter") != "0725-cu124")
                continue;
            auto capabilities = legacy.value("capabilities").toArray();
            capabilities.append(QJsonObject{{"operation", operation}, {"family", family}, {"resources", "20261006"},
                                            {"result", "passed"}, {"report", "fixture"}});
            legacy["capabilities"] = capabilities;
            invalidPackages[index] = legacy;
            break;
        }
        invalidRegistry["packages"] = invalidPackages;
        return QJsonDocument(invalidRegistry).toJson();
    };
    for (const auto &invalid : {QByteArray("{ broken"), QByteArray(1024 * 1024 + 1, ' '),
                                QJsonDocument(QJsonObject{{"format", 1}, {"revision", nextRevision + 1}}).toJson(),
                                unsupportedLegacy("train_gpt", "v2"), unsupportedLegacy("synthesize", "v5turbo")}) {
        bool rejected = false;
        try {
            registry.install(invalid);
        } catch (const std::exception &) {
            rejected = true;
        }
        check(rejected && registry.revision() == nextRevision, "An invalid import replaced an accepted revision");
    }
    CompatibilityRegistry reopened(data, engine);
    check(reopened.revision() == nextRevision && reopened.inspect(package + launcher).package() == "test-synthesis-only",
        "A valid revision did not persist across restart");
    {
        const auto previous = QNetworkProxy::applicationProxy();
        const auto restore = qScopeGuard([&] { QNetworkProxy::setApplicationProxy(previous); });
        QNetworkProxy::setApplicationProxy(QNetworkProxy(QNetworkProxy::HttpProxy, "127.0.0.1", 1));
        QSignalSpy result(&reopened, &CompatibilityRegistry::updateFinished);
        reopened.checkOnline();
        check(result.wait(14000) && result.first().first().toString().contains(QStringLiteral("继续使用修订 %1").arg(nextRevision))
            && reopened.revision() == nextRevision, "Network failure did not preserve the last good registry");
    }
    check(reopened.inspect(sameName + launcher).package().isEmpty(), "Directory name created a false match");
    const auto renamed = data + "/first/Renamed build";
    check(QDir().rename(package, renamed), "Cannot rename engine fixture");
    writeFixture(renamed + launcher, "@rem Changed local launch arguments");
    writeFixture(renamed + "/config.py", "webui_port_main = 19874\nwebui_port_infer_tts = 19872\n");
    auto installation = reopened.inspect(renamed + launcher);
    check(installation.package() == "test-synthesis-only" && !installation.identityNote.isEmpty()
        && enginePorts(renamed, installation.adapter).inference == 19872,
        "Renaming or local launcher and port edits invalidated the identity");
    check(installation.families({"synthesize"}) == QStringList{"v2Pro", "v2"}
        && installation.families({"prepare", "train_sovits", "train_gpt"}).isEmpty(),
        "A synthesis-only family was exposed for full training");
    check(QFile::remove(renamed + speaker), "Cannot remove capability-specific asset");
    installation = reopened.inspect(renamed + launcher);
    check(installation.families({"synthesize"}) == QStringList{"v2"}
        && installation.issue("synthesize", "v2Pro").contains(speaker.mid(1))
        && installation.check("synthesize", "v2Pro").action == CompatibilityAction::Recheck,
        "A missing speaker resource changed unrelated choices or lost its path");
    writeFixture(renamed + speaker);
    check(reopened.inspect(renamed + launcher).families({"synthesize"}) == QStringList{"v2Pro", "v2"},
        "Restoring a resource did not restore availability");
    reopened.recordInferenceIssue(renamed + launcher, installation.fingerprint, "v2", "Recorded inference contract conflict");
    installation = reopened.inspect(renamed + launcher);
    check(installation.families({"synthesize"}) == QStringList{"v2Pro"} && installation.issue("slice").isEmpty()
        && installation.check("synthesize", "v2").action == CompatibilityAction::Details,
        "An observed inference conflict was ignored or disabled other capabilities");
    reopened.clearInterfaceIssues(renamed + launcher);
    check(!reopened.inspect(renamed + launcher).families({"synthesize"}).isEmpty(), "Re-detection did not invalidate the conflict");
    writeFixture(renamed + "/tools/slice_audio.py", "Changed slicer");
    installation = reopened.inspect(renamed + launcher);
    check(installation.issue("slice").contains("tools/slice_audio.py") && !installation.families({"synthesize"}).isEmpty(),
        "A changed operation script affected the wrong capability");
    writeFixture(renamed + "/tools/slice_audio.py");
    writeFixture(renamed + inference, "Changed inference script");
    installation = reopened.inspect(renamed + launcher);
    check(installation.families({"synthesize"}).isEmpty() && installation.issue("slice").isEmpty()
        && installation.issue("synthesize", "v2").contains(inference.mid(1)),
        "The changed inference script was not isolated from package operations");
    writeFixture(renamed + "/webui.py", "Changed main script");
    check(reopened.inspect(renamed + launcher).package().isEmpty(), "An in-place upgrade retained registration");
}

void draftExport(const QDir &root)
{
    using namespace ez::adaptation;
    const auto directory = root.filePath("draft-sample");
    const auto output = root.filePath("exports");
    check(QDir().mkpath(output), "Cannot make the test export directory");
    const QString inference = "GPT_SoVITS/inference_webui_fast.py";
    const QStringList fixtureFiles{"go-webui.bat", "webui.py", inference, "config.py", "runtime/python.exe"};
    for (const auto &path : fixtureFiles) {
        writeFixture(directory + '/' + path, path.toUtf8());
        writeFixture(root.filePath("other-copy/") + path, path.toUtf8());
    }
    Capture capture;
    capture.directory = directory;
    capture.adapter = defaultEngineAdapter();
    capture.fingerprint = engineFingerprint(directory);
    capture.identity = {{"webui.py", engineScriptDigest(directory, "webui.py")},
        {inference, engineScriptDigest(directory, inference)}};
    capture.checks = {{"start", {}, {}, {}, {}}, {"synthesize", "v2", {}, QStringLiteral("快速推理参数变化"), {}}};
    auto baseline = loadBaseline({});
    Draft draft{"wizard-fixture", "Wizard fixture", "Fixture package archive", baseline,
        {{0, "unverified", {}}, {1, "unverified", {}}}};
    const auto path = exportDraft(capture, draft, output, false);
    auto read = [](const QString &file) {
        QFile source(file);
        check(source.open(QIODevice::ReadOnly), "Cannot read generated compatibility draft");
        return source.readAll();
    };
    const auto candidate = read(path + "/registry-candidate.json");
    const auto draftJson = validatedCompatibilityRegistry(candidate);
    const auto entries = draftJson.value("packages").toArray().last().toObject().value("capabilities").toArray();
    check(entries.at(0).toObject().value("result") == "unverified"
        && entries.at(1).toObject().value("result") == "unverified"
        && QFileInfo::exists(path + "/PR-草稿.md"), "A desk check must not mark actual acceptance as passed");
    const auto local = exportDraft(capture, draft, output, true);
    const auto testPath = local + "/registry-local-test.json";
    const auto test = loadCompatibilityTestList(testPath);
    const auto localEntries = test.package.value("capabilities").toArray();
    check(localEntries.at(0).toObject().value("result") == "passed"
        && localEntries.at(1).toObject().value("result") == "unverified", "Local candidate enabled an incompatible operation");
    check(!QFileInfo::exists(local + "/PR-草稿.md"), "Local testing artifacts must be separate from the PR draft");
    const auto storage = root.filePath("registry-test");
    check(QDir().mkpath(storage), "Cannot create test workspace directory");
    EngineManager manager;
    CompatibilityRegistry registry(storage, manager);
    bool blockedFormalImport = false;
    try {
        registry.install(read(testPath));
    } catch (const std::exception &) {
        blockedFormalImport = true;
    }
    registry.beginTest(test);
    const auto launcher = directory + "/go-webui.bat";
    check(blockedFormalImport && registry.testing() && registry.revision() == baseline.value("revision").toInt()
        && !QFileInfo::exists(storage + "/compat-registry-v1.json") && registry.inspect(launcher).issue("start").isEmpty()
        && registry.inspect(root.filePath("other-copy/go-webui.bat")).package().isEmpty(),
        "A temporary list escaped its directory or modified the official revision");
    registry.install(candidate);
    check(registry.inspect(launcher).issue("start").isEmpty(), "Official import unexpectedly changed the temporary list");
    registry.endTest();
    check(!registry.testing() && registry.inspect(launcher).issue("start").contains(QStringLiteral("尚未验证")),
        "Ending compatibility testing did not restore the official candidate");
    CompatibilityRegistry reopened(storage, manager);
    check(!reopened.testing() && reopened.revision() == draftJson.value("revision").toInt()
        && !reopened.inspect(launcher).issue("start").isEmpty(), "Temporary permission survived a restart");
    draft.entries[0].result = "passed";
    bool refused = false;
    try {
        exportDraft(capture, draft, output, false);
    } catch (const std::exception &) {
        refused = true;
    }
    check(refused, "Exported final acceptance without evidence");
    draft.entries[0].evidence = "Observed the standalone startup.";
    const auto accepted = exportDraft(capture, draft, output, false);
    check(accepted != path && validatedCompatibilityRegistry(read(accepted + "/registry-candidate.json")).value("revision").toInt()
        == baseline.value("revision").toInt() + 1, "Draft collision or invalid revision");

    auto scopeCapture = capture;
    scopeCapture.checks[1].issue.clear();
    const auto models = directory + "/GPT_SoVITS/pretrained_models/";
    for (const auto &file : {"chinese-hubert-base/config.json", "chinese-hubert-base/pytorch_model.bin",
            "chinese-roberta-wwm-ext-large/config.json", "chinese-roberta-wwm-ext-large/pytorch_model.bin",
            "chinese-roberta-wwm-ext-large/tokenizer.json"})
        writeFixture(models + file);
    Draft scopeDraft{draft.id, draft.name, draft.source, baseline, {{0, "unverified", {}}}};
    const auto readTest = [&](const Draft &selection) {
        return loadCompatibilityTestList(exportDraft(scopeCapture, selection, output, true) + "/registry-local-test.json");
    };
    const auto startOnly = readTest(scopeDraft);
    scopeDraft.entries.append({1, "unverified", {}});
    check(!matchesLocalTest(scopeCapture, scopeDraft, startOnly), "Adding a synthesis family reused the startup-only list");
    const auto withV2 = readTest(scopeDraft);
    registry.beginTest(withV2);
    check(registry.inspect(launcher).families({"synthesize"}) == QStringList{"v2"}, "The isolated list did not enable the chosen family");
    scopeDraft.entries[1] = {1, "passed", "Task ID 123"};
    check(matchesLocalTest(scopeCapture, scopeDraft, withV2), "An evidence-only change invalidated the effective test scope");
    scopeDraft.entries[1] = {1, "failed", "Reported a failure"};
    check(!matchesLocalTest(scopeCapture, scopeDraft, withV2), "A failed item reused an enabled test capability");
    const auto failedV2 = readTest(scopeDraft);
    scopeDraft.entries[1].evidence = "Updated failure notes";
    check(matchesLocalTest(scopeCapture, scopeDraft, failedV2), "Editing failure notes invalidated the test scope");
    registry.beginTest(failedV2);
    check(registry.inspect(launcher).families({"synthesize"}).isEmpty(), "A failed family remained enabled in the isolated list");
    scopeDraft.entries[1].result = "passed";
    const auto withPublishedV2 = exportDraft(scopeCapture, scopeDraft, output, false);
    scopeDraft.baseline = validatedCompatibilityRegistry(read(withPublishedV2 + "/registry-candidate.json"));
    scopeDraft.entries.removeLast();
    check(!matchesLocalTest(scopeCapture, scopeDraft, withV2), "Removing a family reused the broader list");
    const auto withoutV2 = readTest(scopeDraft);
    registry.beginTest(withoutV2);
    check(matchesLocalTest(scopeCapture, scopeDraft, withoutV2) && registry.inspect(launcher).families({"synthesize"}).isEmpty()
        && registry.revision() == draftJson.value("revision").toInt(),
        "An omitted published capability escaped the isolated selection or changed the formal revision");

    DraftSession session;
    session.directory = directory;
    session.adapter = capture.adapter;
    session.page = 2;
    session.draft = draft;
    session.capture = capture;
    session.rows = {{"check-start", QJsonObject{{"result", "passed"}, {"evidence", QStringLiteral("保存的证据")}}}};
    session.localTestFile = testPath;
    const auto sessionPath = output + "/resume.ez-adaptation.json";
    saveDraftSession(sessionPath, session);
    writeFixture(directory + "/webui.py", "Changed build");
    const auto restored = loadDraftSession(sessionPath);
    const auto row = restored.rows.value("check-start").toObject();
    check(restored.capture.directory.isEmpty() && !restored.captureWarning.isEmpty() && restored.localTestFile.isEmpty()
        && restored.draft.id == draft.id && row.value("result") == "unverified" && row.value("evidence") == QStringLiteral("保存的证据"),
        "A stale snapshot must preserve evidence while requiring another capture and review");
    session.capture = {};
    saveDraftSession(sessionPath, session);
    const auto interrupted = loadDraftSession(sessionPath);
    check(interrupted.rows.value("check-start").toObject().value("result") == "unverified"
        && interrupted.localTestFile.isEmpty(), "A saved draft without a capture cannot retain approval or launch a previous test list");
}

void liveDraftCapture(const QString &engine, const QString &output)
{
    using namespace ez::adaptation;
    const auto captured = scan(engine, defaultEngineAdapter(), true);
    check(captured.inferenceIssue.isEmpty() && !captured.inference.info.isEmpty(),
        "Could not capture the real quick-inference service");
    Draft draft{"20261006", "20261006 live test fixture", "Independent engine fixture", loadBaseline({}), {}};
    for (int index = 0; index < captured.checks.size(); ++index) {
        const auto &operation = captured.checks.at(index);
        if (operation.operation == "start" || (operation.operation == "synthesize" && operation.family == "v5turbo")) {
            check(operation.issue.isEmpty(), operation.issue);
            draft.entries.append({index, "unverified", {}});
        }
    }
    check(draft.entries.size() == 2, "Missing a required operation in the real interface capture");
    const auto draftPath = exportDraft(captured, draft, output, false);
    const auto localPath = exportDraft(captured, draft, output, true);
    check(QFileInfo::exists(draftPath + "/registry-candidate.json") && QFileInfo::exists(draftPath + "/PR-草稿.md")
        && QFileInfo::exists(localPath + "/capture-local/inference-config.json"),
        "Real capture failed to produce the candidate registry, local evidence or PR draft");
    QTemporaryDir storage(QDir(output).filePath("registry-import-XXXXXX"));
    check(storage.isValid(), "Cannot prepare registry import test");
    EngineManager manager;
    CompatibilityRegistry registry(storage.path(), manager);
    const auto localList = localPath + "/registry-local-test.json";
    registry.beginTest(loadCompatibilityTestList(localList));
    const auto launcher = captured.directory + "/go-webui.bat";
    check(registry.inspect(launcher).issue("synthesize", "v5turbo").isEmpty(), "The real temporary list did not open synthesis");
    QFile file(draftPath + "/registry-candidate.json");
    check(file.open(QIODevice::ReadOnly), "Cannot read the generated registry");
    registry.install(file.readAll());
    registry.endTest();
    const auto selected = registry.inspect(launcher);
    check(selected.package() == "20261006" && selected.issue("synthesize", "v5turbo").isEmpty(),
        "Updating an already published build must preserve compatibility while a recheck is pending");
    DraftSession session;
    session.directory = captured.directory;
    session.adapter = captured.adapter;
    session.page = 2;
    session.draft = draft;
    session.capture = captured;
    session.localTestFile = localList;
    session.rows = {{"check-start", QJsonObject{{"result", "passed"}, {"evidence", QStringLiteral("服务已就绪")}}}};
    const auto sessionPath = localPath + "/verification.ez-adaptation.json";
    saveDraftSession(sessionPath, session);
    const auto reopened = loadDraftSession(sessionPath);
    check(reopened.page == 2 && reopened.captureWarning.isEmpty() && reopened.capture.fingerprint == captured.fingerprint
        && reopened.capture.checks.size() == captured.checks.size() && reopened.rows == session.rows
        && reopened.draft.baseline == draft.baseline && reopened.localTestFile == localList,
        "Opening a saved draft must restore snapshots, baseline, test file and recorded progress");
    QTextStream(stdout) << "Real adaptation exports: " << draftPath << " | " << localPath << Qt::endl;
}

void localCompatibilityEvidence(const QDir &root)
{
    using namespace ez::adaptation;
    const auto package = root.filePath("local-proof-engine");
    const auto copy = root.filePath("local-proof-engine-copy");
    const auto output = root.filePath("local-proof-output");
    const auto normal = root.filePath("local-proof-normal");
    check(QDir().mkpath(output) && QDir().mkpath(normal), "Cannot create local verification workspaces");
    const QString inference = "GPT_SoVITS/inference_webui_fast.py";
    const QStringList files{"go-webui.bat", "webui.py", "config.py", "runtime/python.exe", inference, "tools/slice_audio.py",
        "GPT_SoVITS/pretrained_models/chinese-hubert-base/config.json",
        "GPT_SoVITS/pretrained_models/chinese-hubert-base/pytorch_model.bin",
        "GPT_SoVITS/pretrained_models/chinese-roberta-wwm-ext-large/config.json",
        "GPT_SoVITS/pretrained_models/chinese-roberta-wwm-ext-large/pytorch_model.bin",
        "GPT_SoVITS/pretrained_models/chinese-roberta-wwm-ext-large/tokenizer.json"};
    for (const auto &file : files) {
        writeFixture(package + '/' + file, file.toUtf8());
        writeFixture(copy + '/' + file, file.toUtf8());
    }
    writeFixture(copy + "/go-webui.bat", "A different local launcher");
    const auto launcher = package + "/go-webui.bat";
    const auto copyLauncher = copy + "/go-webui.bat";
    Capture capture;
    capture.directory = package;
    capture.adapter = defaultEngineAdapter();
    capture.fingerprint = engineFingerprint(package);
    capture.identity = {{"webui.py", sha(package + "/webui.py")}, {inference, sha(package + '/' + inference)}};
    capture.checks = {{"start", {}, {}, {}, {}}, {"synthesize", "v2", {}, {}, {}}, {"slice", {}, {}, {}, {}}};
    for (auto &capability : capture.checks) {
        for (const auto &script : resourceScripts(capability.operation, capability.family, capability.language))
            capability.scripts[script] = sha(package + '/' + script);
    }
    const auto baseline = loadBaseline({});
    const Draft draft{"local-proof-engine", "Local verification fixture", "Test fixture", baseline,
        {{0, "unverified", {}}, {1, "passed", "Manually marked without evidence"}, {2, "unverified", {}}}};
    const auto folder = exportDraft(capture, draft, output, true);
    const auto manifest = folder + "/registry-local-test.json";
    const auto isolated = folder + "/test-workspace";
    const auto startOnly = readCompatibilityTestEvidence(manifest);
    check(startOnly.passed.isEmpty(), "A temporary permission or a manually passed row became evidence");

    EngineManager manager;
    CompatibilityRegistry workspace(normal, manager);
    const auto revision = workspace.revision();
    workspace.beginTest(startOnly.test);
    auto tested = workspace.inspect(launcher);
    check(tested.testReceipt("start").isEmpty(), "A disconnected engine returned startup evidence");
    tested.connected = true;
    const auto start = tested.testReceipt("start");
    const auto synthesis = tested.testReceipt("synthesize", "v2", QStringLiteral("中文"));
    const auto slice = tested.testReceipt("slice");
    check(!start.isEmpty() && !synthesis.isEmpty() && !slice.isEmpty(), "Isolated operations did not generate scoped evidence");
    workspace.endTest();
    check(workspace.inspect(launcher).check("synthesize", "v2", QStringLiteral("中文")).action == CompatibilityAction::Adapt,
        "An unknown build was already enabled before applying real evidence");

    const auto relativeAudio = QStringLiteral("outputs/verified.wav");
    const auto audio = writeWave(isolated + '/' + relativeAudio, 16000, 120, 1200);
    const auto synthesisDigest = sha(audio);
    const auto connection = QStringLiteral("local-evidence-fixture");
    const auto release = qScopeGuard([&] { QSqlDatabase::removeDatabase(connection); });
    auto database = QSqlDatabase::addDatabase("QSQLITE", connection);
    database.setDatabaseName(isolated + "/library.sqlite");
    check(database.open(), database.lastError().text());
    QSqlQuery sql(database);
    check(sql.exec("CREATE TABLE adaptation_start_checks (scope TEXT,launcher TEXT,checked TEXT,proof BLOB)"), sql.lastError().text());
    sql.prepare("INSERT INTO adaptation_start_checks VALUES (?,?,?,?)");
    for (const auto &value : {QVariant(startOnly.test.scope), QVariant(launcher), QVariant("2026-11-28T00:00:00Z"),
            QVariant(QJsonDocument(start).toJson(QJsonDocument::Compact))})
        sql.addBindValue(value);
    check(sql.exec(), sql.lastError().text());
    check(readCompatibilityTestEvidence(manifest).passed.size() == 1, "Startup evidence did not appear independently");
    check(sql.exec("CREATE TABLE jobs (id TEXT,created TEXT,operation TEXT,state TEXT,launcher TEXT,request BLOB,result BLOB)"),
        sql.lastError().text());
    const auto addJob = [&](const QString &id, QJsonObject request, const QJsonObject &result, const QString &state) {
        request["adaptation_test_scope"] = startOnly.test.scope;
        sql.prepare("INSERT INTO jobs VALUES (?,?,?,?,?,?,?)");
        sql.addBindValue(id);
        sql.addBindValue("2026-11-28T00:00:00Z");
        sql.addBindValue(request.value("operation").toString());
        sql.addBindValue(state);
        sql.addBindValue(launcher);
        sql.addBindValue(QJsonDocument(request).toJson(QJsonDocument::Compact));
        sql.addBindValue(QJsonDocument(result).toJson(QJsonDocument::Compact));
        check(sql.exec(), sql.lastError().text());
    };
    auto synthesisProof = synthesis;
    synthesisProof["wave"] = relativeAudio;
    const QString synthJob = "11111111-2222-4333-8444-555555555551";
    addJob(synthJob, {{"operation", "synthesize"}, {"family", "v2"}, {"language", QStringLiteral("中文")}},
        {{"adaptation_test", synthesisProof}, {"archive_job", synthJob}, {"sha256", synthesisDigest},
            {"bytes", QFileInfo(audio).size()}}, "succeeded");
    addJob("11111111-2222-4333-8444-555555555552",
        {{"operation", "synthesize"}, {"family", "v2"}, {"language", QStringLiteral("英文")}, {"compatibility_trial", true}},
        {{"adaptation_test", synthesisProof}}, "succeeded");
    addJob("11111111-2222-4333-8444-555555555553", {{"operation", "slice"}},
        {{"adaptation_test", slice}}, "succeeded");
    auto proof = readCompatibilityTestEvidence(manifest);
    check(proof.passed.size() == 3 && proof.failed.isEmpty(), "An isolated job was lost or ordinary trial evidence was admitted");
    writeWave(audio, 16000, 120, 1250);
    proof = readCompatibilityTestEvidence(manifest);
    check(proof.passed.size() == 2 && proof.failed.size() == 1, "A modified WAV remained valid evidence");
    writeWave(audio, 16000, 120, 1200);
    proof = readCompatibilityTestEvidence(manifest);
    bool wrongPackage = false;
    try {
        workspace.applyLocalResults(root.filePath("draft-sample/go-webui.bat"), proof.test, proof.passed);
    } catch (const std::exception &) {
        wrongPackage = true;
    }
    check(wrongPackage && workspace.applyLocalResults(copyLauncher, proof.test, proof.passed) == 3,
        "Applying evidence accepted a different build or rejected a matching copy");
    CompatibilityRegistry restarted(normal, manager);
    auto installed = restarted.inspect(copyLauncher);
    check(restarted.revision() == revision && !QFileInfo::exists(normal + "/compat-registry-v1.json")
        && installed.locallyVerified("start") && installed.families({"synthesize"}) == QStringList{"v2"}
        && installed.locallyVerified("synthesize", "v2", QStringLiteral("中文"))
        && !installed.issue("synthesize", "v2", QStringLiteral("英文")).isEmpty()
        && !installed.issue("train_gpt", "v2").isEmpty(), "The local result failed to survive restart with its exact scope");
    writeFixture(copy + "/tools/slice_audio.py", "Changed operation script");
    installed = restarted.inspect(copyLauncher);
    check(!installed.issue("slice").isEmpty() && installed.locallyVerified("synthesize", "v2", QStringLiteral("中文")),
        "An operation-script change invalidated unrelated evidence or left the changed operation usable");
    writeFixture(copy + "/webui.py", "Changed identity script");
    check(!restarted.inspect(copyLauncher).issue("synthesize", "v2", QStringLiteral("中文")).isEmpty(),
        "A changed identity retained local permissions");
    writeFixture(copy + "/webui.py", "webui.py");

    auto published = baseline;
    auto packages = published.value("packages").toArray();
    auto entry = startOnly.test.package;
    auto capabilities = entry.value("capabilities").toArray();
    auto synthesisRow = capabilities.at(1).toObject();
    synthesisRow["result"] = "failed";
    synthesisRow["reason"] = "Declared incompatible in the formal registry";
    capabilities[1] = synthesisRow;
    entry["capabilities"] = capabilities;
    packages.append(entry);
    published["packages"] = packages;
    published["revision"] = revision + 1;
    restarted.install(QJsonDocument(published).toJson(QJsonDocument::Compact));
    check(restarted.inspect(copyLauncher).issue("synthesize", "v2", QStringLiteral("中文")).contains("Declared incompatible"),
        "A published failure did not override an existing local success");
    restarted.revokeLocalResults(copyLauncher);
    check(restarted.inspect(copyLauncher).localResults.isEmpty() && restarted.revision() == revision + 1,
        "Revocation removed the official registration or left local results behind");
}

void wizardDraftProtection(const QDir &root)
{
    const auto wizard = adaptation::createCompatibilityWizard();
    wizard->show();
    auto *package = wizard->page(0)->findChildren<QLineEdit *>().first();
    const auto hasStatus = [&](const QString &text) {
        const auto labels = wizard->page(0)->findChildren<QLabel *>();
        return std::any_of(labels.cbegin(), labels.cend(), [&](const auto *label) {
            return label->isVisible() && label->text().contains(text);
        });
    };
    const auto drive = [&](const std::function<void()> &action, const std::function<void(QDialog &)> &interact) {
        QTimer timer;
        QString error;
        bool seen = false;
        QObject::connect(&timer, &QTimer::timeout, wizard.get(), [&] {
            auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
            if (!dialog || dialog == wizard.get())
                return;
            timer.stop();
            seen = true;
            try {
                interact(*dialog);
            } catch (const std::exception &failure) {
                error = QString::fromUtf8(failure.what());
                dialog->reject();
            }
        });
        timer.start(10);
        action();
        timer.stop();
        check(seen && error.isEmpty(), error.isEmpty() ? QStringLiteral("The draft action opened no dialog") : error);
    };
    const auto chooseFile = [&](const QString &path) {
        return [path](QDialog &dialog) {
            auto *chooser = qobject_cast<QFileDialog *>(&dialog);
            check(chooser, "Expected a draft file chooser");
            chooser->setDirectory(QFileInfo(path).absolutePath());
            chooser->selectFile(QFileInfo(path).fileName());
            check(QMetaObject::invokeMethod(chooser, "accept"), "Cannot accept the draft file chooser");
        };
    };
    const auto draftDirectory = root.filePath("wizard-drafts");
    check(QDir().mkpath(draftDirectory), "Cannot create the draft fixture directory");
    const auto draftPath = draftDirectory + "/first.ez-adaptation.json";
    package->setText(root.filePath("first-package"));
    check(hasStatus(QStringLiteral("未保存")), "Editing the package did not mark the draft as unsaved");
    drive([&] { wizard->close(); }, [](QDialog &dialog) {
        button(dialog, QStringLiteral("继续编辑"))->click();
    });
    check(wizard->isVisible() && !QFileInfo::exists(draftPath) && hasStatus(QStringLiteral("未保存")),
        "Closing a first draft lost the edits or wrote without a chosen location");
    drive([&] { wizard->button(QWizard::CustomButton1)->click(); }, chooseFile(draftPath));
    check(adaptation::loadDraftSession(draftPath).directory == root.filePath("first-package")
        && hasStatus(QStringLiteral("草稿已保存")), "First save did not persist the form");
    package->setText(root.filePath("next-package"));
    package->setText(root.filePath("last-package"));
    check(QTest::qWaitFor([&] {
        return hasStatus(QStringLiteral("草稿已保存"))
            && adaptation::loadDraftSession(draftPath).directory == root.filePath("last-package");
    }, 2500), "Autosave did not persist the last edit");

    check(QDir().rename(draftDirectory, draftDirectory + "-moved"), "Cannot move the draft fixture directory");
    writeFixture(draftDirectory);
    package->setText(root.filePath("edition-after-failure"));
    check(QTest::qWaitFor([&] { return hasStatus(QStringLiteral("草稿另存为")); }, 2500)
        && hasStatus(QStringLiteral("未保存")), "A failed autosave did not retain unsaved status and show a recovery action");
    const auto recovered = root.filePath("recovered.ez-adaptation.json");
    drive([&] { wizard->button(QWizard::CustomButton2)->click(); }, chooseFile(recovered));
    check(adaptation::loadDraftSession(recovered).directory == root.filePath("edition-after-failure"),
        "Save As lost the contents of a failed draft");

    package->setText(root.filePath("close-after-edit"));
    drive([&] { wizard->close(); }, [](QDialog &dialog) {
        button(dialog, QStringLiteral("保存"))->click();
    });
    check(!wizard->isVisible() && adaptation::loadDraftSession(recovered).directory == root.filePath("close-after-edit"),
        "Saving from the close prompt did not persist the last edit");

    const auto engine = root.filePath("local-proof-engine");
    const auto reportWizard = adaptation::createCompatibilityWizard(engine);
    reportWizard->show();
    auto *prefill = reportWizard->page(0)->findChildren<QLineEdit *>().first();
    check(QDir::fromNativeSeparators(prefill->text()) == engine, "The workbench's launcher was not prefilled");
    reportWizard->next();
    check(reportWizard->currentId() == 1, "The prefilled package could not reach the capture page");
    drive([&] { button(*reportWizard->currentPage(), QStringLiteral("导出适配报告"))->click(); },
        [&](QDialog &dialog) {
            const auto digest = sha(engine + "/webui.py");
            auto *preview = dialog.findChild<QPlainTextEdit *>();
            auto *includeDigests = dialog.findChild<QCheckBox *>();
            check(preview && includeDigests && preview->toPlainText().contains(digest)
                && preview->toPlainText().contains(QStringLiteral("兼容清单修订"))
                && !preview->toPlainText().contains(engine), "The shareable report exposed a path or omitted its public fields");
            includeDigests->setChecked(false);
            check(!preview->toPlainText().contains(digest), "Report preview ignored the shareable-field choice");
            dialog.reject();
        });
}

void recordings(const QDir &root)
{
    const auto old = root.filePath("old");
    const QString filename = "clip-1.wav";
    for (int i = 1; i <= 10; ++i)
        writeWave(QDir(old).filePath(QString("clip-%1.wav").arg(i)), 16000, 80, qint16(i * 300));
    const auto original = QDir(old).filePath(filename);
    const auto originalSha = sha(original);
    const auto sameName = writeWave(root.filePath("incoming/" + filename), 16000, 80, 7000);
    const auto next = writeWave(root.filePath("incoming/clip-new.wav"), 16000, 80, 8000);
    std::atomic_bool cancelled = false;
    std::atomic_int completed = 0;
    const auto plan = planRecordings({sameName, next, original}, old, {}, {}, {}, "batch-two", cancelled);
    check(plan.error.isEmpty() && plan.files.size() == 12 && plan.additions == 2
        && plan.duplicates.size() == 1 && plan.conflicts.size() == 1, QStringLiteral("Append plan: %1").arg(plan.error));
    const auto newClips = root.filePath("new");
    const auto error = copyRecordings(plan, newClips, {}, {}, cancelled, completed);
    check(error.isEmpty() && completed == 12, QStringLiteral("Append copy: %1").arg(error));
    check(sha(QDir(newClips).filePath(filename)) == originalSha
        && sha(QDir(newClips).filePath("clip-1-2.wav")) == sha(sameName), "Original or collision contents changed");
    QJsonObject groups;
    for (const auto &recording : plan.files)
        groups[recording.name] = recording.batch;
    const auto replace = planRecordings({sameName}, newClips, groups, {}, "batch-two", "batch-three", cancelled);
    check(replace.error.isEmpty() && replace.files.size() == 11 && replace.additions == 1,
        "Replacing the most recent batch changed a previous batch");
    check(!copyRecordings(plan, original, {}, {}, cancelled, completed).isEmpty() && sha(original) == originalSha,
        "Copy failure changed the existing file");
    auto longPlan = plan;
    const auto large = root.filePath("incoming/large.wav");
    QFile largeFile(large);
    check(largeFile.open(QIODevice::WriteOnly) && largeFile.resize(64 * 1024 * 1024), "Cannot size cancellation fixture");
    largeFile.close();
    longPlan.files.insert(1, {large, "large.wav", "large.wav", "batch-two", {}, true});
    completed = 0;
    std::atomic_bool finished = false;
    std::jthread cancelAfterCopy([&] {
        while (completed == 0 && !finished)
            std::this_thread::yield();
        cancelled = true;
    });
    const auto cancelledCopy = copyRecordings(longPlan, root.filePath("cancelled"), {}, {}, cancelled, completed);
    finished = true;
    cancelAfterCopy.join();
    check(!cancelledCopy.isEmpty() && completed >= 1 && completed < longPlan.files.size()
        && sha(original) == originalSha, "Mid-copy cancellation modified old recordings or completed the import");
}

void exports(const QDir &root)
{
    const auto first = writeWave(root.filePath("export/first.wav"), 8000, 100, 4096);
    const auto second = writeWave(root.filePath("export/second.wav"), 24000, 100, -4096);
    const QList<WaveExportItem> items{{first, sha(first), "001_RoleA.wav"}, {second, sha(second), "002_RoleB.wav"}};
    const auto folder = root.filePath("export");
    std::atomic_bool cancelled = false;
    const auto orderedError = exportOrderedWaves(items, folder, {}, cancelled);
    check(orderedError.isEmpty(), orderedError);
    for (const auto &item : items)
        check(sha(QDir(folder).filePath(item.filename)) == item.sha256, "Ordered export checksum changed");
    check(!exportOrderedWaves(items, folder, {}, cancelled).isEmpty(), "Overwrite took place without approval");
    const auto merged = root.filePath("export/combined.wav");
    const auto mergeError = exportMergedWave(items, merged, 125, false, cancelled);
    check(mergeError.isEmpty(), mergeError);
    QFile audio(merged);
    check(audio.open(QIODevice::ReadOnly), "Cannot reopen merged WAV");
    const auto bytes = audio.readAll();
    check(bytes.startsWith("RIFF") && qFromLittleEndian<quint32>(bytes.constData() + 24) == 48000,
        "Unexpected file type or sample rate");
    const auto frames = qFromLittleEndian<quint32>(bytes.constData() + 40) / 2;
    check(qAbs(int(frames) - 15600) <= 48 && bytes.size() == 44 + frames * 2, "Merged duration or byte count differs");
    const auto value = [&](int frame) { return qFromLittleEndian<qint16>(bytes.constData() + 44 + frame * 2); };
    check(value(2400) > 3000 && value(7500) == 0 && value(13500) < -3000, "Merged clip order or silence is wrong");

    const auto third = writeWave(root.filePath("export/third.wav"), 44100, 177, 2050);
    const auto longSecond = writeWave(root.filePath("export/long-second.wav"), 24000, 220, -4096);
    const QList<WaveExportItem> lines{
        {first, sha(first), "001.wav", QStringLiteral("第一句")},
        {longSecond, sha(longSecond), "002.wav", QStringLiteral("第二句")},
        {third, sha(third), "003.wav", QStringLiteral("第三句")},
    };
    const auto mergedThree = root.filePath("export/three.wav");
    const auto subtitles = root.filePath("export/three.srt");
    const auto waveError = exportMergedWave(lines, mergedThree, 125, false, cancelled);
    check(waveError.isEmpty(), waveError);
    const auto subtitleError = exportScriptSubtitles(lines, subtitles, 125, false, cancelled);
    check(subtitleError.isEmpty(), subtitleError);
    QFile text(subtitles);
    check(text.open(QIODevice::ReadOnly), "Cannot reopen the generated SRT");
    const auto content = QString::fromUtf8(text.readAll());
    check(content.contains(QStringLiteral("1\r\n00:00:00,000 --> 00:00:00,100\r\n第一句"))
        && content.contains(QStringLiteral("2\r\n00:00:00,225 --> 00:00:00,445\r\n第二句"))
        && content.contains(QStringLiteral("3\r\n00:00:00,570 --> 00:00:00,747\r\n第三句")),
        "Mixed-rate subtitles followed stale text, nominal durations, or the wrong gap");
    const auto mergedSamples = (QFileInfo(mergedThree).size() - 44) / 2;
    check((mergedSamples * 1000 + 24000) / 48000 == 747, "The last cue does not end at the actual merged WAV duration");
    auto damaged = lines;
    damaged[1].sha256 = QString(64, '0');
    check(!exportScriptSubtitles(damaged, subtitles, 125, true, cancelled).isEmpty() && text.seek(0)
        && QString::fromUtf8(text.readAll()) == content, "Invalid input replaced a previous subtitle file");
}

QString operateImport(TrainingPanel &panel, const QString &control, const QStringList &files,
                      const QString &previewTitle)
{
    QString result;
    bool localized = false;
    QSet<QString> seen;
    QStringList dialogs;
    QElapsedTimer clock;
    clock.start();
    QTimer driver;
    driver.setInterval(50);
    QObject::connect(&driver, &QTimer::timeout, &panel, [&] {
        auto *widget = QApplication::activeModalWidget();
        if (!widget)
            return;
        const auto description = QString(widget->metaObject()->className()) + " " + widget->windowTitle();
        if (!dialogs.contains(description))
            dialogs.append(description);
        if (clock.elapsed() > 12000) {
            if (auto *dialog = qobject_cast<QDialog *>(widget))
                dialog->reject();
            return;
        }
        if (seen.contains(description))
            return;
        if (auto *dialog = qobject_cast<QFileDialog *>(widget)) {
            auto *input = dialog->findChild<QLineEdit *>("fileNameEdit");
            if (!input)
                return;
            dialog->setDirectory(QFileInfo(files.first()).absolutePath());
            QStringList names;
            for (const auto &file : files)
                names.append(files.size() == 1 ? QFileInfo(file).fileName() : '"' + QFileInfo(file).fileName() + '"');
            input->setFocus();
            input->selectAll();
            QTest::keyClicks(input, names.join(' '));
            seen.insert(description);
            QMetaObject::invokeMethod(dialog, "accept", Qt::QueuedConnection);
        } else if (auto *box = qobject_cast<QMessageBox *>(widget)) {
            QPushButton *choice = nullptr;
            if (widget->windowTitle() == previewTitle) {
                result = box->text() + '\n' + box->detailedText();
                choice = qobject_cast<QPushButton *>(box->button(QMessageBox::Apply));
                const auto *cancel = box->button(QMessageBox::Cancel);
                localized = choice && choice->text() == QStringLiteral("应用")
                    && cancel && cancel->text() == QStringLiteral("取消");
            } else if (widget->windowTitle() == QStringLiteral("导入录音")) {
                choice = button(*box, QStringLiteral("追加"));
            }
            if (choice) {
                seen.insert(description);
                QMetaObject::invokeMethod(choice, "click", Qt::QueuedConnection);
            }
        }
    });
    auto *menu = button(panel, QStringLiteral("更多导入"))->menu();
    check(menu, "Training import menu is missing");
    QAction *operation = nullptr;
    for (auto *action : menu->actions()) {
        if (action->text() == control)
            operation = action;
    }
    check(operation && operation->isEnabled() && operation->isVisible(),
        QStringLiteral("Missing import action %1").arg(control));
    driver.start();
    operation->trigger();
    driver.stop();
    if (result.isEmpty()) {
        for (const auto *label : panel.findChildren<QLabel *>()) {
            if (!label->text().isEmpty())
                dialogs.append(label->text());
        }
        check(false, QStringLiteral("No import preview for %1\n%2").arg(control, dialogs.join('\n')));
    }
    check(localized, QStringLiteral("The import preview buttons must be in Chinese"));
    return result;
}

void trainingReview(const QDir &root)
{
    const auto data = root.filePath("training");
    const auto projectKey = QStringLiteral("11111111111111111111111111111111");
    const auto project = data + "/projects/" + projectKey;
    const auto clips = project + "/clips";
    QString labels;
    for (int index = 0; index < 10; ++index) {
        const auto clip = writeWave(QString("%1/clip-%2.wav").arg(clips).arg(index, 2, 10, QChar('0')),
            16000, 600, qint16(500 + index));
        labels += QString("%1|Speaker|en|Reviewed line %2\n").arg(clip).arg(index);
    }
    const auto annotation = project + "/labels.list";
    QFile labelFile(annotation);
    check(labelFile.open(QIODevice::WriteOnly) && labelFile.write(labels.toUtf8()) == labels.toUtf8().size(), "Cannot seed project labels");
    labelFile.close();
    auto database = QSqlDatabase::addDatabase("QSQLITE");
    database.setDatabaseName(data + "/library.sqlite");
    check(database.open(), database.lastError().text());
    initWorkspaceSettings();
    QSqlQuery query;
    check(query.exec("CREATE TABLE engines(id INTEGER PRIMARY KEY, name TEXT, launcher TEXT)"), query.lastError().text());
    check(openWorkspacePaths(data, {}), "Cannot initialize test library");
    check(query.exec("CREATE TABLE projects(id TEXT PRIMARY KEY,name TEXT,state BLOB)"), query.lastError().text());
    query.prepare("INSERT INTO projects VALUES (?,?,?)");
    query.addBindValue(projectKey);
    query.addBindValue("Recording review");
    query.addBindValue(QJsonDocument(storedWorkspacePaths({
        {"id", projectKey}, {"name", "Recording review"}, {"directory", project}, {"clips", clips},
        {"annotation", annotation}, {"speaker", "Speaker"}, {"language", "en"}, {"family", "v5turbo"},
    })).toJson(QJsonDocument::Compact));
    check(query.exec(), query.lastError().text());
    query.finish();
    EngineManager engine;
    TaskScheduler scheduler(data, data + "/outputs", engine);
    TrainingPanel panel(data, scheduler, [] { return QString(); }, [](QJsonObject) {});
    auto *output = panel.findChild<QComboBox *>("clipAudioOutput");
    check(output && output->count() == QMediaDevices::audioOutputs().size() + 1, "Missing startup audio inventory");
    const auto system = QMediaDevices::defaultAudioOutput();
    const auto expected = system.isNull() ? QStringLiteral("无可用音频输出")
        : QStringLiteral("系统默认 · %1").arg(system.description());
    check(output->itemText(0) == expected, "Default device name is absent from the output selector");
    output->addItem("Disconnected test device", QByteArray("fixture-removed"));
    output->setCurrentIndex(output->count() - 1);
    auto *mediaDevices = output->findChild<QMediaDevices *>();
    check(mediaDevices && QMetaObject::invokeMethod(mediaDevices, "audioOutputsChanged"), "Missing new audio inventory signal");
    check(output->currentIndex() == 0 && output->itemText(0) == expected, "Missing device failed to fall back to the system output");
    output->setItemText(0, "Stale label");
    const auto devices = reportedTrainingDevices(QStringLiteral("0\tNVIDIA GeForce RTX 4070 Laptop GPU\n2\tNVIDIA GeForce RTX 4060"));
    check(devices.size() == 2 && devices.value(2) == "NVIDIA GeForce RTX 4060"
        && reportedTrainingDevices(QStringLiteral("0\tCPU CPU训练,较慢")).value(0) == "CPU",
        "Cannot parse engine device names and ordinals");
    auto *device = panel.findChild<QComboBox *>("trainingDevice");
    check(device, "Cannot find the training device selector");
    panel.setDeviceNames(devices);
    check(device->currentText() == devices.value(0) && device->currentData().toString() == "0",
        "Training device must show the model and retain the request ordinal");
    device->setCurrentIndex(device->findData(2));
    panel.setDeviceNames({{0, devices.value(0)}});
    check(device->currentText() == QStringLiteral("原设备不可用") && device->currentData().toString() == "2",
        "An unavailable saved ordinal must survive a device refresh");
    panel.setDeviceNames(devices);
    check(device->currentText() == devices.value(2), "Returning hardware must recover its model name");
    panel.show();
    check(button(panel, QStringLiteral("切换整合包"))->isVisible()
        && !button(panel, QStringLiteral("查看引擎详情"))->isVisible()
        && !button(panel, QStringLiteral("重新检测"))->isVisible(),
        "The current training blocker did not display one applicable engine action");
    check(output->itemText(0) == expected, "Opening training did not refresh audio output");
    auto *table = panel.findChild<QTableWidget *>();
    check(table && table->rowCount() == 10, "Cannot load reviewed project");
    const auto newA = writeWave(root.filePath("new-clips/new-a.wav"), 16000, 700, 800);
    const auto newB = writeWave(root.filePath("new-clips/new-b.wav"), 16000, 700, 900);
    operateImport(panel, QStringLiteral("导入已切片录音"), {newA, newB}, QStringLiteral("录音导入预览"));
    check(table->rowCount() == 12, "Appending two clips did not retain all ten reviewed clips.");
    for (int index = 0; index < 10; ++index) {
        check(table->item(index, 2)->text() == QStringLiteral("已校对")
            && table->item(index, 3)->text() == QString("Reviewed line %1").arg(index), "A previous review was changed.");
    }
    for (int index = 10; index < 12; ++index)
        check(table->item(index, 2)->text() == QStringLiteral("待校对"), "A new clip was not marked pending.");
    QFile incoming(root.filePath("incoming-annotations.list"));
    check(incoming.open(QIODevice::WriteOnly), "Cannot write incoming annotations fixture");
    incoming.write("new-a.wav|Speaker|en|New line A\nnew-b.wav|Speaker|en|First B\n"
                   "new-b.wav|Speaker|en|Duplicate B\nabsent.wav|Speaker|en|Missing\nmalformed row\n");
    incoming.close();
    const auto report = operateImport(panel, QStringLiteral("导入标注"), {incoming.fileName()}, QStringLiteral("标注导入差异"));
    for (const auto &item : {QStringLiteral("唯一匹配 1 条"), QStringLiteral("音频缺失 1 条"),
                             QStringLiteral("重复片段 1 条"), QStringLiteral("格式错误 1 行")})
        check(report.contains(item), report);
    check(table->item(10, 3)->text() == "New line A" && table->item(11, 3)->text().isEmpty(),
        "The import changed an ambiguous row.");
    table->setCurrentCell(10, 0);
    table->setFocus();
    if (!QMediaDevices::defaultAudioOutput().isNull()) {
        auto *player = panel.findChild<QMediaPlayer *>();
        player->audioOutput()->setMuted(true);
        QTest::keyClick(table, Qt::Key_Space);
        check(QTest::qWaitFor([&] { return player->playbackState() == QMediaPlayer::PlayingState; }, 3000),
            "Space did not start clip playback.");
        QTest::keyClick(table, Qt::Key_Space);
        check(player->playbackState() == QMediaPlayer::PausedState, "Space did not pause clip playback.");
    }
    table->setCurrentCell(10, 3);
    table->editItem(table->item(10, 3));
    QLineEdit *editor = nullptr;
    check(QTest::qWaitFor([&] {
        for (auto *candidate : table->findChildren<QLineEdit *>()) {
            if (candidate->isVisible()) {
                editor = candidate;
                return true;
            }
        }
        return false;
    }, 1000), "Cannot open the subtitle editor.");
    editor->setFocus();
    editor->selectAll();
    QTest::keyClicks(editor, "Edited with spaces");
    QTest::keyClick(editor, Qt::Key_Return, Qt::ControlModifier);
    check(table->currentRow() == 11 && table->item(10, 3)->text() == "Edited with spaces"
        && table->item(10, 2)->text() == QStringLiteral("已校对"), "Saving the edit did not advance.");
    output->setItemText(0, "Stale dropdown label");
    output->showPopup();
    output->hidePopup();
    check(output->itemText(0) == expected, "Opening the audio menu did not refresh the default device label");
    {
        const auto gpt = project + "/fixture.ckpt";
        const auto sovits = project + "/fixture.pth";
        writeFixture(gpt, "GPT fixture");
        writeFixture(sovits, "SoVITS fixture");
        QString voiceLauncher;
        SynthesisPanel synthesis(data, scheduler, [&] { return voiceLauncher; });
        synthesis.show();
        QString interactionError;
        const auto useVoiceDialog = [&](const std::function<void(QDialog &)> &interact) {
            QTimer::singleShot(0, &synthesis, [&, interact] {
                auto *modal = qobject_cast<QDialog *>(QApplication::activeModalWidget());
                try {
                    check(modal, "The voice form did not open");
                    interact(*modal);
                } catch (const std::exception &error) {
                    interactionError = QString::fromUtf8(error.what());
                    if (modal)
                        modal->reject();
                }
            });
        };
        const auto reference = clips + "/clip-00.wav";
        const auto missingPrompt = [&](QDialog &modal) {
            const auto fields = modal.findChildren<QLineEdit *>();
            check(fields.size() == 4 && fields[1]->text() == gpt && fields[2]->text() == sovits
                && fields[3]->text() == reference, "Voice paths were not loaded");
            auto *prompt = modal.findChild<QPlainTextEdit *>();
            auto *save = button(modal, QStringLiteral("保存声音"));
            save->click();
            QStringList messages;
            for (const auto *label : modal.findChildren<QLabel *>()) {
                if (label->isVisible() && !label->text().isEmpty())
                    messages.append(label->text());
            }
            check(modal.isVisible() && modal.focusWidget() == prompt && fields[1]->text() == gpt
                && fields[2]->text() == sovits && fields[3]->text() == reference,
                QStringLiteral("A missing transcript closed the form, lost paths or focused the wrong field. %1").arg(messages.join(" | ")));
            prompt->setPlainText("Reviewed line 0");
        };
        useVoiceDialog([&](QDialog &modal) {
            missingPrompt(modal);
            auto *save = button(modal, QStringLiteral("保存声音"));
            save->click();
            check(!save->isEnabled(), "A running import permitted another submission");
            save->click();
        });
        synthesis.importVoice({{"id", projectKey}, {"name", "Finished voice"}, {"family", "v5turbo"}, {"gpt", gpt},
            {"sovits", sovits}, {"reference", reference}, {"prompt_language", QStringLiteral("英文")}});
        check(interactionError.isEmpty(), interactionError);
        QSqlQuery stored("SELECT settings FROM voices WHERE name='Finished voice'");
        check(stored.next() && readWorkspaceRecord(stored.value(0).toByteArray()).value("project_id") == projectKey
            && !stored.next(), "The trained voice was saved more than once or lost its project");

        const auto manualEngine = root.filePath("compatibility/first/Renamed build");
        writeFixture(manualEngine + "/webui.py");
        writeFixture(manualEngine + "/GPT_SoVITS/inference_webui_fast.py");
        QFile manifest(root.filePath("compatibility/compat-registry-v1.json"));
        check(manifest.open(QIODevice::ReadOnly), "Cannot open the registered synthesis fixture");
        scheduler.compatibility().install(manifest.readAll());
        voiceLauncher = manualEngine + "/go-webui.bat";
        const auto blocked = data + "/assets/models/v2/SoVITS";
        writeFixture(blocked);
        const auto manualVoice = QJsonObject{{"name", "Imported voice"}, {"family", "v2"}, {"gpt", gpt},
            {"sovits", sovits}, {"reference", reference}};
        useVoiceDialog([&](QDialog &modal) {
            missingPrompt(modal);
            const auto fields = modal.findChildren<QLineEdit *>();
            auto *save = button(modal, QStringLiteral("保存声音"));
            const auto moved = gpt + ".moved";
            check(QFile::rename(gpt, moved), "Cannot move the voice fixture");
            save->click();
            check(QFile::rename(moved, gpt), "Cannot restore the voice fixture");
            check(modal.isVisible() && modal.focusWidget() == fields[1], "A moved weight did not focus its field");
            save->click();
            check(QTest::qWaitFor([&] { return save->isEnabled(); }, 3000)
                && modal.isVisible() && fields[1]->text() == gpt && fields[2]->text() == sovits
                && fields[3]->text() == reference && modal.findChild<QPlainTextEdit *>()->toPlainText() == "Reviewed line 0",
                "A destination write failure closed the form or lost input");
            check(QDir(data + "/assets/models/v2/GPT").entryList(QDir::Files).isEmpty(),
                "The failed import left a partial copy in the library");
            check(QFile::remove(blocked), "Cannot unblock the destination fixture");
            save->click();
        });
        synthesis.importVoice(manualVoice);
        check(interactionError.isEmpty(), interactionError);
        useVoiceDialog([&](QDialog &modal) {
            modal.findChildren<QLineEdit *>().first()->setText("Cancelled voice");
            modal.findChild<QPlainTextEdit *>()->setPlainText("Reviewed line 0");
            button(modal, QStringLiteral("保存声音"))->click();
            button(modal, QStringLiteral("取消"))->click();
        });
        synthesis.importVoice(manualVoice);
        check(interactionError.isEmpty(), interactionError);
        QSqlQuery voices("SELECT name FROM voices ORDER BY name");
        for (const auto &name : {"Finished voice", "Imported voice"}) {
            check(voices.next() && voices.value(0).toString() == name, "A voice retry or cancellation saved the wrong preset");
        }
        check(!voices.next() && !synthesis.importing(), "Voice cancellation created a preset or left the copy running");
        check(query.exec("DELETE FROM voices WHERE name='Imported voice'"), query.lastError().text());
        QSqlQuery jobs("SELECT COUNT(*) FROM jobs");
        check(jobs.next() && jobs.value(0).toInt() == 0, "Saving a trained voice must not start a test synthesis");
    }
    const auto failureJob = QStringLiteral("11111111-3333-4555-8666-777777777777");
    writeFixture(data + "/jobs/" + failureJob + "/error.log", "Engine diagnostic log");
    QJsonObject failure{{"phase", QStringLiteral("语义提取")}, {"retry", "prepare"}, {"log_file", "error.log"}};
    auto failureResult = [&] {
        return QJsonDocument(QJsonObject{{"failure", failure}}).toJson(QJsonDocument::Compact);
    };
    query.prepare("INSERT INTO jobs(id,created,launcher,operation,state,request,message,result) "
                  "VALUES(?,'2026-11-28T00:00:00Z','','prepare','failed',?,?,?)");
    query.addBindValue(failureJob);
    query.addBindValue(QJsonDocument(QJsonObject{{"id", projectKey}}).toJson(QJsonDocument::Compact));
    query.addBindValue(QStringLiteral("语义提取阶段没有产出有效记录"));
    query.addBindValue(failureResult());
    check(query.exec(), query.lastError().text());
    panel.refreshEngineSelection();
    const auto notes = panel.findChildren<QLabel *>();
    check(std::any_of(notes.cbegin(), notes.cend(), [](const auto *label) {
        return label->isVisible() && label->text().contains(QStringLiteral("语义提取阶段没有产出有效记录"))
            && label->text().contains(QStringLiteral("准备数据"));
    }) && button(panel, QStringLiteral("打开本次任务日志"))->isVisible()
        && !button(panel, QStringLiteral("定位报告中的片段"))->isVisible(),
        "A task-level failure lost its phase, log, or retry advice, or assigned blame to a clip");

    const auto *clip = table->item(11, 0);
    failure["clip_name"] = clip->text();
    failure["phase"] = QStringLiteral("声学特征提取");
    query.prepare("UPDATE jobs SET request=?, result=? WHERE id=?");
    query.addBindValue(QJsonDocument(QJsonObject{{"id", projectKey},
        {"clip_ids", QJsonObject{{clip->text(), clip->data(Qt::UserRole + 1).toString()}}}}).toJson(QJsonDocument::Compact));
    query.addBindValue(failureResult());
    query.addBindValue(failureJob);
    check(query.exec(), query.lastError().text());
    panel.refreshEngineSelection();
    auto *jump = button(panel, QStringLiteral("定位报告中的片段"));
    check(jump->isVisible(), "A reliable clip ID was not offered");
    jump->click();
    check(table->currentRow() == 11, "Failure details did not navigate to the recorded clip ID");
    query.prepare("DELETE FROM jobs WHERE id=?");
    query.addBindValue(failureJob);
    check(query.exec(), query.lastError().text());

    for (int row = 0; row < table->rowCount(); ++row)
        table->item(row, 3)->setText(QStringLiteral("Reviewed clip %1").arg(row));
    table->item(1, 3)->setText({});
    check(QFile::remove(table->item(2, 0)->data(Qt::UserRole).toString()), "Cannot simulate a missing clip");
    writeFixture(table->item(3, 0)->data(Qt::UserRole).toString(), "Broken WAV");
    table->setCurrentCell(4, 0);
    button(panel, QStringLiteral("排除片段"))->click();
    button(panel, QStringLiteral("检查训练数据"))->click();
    for (const auto &filter : {QStringLiteral("空标注 1"), QStringLiteral("缺少或读不到文件 1"),
            QStringLiteral("无法解码 1"), QStringLiteral("已排除 1")})
        check(button(panel, filter)->isVisible(), QStringLiteral("Missing health count for %1").arg(filter));
    const auto summary = panel.findChildren<QLabel *>();
    check(std::any_of(summary.cbegin(), summary.cend(), [](const auto *label) {
        return label->isVisible() && label->text().contains(QStringLiteral("有效片段 8 · 音频总时长 5.00 秒"));
    }), "Health check counted invalid or excluded audio or lost the valid duration");
    button(panel, QStringLiteral("空标注 1"))->click();
    for (int row = 0; row < table->rowCount(); ++row)
        check(table->isRowHidden(row) == (row != 1), "The health filter selected a different clip");
    table->item(1, 3)->setText("Repaired transcript");
    button(panel, QStringLiteral("复查训练数据"))->click();
    check(!table->isRowHidden(0) && table->item(1, 3)->text() == "Repaired transcript"
        && !button(panel, QStringLiteral("空标注 0"))->isVisible(), "Rechecking did not clear the repaired clip's filter");
}

void scriptReview(const QDir &root)
{
    const auto data = root.filePath("training");
    QSqlQuery query;
    check(query.exec("CREATE TABLE IF NOT EXISTS voices(id TEXT PRIMARY KEY,name TEXT,settings BLOB)"), query.lastError().text());
    check(query.exec("DELETE FROM voices WHERE name='Finished voice'"), query.lastError().text());
    const QString voiceA = "a1111111-1111-1111-1111-111111111111";
    const QString voiceB = "b2222222-2222-2222-2222-222222222222";
    const QStringList voices{voiceA, voiceB, voiceA};
    query.prepare("INSERT INTO voices VALUES(?,?,?)");
    for (const auto &voice : {voiceA, voiceB}) {
        query.bindValue(0, voice);
        query.bindValue(1, voice == voiceA ? "A" : "B");
        query.bindValue(2, QByteArray(R"({"family":"v5turbo","default_language":"英文"})"));
        check(query.exec(), query.lastError().text());
    }
    const auto fake = root.filePath("offline-engine/go-webui.bat");
    check(QDir().mkpath(QFileInfo(fake).path()), "Cannot create fixture engine directory.");
    QFile launcher(fake);
    check(launcher.open(QIODevice::WriteOnly), "Cannot create fixture launcher.");
    launcher.write("@exit /b 1\r\n");
    launcher.close();
    EngineManager engine;
    TaskScheduler scheduler(data, data + "/outputs", engine);
    QJsonArray script;
    QStringList lineIds;
    query.prepare("INSERT INTO jobs(id,created,launcher,operation,state,request,result) VALUES(?,?,?,?,?,?,?)");
    for (int index = 0; index < 3; ++index) {
        const auto lineId = QString("line-%1").arg(index);
        lineIds.append(lineId);
        script.append(QJsonObject{{"id", lineId}, {"revision", "initial"}, {"voice", voices.at(index)},
                                  {"text", QString("Original line %1").arg(index)}});
        const auto wave = writeWave(root.filePath(QString("script-audio/%1.wav").arg(index)), 24000, 100, qint16(100 + index));
        const QJsonObject request{{"line_id", lineId}, {"line_revision", "initial"}, {"voice_id", voices.at(index)}};
        const QJsonObject result{{"audio", wave}, {"sha256", sha(wave)}};
        query.bindValue(0, QString("fixture-job-%1").arg(index));
        query.bindValue(1, "2026-01-01T00:00:00.000Z");
        query.bindValue(2, fake);
        query.bindValue(3, "synthesize");
        query.bindValue(4, "succeeded");
        query.bindValue(5, QJsonDocument(request).toJson(QJsonDocument::Compact));
        query.bindValue(6, QJsonDocument(result).toJson(QJsonDocument::Compact));
        check(query.exec(), query.lastError().text());
    }
    query.finish();
    script.append(QJsonObject{{"id", "line-never-generated"}, {"revision", "initial"}, {"voice", voiceA},
        {"text", "Never generated"}});
    setWorkspaceSetting("scriptLines", QString::fromUtf8(QJsonDocument(script).toJson(QJsonDocument::Compact)));
    QWidget parent;
    QString error;
    QTimer::singleShot(0, &parent, [&] {
        auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
        if (!dialog) {
            error = "Script dialogue did not open.";
            return;
        }
        try {
            auto *table = dialog->findChild<QTableWidget *>();
            check(table && table->rowCount() == 4 && table->item(0, 1)->text() == "A"
                && table->item(1, 1)->text() == "B" && table->item(2, 1)->text() == "A"
                && table->item(1, 3)->text() == QStringLiteral("已生成"), "Script voices or results were not loaded.");
            table->item(1, 2)->setText("Edited middle line");
            check(table->item(1, 3)->text() == QStringLiteral("修改后待重做"), "Editing did not invalidate the old result.");
            bool rejectedOldRevision = false;
            QTimer::singleShot(0, dialog, [&] {
                if (auto *warning = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
                    rejectedOldRevision = warning->windowTitle() == QStringLiteral("部分台词尚无成品")
                        && warning->detailedText().contains(QStringLiteral("第 2 行"))
                        && warning->detailedText().contains(QStringLiteral("第 4 行"));
                    warning->button(QMessageBox::Cancel)->click();
                }
            });
            button(*dialog, QStringLiteral("导出 SRT"))->click();
            check(rejectedOldRevision, "Subtitle export accepted the previous revision's audio");
            table->selectRow(1);
            button(*dialog, QStringLiteral("只重做所选"))->click();
        } catch (const std::exception &failure) {
            error = QString::fromUtf8(failure.what());
        }
        dialog->reject();
    });
    editScriptLines(&parent, scheduler, fake, voiceA, {}, [](const QString &) {});
    check(error.isEmpty(), error);
    check(query.exec("SELECT request FROM jobs ORDER BY rowid"), query.lastError().text());
    int records = 0;
    QJsonObject latest;
    while (query.next()) {
        latest = QJsonDocument::fromJson(query.value(0).toByteArray()).object();
        ++records;
    }
    check(records == 4 && latest.value("line_id").toString() == lineIds.at(1)
        && latest.value("line_revision").toString() != "initial" && latest.value("line_order").toInt() == 2
        && latest.value("text").toString() == "Edited middle line" && latest.value("voice_id").toString() == voiceB,
        "The selected-row retry changed another line or lost the edited snapshot.");
    check(QFileInfo(root.filePath("script-audio/1.wav")).isFile(), "Editing removed the previous revision's WAV.");
}

void openArchiveTestWorkspace(const QString &root)
{
    QSqlDatabase::removeDatabase(QSqlDatabase::defaultConnection);
    check(QDir().mkpath(root), "Cannot prepare archive workspace");
    auto db = QSqlDatabase::addDatabase("QSQLITE");
    db.setDatabaseName(root + "/library.sqlite");
    check(db.open(), db.lastError().text());
    initWorkspaceSettings();
    QSqlQuery query;
    check(query.exec("CREATE TABLE IF NOT EXISTS engines(id INTEGER PRIMARY KEY,name TEXT,launcher TEXT)"), query.lastError().text());
    check(query.exec("CREATE TABLE IF NOT EXISTS projects(id TEXT PRIMARY KEY,name TEXT,state BLOB)"), query.lastError().text());
    check(query.exec("CREATE TABLE IF NOT EXISTS voices(id TEXT PRIMARY KEY,name TEXT,settings BLOB)"), query.lastError().text());
    check(query.exec("CREATE TABLE IF NOT EXISTS jobs(id TEXT PRIMARY KEY,created TEXT,launcher TEXT,operation TEXT,state TEXT,"
                     "request BLOB,message TEXT,result BLOB)"), query.lastError().text());
    check(openWorkspacePaths(root, {}), "Cannot open archive workspace");
}

void archiveInterruptedTraining(const QString &source, const QString &target, const QString &archive,
                                const QString &job, const QString &sovits)
{
    openArchiveTestWorkspace(source);
    QJsonObject request;
    QString launcher;
    {
        QSqlQuery query;
        query.prepare("SELECT launcher,request FROM jobs WHERE id=? AND state='cancelled'");
        query.addBindValue(job);
        check(query.exec() && query.next(), "Missing interrupted training task");
        launcher = query.value(0).toString();
        request = readWorkspaceRecord(query.value(1).toByteArray());
    }
    const auto dataset = engineRoot(launcher) + "/logs/" + request.value("experiment").toString();
    QJsonObject project{
        {"id", request.value("id")}, {"name", "Restored training"}, {"directory", request.value("project")},
        {"clips", request.value("source")}, {"annotation", request.value("annotation")}, {"family", request.value("family")},
        {"language", "zh"}, {"speaker", "Speaker"}, {"experiment", request.value("experiment")},
        {"engine", launcher}, {"dataset", dataset},
    };
    if (!sovits.isEmpty())
        project["sovits"] = sovits;
    std::atomic_bool cancel = false;
    const auto plan = planProjectArchive(source, project, false, true, cancel);
    const auto preview = projectArchivePreview(plan);
    check(preview.counts.value("training") > 0 && preview.counts.value("checkpoints") > 0,
        "Real training artifacts or checkpoint were missing from the backup");
    writeProjectArchive(archive, plan, cancel);
    openArchiveTestWorkspace(target);
    const auto restored = restoreProjectArchive(target, archive, inspectProjectArchive(archive).manifestDigest, cancel);
    const auto ready = attachProjectTraining(target, restored, launcher, "20261006", cancel);
    check(ready.value("restored_resume_epoch").toInt() > 0 && ready.value("dataset").toString() != dataset,
        "Restored training did not validate an independent checkpoint");
    QSqlQuery parent("SELECT id,request FROM jobs WHERE state='interrupted'");
    check(parent.next(), "Missing restored interrupted record");
    auto next = readWorkspaceRecord(parent.value(1).toByteArray());
    next["resume_job"] = parent.value(0).toString();
    const auto bytes = QJsonDocument(next).toJson(QJsonDocument::Compact);
    QTextStream(stdout) << QString::fromUtf8(bytes) << Qt::endl;
}

void archiveExistingProject(const QString &source, const QString &target, const QString &archive, const QString &id)
{
    openArchiveTestWorkspace(source);
    QJsonObject project;
    {
        QSqlQuery query;
        query.prepare("SELECT state FROM projects WHERE id=?");
        query.addBindValue(id);
        check(query.exec() && query.next(), "Missing project for archive verification");
        project = readWorkspaceRecord(query.value(0).toByteArray());
    }
    const std::atomic_bool cancel = false;
    const auto plan = planProjectArchive(source, project, true, false, cancel);
    writeProjectArchive(archive, plan, cancel);
    openArchiveTestWorkspace(target);
    restoreProjectArchive(target, archive, inspectProjectArchive(archive).manifestDigest, cancel);
}

void projectArchiveRoundTrip(const QDir &scratch, const QString &targetRoot = {})
{
    const auto source = scratch.filePath("archive-source");
    const auto target = targetRoot.isEmpty() ? scratch.filePath("archive-destination") : targetRoot;
    openArchiveTestWorkspace(source);
    const auto projectId = QStringLiteral("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
    const auto project = source + "/projects/" + projectId;
    const auto clip = writeWave(project + "/clips/sample.wav", 16000, 250, 800);
    writeWave(project + "/raw/source.wav", 16000, 400, 900);
    const auto external = writeWave(scratch.filePath("custom-out/line.wav"), 22050, 750, 1200);
    const auto gpt = project + "/trained.ckpt";
    const auto voiceWeights = source + "/assets/shared.ckpt";
    const auto sovits = project + "/trained.pth";
    writeFixture(gpt, "shared training checkpoint");
    writeFixture(voiceWeights, "shared training checkpoint");
    writeFixture(sovits, "other checkpoint");
    const auto annotation = project + "/labels.list";
    writeFixture(annotation, clip.toUtf8() + "|Speaker|en|Keep this transcript\n");
    const auto voiceId = QStringLiteral("13131313-1313-4313-8313-131313131313");
    QJsonObject state{{"id", projectId}, {"name", "Archive project"}, {"directory", project}, {"raw", project + "/raw"},
        {"clips", project + "/clips"}, {"annotation", annotation}, {"gpt", gpt}, {"sovits", sovits},
        {"family", "v5turbo"}, {"engine", "Z:/unavailable/go-webui.bat"},
        {"clip_ids", QJsonObject{{"sample.wav", "preserved"}, {"missing.wav", "expected-missing"}}},
        {"reviews", QJsonObject{{"preserved", QJsonObject{{"text", "Keep this transcript"}, {"language", "en"}}}}}};
    {
        QSqlQuery query;
        query.prepare("INSERT INTO projects VALUES(?,?,?)");
        for (const QVariant &value : {QVariant(projectId), QVariant("Archive project"),
                                      QVariant(QJsonDocument(storedWorkspacePaths(state)).toJson(QJsonDocument::Compact))})
            query.addBindValue(value);
        check(query.exec(), query.lastError().text());
        query.prepare("INSERT INTO voices VALUES(?,?,?)");
        query.addBindValue(voiceId);
        query.addBindValue("Archive voice");
        query.addBindValue(QJsonDocument(storedWorkspacePaths({{"name", "Archive voice"}, {"project_id", projectId},
            {"gpt", voiceWeights}, {"sovits", sovits}, {"reference", clip}, {"prompt", "Keep the voice prompt"},
            {"family", "v5turbo"}, {"split", "fixture"}})).toJson(QJsonDocument::Compact));
        check(query.exec(), query.lastError().text());
        query.prepare("INSERT INTO jobs VALUES('original-job','2026-11-29T00:00:00Z','','synthesize','succeeded',?,'',?)");
        query.addBindValue(QJsonDocument(QJsonObject{{"voice_id", voiceId}, {"text", "Archived line"},
            {"external_output", true}}).toJson(QJsonDocument::Compact));
        query.addBindValue(QJsonDocument(QJsonObject{{"audio", external}, {"sha256", sha(external)}}).toJson(QJsonDocument::Compact));
        check(query.exec(), query.lastError().text());
    }
    std::atomic_bool cancelled = false;
    const auto plan = planProjectArchive(source, state, true, false, cancelled);
    const auto planned = projectArchivePreview(plan);
    check(planned.counts.value("raw") == 1 && planned.counts.value("clips") == 1
        && planned.counts.value("weights") == 4 && planned.counts.value("voices") == 1
        && planned.counts.value("results") == 1 && planned.missing == QStringList{"clips/missing.wav"}
        && plan.sources.size() < plan.manifest.value("files").toArray().size(), "Project preview or shared-blob deduplication failed");
    const auto omitted = planProjectArchive(source, state, false, false, cancelled);
    check(!projectArchivePreview(omitted).counts.contains("results"), "Optional results leaked into the smaller archive");
    const auto archive = scratch.filePath("round-trip.ez-project");
    writeProjectArchive(archive, plan, cancelled);
    const auto preview = inspectProjectArchive(archive);
    const auto archiveHash = sha(archive);
    cancelled = true;
    bool cancelledWrite = false;
    try {
        writeProjectArchive(archive, plan, cancelled);
    } catch (const std::exception &) {
        cancelledWrite = true;
    }
    cancelled = false;
    check(cancelledWrite && sha(archive) == archiveHash, "Cancellation replaced the previous archive");
    auto oversized = plan;
    auto entries = oversized.manifest.value("files").toArray();
    entries.append(QJsonObject{{"path", "raw/size-check.wav"}, {"sha256", QString(64, 'a')},
        {"size", QStorageInfo(scratch.absolutePath()).bytesAvailable() + 1}});
    oversized.manifest["files"] = entries;
    bool insufficient = false;
    try {
        writeProjectArchive(archive, oversized, cancelled);
    } catch (const std::exception &error) {
        insufficient = QString::fromUtf8(error.what()).contains(QStringLiteral("空间不足"));
    }
    check(insufficient && sha(archive) == archiveHash, "Free-space check was late or changed the previous archive");

    openArchiveTestWorkspace(target);
    QSqlQuery query;
    check(query.exec("INSERT INTO projects VALUES('already-there','Archive project','{}')"), query.lastError().text());
    const auto restored = restoreProjectArchive(target, archive, preview.manifestDigest, cancelled);
    const auto restoredId = restored.value("id").toString();
    check(restoredId != projectId && restored.value("name") == state.value("name") && !restored.contains("engine")
        && restored.value("reviews") == state.value("reviews") && restored.value("clip_ids") == state.value("clip_ids")
        && sha(restored.value("gpt").toString()) == sha(gpt) && sha(restored.value("sovits").toString()) == sha(sovits),
        "Independent restore lost project state, filenames or weights");
    QFile labels(restored.value("annotation").toString());
    check(labels.open(QIODevice::ReadOnly) && labels.readAll() == restored.value("clips").toString().toUtf8()
        + "/sample.wav|Speaker|en|Keep this transcript\n", "Restored annotation still refers to its original workspace");
    check(query.exec("SELECT id,settings FROM voices") && query.next(), query.lastError().text());
    const auto restoredVoice = query.value(0).toString();
    const auto options = readWorkspaceRecord(query.value(1).toByteArray());
    check(restoredVoice != voiceId && options.value("project_id") == restoredId
        && options.value("prompt") == "Keep the voice prompt" && options.value("split") == "fixture"
        && sha(options.value("reference").toString()) == sha(clip) && sha(options.value("gpt").toString()) == sha(gpt),
        "Restored voice failed to retain its project, prompt or assets");
    check(query.exec("SELECT request,result FROM jobs") && query.next(), query.lastError().text());
    const auto request = readWorkspaceRecord(query.value(0).toByteArray());
    const auto result = readWorkspaceResult(query.value(1).toByteArray(), request);
    check(request.value("project_id") == restoredId && request.value("voice_id") == restoredVoice
        && sha(result.value("audio").toString()) == sha(external), "Restoring a custom output broke its associations or bytes");
    const auto damaged = scratch.filePath("damaged.ez-project");
    check(QFile::copy(archive, damaged), "Cannot prepare damaged archive fixture");
    QFile tamper(damaged);
    check(tamper.open(QIODevice::ReadWrite) && tamper.seek(tamper.size() - 1), "Cannot reach archive payload");
    const auto last = tamper.read(1);
    check(last.size() == 1 && tamper.seek(tamper.size() - 1) && tamper.write(QByteArray(1, last.at(0) ^ 1)) == 1,
        "Cannot alter the archive payload");
    tamper.close();
    bool rejected = false;
    try {
        restoreProjectArchive(target, damaged, preview.manifestDigest, cancelled);
    } catch (const std::exception &) {
        rejected = true;
    }
    check(rejected && query.exec("SELECT COUNT(*) FROM projects") && query.next() && query.value(0).toInt() == 2
        && QDir(target + "/projects").entryList(QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot).size() == 1
        && QFileInfo(clip).isFile(), "Failed restore left a partial project or altered the source");
}

}

int main(int argc, char **argv)
{
    QApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
    QApplication app(argc, argv);
    app.setQuitOnLastWindowClosed(false);
    try {
        const auto arguments = app.arguments();
        if (arguments.size() == 4 && arguments.at(1) == "--capture-adaptation") {
            liveDraftCapture(arguments.at(2), arguments.at(3));
            return 0;
        }
        if (arguments.size() == 5 && arguments.at(1) == "--apply-local-adaptation") {
            const auto evidence = readCompatibilityTestEvidence(arguments.at(2));
            EngineManager engine;
            CompatibilityRegistry registry(arguments.at(3), engine);
            const auto count = registry.applyLocalResults(arguments.at(4), evidence.test, evidence.passed);
            check(count > 0, "No local verification was applied");
            QTextStream(stdout) << "Applied " << count << " isolated operations at formal revision " << registry.revision() << Qt::endl;
            return 0;
        }
        if (arguments.size() == 4 && arguments.at(1) == "--project-archive-round-trip") {
            projectArchiveRoundTrip(QDir(arguments.at(2)), arguments.at(3));
            QTextStream(stdout) << "Project archive round trip passed." << Qt::endl;
            return 0;
        }
        if (arguments.size() == 7 && arguments.at(1) == "--project-archive-recover-training") {
            archiveInterruptedTraining(arguments.at(2), arguments.at(3), arguments.at(4), arguments.at(5), arguments.at(6));
            return 0;
        }
        if (arguments.size() == 6 && arguments.at(1) == "--project-archive-existing") {
            archiveExistingProject(arguments.at(2), arguments.at(3), arguments.at(4), arguments.at(5));
            return 0;
        }
        if (arguments.size() != 2)
            return 2;
        QTemporaryDir scratch(QDir(arguments.at(1)).filePath("workflow-components-XXXXXX"));
        check(scratch.isValid(), "Cannot create temporary project fixtures");
        const QDir root(scratch.path());
        engineCompatibility(root);
        draftExport(root);
        localCompatibilityEvidence(root);
        wizardDraftProtection(root);
        recordings(root);
        exports(root);
        trainingReview(root);
        scriptReview(root);
        comboPopupPlacement();
        projectArchiveRoundTrip(root);
        QTextStream(stdout) << "Compatibility registry, recording append, failed/cancelled copy, Qt label review, script revision, mixed-rate WAV export and dropdown placement passed."
                            << Qt::endl;
    } catch (const std::exception &error) {
        QTextStream(stderr) << error.what() << Qt::endl;
        return 1;
    }
    return 0;
}
