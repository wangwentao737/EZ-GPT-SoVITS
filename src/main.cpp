#include "diagnostics.h"
#include "app-icon-resource.h"
#include "compatverification.h"
#include "engine.h"
#include "jobs.h"
#include "installuse.h"
#include "library.h"
#include "resources.h"
#include "settings.h"
#include "workspacepaths.h"
#include "synthesis.h"
#include "training.h"
#include "ui.h"

#include <windows.h>
#include <dwmapi.h>
#include <propkey.h>
#include <propsys.h>
#include <propvarutil.h>
#include <shellapi.h>

#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QCloseEvent>
#include <QComboBox>
#include <QCommandLineParser>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDesktopServices>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QEventLoop>
#include <QFileDialog>
#include <QFormLayout>
#include <QFutureWatcher>
#include <QHeaderView>
#include <QIcon>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QLocalServer>
#include <QLocalSocket>
#include <QLockFile>
#include <QMenu>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPointer>
#include <QProcess>
#include <QProgressDialog>
#include <QPushButton>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QScrollArea>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QTabWidget>
#include <QTableWidget>
#include <QTabBar>
#include <QTextStream>
#include <QTimer>
#include <QUuid>
#include <QVBoxLayout>
#include <QtConcurrentRun>
#include <algorithm>
#include <atomic>
#include <memory>
#include <stdexcept>
#include <string_view>

namespace {

QString failureMessage(const std::exception &error)
{
    return QString::fromUtf8(error.what());
}

ez::ui::Theme workspaceTheme()
{
    return ez::workspaceSetting("appearanceTheme") == "light" ? ez::ui::Theme::Light : ez::ui::Theme::Dark;
}

void checkQuery(const QSqlQuery &query)
{
    if (query.lastError().isValid())
        throw std::runtime_error(query.lastError().text().toStdString());
}

QString prepareDataRoot(const QString &requested)
{
    const auto path = ez::checkedPath(requested);
    if (!QDir().mkpath(path))
        throw std::runtime_error(QStringLiteral("无法创建数据目录：%1").arg(path).toStdString());
    return path;
}

bool importPortableOnFirstLaunch(const QString &target)
{
    if (QFileInfo(target + "/library.sqlite").isFile())
        return true;
    QMessageBox setup(QMessageBox::Question, QStringLiteral("安装版工作台"),
        QStringLiteral("可以创建空白工作台，也可以从便携版迁入现有数据。"), QMessageBox::Cancel);
    auto *fresh = setup.addButton(QStringLiteral("创建空白工作台"), QMessageBox::AcceptRole);
    auto *import = setup.addButton(QStringLiteral("从便携版迁入…"), QMessageBox::ActionRole);
    setup.setDefaultButton(fresh);
    setup.exec();
    if (setup.clickedButton() != import)
        return setup.clickedButton() == fresh;
    const auto source = QFileDialog::getExistingDirectory(nullptr, QStringLiteral("选择便携版或其 data 目录"));
    if (source.isEmpty())
        return false;
    QProgressDialog progress(QStringLiteral("正在复制便携版工作区…"), QStringLiteral("取消"), 0, 0);
    progress.setMinimumDuration(0);
    progress.setWindowModality(Qt::ApplicationModal);
    std::atomic_bool cancel = false;
    QFutureWatcher<QString> transfer;
    QEventLoop wait;
    QObject::connect(&progress, &QProgressDialog::canceled, &wait, [&] { cancel = true; });
    QObject::connect(&transfer, &QFutureWatcherBase::finished, &wait, &QEventLoop::quit);
    transfer.setFuture(QtConcurrent::run([&] {
        try {
            ez::copyPortableWorkspace(source, target, cancel);
            return QString();
        } catch (const std::exception &error) {
            return failureMessage(error);
        }
    }));
    if (!transfer.isFinished()) {
        progress.show();
        wait.exec();
    }
    const auto error = transfer.result();
    if (cancel.load() && !error.isEmpty())
        return false;
    if (!error.isEmpty())
        throw std::runtime_error(error.toStdString());
    return true;
}

void initDatabase(const QString &root)
{
    auto database = QSqlDatabase::addDatabase("QSQLITE");
    database.setDatabaseName(ez::checkedPath(root + "/library.sqlite"));
    if (!database.open())
        throw std::runtime_error(database.lastError().text().toStdString());
    QSqlQuery query;
    query.exec("CREATE TABLE IF NOT EXISTS engines ("
               "id INTEGER PRIMARY KEY, name TEXT NOT NULL, "
               "launcher TEXT NOT NULL COLLATE NOCASE UNIQUE)");
    checkQuery(query);
    ez::initWorkspaceSettings();
}

QString saveEngineLauncher(const QString &launcher)
{
    const auto directory = ez::engineRoot(launcher);
    const auto path = ez::checkedPath(launcher);
    QSqlQuery query;
    query.prepare("INSERT OR IGNORE INTO engines(name, launcher) VALUES (?, ?)");
    query.addBindValue(QFileInfo(directory).fileName());
    query.addBindValue(path);
    query.exec();
    checkQuery(query);
    ez::setWorkspaceSetting("currentEngine", path);
    return path;
}

void startProbeJob(QProcess &worker, const ez::EngineManager &engine, const ez::EngineInstallation &installation,
                   const QString &root, const QString &requestPath)
{
    QFile source(ez::checkedPath(requestPath));
    if (!source.open(QIODevice::ReadOnly))
        throw std::runtime_error("Could not read the test job request.");
    auto request = QJsonDocument::fromJson(source.readAll()).object();
    if (request.value("operation").toString().isEmpty())
        throw std::runtime_error("The test request must name an operation.");
    const auto issue = installation.issue(ez::compatibilityOperation(request), request.value("family").toString(),
        ez::compatibilityLanguage(request));
    if (!issue.isEmpty())
        throw std::runtime_error(issue.toStdString());

    ez::startJobProcess(worker, engine, root, root + "/probe-job", request);
}

void setWorkbenchTaskbarIdentity(QWidget &window)
{
    if (QApplication::platformName() != "windows")
        return;

    const auto initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(initialized) && initialized != RPC_E_CHANGED_MODE)
        return;
    const auto uninitialize = qScopeGuard([initialized] {
        if (SUCCEEDED(initialized))
            CoUninitialize();
    });

    IPropertyStore *store = nullptr;
    const auto handle = reinterpret_cast<HWND>(window.winId());
    if (FAILED(SHGetPropertyStoreForWindow(handle, IID_PPV_ARGS(&store))))
        return;
    const auto release = qScopeGuard([store] { store->Release(); });
    const auto set = [store](const PROPERTYKEY &key, const QString &text) {
        PROPVARIANT value;
        if (FAILED(InitPropVariantFromString(reinterpret_cast<PCWSTR>(text.utf16()), &value)))
            return false;
        const auto result = store->SetValue(key, value);
        PropVariantClear(&value);
        return SUCCEEDED(result);
    };

    // Explorer uses these resources for the taskbar group and for shortcuts pinned from it.
    const auto executable = QDir::toNativeSeparators(QCoreApplication::applicationFilePath());
    if (set(PKEY_AppUserModel_RelaunchCommand, QLatin1Char('"') + executable + QLatin1Char('"'))
        && set(PKEY_AppUserModel_RelaunchDisplayNameResource,
            QStringLiteral("@%1,-%2").arg(executable).arg(EZ_APP_DISPLAY_NAME_RESOURCE_ID))
        && set(PKEY_AppUserModel_RelaunchIconResource,
            QStringLiteral("%1,-%2").arg(executable).arg(EZ_APP_ICON_RESOURCE_ID))) {
        set(PKEY_AppUserModel_ID, QStringLiteral("EZ.GPTSoVITS.Workbench"));
    }
}

struct InspectionResult {
    QList<ez::ResourceCheck> checks;
    QString heading;
    QString message;
    bool replace = false;
};

class Workspace final : public QWidget {
public:
    Workspace(const QString &root, const QString &defaultOutput, const ez::CompatibilityTestList &test)
        : root_(root), defaultOutput_(defaultOutput), testWorkspace_(!test.package.isEmpty())
    {
        setWindowTitle(testWorkspace_ ? QStringLiteral("GPT-SoVITS · 适配测试工作台")
                                     : QStringLiteral("GPT-SoVITS · 语音工作台"));
        resize(1190, 760);
        setMinimumSize(900, 620);
        setObjectName("workspace");
        ez::ui::applyTheme(workspaceTheme());
        auto *shell = new QHBoxLayout(this);
        shell->setContentsMargins(0, 0, 0, 0);
        shell->setSpacing(0);
        auto *sidebar = new QWidget(this);
        sidebar->setObjectName("sidebar");
        sidebar->setFixedWidth(180);
        auto *rail = new QVBoxLayout(sidebar);
        rail->setContentsMargins(14, 24, 14, 16);
        rail->setSpacing(15);
        auto *brand = new QHBoxLayout;
        auto *mark = new QLabel(sidebar);
        mark->setObjectName("brandMark");
        mark->setFixedSize(34, 34);
        mark->setAlignment(Qt::AlignCenter);
        mark->setPixmap(qApp->windowIcon().pixmap(mark->size(), mark->devicePixelRatioF()));
        auto *brandName = new QLabel(QStringLiteral("GPT-SoVITS"), sidebar);
        brandName->setObjectName("brand");
        brand->addWidget(mark);
        brand->addWidget(brandName, 1);
        rail->addLayout(brand);
        auto *navigation = new QListWidget(sidebar);
        navigation->setObjectName("navigation");
        navigation->setAccessibleName(QStringLiteral("页面导航"));
        navigation->setIconSize(QSize(18, 18));
        rail->addWidget(navigation, 1);
        engineBadge_ = new QLabel(sidebar);
        engineBadge_->setObjectName("engineState");
        rail->addWidget(engineBadge_);
        auto *version = new QLabel(QStringLiteral("版本 %1").arg(qApp->applicationVersion()), sidebar);
        version->setObjectName("version");
        rail->addWidget(version);
        shell->addWidget(sidebar);

        auto *content = new QWidget(this);
        auto *layout = new QVBoxLayout(content);
        layout->setContentsMargins(25, 21, 25, 15);
        layout->setSpacing(10);
        shell->addWidget(content, 1);
        auto *tabs = new QTabWidget(content);
        tabs->tabBar()->hide();
        layout->addWidget(tabs, 1);
        auto *home = new QWidget(tabs);
        tabs->addTab(home, QStringLiteral("工作台"));
        auto *homeLayout = new QVBoxLayout(home);
        ez::ui::pageHeader(homeLayout, home, QStringLiteral("工作台"));

        auto *paths = new QHBoxLayout;
        paths->setSpacing(12);
        const auto workflow = [home, paths](const QString &title, const QString &label, const QString &description) {
            auto *card = new QWidget(home);
            card->setObjectName("card");
            auto *stack = new QVBoxLayout(card);
            stack->setContentsMargins(17, 15, 17, 15);
            stack->setSpacing(7);
            stack->addWidget(ez::ui::sectionTitle(title, card));
            stack->addWidget(ez::ui::hint(description, card));
            auto *button = new QPushButton(label, card);
            stack->addSpacing(4);
            stack->addWidget(button, 0, Qt::AlignLeft);
            paths->addWidget(card, 1);
            return button;
        };
        auto *existing = workflow(QStringLiteral("语音合成"), QStringLiteral("使用已有模型"),
            QStringLiteral("用已有权重和参考音频生成台词。"));
        existing->setObjectName("primary");
        auto *newVoice = workflow(QStringLiteral("声音训练"), QStringLiteral("用录音训练声音"),
            QStringLiteral("把录音切片并校对，训练新的声音。"));
        homeLayout->addLayout(paths);

        auto *engineCard = new QWidget(home);
        engineCard->setObjectName("card");
        auto *engineLayout = new QVBoxLayout(engineCard);
        engineLayout->setContentsMargins(17, 13, 17, 14);
        engineLayout->setSpacing(9);
        auto *engineHeader = new QHBoxLayout;
        engineHeader->addWidget(ez::ui::sectionTitle(QStringLiteral("引擎与资源"), engineCard), 1);
        auto *tools = new QPushButton(QStringLiteral("诊断工具"), engineCard);
        tools->setObjectName("quiet");
        tools->setProperty("menuButton", true);
        auto *diagnosticsMenu = new QMenu(tools);
        digest_ = diagnosticsMenu->addAction(QStringLiteral("计算 SHA-256"));
        auto *log = diagnosticsMenu->addAction(QStringLiteral("启动日志"));
        auto *diagnostic = diagnosticsMenu->addAction(QStringLiteral("导出诊断"));
        tools->setMenu(diagnosticsMenu);
        engineHeader->addWidget(tools);
        auto *configure = new QPushButton(QStringLiteral("引擎设置"), engineCard);
        engineHeader->addWidget(configure);
        engineLayout->addLayout(engineHeader);
        engineLocation_ = ez::ui::hint({}, engineCard);
        engineLayout->addWidget(engineLocation_);
        adaptationActions_ = new QWidget(engineCard);
        auto *adaptation = new QHBoxLayout(adaptationActions_);
        adaptation->setContentsMargins(0, 0, 0, 0);
        auto *checkLatest = new QPushButton(QStringLiteral("检查最新清单"), adaptationActions_);
        auto *openWizard = new QPushButton(QStringLiteral("打开适配向导"), adaptationActions_);
        auto *choosePack = new QPushButton(QStringLiteral("切换整合包"), adaptationActions_);
        checkLatest->setObjectName("quiet");
        choosePack->setObjectName("quiet");
        for (auto *button : {openWizard, checkLatest, choosePack})
            adaptation->addWidget(button);
        adaptation->addStretch();
        adaptationActions_->hide();
        engineLayout->addWidget(adaptationActions_);
        resourceControls_ = new QWidget(engineCard);
        auto *selector = new QHBoxLayout(resourceControls_);
        selector->setContentsMargins(0, 0, 0, 0);
        family_ = new QComboBox(resourceControls_);
        family_->setAccessibleName(QStringLiteral("资源检查模型家族"));
        family_->addItems(ez::adapterFamilies());
        auto *familyLabel = new QLabel(QStringLiteral("检查家族"), resourceControls_);
        familyLabel->setObjectName("fieldLabel");
        familyLabel->setBuddy(family_);
        selector->addWidget(familyLabel);
        selector->addWidget(family_);
        checkVoice_ = new QComboBox(resourceControls_);
        checkVoice_->setAccessibleName(QStringLiteral("检查声音预设"));
        ez::ui::fitComboBox(checkVoice_, 12);
        selector->addWidget(checkVoice_, 1);
        check_ = new QPushButton(QStringLiteral("检查资源"), resourceControls_);
        selector->addWidget(check_);
        start_ = new QPushButton(QStringLiteral("启动引擎"), resourceControls_);
        selector->addWidget(start_);
        engineLayout->addWidget(resourceControls_);
        homeLayout->addWidget(engineCard);

        auto *resultBar = new QWidget(home);
        auto *reportActions = new QHBoxLayout(resultBar);
        reportActions->setContentsMargins(0, 0, 0, 0);
        reportActions->addWidget(ez::ui::sectionTitle(QStringLiteral("检查结果"), resultBar), 1);
        failedCheck_ = new QComboBox(home);
        failedCheck_->setAccessibleName(QStringLiteral("需要复查的资源"));
        ez::ui::fitComboBox(failedCheck_, 10);
        retryCheck_ = new QPushButton(QStringLiteral("复查所选项"), home);
        auto *copyReport = new QPushButton(QStringLiteral("复制报告"), home);
        copyReport->setObjectName("quiet");
        cancelCheck_ = new QPushButton(QStringLiteral("取消检查"), home);
        reportActions->addWidget(failedCheck_);
        reportActions->addWidget(retryCheck_);
        reportActions->addWidget(cancelCheck_);
        reportActions->addWidget(copyReport);
        homeLayout->addWidget(resultBar);

        report_ = new QPlainTextEdit(home);
        report_->setAccessibleName(QStringLiteral("引擎与资源检查结果"));
        report_->setReadOnly(true);
        homeLayout->addWidget(report_, 1);
        auto *homeFiller = new QWidget(home);
        homeLayout->addWidget(homeFiller, 1);
        resultBar->hide();
        report_->hide();
        status_ = new QLabel(content);
        status_->hide();
        status_->setWordWrap(true);
        status_->setTextFormat(Qt::PlainText);
        status_->setObjectName("statusLine");
        auto *activityLine = ez::ui::hint({}, content);
        activityLine->setObjectName("stageHint");
        activityLine->setAccessibleName(QStringLiteral("当前任务阶段与耗时"));
        activityLine->hide();
        layout->addWidget(activityLine);
        layout->addWidget(status_);

        auto *settings = createSettings(tabs);
        showEngineSettings_ = [tabs, settings] { tabs->setCurrentWidget(settings); };
        scheduler_ = new ez::TaskScheduler(root_, defaultOutput_, engine_, this);
        if (testWorkspace_)
            scheduler_->compatibility().beginTest(test);
        connect(scheduler_, &ez::TaskScheduler::activityChanged, activityLine, [this, activityLine] {
            const auto text = ez::jobActivityText(scheduler_->activity());
            activityLine->setText(text);
            activityLine->setVisible(!text.isEmpty());
        });
        connect(scheduler_, &ez::TaskScheduler::failed, this, [this](const QString &message) {
            showStatus(message.section('\n', 0, 0));
        });
        auto *synthesis = new ez::SynthesisPanel(root_, *scheduler_, [this] { return currentLauncher(); }, tabs);
        tabs->addTab(synthesis, QStringLiteral("语音合成"));
        auto *training = new ez::TrainingPanel(root_, *scheduler_, [this] { return currentLauncher(); },
            [tabs, synthesis](const QJsonObject &settings) {
                tabs->setCurrentWidget(synthesis);
                synthesis->importVoice(settings);
            }, tabs);
        const auto &switchPack = showEngineSettings_;
        connect(synthesis, &ez::SynthesisPanel::engineDetailsRequested, this, &Workspace::showEngineDetails);
        connect(training, &ez::TrainingPanel::engineDetailsRequested, this, &Workspace::showEngineDetails);
        connect(synthesis, &ez::SynthesisPanel::engineRecheckRequested, this, &Workspace::recheckEngine);
        connect(training, &ez::TrainingPanel::engineRecheckRequested, this, &Workspace::recheckEngine);
        connect(synthesis, &ez::SynthesisPanel::engineSwitchRequested, tabs, switchPack);
        connect(training, &ez::TrainingPanel::engineSwitchRequested, tabs, switchPack);
        connect(synthesis, &ez::SynthesisPanel::engineAdaptationRequested, this, &Workspace::openCompatibilityWizard);
        connect(training, &ez::TrainingPanel::engineAdaptationRequested, this, &Workspace::openCompatibilityWizard);
        const auto refreshDevices = [this, training] {
            training->setDeviceNames(engine_.trainingDevices(currentLauncher()));
        };
        connect(&engine_, &ez::EngineManager::trainingDevicesChanged, training, refreshDevices);
        connect(&engine_, &ez::EngineManager::readinessChanged, training, refreshDevices);
        refreshSelection_ = [synthesis, training, refreshDevices] {
            synthesis->refreshEngineSelection();
            refreshDevices();
            training->refreshEngineSelection();
        };
        connect(profiles_, &QComboBox::currentIndexChanged, this, [this] { refreshSelection_(); });
        connect(&scheduler_->compatibility(), &ez::CompatibilityRegistry::changed, this, [this] { resetReport(); });
        connect(&scheduler_->compatibility(), &ez::CompatibilityRegistry::updateFinished, this, &Workspace::showStatus);
        connect(&scheduler_->compatibility(), &ez::CompatibilityRegistry::onlineCheckSucceeded, this, [this] {
            try {
                ez::setWorkspaceSetting("compatibilityLastCheck", QDateTime::currentDateTimeUtc().toString(Qt::ISODate));
            } catch (const std::exception &error) {
                showStatus(failureMessage(error));
            }
        });
        connect(&adaptationServer_, &QLocalServer::newConnection, this, &Workspace::receiveAdaptationRequest);
        connect(checkLatest, &QPushButton::clicked, this, &Workspace::checkCompatibilityOnline);
        connect(openWizard, &QPushButton::clicked, this, &Workspace::openCompatibilityWizard);
        connect(choosePack, &QPushButton::clicked, this, showEngineSettings_);
        tabs->addTab(training, QStringLiteral("训练项目"));
        tabs->addTab(ez::createLibraryPage(root_, defaultOutput_, *scheduler_, synthesis, tabs), QStringLiteral("声音与素材"));
        tabs->addTab(createHistory(tabs, synthesis), QStringLiteral("任务记录"));
        tabs->addTab(settings, QStringLiteral("设置"));
        const auto symbols = {ez::ui::PageSymbol::Home, ez::ui::PageSymbol::Synthesis,
            ez::ui::PageSymbol::Training, ez::ui::PageSymbol::Library, ez::ui::PageSymbol::History,
            ez::ui::PageSymbol::Settings};
        int index = 0;
        for (const auto symbol : symbols)
            new QListWidgetItem(ez::ui::navigationIcon(symbol), tabs->tabText(index++), navigation);
        navigation->setCurrentRow(tabs->currentIndex());
        connect(navigation, &QListWidget::currentRowChanged, tabs, &QTabWidget::setCurrentIndex);
        connect(tabs, &QTabWidget::currentChanged, navigation, [navigation](int index) {
            navigation->setCurrentRow(index);
        });
        connect(existing, &QPushButton::clicked, tabs, [tabs, synthesis] { tabs->setCurrentWidget(synthesis); });
        connect(newVoice, &QPushButton::clicked, tabs, [tabs, training] { tabs->setCurrentWidget(training); });

        connect(configure, &QPushButton::clicked, tabs, [tabs, settings] { tabs->setCurrentWidget(settings); });
        connect(check_, &QPushButton::clicked, this, [this] { checkEngine({}); });
        connect(retryCheck_, &QPushButton::clicked, this, [this] {
            const auto id = failedCheck_->currentData().toString();
            if (!id.isEmpty())
                checkEngine(id);
        });
        connect(digest_, &QAction::triggered, this, &Workspace::checkDigest);
        connect(cancelCheck_, &QPushButton::clicked, this, [this] { cancelled_.store(true); });
        connect(copyReport, &QPushButton::clicked, this, [this] {
            QApplication::clipboard()->setText(report_->toPlainText());
        });
        connect(report_, &QPlainTextEdit::textChanged, this, [this, resultBar, homeFiller] {
            const bool hasReport = !report_->document()->isEmpty();
            resultBar->setVisible(hasReport);
            report_->setVisible(hasReport);
            homeFiller->setVisible(!hasReport);
        });
        connect(family_, &QComboBox::currentTextChanged, this, [this] {
            reloadCheckVoices();
            resetReport();
        });
        connect(checkVoice_, &QComboBox::currentIndexChanged, this, [this] { resetReport(); });
        connect(tabs, &QTabWidget::currentChanged, this, [this, tabs, home] {
            if (tabs->currentWidget() == home)
                reloadCheckVoices();
        });
        connect(start_, &QPushButton::clicked, this, &Workspace::toggleEngine);
        connect(log, &QAction::triggered, this, [this] {
            if (QFileInfo::exists(logPath()))
                QDesktopServices::openUrl(QUrl::fromLocalFile(logPath()));
            else
                showStatus(QStringLiteral("启动引擎后可查看日志"));
        });
        connect(diagnostic, &QAction::triggered, this, [this] { showDiagnostics(); });
        connect(&engine_, &ez::EngineManager::statusChanged, this, [this](const QString &message) {
            showStatus(message);
            refreshActions();
        });
        connect(profiles_, &QComboBox::currentIndexChanged, this, [this] {
            try {
                if (!currentLauncher().isEmpty())
                    ez::setWorkspaceSetting("currentEngine", currentLauncher());
                resetReport();
                refreshActions();
                maybeCheckCompatibility();
            } catch (const std::exception &error) {
                showStatus(failureMessage(error));
            }
        });
        connect(&inspection_, &QFutureWatcher<InspectionResult>::finished, this, [this] {
            checking_ = false;
            const auto result = inspection_.result();
            if (result.checks.isEmpty()) {
                report_->setPlainText(result.message);
            } else {
                updateReport(result);
            }
            refreshActions();
        });
        reloadCheckVoices();
        reloadProfiles();
        engine_.discoverLocalDevices();
    }

    ~Workspace() override
    {
        cancelled_.store(true);
        inspection_.waitForFinished();
    }

protected:
    void showEvent(QShowEvent *event) override
    {
        QWidget::showEvent(event);
        updateTitleBar();
    }

    void closeEvent(QCloseEvent *event) override
    {
        if (scheduler_->running()) {
            QMessageBox box(QMessageBox::Question, QStringLiteral("有任务正在运行"),
                            QStringLiteral("是否取消当前任务并退出？"), QMessageBox::NoButton, this);
            auto *keep = box.addButton(QStringLiteral("继续等待"), QMessageBox::RejectRole);
            box.addButton(QStringLiteral("取消任务并退出"), QMessageBox::AcceptRole);
            box.setDefaultButton(keep);
            box.exec();
            if (box.clickedButton() == keep || box.clickedButton() == nullptr) {
                event->ignore();
                return;
            }
        }
        scheduler_->stop();
        engine_.stop();
        event->accept();
    }

private:
    QString root_;
    QString defaultOutput_;
    ez::EngineManager engine_;
    QFutureWatcher<InspectionResult> inspection_;
    std::atomic_bool cancelled_ = false;
    bool checking_ = false;
    QList<ez::ResourceCheck> resourceChecks_;
    QString resourceReport_;
    QComboBox *profiles_ = nullptr;
    QComboBox *family_ = nullptr;
    QComboBox *checkVoice_ = nullptr;
    QComboBox *failedCheck_ = nullptr;
    QLineEdit *enginePath_ = nullptr;
    QLabel *engineLocation_ = nullptr;
    QLabel *engineBadge_ = nullptr;
    QLabel *registryRevision_ = nullptr;
    QWidget *adaptationActions_ = nullptr;
    bool testWorkspace_ = false;
    QPlainTextEdit *report_ = nullptr;
    QLabel *status_ = nullptr;
    QPushButton *check_ = nullptr;
    QAction *digest_ = nullptr;
    QWidget *resourceControls_ = nullptr;
    QPushButton *cancelCheck_ = nullptr;
    QPushButton *retryCheck_ = nullptr;
    QPushButton *start_ = nullptr;
    QPushButton *addEngine_ = nullptr;
    ez::TaskScheduler *scheduler_ = nullptr;
    std::function<void()> refreshSelection_;
    std::function<void()> showEngineSettings_;
    QLocalServer adaptationServer_;
    QDateTime lastCompatibilityAttempt_;

    QString logPath() const { return root_ + "/engine-start.log"; }
    QString currentLauncher() const { return profiles_->currentData().toString(); }

    void updateTitleBar()
    {
        const auto handle = reinterpret_cast<HWND>(winId());
        const auto setColor = [handle](DWORD attribute, const QColor &color) {
            const auto rgb = RGB(color.red(), color.green(), color.blue());
            DwmSetWindowAttribute(handle, attribute, &rgb, sizeof(rgb));
        };
        const auto colors = QApplication::palette();
        setColor(DWMWA_CAPTION_COLOR, colors.color(QPalette::Window));
        setColor(DWMWA_TEXT_COLOR, colors.color(QPalette::WindowText));
    }

    void showStatus(const QString &message)
    {
        status_->setText(message);
        status_->setVisible(!message.isEmpty());
    }

    void checkCompatibilityOnline()
    {
        lastCompatibilityAttempt_ = QDateTime::currentDateTimeUtc();
        showStatus(QStringLiteral("正在从 GitHub 检查整合包兼容清单…"));
        scheduler_->compatibility().checkOnline();
    }

    void maybeCheckCompatibility()
    {
        if (testWorkspace_ || currentLauncher().isEmpty() || ez::workspaceSetting("compatibilityAutoCheck") != "true")
            return;
        const auto now = QDateTime::currentDateTimeUtc();
        const auto lastCheck = QDateTime::fromString(ez::workspaceSetting("compatibilityLastCheck"), Qt::ISODate);
        if ((!lastCheck.isValid() || lastCheck.secsTo(now) >= 24 * 60 * 60)
            && (!lastCompatibilityAttempt_.isValid() || lastCompatibilityAttempt_.secsTo(now) >= 15 * 60))
            checkCompatibilityOnline();
    }

    void openCompatibilityWizard()
    {
        try {
            const auto launcher = currentLauncher();
            if (launcher.isEmpty())
                throw std::runtime_error(QStringLiteral("请先选择要验收的整合包。").toStdString());
            const auto directory = ez::engineRoot(launcher);
            const auto executable = QDir(QCoreApplication::applicationDirPath()).filePath("EZ-Compatibility-Wizard.exe");
            if (!QFileInfo(executable).isFile())
                throw std::runtime_error(QStringLiteral("找不到适配向导，请恢复便携目录中的 EZ-Compatibility-Wizard.exe。").toStdString());
            if (!adaptationServer_.isListening()) {
                adaptationServer_.setSocketOptions(QLocalServer::UserAccessOption);
                if (!adaptationServer_.listen("EZ-Adaptation-" + QUuid::createUuid().toString(QUuid::WithoutBraces)))
                    throw std::runtime_error(adaptationServer_.errorString().toStdString());
            }
            QStringList arguments{"--engine", directory, "--workspace-connection", adaptationServer_.serverName()};
            if (workspaceTheme() == ez::ui::Theme::Light)
                arguments << "--light-theme";
            const auto baseline = scheduler_->compatibility().cachedRegistryPath();
            if (!baseline.isEmpty())
                arguments << "--baseline" << baseline;
            if (!QProcess::startDetached(executable, arguments))
                throw std::runtime_error(QStringLiteral("无法启动适配向导，请检查便携目录是否完整。").toStdString());
        } catch (const std::exception &error) {
            showStatus(failureMessage(error));
        }
    }

    void receiveAdaptationRequest()
    {
        while (auto *client = adaptationServer_.nextPendingConnection()) {
            client->setReadBufferSize(65537);
            connect(client, &QLocalSocket::disconnected, client, &QObject::deleteLater);
            QTimer::singleShot(60000, client, [client] { client->disconnectFromServer(); });
            const auto reply = [client](bool ok, const QString &message) {
                const auto response = QJsonDocument(QJsonObject{{"ok", ok}, {"message", message}}).toJson(QJsonDocument::Compact);
                client->write(response + '\n');
                client->disconnectFromServer();
            };
            const auto receive = [this, client, reply] {
                if (client->property("adaptationRequestRead").toBool())
                    return;
                if (!client->canReadLine()) {
                    if (client->bytesAvailable() > 65536)
                        reply(false, QStringLiteral("适配向导请求过长。"));
                    return;
                }
                client->setProperty("adaptationRequestRead", true);
                const auto request = QJsonDocument::fromJson(client->readLine(65537)).object();
                const auto path = request.value("manifest").toString();
                if (request.value("action") != "apply" || path.isEmpty()) {
                    reply(false, QStringLiteral("适配向导请求格式无效。"));
                    return;
                }
                readAdaptationEvidence(path, [this, connection = QPointer<QLocalSocket>(client), reply]
                    (const ez::CompatibilityTestEvidence &evidence, const QString &error) {
                    if (!connection || connection->state() != QLocalSocket::ConnectedState)
                        return;
                    try {
                        if (!error.isEmpty())
                            throw std::runtime_error(error.toStdString());
                        const auto message = applyAdaptationEvidence(evidence);
                        showStatus(message);
                        reply(true, message);
                    } catch (const std::exception &failure) {
                        reply(false, failureMessage(failure));
                    }
                });
            };
            connect(client, &QLocalSocket::readyRead, this, receive);
            if (client->bytesAvailable())
                receive();
        }
    }

    void readAdaptationEvidence(const QString &path,
        const std::function<void(const ez::CompatibilityTestEvidence &, const QString &)> &completed)
    {
        using Evidence = std::pair<ez::CompatibilityTestEvidence, QString>;
        auto *watcher = new QFutureWatcher<Evidence>(this);
        connect(watcher, &QFutureWatcher<Evidence>::finished, this, [watcher, completed] {
            const auto [evidence, error] = watcher->result();
            watcher->deleteLater();
            completed(evidence, error);
        });
        watcher->setFuture(QtConcurrent::run([path] {
            try {
                return Evidence{ez::readCompatibilityTestEvidence(path), {}};
            } catch (const std::exception &error) {
                return Evidence{{}, failureMessage(error)};
            }
        }));
    }

    QString applyAdaptationEvidence(const ez::CompatibilityTestEvidence &evidence)
    {
        if (evidence.passed.isEmpty())
            throw std::runtime_error(QStringLiteral("没有可应用的实测结果。请先在隔离工作台完成验收。").toStdString());
        const auto count = scheduler_->compatibility().applyLocalResults(currentLauncher(), evidence.test, evidence.passed);
        return count > 0 ? QStringLiteral("已应用 %1 项本机验收结果。").arg(count)
            : QStringLiteral("正式清单已有这些项目的验收结论。");
    }

    void importAdaptationResults()
    {
        const auto path = QFileDialog::getOpenFileName(this, QStringLiteral("选择隔离工作台的测试清单"),
            {}, QStringLiteral("本机测试清单 (registry-local-test.json);;JSON 文件 (*.json)"));
        if (path.isEmpty())
            return;
        showStatus(QStringLiteral("正在核对隔离工作台的实测记录…"));
        readAdaptationEvidence(path, [this](const ez::CompatibilityTestEvidence &evidence, const QString &error) {
            try {
                if (!error.isEmpty())
                    throw std::runtime_error(error.toStdString());
                if (!evidence.passed.isEmpty() && QMessageBox::question(this, QStringLiteral("应用本机验收结果"),
                    QStringLiteral("读取到 %1 项通过记录。是否核对并应用到当前整合包？").arg(evidence.passed.size()),
                    QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel) != QMessageBox::Yes) {
                    showStatus(QStringLiteral("已取消应用。"));
                    return;
                }
                showStatus(applyAdaptationEvidence(evidence));
            } catch (const std::exception &failure) {
                showStatus(failureMessage(failure));
            }
        });
    }

    void showLocalCompatibility()
    {
        const auto launcher = currentLauncher();
        const auto installation = scheduler_->compatibility().inspect(launcher);
        if (installation.localResults.isEmpty()) {
            QMessageBox::information(this, QStringLiteral("本机验收"),
                QStringLiteral("当前整合包没有本机验收记录。可从适配向导打开隔离工作台进行验收。"));
            return;
        }
        QDialog dialog(this);
        dialog.setWindowTitle(QStringLiteral("本机验收"));
        dialog.resize(720, 360);
        auto *layout = new QVBoxLayout(&dialog);
        auto *table = new QTableWidget(installation.localResults.size(), 4, &dialog);
        table->setHorizontalHeaderLabels({QStringLiteral("操作"), QStringLiteral("家族"), QStringLiteral("语种"), QStringLiteral("实际可用状态")});
        table->setEditTriggers(QAbstractItemView::NoEditTriggers);
        table->horizontalHeader()->setStretchLastSection(true);
        int index = 0;
        for (const auto &value : installation.localResults) {
            const auto record = value.toObject();
            const auto operation = record.value("operation").toString();
            const auto family = record.value("family").toString();
            const auto language = record.value("language").toString();
            const auto issue = installation.issue(operation, family, language);
            const auto state = issue.isEmpty() ? (installation.locallyVerified(operation, family, language)
                ? QStringLiteral("本机已验证") : QStringLiteral("采用正式清单")) : issue;
            const QStringList cells{ez::operationLabel(operation), family, language, state.simplified()};
            for (int column = 0; column < cells.size(); ++column) {
                auto *item = new QTableWidgetItem(cells.at(column));
                item->setToolTip(column == 3 ? state : cells.at(column));
                table->setItem(index, column, item);
            }
            ++index;
        }
        layout->addWidget(table);
        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
        auto *revoke = buttons->addButton(QStringLiteral("撤销当前整合包的本机验收"), QDialogButtonBox::ActionRole);
        connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
        connect(revoke, &QPushButton::clicked, &dialog, [this, &dialog, launcher] {
            if (QMessageBox::question(&dialog, QStringLiteral("撤销本机验收"),
                QStringLiteral("撤销后，当前整合包的功能将按正式清单重新判定。"),
                QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel) != QMessageBox::Yes)
                return;
            try {
                scheduler_->compatibility().revokeLocalResults(launcher);
                dialog.accept();
                showStatus(QStringLiteral("已撤销当前整合包的本机验收。"));
            } catch (const std::exception &error) {
                QMessageBox::warning(&dialog, QStringLiteral("无法撤销"), failureMessage(error));
            }
        });
        layout->addWidget(buttons);
        dialog.exec();
    }

    QWidget *createSettings(QWidget *parent)
    {
        auto *page = new QWidget(parent);
        auto *pageLayout = new QVBoxLayout(page);
        auto *header = ez::ui::pageHeader(pageLayout, page, QStringLiteral("设置"));
        auto *scroll = new QScrollArea(page);
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->setWidgetResizable(true);
        auto *body = new QWidget;
        body->setObjectName("settingsBody");
        auto *layout = new QVBoxLayout(body);
        layout->setContentsMargins(0, 0, 6, 0);
        layout->setSpacing(12);
        scroll->setWidget(body);
        pageLayout->addWidget(scroll, 1);
        const auto section = [page, layout](const QString &title, const QString &description) {
            auto *card = new QWidget(page);
            card->setObjectName("card");
            auto *stack = new QVBoxLayout(card);
            stack->setContentsMargins(16, 13, 16, 13);
            stack->addWidget(ez::ui::sectionTitle(title, card));
            if (!description.isEmpty())
                stack->addWidget(ez::ui::hint(description, card));
            auto *form = new QFormLayout;
            form->setContentsMargins(0, 0, 0, 0);
            form->setHorizontalSpacing(14);
            form->setVerticalSpacing(9);
            form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
            form->setRowWrapPolicy(QFormLayout::WrapLongRows);
            stack->addLayout(form);
            layout->addWidget(card);
            return form;
        };
        auto *theme = new QComboBox(page);
        theme->addItem(QStringLiteral("深色"), QStringLiteral("dark"));
        theme->addItem(QStringLiteral("浅色"), QStringLiteral("light"));
        theme->setAccessibleName(QStringLiteral("界面主题"));
        theme->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
        theme->setMinimumWidth(116);
        theme->setCurrentIndex(workspaceTheme() == ez::ui::Theme::Light ? 1 : 0);
        connect(theme, &QComboBox::activated, page, [this, theme](int index) {
            const auto value = theme->itemData(index).toString();
            const auto selected = value == "light" ? ez::ui::Theme::Light : ez::ui::Theme::Dark;
            if (selected == workspaceTheme())
                return;
            try {
                ez::setWorkspaceSetting("appearanceTheme", value);
                ez::ui::applyTheme(selected);
                updateTitleBar();
            } catch (const std::exception &error) {
                const QSignalBlocker block(theme);
                theme->setCurrentIndex(workspaceTheme() == ez::ui::Theme::Light ? 1 : 0);
                showStatus(failureMessage(error));
            }
        }, Qt::QueuedConnection);
        auto *themeLabel = new QLabel(QStringLiteral("主题"), page);
        themeLabel->setObjectName("fieldLabel");
        themeLabel->setBuddy(theme);
        header->addWidget(themeLabel);
        header->addWidget(theme);

        auto *engineForm = section(QStringLiteral("GPT-SoVITS 引擎"), {});
        auto *options = new QHBoxLayout;
        options->setSpacing(8);
        profiles_ = new QComboBox(page);
        profiles_->setPlaceholderText(QStringLiteral("尚未配置引擎"));
        ez::ui::fitComboBox(profiles_, 15);
        addEngine_ = new QPushButton(QStringLiteral("添加启动路径"), page);
        auto *moveEngine = new QPushButton(QStringLiteral("重新定位引擎"), page);
        auto *engineDetails = new QPushButton(QStringLiteral("引擎详情"), page);
        auto *recheck = new QPushButton(QStringLiteral("重新检测"), page);
        options->addWidget(profiles_, 1);
        options->addWidget(addEngine_);
        engineForm->addRow(QStringLiteral("当前引擎"), options);

        enginePath_ = new QLineEdit(page);
        enginePath_->setReadOnly(true);
        enginePath_->setPlaceholderText(QStringLiteral("请选择已安装的 GPT-SoVITS 中的 go-webui.bat"));
        engineForm->addRow(QStringLiteral("启动文件"), enginePath_);
        auto *engineActions = new QHBoxLayout;
        engineActions->setSpacing(8);
        engineActions->addWidget(moveEngine);
        engineActions->addWidget(engineDetails);
        engineActions->addWidget(recheck);
        engineActions->addStretch();
        engineForm->addRow(engineActions);
        auto *compatibilityForm = section(QStringLiteral("兼容与适配"), {});
        auto *registryActions = new QHBoxLayout;
        registryActions->setSpacing(8);
        registryRevision_ = ez::ui::hint({}, page);
        auto *updateRegistry = new QPushButton(QStringLiteral("检查清单更新"), page);
        auto *importRegistry = new QPushButton(QStringLiteral("导入清单"), page);
        registryActions->addWidget(registryRevision_, 1);
        registryActions->addWidget(updateRegistry);
        registryActions->addWidget(importRegistry);
        if (testWorkspace_) {
            auto *endTest = new QPushButton(QStringLiteral("结束临时测试"), page);
            registryActions->addWidget(endTest);
            connect(endTest, &QPushButton::clicked, this, [this, endTest] {
                if (engine_.active() || scheduler_->running()) {
                    showStatus(QStringLiteral("请结束任务并停止引擎，再退出临时清单。"));
                    return;
                }
                scheduler_->compatibility().endTest();
                endTest->hide();
                setWindowTitle(QStringLiteral("GPT-SoVITS · 适配验收工作台"));
                refreshActions();
                showStatus(QStringLiteral("已退出临时清单。可在当前测试工作台导入候选清单。"));
            });
        }
        compatibilityForm->addRow(QStringLiteral("正式清单"), registryActions);
        if (!testWorkspace_) {
            auto *automatic = new QCheckBox(QStringLiteral("选包时自动检查兼容清单"), page);
            automatic->setChecked(ez::workspaceSetting("compatibilityAutoCheck") == "true");
            compatibilityForm->addRow(automatic);
            connect(automatic, &QCheckBox::toggled, this, [this, automatic](bool checked) {
                try {
                    ez::setWorkspaceSetting("compatibilityAutoCheck", checked ? QStringLiteral("true") : QStringLiteral("false"));
                    if (checked)
                        maybeCheckCompatibility();
                } catch (const std::exception &error) {
                    const QSignalBlocker blocker(automatic);
                    automatic->setChecked(!checked);
                    showStatus(failureMessage(error));
                }
            });
            auto *localActions = new QHBoxLayout;
            auto *wizard = new QPushButton(QStringLiteral("打开适配向导"), page);
            auto *localResults = new QPushButton(QStringLiteral("查看本机验收"), page);
            auto *applyResults = new QPushButton(QStringLiteral("应用验收结果"), page);
            wizard->setObjectName("quiet");
            applyResults->setObjectName("quiet");
            localActions->addWidget(localResults);
            localActions->addWidget(wizard);
            localActions->addWidget(applyResults);
            localActions->addStretch();
            compatibilityForm->addRow(localActions);
            connect(wizard, &QPushButton::clicked, this, &Workspace::openCompatibilityWizard);
            connect(localResults, &QPushButton::clicked, this, &Workspace::showLocalCompatibility);
            connect(applyResults, &QPushButton::clicked, this, &Workspace::importAdaptationResults);
        }
        connect(recheck, &QPushButton::clicked, this, &Workspace::recheckEngine);
        connect(updateRegistry, &QPushButton::clicked, this, &Workspace::checkCompatibilityOnline);
        connect(importRegistry, &QPushButton::clicked, this, [this] {
            const auto path = QFileDialog::getOpenFileName(this, QStringLiteral("导入整合包兼容清单"),
                {}, QStringLiteral("整合包兼容清单 (*.json)"));
            if (path.isEmpty())
                return;
            try {
                QFile file(ez::checkedPath(path));
                if (!file.open(QIODevice::ReadOnly))
                    throw std::runtime_error(file.errorString().toStdString());
                showStatus(scheduler_->compatibility().install(file.read(1024 * 1024 + 1)));
            } catch (const std::exception &error) {
                showStatus(QStringLiteral("%1 继续使用修订 %2。")
                    .arg(failureMessage(error)).arg(scheduler_->compatibility().revision()));
            }
        });
        auto *outputForm = section(QStringLiteral("文件位置"),
            QStringLiteral("更改成品目录只影响新提交的任务。"));
        const auto savedOutput = ez::workspaceSetting("outputRoot");
        auto *output = new QLineEdit(QDir::toNativeSeparators(savedOutput.isEmpty() ? defaultOutput_
            : ez::resolvedOutputDirectory(savedOutput)), page);
        output->setReadOnly(true);
        output->setCursorPosition(0);
        output->setToolTip(output->text());
        outputForm->addRow(QStringLiteral("成品目录"), output);

        auto *actions = new QHBoxLayout;
        actions->setSpacing(8);
        auto *choose = new QPushButton(QStringLiteral("更改目录"), page);
        auto *reset = new QPushButton(QStringLiteral("恢复默认目录"), page);
        auto *open = new QPushButton(QStringLiteral("打开成品目录"), page);
        auto *moveOutput = new QPushButton(QStringLiteral("重新定位成品"), page);
        actions->addWidget(choose);
        actions->addWidget(reset);
        actions->addWidget(open);
        actions->addWidget(moveOutput);
        actions->addStretch();
        outputForm->addRow(actions);
        auto *dataFolder = new QLineEdit(QDir::toNativeSeparators(root_), page);
        dataFolder->setReadOnly(true);
        dataFolder->setCursorPosition(0);
        dataFolder->setToolTip(dataFolder->text());
        auto *openData = new QPushButton(QStringLiteral("打开数据目录"), page);
        auto *dataActions = new QHBoxLayout;
        dataActions->setSpacing(8);
        dataActions->addWidget(dataFolder, 1);
        dataActions->addWidget(openData);
        outputForm->addRow(QStringLiteral("项目数据"), dataActions);
        layout->addStretch(1);

        const auto saveOutput = [this, output](const QString &selected) {
            try {
                const auto path = ez::checkedPath(selected.isEmpty() ? defaultOutput_ : selected);
                if (!QDir().mkpath(path) || !QFileInfo(path).isWritable())
                    throw std::runtime_error(QStringLiteral("此目录无法写入，请选择可写目录").toStdString());
                ez::setWorkspaceSetting("outputRoot", selected.isEmpty() ? QStringLiteral("") : path);
                output->setText(QDir::toNativeSeparators(path));
                output->setCursorPosition(0);
                output->setToolTip(output->text());
                showStatus(QStringLiteral("生成目录已更新，新提交的合成任务将使用此目录。"));
            } catch (const std::exception &error) {
                showStatus(failureMessage(error));
            }
        };
        connect(addEngine_, &QPushButton::clicked, this, &Workspace::addEngine);
        connect(engineDetails, &QPushButton::clicked, page, [this] { showEngineDetails(); });
        connect(moveEngine, &QPushButton::clicked, page, [this] {
            if (engine_.active() || scheduler_->running() || checking_) {
                showStatus(QStringLiteral("请先结束任务并停止引擎。"));
                return;
            }
            const auto previous = currentLauncher();
            if (previous.isEmpty())
                return;
            const auto selected = QFileDialog::getOpenFileName(this, QStringLiteral("选择搬迁后的 go-webui.bat"),
                {}, QStringLiteral("启动入口 (go-webui.bat)"));
            if (selected.isEmpty())
                return;
            try {
                if (ez::relocateWorkspaceEngine(previous, selected, [this](const QString &details) {
                        return QMessageBox::question(this, QStringLiteral("重新定位引擎"), details) == QMessageBox::Yes;
                    })) {
                    reloadProfiles(ez::workspaceSetting("currentEngine"));
                    showStatus(QStringLiteral("引擎位置已更新。"));
                }
            } catch (const std::exception &error) {
                showStatus(failureMessage(error));
            }
        });
        connect(moveOutput, &QPushButton::clicked, page, [this, output] {
            if (scheduler_->running()) {
                showStatus(QStringLiteral("请先等待当前任务结束。"));
                return;
            }
            try {
                const auto choices = ez::workspaceOutputDirectories();
                if (choices.isEmpty()) {
                    showStatus(QStringLiteral("默认成品随数据目录搬迁。目前没有可重新定位的自定义成品目录。"));
                    return;
                }
                bool accepted = true;
                const auto previous = choices.size() == 1 ? choices.first() : QInputDialog::getItem(this,
                    QStringLiteral("选择要重新定位的目录"), QStringLiteral("原成品位置"), choices, 0, false, &accepted);
                if (!accepted)
                    return;
                const auto selected = QFileDialog::getExistingDirectory(this, QStringLiteral("选择搬迁后的自定义成品目录"));
                if (selected.isEmpty())
                    return;
                if (ez::relocateWorkspaceOutput(previous, selected, [this](const QString &details) {
                        return QMessageBox::question(this, QStringLiteral("重新定位成品"), details) == QMessageBox::Yes;
                    })) {
                    output->setText(QDir::toNativeSeparators(ez::configuredOutputRoot(defaultOutput_)));
                    showStatus(QStringLiteral("自定义成品位置已更新。"));
                }
            } catch (const std::exception &error) {
                showStatus(failureMessage(error));
            }
        });
        connect(choose, &QPushButton::clicked, page, [this, output, saveOutput] {
            const auto selected = QFileDialog::getExistingDirectory(this, QStringLiteral("选择成品生成目录"), output->text());
            if (!selected.isEmpty())
                saveOutput(selected);
        });
        connect(reset, &QPushButton::clicked, page, [saveOutput] { saveOutput({}); });
        connect(open, &QPushButton::clicked, page, [this] {
            try {
                openFolder(ez::configuredOutputRoot(defaultOutput_));
            } catch (const std::exception &error) {
                showStatus(failureMessage(error));
            }
        });
        connect(openData, &QPushButton::clicked, page, [this] {
            try {
                openFolder(root_);
            } catch (const std::exception &error) {
                showStatus(failureMessage(error));
            }
        });
        return page;
    }

    void showEngineDetails()
    {
        const auto launcher = currentLauncher();
        if (launcher.isEmpty()) {
            showStatus(QStringLiteral("请先选择要检查的引擎。"));
            return;
        }
        QString directory;
        try {
            directory = ez::engineRoot(launcher);
        } catch (const std::exception &error) {
            showStatus(failureMessage(error));
            return;
        }
        QDialog dialog(this);
        dialog.setWindowTitle(QStringLiteral("引擎详情"));
        dialog.resize(850, 530);
        auto *layout = new QVBoxLayout(&dialog);
        auto *summary = ez::ui::hint({}, &dialog);
        layout->addWidget(summary);
        auto *selectors = new QFormLayout;
        auto *family = new QComboBox(&dialog);
        family->addItems(ez::adapterFamilies(scheduler_->compatibility().inspect(launcher).adapter));
        family->setCurrentText(family_->currentText());
        auto *voices = new QComboBox(&dialog);
        QSqlQuery presets("SELECT id,name,settings FROM voices ORDER BY name");
        while (presets.next()) {
            voices->addItem(presets.value(1).toString(), presets.value(0));
            voices->setItemData(voices->count() - 1, presets.value(2), Qt::UserRole + 1);
        }
        voices->setCurrentIndex(qMax(0, voices->findData(checkVoice_->currentData())));
        selectors->addRow(QStringLiteral("模型家族"), family);
        selectors->addRow(QStringLiteral("试音声音"), voices);
        layout->addLayout(selectors);
        auto *table = new QTableWidget(&dialog);
        table->setColumnCount(3);
        table->setHorizontalHeaderLabels({QStringLiteral("功能"), QStringLiteral("状态"), QStringLiteral("依据")});
        table->setEditTriggers(QAbstractItemView::NoEditTriggers);
        table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
        table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
        table->horizontalHeader()->setStretchLastSection(true);
        layout->addWidget(table, 1);
        auto *actions = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
        auto *start = actions->addButton(QStringLiteral("启动并检查"), QDialogButtonBox::ActionRole);
        auto *recheck = actions->addButton(QStringLiteral("重新检测"), QDialogButtonBox::ActionRole);
        auto *trial = actions->addButton(QStringLiteral("用当前声音试合成一句"), QDialogButtonBox::ActionRole);
        auto *notice = ez::ui::hint({}, &dialog);
        layout->addWidget(notice);
        layout->addWidget(actions);
        connect(actions, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);

        const auto operations = ez::compatibilityOperations();
        const auto refresh = [&, this] {
            try {
                const auto installation = scheduler_->compatibility().inspect(launcher);
                const auto ports = ez::enginePorts(directory, installation.adapter);
                summary->setText(QStringLiteral("%1\n%2\n适配器 %3 · 清单修订 %4 · 主服务 %5 · 推理服务 %6 · Gradio %7\nSHA-256 %8")
                    .arg(directory, installation.description(), installation.adapter)
                    .arg(scheduler_->compatibility().revision()).arg(ports.main).arg(ports.inference)
                    .arg(installation.connected ? engine_.gradioVersion() : QStringLiteral("待检查"), installation.fingerprint));
                start->setEnabled(!engine_.active());
                recheck->setEnabled(!scheduler_->running());
                const auto voice = ez::readWorkspaceRecord(voices->currentData(Qt::UserRole + 1).toByteArray());
                const auto trialIssue = voice.isEmpty() ? QStringLiteral("请先选择已导入的声音。")
                    : scheduler_->voiceIssue(installation, voice, true);
                trial->setEnabled(trialIssue.isEmpty());
                trial->setToolTip(trialIssue);
                table->setRowCount(operations.size());
                const auto selectedFamily = family->currentText();
                for (int row = 0; row < operations.size(); ++row) {
                    const auto operation = operations[row];
                    const auto label = ez::operationLabel(operation);
                    auto detail = installation.issue(operation, selectedFamily);
                    QString status = QStringLiteral("不可用");
                    if (detail.isEmpty()) {
                        status = installation.locallyVerified(operation, selectedFamily) ? QStringLiteral("本机已验证")
                            : QStringLiteral("已登记 · 可选");
                        detail = installation.report(operation, selectedFamily);
                        if (operation.startsWith("resume_"))
                            detail += QStringLiteral("\n需核对当前项目的输入签名和检查点。");
                    } else if (operation == "start" && installation.connected) {
                        status = QStringLiteral("本机已启动");
                    } else if (operation == "synthesize" && installation.entry.isEmpty()
                               && !installation.interfaces.contains("synthesize")
                               && !installation.interfaces.contains("synthesize_fast/" + selectedFamily)) {
                        if (installation.connected && installation.issue(operation, selectedFamily, "zh", true).isEmpty())
                            status = QStringLiteral("主服务接口已识别");
                        QSqlQuery proof;
                        proof.prepare("SELECT created FROM jobs WHERE state='succeeded' AND launcher=? COLLATE NOCASE "
                            "AND json_extract(CAST(result AS TEXT),'$.engine_fingerprint')=? "
                            "AND operation='synthesize' AND json_extract(CAST(request AS TEXT),'$.compatibility_trial')=1 "
                            "AND json_extract(CAST(request AS TEXT),'$.family')=? ORDER BY rowid DESC LIMIT 1");
                        for (const auto &value : {launcher, installation.fingerprint, selectedFamily})
                            proof.addBindValue(value);
                        if (proof.exec() && proof.next()) {
                            detail = QStringLiteral("%1 · 常规合成尚未登记。").arg(proof.value(0).toString());
                            status = QStringLiteral("本机试音通过");
                        }
                    }
                    for (const auto &[column, text] : {std::pair{0, label}, {1, status}, {2, detail.simplified()}}) {
                        auto *cell = new QTableWidgetItem(text);
                        cell->setToolTip(text);
                        table->setItem(row, column, cell);
                    }
                }
            } catch (const std::exception &error) {
                notice->setText(failureMessage(error));
            }
        };
        connect(start, &QPushButton::clicked, &dialog, [this, launcher] { scheduler_->startEngine(launcher); });
        connect(recheck, &QPushButton::clicked, &dialog, [this] { recheckEngine(); });
        QString trialJob;
        connect(trial, &QPushButton::clicked, &dialog, [&, this] {
            try {
                auto request = ez::readWorkspaceRecord(voices->currentData(Qt::UserRole + 1).toByteArray());
                const auto language = request.value("default_language").toString(QStringLiteral("中文"));
                bool accepted = false;
                const auto line = QInputDialog::getText(&dialog, QStringLiteral("引擎试合成"), QStringLiteral("试音台词"),
                    QLineEdit::Normal, language == QStringLiteral("英文") ? "Hello, this is an engine test."
                        : QStringLiteral("你好，这是一段引擎试音。"), &accepted).trimmed();
                if (!accepted || line.isEmpty())
                    return;
                request["operation"] = "synthesize";
                request["voice_id"] = voices->currentData().toString();
                request["name"] = voices->currentText();
                request["text"] = line;
                request["language"] = language;
                family->setCurrentText(request.value("family").toString());
                trialJob = scheduler_->enqueueTrial(launcher, request);
                notice->setText(QStringLiteral("试音已提交，可在「任务记录」试听 WAV。"));
            } catch (const std::exception &error) {
                notice->setText(failureMessage(error));
            }
        });
        connect(family, &QComboBox::currentIndexChanged, &dialog, refresh);
        connect(voices, &QComboBox::currentIndexChanged, &dialog, refresh);
        connect(&scheduler_->compatibility(), &ez::CompatibilityRegistry::changed, &dialog, refresh);
        connect(scheduler_, &ez::TaskScheduler::changed, &dialog, refresh);
        connect(&engine_, &ez::EngineManager::statusChanged, &dialog, [&, this](const QString &message) {
            notice->setText(message);
            refresh();
        });
        connect(scheduler_, &ez::TaskScheduler::completed, &dialog, [&](const QString &id) {
            if (id == trialJob) {
                notice->setText(QStringLiteral("试音 WAV 已校验并归档。"));
                refresh();
            }
        });
        connect(scheduler_, &ez::TaskScheduler::failed, &dialog, [notice](const QString &message) { notice->setText(message); });
        refresh();
        dialog.exec();
    }

    void openFolder(const QString &location)
    {
        const auto path = ez::checkedPath(location);
        if (!QDir().mkpath(path) || !QDesktopServices::openUrl(QUrl::fromLocalFile(path)))
            throw std::runtime_error(QStringLiteral("无法打开目录：%1").arg(path).toStdString());
    }

    QWidget *createHistory(QTabWidget *parent, ez::SynthesisPanel *synthesis)
    {
        auto *page = new QWidget(parent);
        auto *layout = new QVBoxLayout(page);
        auto *header = ez::ui::pageHeader(layout, page, QStringLiteral("任务记录"));
        auto *batches = new QComboBox(page);
        ez::ui::fitComboBox(batches, 13);
        batches->setAccessibleName(QStringLiteral("按批次筛选任务"));
        batches->addItem(QStringLiteral("全部任务"));
        auto *retryBatch = new QPushButton(QStringLiteral("重试本批失败项"), page);
        auto *cancelBatch = new QPushButton(QStringLiteral("取消本批排队项"), page);
        header->addWidget(batches);
        header->addWidget(retryBatch);
        header->addWidget(cancelBatch);
        auto *table = new QTableWidget(0, 4, page);
        table->setHorizontalHeaderLabels({QStringLiteral("创建时间"), QStringLiteral("操作"),
                                          QStringLiteral("状态"), QStringLiteral("结果")});
        table->setEditTriggers(QAbstractItemView::NoEditTriggers);
        ez::ui::styleTable(table);
        ez::ui::styleTaskStatus(table, 2);
        table->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
        table->horizontalHeader()->setSectionResizeMode(3, QHeaderView::Stretch);
        table->horizontalHeader()->setStretchLastSection(true);
        layout->addWidget(table, 1);
        auto *pagination = new QWidget(page);
        auto *pageControls = new QHBoxLayout(pagination);
        pageControls->setContentsMargins(0, 0, 0, 0);
        auto *older = new QPushButton(QStringLiteral("下一页"), page);
        auto *newer = new QPushButton(QStringLiteral("上一页"), page);
        older->setObjectName("quiet");
        newer->setObjectName("quiet");
        auto *pageNumber = ez::ui::hint({}, page);
        pageControls->addWidget(newer);
        pageControls->addWidget(pageNumber);
        pageControls->addWidget(older);
        auto *empty = new QLabel(page);
        empty->setObjectName("emptyState");
        empty->setAlignment(Qt::AlignCenter);
        empty->setWordWrap(true);
        empty->setText(QStringLiteral("生成语音或开始训练后，任务会出现在这里。"));
        layout->addWidget(empty, 1);
        auto *actionBar = new QWidget(page);
        auto *actions = new QHBoxLayout(actionBar);
        actions->setContentsMargins(0, 0, 0, 0);
        auto *open = new QPushButton(QStringLiteral("产物或日志"), page);
        auto *play = new QPushButton(QStringLiteral("播放成品"), page);
        play->setObjectName("primary");
        auto *more = new QPushButton(QStringLiteral("更多操作"), page);
        more->setObjectName("quiet");
        more->setProperty("menuButton", true);
        auto *menu = new QMenu(more);
        auto *reuse = menu->addAction(QStringLiteral("复用合成参数"));
        auto *retry = new QAction(QStringLiteral("重试所选任务"), page);
        auto *cancel = new QAction(QStringLiteral("取消所选任务"), page);
        menu->addSeparator();
        auto *copyResult = menu->addAction(QStringLiteral("复制结果"));
        auto *exportJob = menu->addAction(QStringLiteral("导出所选任务诊断"));
        auto *filterBatch = menu->addAction(QStringLiteral("只看此批任务"));
        more->setMenu(menu);
        actions->addWidget(play);
        actions->addWidget(open);
        auto *queueAction = new QPushButton(page);
        actions->addWidget(queueAction);
        connect(queueAction, &QPushButton::clicked, page, [cancel, retry] {
            (cancel->isEnabled() ? cancel : retry)->trigger();
        });
        actions->addWidget(more);
        auto *footer = new QHBoxLayout;
        footer->addWidget(actionBar);
        footer->addStretch();
        footer->addWidget(pagination);
        layout->addLayout(footer);
        const auto selection = [table] {
            const auto *item = table->item(ez::ui::selectedRow(table), 0);
            return item ? item->data(Qt::UserRole).toString() : QString();
        };
        const auto lastJob = std::make_shared<qint64>(-1);
        const auto loadBatches = [batches, lastJob] {
            QSqlQuery latest("SELECT COALESCE(MAX(rowid), 0) FROM jobs");
            if (!latest.next() || latest.value(0).toLongLong() == *lastJob)
                return;
            *lastJob = latest.value(0).toLongLong();
            const auto previous = batches->currentData().toString();
            const QSignalBlocker block(batches);
            batches->clear();
            batches->addItem(QStringLiteral("全部任务"));
            QSqlQuery query("SELECT json_extract(CAST(request AS TEXT),'$.batch_id') AS batch, MIN(created), COUNT(*)"
                            " FROM jobs WHERE operation='synthesize' AND json_valid(CAST(request AS TEXT))"
                            " GROUP BY batch HAVING batch IS NOT NULL"
                            " ORDER BY MIN(rowid) DESC");
            while (query.next()) {
                const auto time = QDateTime::fromString(query.value(1).toString(), Qt::ISODateWithMs).toLocalTime();
                batches->addItem(QStringLiteral("批次 %1 · %2 条")
                    .arg(time.toString("MM-dd HH:mm:ss")).arg(query.value(2).toInt()), query.value(0));
            }
            batches->setCurrentIndex(qMax(0, batches->findData(previous)));
        };
        struct PageAnchor {
            QString created;
            qint64 rowid = 0;
        };
        const auto pageAnchors = std::make_shared<QList<PageAnchor>>(QList<PageAnchor>{{}});
        const auto nextAnchor = std::make_shared<PageAnchor>();
        const int pageSize = 60;
        const auto refresh = [=](bool resolvePaths = false) {
            const auto selected = selection();
            const auto batch = batches->currentData().toString();
            const auto scroll = table->verticalScrollBar()->value();
            const auto anchor = pageAnchors->last();
            QSqlQuery query;
            const QString select = "SELECT id,created,operation,state,message,result,request,rowid FROM jobs";
            if (batch.isEmpty()) {
                query.prepare(select + (anchor.rowid ? " WHERE (created,rowid)< (?,?)" : "")
                    + " ORDER BY created DESC,rowid DESC LIMIT ?");
                if (anchor.rowid) {
                    query.addBindValue(anchor.created);
                    query.addBindValue(anchor.rowid);
                }
            } else {
                query.prepare(select + " WHERE json_valid(CAST(request AS TEXT))"
                    " AND json_extract(CAST(request AS TEXT),'$.batch_id')=? AND rowid>? ORDER BY rowid LIMIT ?");
                query.addBindValue(batch);
                query.addBindValue(anchor.rowid);
            }
            query.addBindValue(pageSize + 1);
            query.exec();
            const QMap<QString, QString> names{{"synthesize", QStringLiteral("语音合成")},
                {"slice", QStringLiteral("音频切片")}, {"asr", QStringLiteral("自动转写")},
                {"prepare", QStringLiteral("准备数据")}, {"train_gpt", QStringLiteral("训练 GPT")},
                {"train_sovits", QStringLiteral("训练 SoVITS")}};
            const QMap<QString, QString> states{{"queued", QStringLiteral("排队")}, {"running", QStringLiteral("运行")},
                {"succeeded", QStringLiteral("成功")}, {"failed", QStringLiteral("失败")},
                {"cancelled", QStringLiteral("已取消")}, {"interrupted", QStringLiteral("中断")}};
            const QSignalBlocker block(table);
            int row = 0;
            int selectedRow = -1;
            *nextAnchor = {};
            PageAnchor tail;
            while (query.next()) {
                if (row == pageSize) {
                    *nextAnchor = tail;
                    break;
                }
                const auto id = query.value(0).toString();
                tail = {query.value(1).toString(), query.value(7).toLongLong()};
                if (id == selected)
                    selectedRow = row;
                const auto message = query.value(4).toString();
                const auto state = query.value(3).toString();
                const auto payload = query.value(5).toByteArray();
                if (!resolvePaths && row < table->rowCount() && table->item(row, 0)->data(Qt::UserRole).toString() == id
                    && table->item(row, 2)->data(Qt::UserRole).toString() == state
                    && table->item(row, 3)->data(Qt::UserRole + 1).toString() == message
                    && table->item(row, 3)->data(Qt::UserRole + 2).toByteArray() == payload) {
                    ++row;
                    continue;
                }
                const auto time = QDateTime::fromString(query.value(1).toString(), Qt::ISODateWithMs).toLocalTime();
                const auto operation = query.value(2).toString();
                const auto request = QJsonDocument::fromJson(query.value(6).toByteArray()).object();
                const auto result = ez::readWorkspaceResult(payload, request);
                const auto audio = result.value("audio").toString();
                const auto taskBatch = request.value("batch_id").toString();
                auto operationText = names.value(operation, operation);
                auto details = audio.isEmpty() ? message : QFileInfo(audio).fileName();
                auto tooltip = audio.isEmpty() ? message : audio;
                const auto failure = result.value("failure").toObject();
                const auto failurePhase = failure.value("phase").toString();
                if (state == "failed" && !failurePhase.isEmpty()) {
                    details = QStringLiteral("%1 · %2").arg(failurePhase, message);
                    tooltip = details;
                    const auto raw = failure.value("engine_detail").toString();
                    if (!raw.isEmpty())
                        tooltip += '\n' + raw;
                }
                if (!taskBatch.isEmpty()) {
                    operationText += QStringLiteral(" · %1/%2")
                        .arg(request.value("batch_index").toInt()).arg(request.value("batch_size").toInt());
                    const auto text = request.value("text").toString();
                    const auto outcome = audio.isEmpty() ? message : QFileInfo(audio).fileName();
                    tooltip = tooltip.isEmpty() ? text : text + '\n' + tooltip;
                    details = outcome.isEmpty() ? text : outcome + QStringLiteral(" · ") + text;
                }
                if (row == table->rowCount())
                    table->insertRow(row);
                const QStringList columns{time.toString("yyyy-MM-dd HH:mm:ss"), operationText, states.value(state, state), details};
                for (int column = 0; column < columns.size(); ++column)
                    table->setItem(row, column, new QTableWidgetItem(columns[column]));
                table->item(row, 0)->setData(Qt::UserRole, id);
                table->item(row, 0)->setData(Qt::UserRole + 1, taskBatch);
                table->item(row, 1)->setData(Qt::UserRole, operation);
                table->item(row, 2)->setData(Qt::UserRole, state);
                table->item(row, 3)->setData(Qt::UserRole, audio);
                table->item(row, 3)->setData(Qt::UserRole + 1, message);
                table->item(row, 3)->setData(Qt::UserRole + 2, payload);
                table->item(row, 3)->setToolTip(tooltip);
                ++row;
            }
            table->setRowCount(row);
            if (selectedRow >= 0)
                table->selectRow(selectedRow);
            else
                table->clearSelection();
            table->verticalScrollBar()->setValue(scroll);
            pageNumber->setText(QStringLiteral("第 %1 页").arg(pageAnchors->size()));
            newer->setEnabled(pageAnchors->size() > 1);
            older->setEnabled(nextAnchor->rowid != 0);
            table->setVisible(row > 0);
            empty->setVisible(row == 0);
            actionBar->setVisible(row > 0);
            pagination->setVisible(row > 0 || pageAnchors->size() > 1);
            bool hasQueued = false;
            bool hasFailed = false;
            if (!batch.isEmpty()) {
                QSqlQuery totals;
                totals.prepare("SELECT COUNT(*),SUM(state='queued'),SUM(state IN ('failed','interrupted')) FROM jobs "
                    "WHERE json_valid(CAST(request AS TEXT)) AND json_extract(CAST(request AS TEXT),'$.batch_id')=?");
                totals.addBindValue(batch);
                if (totals.exec() && totals.next()) {
                    pageNumber->setText(QStringLiteral("第 %1 页 · 本批 %2 条")
                        .arg(pageAnchors->size()).arg(totals.value(0).toInt()));
                    hasQueued = totals.value(1).toInt() > 0;
                    hasFailed = totals.value(2).toInt() > 0;
                }
            }
            retryBatch->setVisible(!batch.isEmpty());
            retryBatch->setEnabled(hasFailed);
            cancelBatch->setVisible(!batch.isEmpty());
            cancelBatch->setEnabled(hasQueued);
        };
        loadBatches();
        refresh();
        const auto updateActions = [=] {
            const int row = ez::ui::selectedRow(table);
            const auto *identity = table->item(row, 0);
            const auto *operation = table->item(row, 1);
            const auto *status = table->item(row, 2);
            const auto *result = table->item(row, 3);
            const auto state = status ? status->data(Qt::UserRole).toString() : QString();
            play->setEnabled(result && !result->data(Qt::UserRole).toString().isEmpty());
            open->setEnabled(status != nullptr);
            reuse->setEnabled(operation && operation->data(Qt::UserRole).toString() == "synthesize");
            cancel->setEnabled(state == "queued" || state == "running");
            retry->setEnabled(state == "failed" || state == "interrupted" || state == "cancelled");
            queueAction->setText(cancel->isEnabled() ? cancel->text() : retry->text());
            queueAction->setVisible(cancel->isEnabled() || retry->isEnabled());
            more->setEnabled(status != nullptr);
            copyResult->setEnabled(result && !result->text().isEmpty());
            exportJob->setEnabled(status != nullptr);
            filterBatch->setEnabled(identity && !identity->data(Qt::UserRole + 1).toString().isEmpty());
        };
        const auto showBatch = [=](const QString &batch) {
            loadBatches();
            const int index = batches->findData(batch);
            if (index > 0)
                batches->setCurrentIndex(index);
            parent->setCurrentWidget(page);
        };
        updateActions();
        connect(table, &QTableWidget::itemSelectionChanged, page, updateActions);
        connect(batches, &QComboBox::currentIndexChanged, page, [pageAnchors, refresh, updateActions] {
            *pageAnchors = {PageAnchor{}};
            refresh();
            updateActions();
        });
        connect(older, &QPushButton::clicked, page, [pageAnchors, nextAnchor, refresh, updateActions] {
            if (nextAnchor->rowid)
                pageAnchors->append(*nextAnchor);
            refresh();
            updateActions();
        });
        connect(newer, &QPushButton::clicked, page, [pageAnchors, refresh, updateActions] {
            if (pageAnchors->size() > 1)
                pageAnchors->removeLast();
            refresh();
            updateActions();
        });
        const auto updateVisible = [parent, page, loadBatches, refresh, updateActions] {
            if (parent->currentWidget() != page)
                return;
            loadBatches();
            refresh();
            updateActions();
        };
        connect(scheduler_, &ez::TaskScheduler::changed, page, updateVisible);
        connect(parent, &QTabWidget::currentChanged, page, [=] {
            if (parent->currentWidget() == page) {
                loadBatches();
                refresh(true);
                updateActions();
            }
        });
        connect(synthesis, &ez::SynthesisPanel::viewBatchRequested, page, showBatch);
        connect(filterBatch, &QAction::triggered, page, [table, showBatch] {
            if (const auto *item = table->item(ez::ui::selectedRow(table), 0))
                showBatch(item->data(Qt::UserRole + 1).toString());
        });
        connect(cancelBatch, &QPushButton::clicked, page, [this, batches] {
            try {
                scheduler_->cancelQueuedBatch(batches->currentData().toString());
            } catch (const std::exception &error) {
                showStatus(failureMessage(error));
            }
        });
        connect(retryBatch, &QPushButton::clicked, page, [this, batches, showBatch] {
            try {
                QSqlQuery query;
                query.prepare("SELECT launcher,request FROM jobs WHERE operation='synthesize'"
                              " AND state IN ('failed','interrupted')"
                              " AND json_extract(CAST(request AS TEXT),'$.batch_id')=? ORDER BY rowid");
                query.addBindValue(batches->currentData().toString());
                query.exec();
                checkQuery(query);
                QString launcher;
                QList<QJsonObject> requests;
                while (query.next()) {
                    launcher = query.value(0).toString();
                    requests.append(ez::readWorkspaceRecord(query.value(1).toByteArray()));
                }
                query.finish();
                if (!requests.isEmpty())
                    showBatch(scheduler_->enqueueSynthesisBatch(launcher, requests));
            } catch (const std::exception &error) {
                showStatus(failureMessage(error));
            }
        });
        connect(copyResult, &QAction::triggered, page, [table] {
            if (const auto *result = table->item(ez::ui::selectedRow(table), 3)) {
                const auto audio = result->data(Qt::UserRole).toString();
                const auto message = result->data(Qt::UserRole + 1).toString();
                const auto text = !audio.isEmpty() ? audio : message;
                QApplication::clipboard()->setText(text.isEmpty() ? result->text() : text);
            }
        });
        connect(exportJob, &QAction::triggered, page, [this, selection] {
            if (const auto id = selection(); !id.isEmpty())
                showDiagnostics(id);
        });
        connect(cancel, &QAction::triggered, page, [this, selection] {
            if (const auto id = selection(); !id.isEmpty()) {
                try {
                    scheduler_->cancel(id);
                } catch (const std::exception &error) {
                    showStatus(failureMessage(error));
                }
            }
        });
        connect(retry, &QAction::triggered, page, [this, selection] {
            QSqlQuery query;
            query.prepare("SELECT launcher,request,operation FROM jobs WHERE id=? AND state IN ('failed','interrupted','cancelled')");
            query.addBindValue(selection());
            if (!query.exec() || !query.next())
                return;
            if (query.value(2).toString() != "synthesize") {
                showStatus(QStringLiteral("请从训练项目重跑该阶段"));
                return;
            }
            const auto launcher = query.value(0).toString();
            const auto request = ez::readWorkspaceRecord(query.value(1).toByteArray());
            query.finish();
            try {
                scheduler_->enqueue(launcher, request);
            } catch (const std::exception &error) {
                showStatus(failureMessage(error));
            }
        });
        connect(open, &QPushButton::clicked, page, [this, table, selection] {
            const auto id = selection();
            if (id.isEmpty())
                return;
            const auto *result = table->item(ez::ui::selectedRow(table), 3);
            const auto audio = result->data(Qt::UserRole).toString();
            try {
                const auto path = ez::checkedPath(audio.isEmpty() ? root_ + "/jobs/" + id : QFileInfo(audio).absolutePath());
                if (QFileInfo(path).isDir())
                    QDesktopServices::openUrl(QUrl::fromLocalFile(path));
                else if (const auto message = result->data(Qt::UserRole + 1).toString(); !message.isEmpty()) {
                    QMessageBox box(QMessageBox::Information, QStringLiteral("任务结果"), message, QMessageBox::Ok, this);
                    box.setTextFormat(Qt::PlainText);
                    box.exec();
                } else {
                    showStatus(QStringLiteral("此任务暂无可打开的产物或日志。"));
                }
            } catch (const std::exception &error) {
                showStatus(failureMessage(error));
            }
        });
        connect(play, &QPushButton::clicked, page, [this, parent, synthesis, table] {
            const auto *item = table->item(ez::ui::selectedRow(table), 3);
            if (!item || item->data(Qt::UserRole).toString().isEmpty())
                return;
            try {
                synthesis->playAudio(item->data(Qt::UserRole).toString());
                parent->setCurrentWidget(synthesis);
            } catch (const std::exception &error) {
                showStatus(failureMessage(error));
            }
        });
        connect(reuse, &QAction::triggered, page, [parent, synthesis, selection] {
            QSqlQuery query;
            query.prepare("SELECT request FROM jobs WHERE id=? AND operation='synthesize'");
            query.addBindValue(selection());
            if (query.exec() && query.next()) {
                synthesis->loadRequest(ez::readWorkspaceRecord(query.value(0).toByteArray()));
                parent->setCurrentWidget(synthesis);
            }
        });
        ez::ui::enableRowMenu(table, {play, open}, {reuse, retry, cancel, filterBatch, copyResult, exportJob});
        return page;
    }

    void refreshActions()
    {
        const bool selected = !currentLauncher().isEmpty();
        enginePath_->setText(QDir::toNativeSeparators(currentLauncher()));
        enginePath_->setCursorPosition(0);
        enginePath_->setToolTip(enginePath_->text());
        const auto installation = scheduler_->compatibility().inspect(currentLauncher());
        const auto &compatibility = scheduler_->compatibility();
        registryRevision_->setText((compatibility.testing() ? QStringLiteral("临时测试 · 正式修订 %1") : QStringLiteral("修订 %1"))
            .arg(compatibility.revision()));
        const auto description = installation.description();
        const bool unknown = selected && !testWorkspace_ && installation.error.isEmpty() && installation.entry.isEmpty();
        adaptationActions_->setVisible(unknown);
        const auto summary = !installation.entry.isEmpty() && installation.error.isEmpty()
            ? installation.entry.value("name").toString()
            : unknown && installation.localResults.isEmpty()
                ? QStringLiteral("当前整合包尚未适配，可打开向导验证所需功能。")
                : description.section('\n', 0, 0);
        engineLocation_->setText(selected ? summary
            : QStringLiteral("请在「设置」中添加 GPT-SoVITS 引擎路径。"));
        engineLocation_->setToolTip(selected ? description + '\n' + QDir::toNativeSeparators(currentLauncher()) : QString());
        engineBadge_->setToolTip(engine_.active() ? engine_.root() : QString());
        engineBadge_->setText(engine_.ready() ? QStringLiteral("引擎可使用") : engine_.active() ? QStringLiteral("引擎正在启动")
            : selected ? QStringLiteral("引擎未启动") : QStringLiteral("引擎未配置"));
        check_->setEnabled(selected && !checking_);
        resourceControls_->setVisible(selected || engine_.active());
        digest_->setEnabled(!checking_);
        cancelCheck_->setVisible(checking_);
        retryCheck_->setEnabled(selected && !checking_ && failedCheck_->count() > 0);
        failedCheck_->setEnabled(retryCheck_->isEnabled());
        retryCheck_->setVisible(failedCheck_->count() > 0);
        failedCheck_->setVisible(failedCheck_->count() > 0);
        family_->setEnabled(!checking_);
        checkVoice_->setEnabled(!checking_);
        start_->setEnabled(selected || engine_.active());
        start_->setText(engine_.active() ? QStringLiteral("停止引擎") : QStringLiteral("启动引擎"));
        profiles_->setEnabled(!checking_);
        addEngine_->setEnabled(!checking_);
    }

    void reloadProfiles(const QString &selected = {})
    {
        QSqlQuery query("SELECT name, launcher FROM engines ORDER BY id");
        checkQuery(query);
        const QSignalBlocker block(profiles_);
        profiles_->clear();
        profiles_->setPlaceholderText(QStringLiteral("请选择 GPT-SoVITS 引擎"));
        while (query.next()) {
            profiles_->addItem(query.value(0).toString(), query.value(1).toString());
            profiles_->setItemData(profiles_->count() - 1, query.value(1), Qt::ToolTipRole);
        }
        const auto saved = selected.isEmpty() ? ez::workspaceSetting("currentEngine") : selected;
        const int match = profiles_->findData(saved);
        profiles_->setCurrentIndex(match >= 0 ? match : (profiles_->count() ? 0 : -1));
        resetReport();
        refreshSelection_();
        maybeCheckCompatibility();
    }

    void recheckEngine()
    {
        const auto launcher = currentLauncher();
        if (launcher.isEmpty()) {
            showStatus(QStringLiteral("请在「设置」中选择整合包。"));
            return;
        }
        const bool selectedIsRunning = engine_.active()
            && QString::compare(engine_.root() + "/go-webui.bat", launcher, Qt::CaseInsensitive) == 0;
        if (selectedIsRunning && (!engine_.ready() || scheduler_->running())) {
            showStatus(QStringLiteral("当前引擎正在工作。任务结束后可重新核对运行接口。"));
            return;
        }
        scheduler_->compatibility().clearInterfaceIssues(launcher);
        if (selectedIsRunning) {
            engine_.stop();
            scheduler_->startEngine(launcher);
        } else
            showStatus(QStringLiteral("已重新检测当前整合包的脚本和本机资源。"));
        checkEngine({});
    }

    void addEngine()
    {
        const auto launcher = QFileDialog::getOpenFileName(this, QStringLiteral("选择 GPT-SoVITS 的 go-webui.bat"),
                                                          {}, QStringLiteral("启动入口 (go-webui.bat)"));
        if (launcher.isEmpty())
            return;
        try {
            reloadProfiles(saveEngineLauncher(launcher));
            showStatus(QStringLiteral("引擎已保存，可回到工作台检查资源或启动。"));
        } catch (const std::exception &error) {
            QMessageBox::warning(this, QStringLiteral("无法添加引擎"), failureMessage(error));
        }
    }

    void reloadCheckVoices()
    {
        if (checking_)
            return;
        QSqlQuery query("SELECT id,name,settings FROM voices ORDER BY name");
        if (query.lastError().isValid())
            return;
        const auto oldVoice = checkVoice_->currentData();
        const auto oldSettings = checkVoice_->currentData(Qt::UserRole + 1);
        const QSignalBlocker block(checkVoice_);
        checkVoice_->clear();
        checkVoice_->addItem(QStringLiteral("检查声音预设（可选）"));
        while (query.next()) {
            const auto settings = query.value(2).toByteArray();
            if (QJsonDocument::fromJson(settings).object().value("family").toString() == family_->currentText()) {
                checkVoice_->addItem(query.value(1).toString(), query.value(0));
                checkVoice_->setItemData(checkVoice_->count() - 1, settings, Qt::UserRole + 1);
            }
        }
        checkVoice_->setCurrentIndex(qMax(0, checkVoice_->findData(oldVoice)));
        if (oldSettings != checkVoice_->currentData(Qt::UserRole + 1))
            resetReport();
    }

    void resetReport()
    {
        if (!resourceChecks_.isEmpty()) {
            resourceChecks_.clear();
            resourceReport_.clear();
            report_->clear();
        }
        failedCheck_->clear();
        refreshActions();
    }

    void updateReport(const InspectionResult &result)
    {
        if (result.replace)
            resourceChecks_.clear();
        for (const auto &check : result.checks) {
            const auto old = std::find_if(resourceChecks_.begin(), resourceChecks_.end(),
                                          [&](const ez::ResourceCheck &entry) { return entry.id == check.id; });
            if (old == resourceChecks_.end())
                resourceChecks_.append(check);
            else
                *old = check;
        }
        QStringList lines{result.heading};
        const auto selected = failedCheck_->currentData();
        failedCheck_->clear();
        for (const auto &entry : resourceChecks_) {
            lines << QStringLiteral("%1 · %2\n%3").arg(entry.passed ? QStringLiteral("通过") : QStringLiteral("需处理"),
                                                       entry.label, entry.detail);
            if (!entry.passed)
                failedCheck_->addItem(entry.label, entry.id);
        }
        if (failedCheck_->count() > 0)
            failedCheck_->setCurrentIndex(qMax(0, failedCheck_->findData(selected)));
        resourceReport_ = lines.join("\n\n");
        report_->setPlainText(resourceReport_);
    }

    void beginInspection(const QString &message, auto work)
    {
        cancelled_.store(false);
        checking_ = true;
        report_->setPlainText(message);
        inspection_.setFuture(QtConcurrent::run(std::move(work)));
        refreshActions();
    }

    void checkEngine(const QString &only)
    {
        if (checking_)
            return;
        try {
            const auto launcher = currentLauncher();
            const auto family = family_->currentText();
            const auto root = root_;
            const auto configured = ez::workspaceSetting("outputRoot");
            const auto output = configured.isEmpty() ? defaultOutput_ : configured;
            const auto voice = ez::readWorkspaceRecord(checkVoice_->currentData(Qt::UserRole + 1).toByteArray());
            const auto installation = scheduler_->compatibility().inspect(launcher);
            auto devices = installation.connected ? engine_.devices() : QString();
            if (devices.isEmpty())
                devices = installation.connected ? QStringLiteral("此引擎未报告设备信息") : QStringLiteral("启动当前引擎后可查看");
            const auto heading = QStringLiteral("引擎 · %1\n模型家族 · %2\n设备 · %3").arg(launcher, family, devices);
            beginInspection(QStringLiteral("正在检查资源…"), [this, launcher, family, root, output, voice, installation, only, heading] {
                const auto checks = ez::inspectResources(launcher, family, root, output, voice, installation, only, cancelled_);
                return InspectionResult{checks, heading, QStringLiteral("已取消资源检查"), only.isEmpty()};
            });
        } catch (const std::exception &error) {
            showStatus(failureMessage(error));
        }
    }

    void checkDigest()
    {
        if (checking_)
            return;
        const auto chosen = QFileDialog::getOpenFileName(this, QStringLiteral("选择要校验的文件"), root_);
        if (chosen.isEmpty())
            return;
        bool accepted = false;
        const auto expected = QInputDialog::getText(this, QStringLiteral("参考摘要"),
            QStringLiteral("可填写可信来源提供的 SHA-256 摘要，留空则只计算文件摘要。"),
            QLineEdit::Normal, {}, &accepted).trimmed().toLower();
        if (!accepted)
            return;
        if (!expected.isEmpty() && !QRegularExpression("^[0-9a-f]{64}$").match(expected).hasMatch()) {
            showStatus(QStringLiteral("参考摘要应为 64 位十六进制字符"));
            return;
        }
        beginInspection(QStringLiteral("正在计算 SHA-256…"), [this, chosen, expected] {
            InspectionResult result;
            try {
                QFile file(ez::checkedPath(chosen));
                if (!file.open(QIODevice::ReadOnly))
                    throw std::runtime_error(file.errorString().toStdString());
                QCryptographicHash hash(QCryptographicHash::Sha256);
                while (!file.atEnd() && !cancelled_.load()) {
                    const auto block = file.read(1024 * 1024);
                    if (file.error() != QFileDevice::NoError)
                        throw std::runtime_error(file.errorString().toStdString());
                    hash.addData(block);
                }
                if (cancelled_.load()) {
                    result.message = QStringLiteral("已取消校验");
                } else {
                    const auto actual = QString::fromLatin1(hash.result().toHex());
                    const auto status = expected.isEmpty() ? QStringLiteral("已计算摘要，缺少同版本校验依据")
                        : expected == actual ? QStringLiteral("摘要匹配") : QStringLiteral("内容不匹配");
                    result.message = QStringLiteral("%1\n%2\n%3").arg(status, chosen, actual);
                }
            } catch (const std::exception &error) {
                result.message = failureMessage(error);
            }
            return result;
        });
    }

    void showDiagnostics(const QString &job = {})
    {
        try {
            const auto state = engine_.ready() ? QStringLiteral("已就绪")
                : engine_.active() ? QStringLiteral("正在启动") : QStringLiteral("未启动");
            if (ez::exportDiagnostics(this, root_, state, resourceReport_, job))
                showStatus(QStringLiteral("已保存诊断报告"));
        } catch (const std::exception &error) {
            showStatus(failureMessage(error));
        }
    }

    void toggleEngine()
    {
        if (engine_.active()) {
            if (scheduler_->running()) {
                showStatus(QStringLiteral("请先在任务记录取消运行中的任务"));
                return;
            }
            engine_.stop();
            return;
        }
        try {
            scheduler_->startEngine(currentLauncher());
        } catch (const std::exception &error) {
            showStatus(failureMessage(error));
        }
    }
};

}

int main(int argc, char **argv)
{
    if (argc == 3 && std::string_view(argv[1]) == ez::engineBrowserNotification)
        return 0;
    QApplication app(argc, argv);
    QApplication::setStyle("Fusion");
    ez::ui::localizeStandardControls();
    app.setApplicationName("EZ-GPT-SoVITS");
    app.setOrganizationName("EZ-GPT-SoVITS");
    app.setApplicationVersion(QStringLiteral(EZ_APP_VERSION));
    app.setWindowIcon(QIcon(QStringLiteral(":/branding/app-icon.png")));
    QCommandLineParser parser;
    parser.addHelpOption();
    parser.addVersionOption();
    const QCommandLineOption dataOption("data-root", "Set the directory for EZ data.", "directory");
    const QCommandLineOption testListOption("compatibility-test", "Open a separate workspace with a temporary compatibility list.", "file");
    const QCommandLineOption probeOption("probe-engine", "Start, check and stop a test engine.", "go-webui.bat");
    const QCommandLineOption jobOption("probe-job", "Run a test job using a started test engine.", "request.json");
    const QCommandLineOption queueOption("probe-queue", "Run the persistent scheduler in command-line verification.");
    const QCommandLineOption cancelOption("probe-cancel-file", "Cancel the first queue job when this verification file is created.", "path");
    const QCommandLineOption smokeOption("smoke-test", "Show the workspace and quit after startup.");
    const QCommandLineOption importOption("import-portable", "Copy a portable workspace into a new data directory.", "directory");
    parser.addOptions({dataOption, testListOption, probeOption, jobOption, queueOption, cancelOption, smokeOption, importOption});
    parser.process(app);

    try {
        const ez::InstallationUse use(ez::installedProduct(QCoreApplication::applicationDirPath()));
        const auto portableData = QCoreApplication::applicationDirPath() + "/data";
        const auto installed = !parser.isSet(dataOption) && !parser.isSet(testListOption)
            ? ez::installedWorkspaceRoot(QCoreApplication::applicationDirPath()) : QString();
        auto requested = parser.isSet(dataOption) ? parser.value(dataOption) : installed.isEmpty() ? portableData : installed;
        ez::CompatibilityTestList test;
        if (parser.isSet(testListOption)) {
            if (parser.isSet(dataOption) || parser.isSet(probeOption) || parser.isSet(importOption))
                throw std::runtime_error(QStringLiteral("适配测试会使用独立目录。请移除 data-root、probe-engine 和 import-portable 参数。").toStdString());
            const auto path = ez::checkedPath(parser.value(testListOption));
            test = ez::loadCompatibilityTestList(path);
            requested = QFileInfo(path).absolutePath() + "/test-workspace";
        }
        if (parser.isSet(importOption)) {
            const std::atomic_bool cancel = false;
            ez::copyPortableWorkspace(parser.value(importOption), requested, cancel);
        } else if (!installed.isEmpty() && !parser.isSet(probeOption) && !parser.isSet(smokeOption)
                   && !importPortableOnFirstLaunch(installed)) {
            return 0;
        }
        const auto root = prepareDataRoot(requested);
        const auto defaultOutput = root + "/outputs";
        QLockFile lock(ez::checkedPath(root + "/workspace.lock"));
        if (!lock.tryLock())
            throw std::runtime_error(QStringLiteral("此数据目录已由另一个语音工作台实例使用").toStdString());
        initDatabase(root);
        const auto preview = [&](const QString &summary) {
            if (parser.isSet(probeOption) || parser.isSet(smokeOption)) {
                QTextStream(stdout) << summary << Qt::endl;
                return true;
            }
            QMessageBox review(QMessageBox::Information, QStringLiteral("素材库迁移预览"),
                QStringLiteral("检测到需要更新的素材库引用。应用前会备份索引。"),
                QMessageBox::Apply | QMessageBox::Cancel);
            review.setDetailedText(summary);
            review.setDefaultButton(QMessageBox::Apply);
            return review.exec() == QMessageBox::Apply;
        };
        if (!ez::openWorkspacePaths(root, preview))
            return 0;
        if (!test.directory.isEmpty())
            saveEngineLauncher(test.directory + "/go-webui.bat");
        if (parser.isSet(probeOption) || (!test.directory.isEmpty() && parser.isSet(queueOption))) {
            ez::EngineManager engine;
            if (parser.isSet(queueOption)) {
                ez::TaskScheduler scheduler(root, defaultOutput, engine);
                if (!test.directory.isEmpty())
                    scheduler.compatibility().beginTest(test);
                QFile source(ez::checkedPath(parser.value(jobOption)));
                if (!source.open(QIODevice::ReadOnly))
                    return 3;
                const auto document = QJsonDocument::fromJson(source.readAll());
                const auto requests = document.isArray() ? document.array() : QJsonArray{document.object()};
                if (requests.isEmpty())
                    return 3;
                QList<QJsonObject> batch;
                for (const auto &value : requests) {
                    const auto request = value.toObject();
                    if (request.value("operation").toString().isEmpty())
                        return 3;
                    batch.append(request);
                }
                const auto launcher = test.directory.isEmpty() ? parser.value(probeOption) : test.directory + "/go-webui.bat";
                const auto submitted = scheduler.enqueueBatch(launcher, batch);
                const auto checkBatch = [&app, &submitted] {
                    bool failed = false;
                    QSqlQuery query;
                    query.prepare("SELECT state FROM jobs WHERE id=?");
                    for (const auto &id : submitted) {
                        query.bindValue(0, id);
                        if (!query.exec() || !query.next()) {
                            app.exit(3);
                            return;
                        }
                        const auto state = query.value(0).toString();
                        query.finish();
                        if (state == "queued" || state == "running")
                            return;
                        failed |= state != "succeeded" && state != "cancelled";
                    }
                    if (!submitted.isEmpty())
                        app.exit(failed ? 3 : 0);
                };
                const auto first = submitted.constFirst();
                QObject::connect(&scheduler, &ez::TaskScheduler::changed, &app, checkBatch, Qt::QueuedConnection);
                QTimer::singleShot(0, &app, checkBatch);
                QTimer cancellation;
                if (parser.isSet(cancelOption)) {
                    const auto marker = ez::checkedPath(parser.value(cancelOption));
                    QObject::connect(&cancellation, &QTimer::timeout, &app, [&, marker] {
                        if (!QFileInfo::exists(marker))
                            return;
                        cancellation.stop();
                        try {
                            scheduler.cancel(first);
                        } catch (const std::exception &error) {
                            QTextStream(stderr) << failureMessage(error) << Qt::endl;
                            app.exit(3);
                        }
                    });
                    cancellation.start(50);
                }
                return app.exec();
            }
            const auto launcher = parser.value(probeOption);
            ez::CompatibilityRegistry registry(root, engine);
            QProcess worker;
            QObject::connect(&worker, &QProcess::errorOccurred, &app, [&app] { app.exit(3); });
            QObject::connect(&worker, &QProcess::finished, &app,
                [&app](int code, QProcess::ExitStatus exit) { app.exit(code == 0 && exit == QProcess::NormalExit ? 0 : 3); });
            QObject::connect(&engine, &ez::EngineManager::statusChanged, &app, [&](const QString &message) {
                QFile result(root + "/probe-result.txt");
                if (result.open(QIODevice::Append | QIODevice::Text))
                    result.write(message.toUtf8() + '\n');
                if (engine.ready()) {
                    if (!parser.isSet(jobOption)) {
                        app.exit(0);
                        return;
                    }
                    try {
                        startProbeJob(worker, engine, registry.inspect(launcher), root, parser.value(jobOption));
                    } catch (const std::exception &error) {
                        if (result.isOpen())
                            result.write(failureMessage(error).toUtf8() + '\n');
                        app.exit(3);
                    }
                } else if (!engine.active()) {
                    app.exit(2);
                }
            });
            engine.start(launcher, root + "/engine-start.log", registry.inspect(launcher).adapter);
            return app.exec();
        }
        Workspace window(root, defaultOutput, test);
        ez::ui::prepareTaskbarWindow(window);
        if (test.directory.isEmpty())
            setWorkbenchTaskbarIdentity(window);
        window.show();
        if (parser.isSet(smokeOption))
            QTimer::singleShot(750, &app, &QApplication::quit);
        return app.exec();
    } catch (const std::exception &error) {
        if (parser.isSet(probeOption) || parser.isSet(smokeOption))
            QTextStream(stderr) << failureMessage(error) << Qt::endl;
        else
            QMessageBox::critical(nullptr, QStringLiteral("无法打开语音工作台"), failureMessage(error));
        return 1;
    }
}
