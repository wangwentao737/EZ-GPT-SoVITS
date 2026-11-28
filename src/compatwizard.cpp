#include "compatwizard.h"
#include "compatdraft.h"
#include "compatibility.h"
#include "compatverification.h"
#include "ui.h"

#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFormLayout>
#include <QHeaderView>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QLocalSocket>
#include <QMenu>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProcess>
#include <QPushButton>
#include <QRegularExpression>
#include <QSaveFile>
#include <QScopedValueRollback>
#include <QTableWidget>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>
#include <QVBoxLayout>
#include <QWizard>
#include <QtConcurrentRun>
#include <algorithm>
#include <stdexcept>
#include <utility>

namespace {
using namespace ez::adaptation;

struct ScanResult {
    Capture capture;
    QString error;
};

struct EvidenceResult {
    ez::CompatibilityTestEvidence evidence;
    QString error;
};

QString outcomeStatus(const Check &check, const Entry &entry, const QString &language, const ez::CompatibilityTestEvidence &evidence)
{
    const auto matches = [&](const QJsonValue &value) {
        const auto record = value.toObject();
        return record.value("operation") == check.operation && record.value("family").toString() == check.family
            && record.value("language").toString() == language;
    };
    if (entry.result == "failed")
        return QStringLiteral("未通过（草稿）");
    if (std::any_of(evidence.passed.begin(), evidence.passed.end(), matches))
        return QStringLiteral("已通过");
    if (std::any_of(evidence.failed.begin(), evidence.failed.end(), matches))
        return QStringLiteral("未通过");
    return QStringLiteral("待验收");
}

QList<QStringList> verificationRows(const Capture &capture, const Draft &draft, const ez::CompatibilityTestEvidence &evidence)
{
    QList<QStringList> rows;
    for (const auto &entry : draft.entries) {
        const auto &check = capture.checks.at(entry.checkIndex);
        const auto languages = check.operation == "synthesize" && entry.result != "failed"
            ? ez::synthesisLanguages() : QStringList{check.language};
        for (const auto &language : languages) {
            auto label = check.label();
            if (check.operation == "synthesize" && !language.isEmpty())
                label += QStringLiteral(" · ") + language;
            rows.append({label, outcomeStatus(check, entry, language, evidence)});
        }
    }
    return rows;
}

QString sendToWorkspace(const QString &name, const QJsonObject &request)
{
    QLocalSocket connection;
    connection.connectToServer(name);
    if (!connection.waitForConnected(3000))
        return QStringLiteral("常用工作台已关闭。重新打开后可在「设置」应用隔离工作台的验收结果。");
    const auto message = QJsonDocument(request).toJson(QJsonDocument::Compact) + '\n';
    if (connection.write(message) != message.size()
        || (connection.bytesToWrite() > 0 && !connection.waitForBytesWritten(3000)))
        return QStringLiteral("无法将验收请求发送到常用工作台。");
    while (!connection.canReadLine()) {
        if (!connection.waitForReadyRead(45000))
            return QStringLiteral("常用工作台没有返回验收结果。可在「设置」查看或重新应用。");
    }
    const auto response = QJsonDocument::fromJson(connection.readLine(65537)).object();
    return response.value("message").toString(QStringLiteral("常用工作台返回的验收结果无效。"));
}

class Wizard final : public QWizard {
public:
    Wizard(const QString &directory, const QString &baseline, QString workspaceConnection)
        : workspaceConnection_(std::move(workspaceConnection))
    {
        setWindowTitle(QStringLiteral("EZ · 整合包适配向导"));
        resize(980, 670);
        setMinimumSize(780, 550);
        setWizardStyle(QWizard::ModernStyle);
        setOption(QWizard::NoBackButtonOnStartPage);
        setOption(QWizard::HaveCustomButton1);
        setOption(QWizard::HaveCustomButton2);
        setButtonText(QWizard::CustomButton1, QStringLiteral("保存草稿"));
        setButtonText(QWizard::CustomButton2, QStringLiteral("草稿另存为…"));
        setButtonText(QWizard::BackButton, QStringLiteral("上一步"));
        setButtonText(QWizard::NextButton, QStringLiteral("下一步"));
        setButtonText(QWizard::CancelButton, QStringLiteral("关闭"));
        setButtonText(QWizard::FinishButton, QStringLiteral("导出待审资料"));
        button(QWizard::NextButton)->setObjectName("primary");
        setupPackage();
        setupCapture();
        setupDraft();
        package_->setText(QDir::toNativeSeparators(directory));
        baseline_->setText(QDir::toNativeSeparators(baseline));
        autosave_.setSingleShot(true);
        autosave_.setInterval(850);
        connect(&autosave_, &QTimer::timeout, this, [this] { saveSession(false, true); });
        for (auto *field : {package_, baseline_, id_, name_, origin_})
            connect(field, &QLineEdit::textChanged, this, &Wizard::draftChanged);
        connect(adapter_, &QComboBox::currentIndexChanged, this, &Wizard::draftChanged);
        connect(id_, &QLineEdit::textChanged, this, &Wizard::refreshFinish);
        connect(this, &QWizard::customButtonClicked, this, [this](int button) {
            if (button == QWizard::CustomButton1)
                saveSession();
            if (button == QWizard::CustomButton2)
                saveSession(true);
        });
        connect(this, &QWizard::currentIdChanged, this, [this](int page) {
            if (page == 1)
                refreshCapturePage();
            if (page == 2)
                refreshFinish();
            if (page >= 0)
                refreshDraftStatus();
        });
        connect(&scan_, &QFutureWatcher<ScanResult>::finished, this, [this] {
            const auto result = scan_.result();
            scanButton_->setEnabled(true);
            quick_->setEnabled(true);
            button(QWizard::BackButton)->setEnabled(true);
            if (!result.error.isEmpty()) {
                captureText_->setPlainText(result.error);
                return;
            }
            applyCapture(result.capture);
            draftChanged();
        });
        connect(&evidence_, &QFutureWatcher<EvidenceResult>::finished, this, [this] {
            const auto result = evidence_.result();
            evidenceButton_->setEnabled(true);
            reportButton_->setEnabled(true);
            if (currentId() != 2 || localTestFile_ != evidenceFile_)
                return;
            if (!currentTestMatches(currentDraft())) {
                exportError_->setText(QStringLiteral("验收范围已变化，请重新导出并核对当前结果。"));
                return;
            }
            if (readingReport_) {
                exportError_->clear();
                showReport(result.evidence);
            } else if (!result.error.isEmpty()) {
                exportError_->setText(result.error);
            } else {
                showEvidence(result.evidence);
            }
        });
    }

    ~Wizard() override { scan_.waitForFinished(); }

protected:
    void reject() override
    {
        if (confirmDraftReplacement())
            QWizard::reject();
    }

    bool validateCurrentPage() override
    {
        if (currentId() == 0) {
            try {
                const auto path = ez::engineRoot(QDir(package_->text().trimmed()).filePath("go-webui.bat"));
                if (path.compare(scanPath_, Qt::CaseInsensitive) != 0 || adapter_->currentText() != scanAdapter_) {
                    capture_ = {};
                    previousCapture_ = {};
                    rows_ = {};
                    setLocalTestFile({});
                }
                scanPath_ = path;
                scanAdapter_ = adapter_->currentText();
                const auto baselinePath = baseline_->text().trimmed();
                baselineList_ = !restoredBaseline_.isEmpty() && baselinePath == restoredBaselinePath_
                    ? restoredBaseline_ : loadBaseline(baselinePath);
                activeBaselinePath_ = baselinePath;
                packageError_->clear();
            } catch (const std::exception &error) {
                packageError_->setText(QString::fromUtf8(error.what()));
                return false;
            }
        }
        return currentId() != 1 || (!scan_.isRunning() && !capture_.directory.isEmpty());
    }

    void accept() override
    {
        exportFiles(false);
    }

private:
    static QVBoxLayout *stepLayout(QWizardPage *page, int step, const QString &title, const QString &help)
    {
        auto *layout = new QVBoxLayout(page);
        auto *header = ez::ui::pageHeader(layout, page, title);
        header->addWidget(ez::ui::hint(QStringLiteral("步骤 %1 / 3").arg(step), page));
        layout->setContentsMargins(9, 9, 9, 5);
        layout->addWidget(ez::ui::hint(help, page));
        return layout;
    }

    void setupPackage()
    {
        auto *page = new QWizardPage(this);
        auto *layout = stepLayout(page, 1, QStringLiteral("选择整合包"),
            QStringLiteral("选择包含 go-webui.bat、可独立启动的整合包副本。"));
        auto *card = new QWidget(page);
        card->setObjectName("card");
        auto *form = new QFormLayout(card);
        form->setContentsMargins(16, 14, 16, 14);
        form->setSpacing(10);
        form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        layout->addWidget(card);
        package_ = pathField(form, QStringLiteral("整合包副本"), false);
        baseline_ = pathField(form, QStringLiteral("基准清单"), true);
        baseline_->setPlaceholderText(QStringLiteral("留空使用向导内置清单"));
        adapter_ = new QComboBox(page);
        adapter_->addItems(ez::supportedEngineAdapters());
        form->addRow(QStringLiteral("对照的适配器"), adapter_);
        adapter_->setToolTip(QStringLiteral("不确定时先选 20261006。旧版快速推理入参不匹配时，可改选 0725-cu124。"));
        baseline_->setToolTip(QStringLiteral("也可使用上游 main 中的 registry-v1.json 作为基准。"));
        auto *manual = new QPushButton(QStringLiteral("打开新手手册"), page);
        manual->setObjectName("quiet");
        connect(manual, &QPushButton::clicked, this, [this] {
            const auto path = QDir(QCoreApplication::applicationDirPath()).filePath("compat/quickstart-zh.md");
            if (!QDesktopServices::openUrl(QUrl::fromLocalFile(path)))
                packageError_->setText(QStringLiteral("手册位于便携目录的 compat/quickstart-zh.md。"));
        });
        auto *actions = new QHBoxLayout;
        auto *openDraft = new QPushButton(QStringLiteral("恢复草稿…"), page);
        connect(openDraft, &QPushButton::clicked, this, &Wizard::restoreSession);
        actions->addWidget(openDraft);
        actions->addWidget(manual);
        actions->addStretch();
        layout->addLayout(actions);
        packageError_ = ez::ui::hint({}, page);
        layout->addWidget(packageError_);
        draftStatus_[0] = ez::ui::hint({}, page);
        layout->addWidget(draftStatus_[0]);
        layout->addStretch(1);
        setPage(0, page);
    }

    void setupCapture()
    {
        auto *page = new QWizardPage(this);
        auto *layout = stepLayout(page, 2, QStringLiteral("核对接口"),
            QStringLiteral("先启动副本的 WebUI。验收语音合成时，还需在 WebUI 打开快速推理。"));
        ports_ = ez::ui::hint({}, page);
        auto *actions = new QHBoxLayout;
        actions->addWidget(ports_, 1);
        quick_ = new QCheckBox(QStringLiteral("同时采集快速推理"), page);
        quick_->setChecked(true);
        actions->addWidget(quick_);
        scanButton_ = new QPushButton(QStringLiteral("采集并核对"), page);
        scanButton_->setObjectName("primary");
        actions->addWidget(scanButton_);
        layout->addLayout(actions);
        captureText_ = new QPlainTextEdit(page);
        captureText_->setReadOnly(true);
        captureText_->setPlaceholderText(QStringLiteral("点击「采集并核对」查看接口差异和缺失资源。"));
        layout->addWidget(captureText_, 1);
        captureStatus_ = ez::ui::hint({}, page);
        layout->addWidget(captureStatus_);
        auto *fallback = new QHBoxLayout;
        auto *switchPack = new QPushButton(QStringLiteral("切换整合包"), page);
        auto *report = new QPushButton(QStringLiteral("导出适配报告"), page);
        switchPack->setObjectName("quiet");
        report->setObjectName("quiet");
        fallback->addWidget(switchPack);
        fallback->addWidget(report);
        fallback->addStretch();
        layout->addLayout(fallback);
        connect(switchPack, &QPushButton::clicked, this, [this] { if (!scan_.isRunning()) back(); });
        connect(report, &QPushButton::clicked, this, [this] { showReport({}); });
        draftStatus_[1] = ez::ui::hint({}, page);
        layout->addWidget(draftStatus_[1]);
        connect(quick_, &QCheckBox::toggled, this, [this] {
            capture_ = {};
            captureStatus_->clear();
            captureText_->clear();
            button(QWizard::NextButton)->setEnabled(false);
            draftChanged();
        });
        connect(scanButton_, &QPushButton::clicked, this, [this] {
            if (!capture_.directory.isEmpty())
                draftChanged();
            capture_ = {};
            captureStatus_->clear();
            scanButton_->setEnabled(false);
            quick_->setEnabled(false);
            button(QWizard::BackButton)->setEnabled(false);
            button(QWizard::NextButton)->setEnabled(false);
            captureText_->setPlainText(QStringLiteral("正在检查脚本、服务归属和接口…"));
            scan_.setFuture(QtConcurrent::run([path = scanPath_, adapter = scanAdapter_, quick = quick_->isChecked()] {
                try {
                    return ScanResult{scan(path, adapter, quick), {}};
                } catch (const std::exception &error) {
                    return ScanResult{{}, QString::fromUtf8(error.what())};
                }
            }));
        });
        setPage(1, page);
    }

    void setupDraft()
    {
        auto *page = new QWizardPage(this);
        auto *layout = stepLayout(page, 3, QStringLiteral("验收与导出"),
            QStringLiteral("选定待验收操作，到隔离工作台实测后返回查看结果。"));
        auto *package = new QWidget(page);
        package->setObjectName("toolbar");
        auto *form = new QFormLayout(package);
        form->setContentsMargins(14, 9, 14, 9);
        form->setSpacing(7);
        form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        id_ = new QLineEdit(page);
        id_->setPlaceholderText(QStringLiteral("例如 gpt-sovits-20270115-cu124"));
        name_ = new QLineEdit(page);
        name_->setPlaceholderText(QStringLiteral("可与整合包发布名称一致"));
        origin_ = new QLineEdit(page);
        origin_->setPlaceholderText(QStringLiteral("发布页链接或归档文件名"));
        form->addRow(QStringLiteral("整合包 ID"), id_);
        form->addRow(QStringLiteral("显示名称"), name_);
        form->addRow(QStringLiteral("公开来源"), origin_);
        layout->addWidget(package);
        checks_ = new QTableWidget(0, 4, page);
        checks_->setHorizontalHeaderLabels({QStringLiteral("操作"), QStringLiteral("接口与资源"), QStringLiteral("实测结果"), QStringLiteral("任务号或现象")});
        ez::ui::styleTable(checks_);
        checks_->horizontalHeader()->setSectionResizeMode(3, QHeaderView::Stretch);
        checks_->setColumnWidth(0, 147);
        checks_->setColumnWidth(1, 133);
        checks_->setColumnWidth(2, 134);
        checks_->setMinimumHeight(144);
        layout->addWidget(checks_, 1);
        checkDetails_ = ez::ui::hint({}, page);
        checkDetails_->hide();
        layout->addWidget(checkDetails_);
        connect(checks_, &QTableWidget::currentCellChanged, this, [this](int row) {
            const auto detail = row < 0 || row >= capture_.checks.size() ? QString()
                : capture_.checks.at(row).issue.simplified().left(200);
            checkDetails_->setText(detail);
            checkDetails_->setVisible(!detail.isEmpty());
        });
        auto *actions = new QHBoxLayout;
        auto *localTest = new QPushButton(QStringLiteral("导出本机测试清单"), page);
        connect(localTest, &QPushButton::clicked, this, [this] { exportFiles(true); });
        launchTest_ = new QPushButton(QStringLiteral("打开工作台测试"), page);
        launchTest_->setObjectName("primary");
        connect(launchTest_, &QPushButton::clicked, this, &Wizard::launchTestWorkspace);
        actions->addWidget(launchTest_);
        evidenceButton_ = new QPushButton(QStringLiteral("查看本机验收结果"), page);
        actions->addWidget(evidenceButton_);
        actions->addStretch();
        actions->addWidget(localTest);
        auto *reports = new QPushButton(QStringLiteral("报告与文件"), page);
        reports->setObjectName("quiet");
        reports->setProperty("menuButton", true);
        auto *reportMenu = new QMenu(reports);
        reportButton_ = reportMenu->addAction(QStringLiteral("导出适配报告"));
        openOutput_ = reportMenu->addAction(QStringLiteral("打开导出目录"));
        openOutput_->setEnabled(false);
        reports->setMenu(reportMenu);
        actions->addWidget(reports);
        layout->addLayout(actions);
        connect(openOutput_, &QAction::triggered, this, [this] { QDesktopServices::openUrl(QUrl::fromLocalFile(exported_)); });
        connect(evidenceButton_, &QPushButton::clicked, this, [this] { reviewEvidence(false); });
        connect(reportButton_, &QAction::triggered, this, [this] { reviewEvidence(true); });
        exportError_ = ez::ui::hint({}, page);
        layout->addWidget(exportError_);
        draftStatus_[2] = ez::ui::hint({}, page);
        layout->addWidget(draftStatus_[2]);
        setPage(2, page);
    }

    QLineEdit *pathField(QFormLayout *form, const QString &label, bool file)
    {
        auto *value = new QLineEdit(this);
        auto *browse = new QPushButton(QStringLiteral("浏览…"), this);
        auto *row = new QHBoxLayout;
        row->addWidget(value, 1);
        row->addWidget(browse);
        form->addRow(label, row);
        connect(browse, &QPushButton::clicked, this, [this, value, file] {
            const auto picked = file
                ? QFileDialog::getOpenFileName(this, QStringLiteral("选择基准清单"), value->text(), QStringLiteral("JSON (*.json)"))
                : QFileDialog::getExistingDirectory(this, QStringLiteral("选择整合包副本"), value->text());
            if (!picked.isEmpty())
                value->setText(QDir::toNativeSeparators(picked));
        });
        return value;
    }

    void refreshCapturePage()
    {
        try {
            const auto ports = ez::enginePorts(scanPath_, scanAdapter_);
            ports_->setText(QStringLiteral("主服务端口 %1，快速推理端口 %2。").arg(ports.main).arg(ports.inference));
        } catch (const std::exception &error) {
            ports_->setText(QString::fromUtf8(error.what()));
        }
        if (capture_.directory.isEmpty())
            captureText_->clear();
        button(QWizard::NextButton)->setEnabled(!capture_.directory.isEmpty() && !scan_.isRunning());
    }

    void applyCapture(Capture capture)
    {
        bool retest = false;
        for (const auto &old : previousCapture_.checks) {
            for (const auto &now : capture.checks) {
                if (old.anchor() != now.anchor() || (previousCapture_.fingerprint == capture.fingerprint
                    && old.scripts == now.scripts && old.issue == now.issue))
                    continue;
                auto row = rows_.value(old.anchor()).toObject();
                if (row.value("result") == "passed" || row.value("result") == "failed") {
                    row["result"] = "unverified";
                    rows_[old.anchor()] = row;
                    retest = true;
                }
                break;
            }
        }
        if (retest) {
            setLocalTestFile({});
            captureStatus_->setText(QStringLiteral("部分接口或资源已变化。已保留记录，对应项目需要重新验收。"));
        }
        capture_ = std::move(capture);
        previousCapture_ = capture_;
        QStringList report{QStringLiteral("主服务 %1 · Gradio %2")
            .arg(capture_.ports.main).arg(capture_.main.config.value("version").toString())};
        if (capture_.inferenceIssue.isEmpty())
            report << QStringLiteral("快速推理 %1 · Gradio %2")
                .arg(capture_.ports.inference).arg(capture_.inference.config.value("version").toString());
        else
            report << capture_.inferenceIssue;
        report << QString();
        for (const auto &check : capture_.checks)
            report << check.label() + QStringLiteral(" · ")
                + (check.issue.isEmpty() ? QStringLiteral("可进入实际验收") : check.issue);
        captureText_->setPlainText(report.join('\n'));
        fillChecks();
        button(QWizard::NextButton)->setEnabled(true);
    }

    void fillChecks()
    {
        checks_->setRowCount(0);
        for (const auto &check : capture_.checks) {
            const auto row = checks_->rowCount();
            checks_->insertRow(row);
            auto *operation = new QTableWidgetItem(check.label());
            operation->setFlags(operation->flags() & ~Qt::ItemIsEditable);
            checks_->setItem(row, 0, operation);
            auto *finding = new QTableWidgetItem(check.issue.isEmpty() ? QStringLiteral("可以实测") : QStringLiteral("有待处理项"));
            finding->setFlags(finding->flags() & ~Qt::ItemIsEditable);
            finding->setToolTip(check.issue);
            checks_->setItem(row, 1, finding);
            auto *result = new QComboBox(checks_);
            result->addItem(QStringLiteral("不纳入"), QString());
            result->addItem(QStringLiteral("待验收"), QStringLiteral("unverified"));
            if (check.issue.isEmpty())
                result->addItem(QStringLiteral("通过"), QStringLiteral("passed"));
            result->addItem(QStringLiteral("未通过"), QStringLiteral("failed"));
            if (check.operation == "start" && check.issue.isEmpty())
                result->setCurrentIndex(1);
            connect(result, &QComboBox::currentIndexChanged, this, &Wizard::refreshFinish);
            checks_->setCellWidget(row, 2, result);
            auto *evidence = new QLineEdit(checks_);
            evidence->setPlaceholderText(QStringLiteral("填任务号、音频摘要或错误信息"));
            checks_->setCellWidget(row, 3, evidence);
            const auto key = check.anchor();
            if (const auto saved = rows_.value(key).toObject(); !saved.isEmpty()) {
                const auto selected = result->findData(saved.value("result").toString());
                result->setCurrentIndex(selected >= 0 ? selected : result->findData(QStringLiteral("unverified")));
                evidence->setText(saved.value("evidence").toString());
            }
            const auto remember = [this, key, result, evidence] {
                rows_[key] = QJsonObject{{"result", result->currentData().toString()}, {"evidence", evidence->text()}};
                draftChanged();
            };
            connect(result, &QComboBox::currentIndexChanged, this, remember);
            connect(evidence, &QLineEdit::textChanged, this, remember);
        }
    }

    void refreshFinish()
    {
        if (currentId() != 2)
            return;
        const auto draft = currentDraft();
        const bool hasEntry = !draft.entries.isEmpty();
        button(QWizard::FinishButton)->setEnabled(hasEntry);
        const bool reusable = hasEntry && currentTestMatches(draft);
        launchTest_->setText(reusable ? QStringLiteral("打开工作台测试") : localTestFile_.isEmpty()
            ? QStringLiteral("导出并打开测试工作台") : QStringLiteral("重新导出并测试"));
        launchTest_->setEnabled(hasEntry);
    }

    Draft currentDraft() const
    {
        Draft draft{id_->text().trimmed(), name_->text().trimmed(), origin_->text().trimmed(), baselineList_, {}};
        for (int row = 0; row < checks_->rowCount(); ++row) {
            const auto result = qobject_cast<QComboBox *>(checks_->cellWidget(row, 2))->currentData().toString();
            if (result.isEmpty())
                continue;
            const auto evidence = qobject_cast<QLineEdit *>(checks_->cellWidget(row, 3))->text();
            draft.entries.append({row, result, evidence});
        }
        return draft;
    }

    bool exportFiles(bool local)
    {
        try {
            const auto draft = currentDraft();
            validateDraft(capture_, draft, local);
            auto previousExport = exported_;
            if (previousExport.isEmpty() && !localTestFile_.isEmpty())
                previousExport = QFileInfo(localTestFile_).absolutePath();
            const auto start = previousExport.isEmpty() ? QString() : QFileInfo(previousExport).absolutePath();
            const auto parent = QFileDialog::getExistingDirectory(this, QStringLiteral("选择导出资料的文件夹"), start);
            if (parent.isEmpty())
                return false;
            exported_ = exportDraft(capture_, draft, parent, local);
            if (local) {
                setLocalTestFile(QDir(exported_).filePath("registry-local-test.json"));
                draftChanged();
                refreshFinish();
            }
            openOutput_->setEnabled(true);
            exportError_->setText(QStringLiteral("已导出到 %1").arg(QDir::toNativeSeparators(exported_)));
            return true;
        } catch (const std::exception &error) {
            exportError_->setText(QString::fromUtf8(error.what()));
            return false;
        }
    }

    QLabel *sessionStatus() const
    {
        return currentId() == 2 ? exportError_ : currentId() == 1 ? captureStatus_ : packageError_;
    }

    void refreshDraftStatus()
    {
        auto message = dirty_ ? QStringLiteral("草稿未保存") : draftFile_.isEmpty() ? QString()
            : QStringLiteral("草稿已保存 · %1").arg(QDir::toNativeSeparators(draftFile_));
        if (!saveError_.isEmpty())
            message += QStringLiteral(" · %1。可点「保存草稿」重试，或选择「草稿另存为」。").arg(saveError_);
        for (auto *label : draftStatus_) {
            label->setText(message);
            label->setVisible(!message.isEmpty());
        }
        button(QWizard::CustomButton2)->setEnabled(!draftFile_.isEmpty() || !saveError_.isEmpty());
    }

    void draftChanged()
    {
        if (restoring_)
            return;
        dirty_ = true;
        if (!draftFile_.isEmpty())
            autosave_.start();
        refreshDraftStatus();
    }

    bool confirmDraftReplacement()
    {
        if (!dirty_)
            return true;
        const bool pending = autosave_.isActive();
        autosave_.stop();
        QMessageBox prompt(QMessageBox::Warning, QStringLiteral("草稿尚未保存"),
            QStringLiteral("是否保存当前适配草稿的更改？"), QMessageBox::NoButton, this);
        auto *save = prompt.addButton(QStringLiteral("保存"), QMessageBox::AcceptRole);
        auto *discard = prompt.addButton(QStringLiteral("放弃更改"), QMessageBox::DestructiveRole);
        auto *stay = prompt.addButton(QStringLiteral("继续编辑"), QMessageBox::RejectRole);
        prompt.setDefaultButton(stay);
        prompt.setEscapeButton(stay);
        prompt.exec();
        if (prompt.clickedButton() == save)
            return saveSession();
        if (prompt.clickedButton() == discard)
            return true;
        if (pending)
            autosave_.start();
        return false;
    }

    bool saveSession(bool saveAs = false, bool automatic = false)
    {
        if (automatic && (!dirty_ || draftFile_.isEmpty()))
            return false;
        if (automatic && saveDialogOpen_) {
            autosave_.start();
            return false;
        }
        try {
            auto path = draftFile_;
            if (saveAs || path.isEmpty()) {
                QScopedValueRollback<bool> choosing(saveDialogOpen_, true);
                QFileDialog chooser(this, QStringLiteral("保存适配草稿"),
                    path.isEmpty() ? QStringLiteral("适配草稿.ez-adaptation.json") : path,
                    QStringLiteral("适配草稿 (*.ez-adaptation.json)"));
                chooser.setAcceptMode(QFileDialog::AcceptSave);
                chooser.setDefaultSuffix("ez-adaptation.json");
                if (chooser.exec() != QDialog::Accepted)
                    return false;
                path = chooser.selectedFiles().constFirst();
            }
            autosave_.stop();
            DraftSession session;
            session.directory = package_->text().trimmed();
            if (!session.directory.isEmpty())
                session.directory = QDir::cleanPath(QDir::fromNativeSeparators(session.directory));
            session.adapter = adapter_->currentText();
            session.page = currentId();
            session.quick = quick_->isChecked();
            session.baselinePath = baseline_->text().trimmed();
            session.draft = {id_->text(), name_->text(), origin_->text(),
                session.baselinePath == activeBaselinePath_ ? baselineList_ : QJsonObject(), {}};
            if (session.directory.compare(scanPath_, Qt::CaseInsensitive) == 0 && session.adapter == scanAdapter_) {
                session.rows = rows_;
                session.capture = capture_;
                session.localTestFile = localTestFile_;
            }
            saveDraftSession(path, session);
            draftFile_ = path;
            dirty_ = false;
            saveError_.clear();
            refreshDraftStatus();
            return true;
        } catch (const std::exception &error) {
            dirty_ = true;
            saveError_ = QString::fromUtf8(error.what());
            refreshDraftStatus();
            return false;
        }
    }

    void restoreSession()
    {
        const auto file = QFileDialog::getOpenFileName(this, QStringLiteral("恢复适配草稿"), draftFile_,
            QStringLiteral("适配草稿 (*.ez-adaptation.json);;JSON (*.json)"));
        if (file.isEmpty() || !confirmDraftReplacement())
            return;
        try {
            const auto session = loadDraftSession(file);
            QScopedValueRollback<bool> restoring(restoring_, true);
            autosave_.stop();
            draftFile_ = file;
            dirty_ = false;
            saveError_.clear();
            restart();
            packageError_->clear();
            captureStatus_->clear();
            exportError_->clear();
            package_->setText(QDir::toNativeSeparators(session.directory));
            adapter_->setCurrentText(session.adapter);
            baseline_->setText(session.baselinePath);
            quick_->setChecked(session.quick);
            scanPath_ = session.directory;
            scanAdapter_ = session.adapter;
            restoredBaselinePath_ = session.baselinePath;
            activeBaselinePath_ = session.baselinePath;
            baselineList_ = restoredBaseline_ = session.draft.baseline;
            id_->setText(session.draft.id);
            name_->setText(session.draft.name);
            origin_->setText(session.draft.source);
            rows_ = session.rows;
            capture_ = {};
            previousCapture_ = {};
            exported_.clear();
            openOutput_->setEnabled(false);
            setLocalTestFile(session.localTestFile);
            if (session.page > 0)
                next();
            if (currentId() == 1 && !session.capture.directory.isEmpty()) {
                applyCapture(session.capture);
                if (session.page == 2)
                    next();
            }
            if (!session.captureWarning.isEmpty())
                sessionStatus()->setText(session.captureWarning);
            else if (currentId() == session.page)
                sessionStatus()->setText(QStringLiteral("已恢复草稿。"));
            refreshDraftStatus();
        } catch (const std::exception &error) {
            packageError_->setText(QString::fromUtf8(error.what()));
            if (dirty_ && !draftFile_.isEmpty() && saveError_.isEmpty())
                autosave_.start();
        }
    }

    void setLocalTestFile(const QString &path)
    {
        localTestFile_ = path;
    }

    bool currentTestMatches(const Draft &draft) const
    {
        if (localTestFile_.isEmpty())
            return false;
        try {
            return matchesLocalTest(capture_, draft, ez::loadCompatibilityTestList(localTestFile_));
        } catch (const std::exception &) {
            return false;
        }
    }

    void launchTestWorkspace()
    {
        try {
            const auto draft = currentDraft();
            if (currentTestMatches(draft)) {
                validateCapturedScripts(capture_, draft);
            } else if (!exportFiles(true)) {
                refreshFinish();
                return;
            }
            const auto desktop = QDir(QCoreApplication::applicationDirPath()).filePath("EZ-GPT-SoVITS.exe");
            if (!QProcess::startDetached(desktop, {"--compatibility-test", localTestFile_}))
                throw std::runtime_error(QStringLiteral("无法打开测试工作台。请检查两个 EXE 是否在同一目录。").toStdString());
            exportError_->setText(QStringLiteral("已打开独立测试工作台。"));
        } catch (const std::exception &error) {
            exportError_->setText(QString::fromUtf8(error.what()));
        }
    }

    void reviewEvidence(bool forReport)
    {
        if (evidence_.isRunning())
            return;
        if (!currentTestMatches(currentDraft())) {
            if (forReport)
                showReport({});
            else
                exportError_->setText(QStringLiteral("请先为当前验收范围导出清单，并在隔离工作台内完成实测。"));
            return;
        }
        evidenceFile_ = localTestFile_;
        readingReport_ = forReport;
        evidenceButton_->setEnabled(false);
        reportButton_->setEnabled(false);
        exportError_->setText(QStringLiteral("正在检查隔离工作台的实测记录…"));
        evidence_.setFuture(QtConcurrent::run([path = evidenceFile_] {
            try {
                return EvidenceResult{ez::readCompatibilityTestEvidence(path), {}};
            } catch (const std::exception &error) {
                return EvidenceResult{{}, QString::fromUtf8(error.what())};
            }
        }));
    }

    void showEvidence(const ez::CompatibilityTestEvidence &evidence)
    {
        exportError_->clear();
        QDialog dialog(this);
        dialog.setWindowTitle(QStringLiteral("本机验收结果"));
        dialog.resize(620, 420);
        auto *layout = new QVBoxLayout(&dialog);
        const auto rows = verificationRows(capture_, currentDraft(), evidence);
        auto *table = new QTableWidget(rows.size(), 2, &dialog);
        table->setHorizontalHeaderLabels({QStringLiteral("测试范围"), QStringLiteral("实测结果")});
        table->setEditTriggers(QAbstractItemView::NoEditTriggers);
        ez::ui::styleTable(table);
        table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
        layout->addWidget(table);
        for (int row = 0; row < rows.size(); ++row) {
            table->setItem(row, 0, new QTableWidgetItem(rows.at(row).at(0)));
            table->setItem(row, 1, new QTableWidgetItem(rows.at(row).at(1)));
        }
        auto *status = ez::ui::hint(workspaceConnection_.isEmpty()
            ? QStringLiteral("可在常用工作台的「设置」中选择「应用验收结果」，并选取本次测试清单。")
            : QStringLiteral("应用后可在常用工作台的当前项目里使用已通过的功能。"), &dialog);
        layout->addWidget(status);
        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
        auto *apply = buttons->addButton(QStringLiteral("应用到本机"), QDialogButtonBox::ActionRole);
        apply->setObjectName("primary");
        apply->setEnabled(!evidence.passed.isEmpty() && !workspaceConnection_.isEmpty());
        connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
        QFutureWatcher<QString> sending;
        connect(&sending, &QFutureWatcher<QString>::finished, &dialog, [&] {
            status->setText(sending.result());
            apply->setEnabled(true);
        });
        connect(apply, &QPushButton::clicked, &dialog, [this, apply, status, &sending] {
            apply->setEnabled(false);
            status->setText(QStringLiteral("正在让常用工作台核对当前整合包…"));
            sending.setFuture(QtConcurrent::run([name = workspaceConnection_, path = localTestFile_] {
                return sendToWorkspace(name, {{"action", "apply"}, {"manifest", path}});
            }));
        });
        layout->addWidget(buttons);
        dialog.exec();
    }

    void showReport(const ez::CompatibilityTestEvidence &evidence)
    {
        QDialog dialog(this);
        dialog.setWindowTitle(QStringLiteral("预览适配报告"));
        dialog.resize(700, 490);
        auto *layout = new QVBoxLayout(&dialog);
        auto *digests = new QCheckBox(QStringLiteral("包含构建脚本摘要"), &dialog);
        digests->setChecked(true);
        layout->addWidget(digests);
        auto *preview = new QPlainTextEdit(&dialog);
        preview->setReadOnly(true);
        layout->addWidget(preview, 1);
        auto *status = ez::ui::hint(QStringLiteral("可保存这份报告，也可打开预填的 GitHub Issue，在浏览器中决定是否发布。"), &dialog);
        layout->addWidget(status);
        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
        auto *save = buttons->addButton(QStringLiteral("保存报告…"), QDialogButtonBox::ActionRole);
        auto *github = buttons->addButton(QStringLiteral("在 GitHub 提交…"), QDialogButtonBox::ActionRole);
        layout->addWidget(buttons);
        auto identity = capture_.identity;
        if (identity.isEmpty() && !scanPath_.isEmpty()) {
            try {
                for (const QString &script : {QStringLiteral("webui.py"), QStringLiteral("GPT_SoVITS/inference_webui_fast.py")})
                    identity[script] = ez::engineScriptDigest(scanPath_, script);
            } catch (const std::exception &) {
                // A report can still be shared when the package is unavailable.
            }
        }
        const auto rows = currentId() == 2 ? verificationRows(capture_, currentDraft(), evidence) : QList<QStringList>();
        const auto render = [&] {
            QString report = QStringLiteral("# GPT-SoVITS 整合包适配报告\n\n- EZ 版本 %1\n- 兼容清单修订 %2\n- 适配器 %3\n")
                .arg(QStringLiteral(EZ_APP_VERSION)).arg(baselineList_.value("revision").toInt()).arg(adapter_->currentText());
            if (digests->isChecked()) {
                static const QRegularExpression hash("^[a-f0-9]{64}$");
                for (const QString &script : {QStringLiteral("webui.py"), QStringLiteral("GPT_SoVITS/inference_webui_fast.py")}) {
                    const auto digest = identity.value(script).toString();
                    if (hash.match(digest).hasMatch())
                        report += QStringLiteral("- `%1` · `%2`\n").arg(script, digest);
                }
            }
            report += QStringLiteral("\n## 测试范围及结果\n\n");
            if (rows.isEmpty())
                report += QStringLiteral("尚无隔离工作台实测结果，可补充需支持的功能。\n");
            for (const auto &row : rows)
                report += QStringLiteral("- %1 · %2\n").arg(row.at(0), row.at(1));
            preview->setPlainText(report);
        };
        render();
        connect(digests, &QCheckBox::toggled, &dialog, render);
        connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
        connect(save, &QPushButton::clicked, &dialog, [&] {
            const auto path = QFileDialog::getSaveFileName(&dialog, QStringLiteral("保存适配报告"),
                QStringLiteral("适配报告.md"), QStringLiteral("Markdown (*.md)"));
            if (path.isEmpty())
                return;
            try {
                QSaveFile file(ez::checkedPath(path));
                const auto data = preview->toPlainText().toUtf8();
                if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size() || !file.commit())
                    throw std::runtime_error(file.errorString().toStdString());
                status->setText(QStringLiteral("已保存报告。"));
            } catch (const std::exception &error) {
                status->setText(QString::fromUtf8(error.what()));
            }
        });
        connect(github, &QPushButton::clicked, &dialog, [&] {
            if (QMessageBox::question(&dialog, QStringLiteral("确认分享预览内容"),
                QStringLiteral("是否把预览中的字段填入 GitHub Issue？发布仍需在浏览器中确认。"),
                QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel) != QMessageBox::Yes)
                return;
            QUrl url("https://github.com/wangwentao737/EZ-GPT-SoVITS/issues/new");
            QUrlQuery query;
            query.addQueryItem("title", QStringLiteral("GPT-SoVITS 整合包适配反馈"));
            query.addQueryItem("body", preview->toPlainText());
            url.setQuery(query);
            if (url.toEncoded().size() > 7500)
                status->setText(QStringLiteral("报告较长。请先保存报告，再将需要的字段复制到 GitHub Issue。"));
            else if (!QDesktopServices::openUrl(url))
                status->setText(QStringLiteral("无法打开 GitHub。可以先保存这份报告。"));
        });
        dialog.exec();
    }

    QLineEdit *package_ = nullptr;
    QLineEdit *baseline_ = nullptr;
    QLineEdit *id_ = nullptr;
    QLineEdit *name_ = nullptr;
    QLineEdit *origin_ = nullptr;
    QComboBox *adapter_ = nullptr;
    QLabel *packageError_ = nullptr;
    QLabel *ports_ = nullptr;
    QLabel *checkDetails_ = nullptr;
    QLabel *exportError_ = nullptr;
    QLabel *captureStatus_ = nullptr;
    QLabel *draftStatus_[3]{};
    QCheckBox *quick_ = nullptr;
    QPushButton *scanButton_ = nullptr;
    QAction *openOutput_ = nullptr;
    QPushButton *launchTest_ = nullptr;
    QPushButton *evidenceButton_ = nullptr;
    QAction *reportButton_ = nullptr;
    QPlainTextEdit *captureText_ = nullptr;
    QTableWidget *checks_ = nullptr;
    QJsonObject baselineList_, restoredBaseline_, rows_;
    QString scanPath_, scanAdapter_, exported_, draftFile_, localTestFile_, restoredBaselinePath_, activeBaselinePath_, saveError_;
    Capture capture_, previousCapture_;
    QString workspaceConnection_, evidenceFile_;
    bool readingReport_ = false;
    QTimer autosave_;
    bool dirty_ = false;
    bool restoring_ = false;
    bool saveDialogOpen_ = false;
    QFutureWatcher<ScanResult> scan_;
    QFutureWatcher<EvidenceResult> evidence_;
};

}

std::unique_ptr<QWizard> ez::adaptation::createCompatibilityWizard(const QString &directory, const QString &baseline,
                                                                    const QString &workspaceConnection)
{
    return std::make_unique<Wizard>(directory, baseline, workspaceConnection);
}
