#include "core/AppController.h"
#include "core/AppPaths.h"
#include "core/SingleInstance.h"
#include "core/TerminationSignals.h"
#include "tui/TuiApp.h"
#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QGuiApplication>
#include <QLoggingCategory>
#include <QTextStream>
#include <memory>

#ifndef GOFI_VERSION
#define GOFI_VERSION "2.0.11"
#endif

int main(int argc, char* argv[]) {
    // Force offscreen QPA platform plugin so that QTextDocument and QPdfWriter
    // can initialize font metrics and render PDFs without requiring an X11 or Wayland display.
    qputenv("QT_QPA_PLATFORM", "offscreen");

    if (qEnvironmentVariableIsEmpty("QT_FFMPEG_DECODING_HW_DEVICE_TYPES")) {
        qputenv("QT_FFMPEG_DECODING_HW_DEVICE_TYPES", ",");
    }
    QLoggingCategory::setFilterRules(QStringLiteral(
        "qt.multimedia.ffmpeg.info=false\n"
        "qt.multimedia.ffmpeg.debug=false\n"
        "qt.qpa.services.warning=false"
    ));

    QGuiApplication app(argc, argv);
    QGuiApplication::setApplicationName(QStringLiteral("go-for-it-qt"));
    QGuiApplication::setApplicationVersion(QStringLiteral(GOFI_VERSION));
    QGuiApplication::setOrganizationName(QStringLiteral("go-for-it-qt"));
    // Before anything reads the data directory (translations, database).
    gofi::AppPaths::migrateLegacyDataDir();
    // Quit normally on SIGTERM/SIGHUP/SIGINT so a running timer is logged (KB-162).
    gofi::installQuitOnTerminationSignals(&app);

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("Go for It Qt — Terminal UI (TUI) with Vim keybindings"));
    parser.addHelpOption();
    parser.addVersionOption();

    QCommandLineOption listOption(QStringLiteral("list"), QStringLiteral("Show configured lists and exit"));
    QCommandLineOption logFileOption(QStringLiteral("logfile"), QStringLiteral("CSV file to log activities to."), QStringLiteral("FILE"));
    QCommandLineOption loadOption(QStringLiteral("load"), QStringLiteral("Load the list specified by ID."), QStringLiteral("LIST-ID"));
    QCommandLineOption dbOption(QStringLiteral("db"), QStringLiteral("Custom SQLite database file path."), QStringLiteral("DB-FILE"));
    QCommandLineOption mdOption(QStringLiteral("md"), QStringLiteral("Open a Markdown (.md) file directly in the Vim Markdown viewer."), QStringLiteral("MD-FILE"));
    parser.addOption(listOption);
    parser.addOption(logFileOption);
    parser.addOption(loadOption);
    parser.addOption(dbOption);
    parser.addOption(mdOption);
    parser.process(app);

    const QString customDbPath = parser.value(dbOption);

    // One TUI per database (a GUI may run next to it).
    std::unique_ptr<gofi::SingleInstance> tuiInstance;
    if (!parser.isSet(listOption) && !(parser.isSet(dbOption) && customDbPath.isEmpty())) {
        tuiInstance = gofi::claimTuiInstance(customDbPath);
        if (!tuiInstance) return 1;
    }

    if (parser.isSet(dbOption)) {
        if (customDbPath.isEmpty() || !gofi::DatabaseManager::instance().initialize(customDbPath)) {
            QTextStream err(stderr);
            err << "Error: Failed to open database at: " << customDbPath << "\n";
            return 1;
        }
    }

    gofi::AppController controller(parser.value(logFileOption), customDbPath);

    if (parser.isSet(listOption)) {
        QTextStream out(stdout);
        out << "Lists (List type : List ID - List name):\n";
        for (const gofi::TodoListEntry& e : controller.listManager()->entries()) {
            out << '"' << gofi::TuiApp::sanitizeTerminalText(e.provider)
                << "\" : \"" << gofi::TuiApp::sanitizeTerminalText(e.id)
                << "\" - \"" << gofi::TuiApp::sanitizeTerminalText(e.name) << "\"\n";
        }
        return 0;
    }

    if (parser.isSet(loadOption)) {
        controller.selectListById(parser.value(loadOption));
    }

    gofi::TuiApp tui(&controller);
    if (!tui.start()) {
        QTextStream err(stderr);
        err << "Error: go-for-it-tui requires an interactive terminal (TTY).\n";
        return 1;
    }
    if (parser.isSet(mdOption)) {
        tui.openMarkdownFile(parser.value(mdOption));
    }
    return app.exec();
}
