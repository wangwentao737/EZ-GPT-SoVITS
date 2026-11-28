#include "compatwizard.h"
#include "installuse.h"
#include "ui.h"

#include <QApplication>
#include <QCommandLineParser>
#include <QIcon>
#include <QMessageBox>
#include <QTimer>
#include <QWizard>

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    QApplication::setStyle("Fusion");
    ez::ui::localizeStandardControls();
    app.setWindowIcon(QIcon(":/branding/app-icon.png"));
    QCommandLineParser arguments;
    arguments.addHelpOption();
    const QCommandLineOption engine("engine", "Preselect the GPT-SoVITS directory.", "directory");
    const QCommandLineOption baseline("baseline", "Use the workbench's cached compatibility registry.", "file");
    const QCommandLineOption connection("workspace-connection", "Return verified results to the calling workbench.", "name");
    const QCommandLineOption lightTheme("light-theme", "Use the calling workbench's light theme.");
    const QCommandLineOption smoke("smoke-test", "Show the adaptation wizard and quit after startup.");
    arguments.addOptions({engine, baseline, connection, lightTheme, smoke});
    arguments.process(app);
    ez::ui::applyTheme(arguments.isSet(lightTheme) ? ez::ui::Theme::Light : ez::ui::Theme::Dark);
    try {
        const ez::InstallationUse use(ez::installedProduct(QCoreApplication::applicationDirPath()));
        const auto wizard = ez::adaptation::createCompatibilityWizard(
            arguments.value(engine), arguments.value(baseline), arguments.value(connection));
        wizard->setWindowFlags((wizard->windowFlags() & ~Qt::WindowType_Mask) | Qt::Window);
        ez::ui::prepareTaskbarWindow(*wizard);
        wizard->show();
        if (arguments.isSet(smoke))
            QTimer::singleShot(250, &app, &QCoreApplication::quit);
        return app.exec();
    } catch (const std::exception &error) {
        QMessageBox::critical(nullptr, QStringLiteral("整合包适配向导"), QString::fromUtf8(error.what()));
        return 1;
    }
}
