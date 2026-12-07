// Hooks, notifications, ambient sound, shortcuts, translations and packaging.
#include "TestSupport.h"
#include "core/ActivityLog.h"
#include "core/AmbientSoundService.h"
#include "core/AnalyticsService.h"
#include "core/AppController.h"
#include "core/CredentialStore.h"
#include <QSet>
#include "core/DesktopIntegration.h"
#include "core/IssueTrackerService.h"
#include "core/JsonTranslator.h"
#include "core/NotificationService.h"
#include "core/Schedule.h"
#include "core/ShortcutManager.h"
#include "core/SystemHookService.h"
#include "todotxt/TaskFilterProxyModel.h"
#include "todotxt/TaskManager.h"
#include "todotxt/TaskStoreModel.h"
#include "todotxt/TxtTask.h"
#include "tui/TuiApp.h"
#include <QDBusConnection>
#include <QDBusContext>
#include <QDBusMessage>
#include <QDBusVirtualObject>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QSqlQuery>
#include <QSqlError>
#include <QScopeGuard>
#include <QTcpServer>
#include <QTcpSocket>
#include <QLocalSocket>
#include <QDesktopServices>
#include <QDirIterator>
#include <QNetworkProxy>
#include <QTimeZone>
#include <QWindow>
#include <QtTest>
#include "ShortcutManager.h"
#include "SingleInstance.h"
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQmlContext>
#include <QJSEngine>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <unistd.h>
#include <cstdio>
#include <functional>
#include <limits>
#include <memory>
#include <atomic>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <cstring>

using namespace gofi;

class TestSystem : public QObject {
    Q_OBJECT

private:
    TestSandbox m_testSandbox;

private slots:
    void initTestCase() {
        QVERIFY(m_testSandbox.init());
        QSettings probe(QSettings::IniFormat, QSettings::UserScope, QStringLiteral("go-for-it-qt"), QStringLiteral("go-for-it"));
        QVERIFY(probe.fileName().startsWith(m_testSandbox.path()));
    }

    void cleanupTestCase() {
        if (m_testSandbox.isValid()) {
            m_testSandbox.remove();
        }
    }

    void cleanup() {
        DatabaseManager::instance().close();
        SystemHookService::setSystemIntegrationEnabled(false);
    }

    void testShortcutsAndSoundResolution() {
        ShortcutManager sm;
        sm.resetDefaults();
        QCOMPARE(sm.shortcutFor(QStringLiteral("filter")), QStringLiteral("Ctrl+F"));

        // Assign "Ctrl+F" to "sort" -> should clear "filter" due to conflict resolution
        sm.setShortcut(QStringLiteral("sort"), QStringLiteral("Ctrl+F"));
        QCOMPARE(sm.shortcutFor(QStringLiteral("sort")), QStringLiteral("Ctrl+F"));
        QCOMPARE(sm.shortcutFor(QStringLiteral("filter")), QString());
        sm.resetDefaults();

        const QUrl bellUrl = NotificationService::resolveSoundUrl(QStringLiteral("bell.ogg"));
        QVERIFY(bellUrl.isValid());
        QVERIFY(QFileInfo::exists(bellUrl.toLocalFile()));
    }

    void testAmbientSoundGeneration() {
        const QString whiteNoisePath = m_testSandbox.filePath(QStringLiteral("test_ambient_white.wav"));
        const QString rainPath = m_testSandbox.filePath(QStringLiteral("test_ambient_rain.wav"));
        const QString clockPath = m_testSandbox.filePath(QStringLiteral("test_ambient_clock.wav"));

        QFile::remove(whiteNoisePath);
        QFile::remove(rainPath);
        QFile::remove(clockPath);

        QVERIFY(AmbientSoundService::generateAmbientWav(QStringLiteral("white_noise"), whiteNoisePath));
        QVERIFY(QFile::exists(whiteNoisePath));
        QVERIFY(QFileInfo(whiteNoisePath).size() > 44);

        QVERIFY(AmbientSoundService::generateAmbientWav(QStringLiteral("rain"), rainPath));
        QVERIFY(QFile::exists(rainPath));
        QVERIFY(QFileInfo(rainPath).size() > 44);

        const QString oceanPath = m_testSandbox.filePath(QStringLiteral("test_ocean.wav"));
        QFile::remove(oceanPath);
        QVERIFY(AmbientSoundService::generateAmbientWav(QStringLiteral("ocean"), oceanPath));
        QVERIFY(QFile::exists(oceanPath));
        QVERIFY(QFileInfo(oceanPath).size() > 44);
        QFile::remove(oceanPath);

        QVERIFY(AmbientSoundService::generateAmbientWav(QStringLiteral("clock"), clockPath));
        QVERIFY(QFile::exists(clockPath));
        QVERIFY(QFileInfo(clockPath).size() > 44);

        // Verify RIFF WAVE header in one of the files
        QFile f(clockPath);
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QByteArray hdr = f.read(12);
        QVERIFY(hdr.startsWith("RIFF"));
        QVERIFY(hdr.endsWith("WAVE"));
        f.close();

        QFile::remove(whiteNoisePath);
        QFile::remove(rainPath);
        QFile::remove(clockPath);
    }

    void testSystemHookServiceAndFocusSettings() {
        const QString testDb = m_testSandbox.filePath(QStringLiteral("test_gofi_hooks.db"));
        QFile::remove(testDb);

        AppController controller(QString(), testDb);
        SettingsManager* settings = controller.settings();
        SystemHookService* hooks = controller.systemHooks();
        QVERIFY(settings != nullptr);
        QVERIFY(hooks != nullptr);

        // Test focus & hook settings
        bool signalEmitted = false;
        connect(settings, &SettingsManager::hookSettingsChanged, [&signalEmitted]() {
            signalEmitted = true;
        });

        settings->setDndFocusEnabled(true);
        QVERIFY(settings->dndFocusEnabled());
        QVERIFY(signalEmitted);

        signalEmitted = false;
        settings->setInhibitSleepEnabled(true);
        QVERIFY(settings->inhibitSleepEnabled());
        QVERIFY(signalEmitted);

        signalEmitted = false;
        settings->setCustomHooksEnabled(true);
        QVERIFY(settings->customHooksEnabled());
        QVERIFY(signalEmitted);

        settings->setHookWorkStartCommand(QStringLiteral("echo 'working'"));
        QCOMPARE(settings->hookWorkStartCommand(), QStringLiteral("echo 'working'"));

        settings->setHookTaskCompletedCommand(QStringLiteral("echo 'done'"));
        QCOMPARE(settings->hookTaskCompletedCommand(), QStringLiteral("echo 'done'"));

        // Test hooks directory creation and sample script
        const QString hooksDir = m_testSandbox.filePath(QStringLiteral("test_gofi_hooks"));
        QDir(hooksDir).removeRecursively();
        hooks->setCustomHooksDirectory(hooksDir);
        const QString dirPath = hooks->hooksDirectory();
        QCOMPARE(dirPath, hooksDir);
        QVERIFY(QDir(dirPath).exists());
        QVERIFY(QFile::exists(QDir(dirPath).filePath(QStringLiteral("sample_hook.sh"))));

        // Test testHook execution
        QVERIFY(hooks->testHook(QStringLiteral("work_start")));
        QVERIFY(hooks->testHook(QStringLiteral("task_completed")));
        QVERIFY(!hooks->testHook(QStringLiteral("invalid_event")));

        // Test timer start triggers work_start hook / DND
        controller.addNewTask(QStringLiteral("Test Task for Hook @focus"));
        controller.setActiveTodoRow(0);
        controller.timer()->start();
        QVERIFY(controller.timer()->isRunning());
        controller.timer()->stop();
        QVERIFY(!controller.timer()->isRunning());

        QFile::remove(testDb);
        QDir(hooksDir).removeRecursively();
    }

    void testRealHookProcessExecutionInSandbox() {
        const QString testDb = m_testSandbox.filePath(QStringLiteral("test_real_hook.db"));
        QFile::remove(testDb);

        AppController controller(QString(), testDb);
        SettingsManager* settings = controller.settings();
        SystemHookService* hooks = controller.systemHooks();
        QVERIFY(settings != nullptr);
        QVERIFY(hooks != nullptr);

        SystemHookService::setSystemIntegrationEnabled(true);
        const auto resetIntegration = qScopeGuard([]() {
            SystemHookService::setSystemIntegrationEnabled(false);
        });

        const QString hookOutputDir = m_testSandbox.filePath(QStringLiteral("hook_run"));
        QDir().mkpath(hookOutputDir);
        const QString markerFile = QDir(hookOutputDir).filePath(QStringLiteral("hook_executed.marker"));
        QFile::remove(markerFile);

        settings->setCustomHooksEnabled(true);
        settings->setHookWorkStartCommand(QStringLiteral("echo 'test_payload' > '%1'").arg(markerFile));

        QSignalSpy spy(hooks, &SystemHookService::hookExecuted);
        QVERIFY(hooks->testHook(QStringLiteral("work_start")));

        QVERIFY(spy.wait(2000));
        QCOMPARE(spy.count(), 1);
        const QList<QVariant> args = spy.takeFirst();
        QCOMPARE(args.at(0).toString(), QStringLiteral("work_start"));
        QCOMPARE(args.at(1).toBool(), true);

        QVERIFY(QFile::exists(markerFile));
        QFile f(markerFile);
        QVERIFY(f.open(QIODevice::ReadOnly | QIODevice::Text));
        QCOMPARE(QString::fromUtf8(f.readAll()).trimmed(), QStringLiteral("test_payload"));

        SystemHookService::setSystemIntegrationEnabled(false);
        QFile::remove(testDb);
        QFile::remove(markerFile);
    }

    void testTaskCompletedHookCallback() {
        const QString testDb = m_testSandbox.filePath(QStringLiteral("hook_test.db"));
        QFile::remove(testDb);

        AppController controller(QString(), testDb);
        SettingsManager* settings = controller.settings();
        SystemHookService* hooks = controller.systemHooks();
        QVERIFY(settings != nullptr);
        QVERIFY(hooks != nullptr);

        SystemHookService::setSystemIntegrationEnabled(true);
        const auto resetIntegration = qScopeGuard([]() {
            SystemHookService::setSystemIntegrationEnabled(false);
        });

        const QString markerFile = m_testSandbox.filePath(QStringLiteral("task_completed.marker"));
        QFile::remove(markerFile);

        settings->setCustomHooksEnabled(true);
        settings->setHookTaskCompletedCommand(QStringLiteral("echo \"$GOFI_TASK_TITLE|$GOFI_TASK_KEY\" >> '%1'").arg(markerFile));

        const QString listId = controller.listManager()->addList(QStringLiteral("HookList"));
        controller.selectListById(listId);
        const int initialCount = controller.todoProxyModel()->rowCount();

        controller.addNewTask(QStringLiteral("First task GH#123"));
        controller.addNewTask(QStringLiteral("Second task PR#456"));

        QCOMPARE(controller.todoProxyModel()->rowCount(), initialCount + 2);

        const QString completedDesc = controller.todoProxyModel()->data(controller.todoProxyModel()->index(0, 0), TaskStoreModel::DescriptionRole).toString();

        QSignalSpy spy(hooks, &SystemHookService::hookExecuted);

        controller.toggleTaskDone(false, 0);

        QVERIFY(spy.wait(2000));
        QCOMPARE(spy.count(), 1);
        const QList<QVariant> args = spy.takeFirst();
        QCOMPARE(args.at(0).toString(), QStringLiteral("task_completed"));

        QVERIFY(QFile::exists(markerFile));
        {
            QFile f(markerFile);
            QVERIFY(f.open(QIODevice::ReadOnly | QIODevice::Text));
            const QString content = QString::fromUtf8(f.readAll());
            f.close();
            QVERIFY(content.contains(completedDesc));
        }

        // Test changeTaskStatus with lowercase "done"
        QCOMPARE(controller.todoProxyModel()->rowCount(), initialCount + 1);
        const QString secondDesc = controller.todoProxyModel()->data(controller.todoProxyModel()->index(0, 0), TaskStoreModel::DescriptionRole).toString();

        controller.changeTaskStatus(false, 0, QStringLiteral("done"));

        QVERIFY(spy.wait(2000));
        QCOMPARE(spy.count(), 1);
        const QList<QVariant> args2 = spy.takeFirst();
        QCOMPARE(args2.at(0).toString(), QStringLiteral("task_completed"));

        {
            QFile f(markerFile);
            QVERIFY(f.open(QIODevice::ReadOnly | QIODevice::Text));
            const QString content = QString::fromUtf8(f.readAll());
            f.close();
            QVERIFY(content.contains(secondDesc));
        }

        SystemHookService::setSystemIntegrationEnabled(false);
        DatabaseManager::instance().close();
        QFile::remove(testDb);
        QFile::remove(markerFile);
    }

    // KB-24: links from tracker-controlled text (task details / comments rendered as
    // Markdown in TaskDetailsDialog.qml) reach Qt.openUrlExternally / app.openUrlExternally
    // without the http/https/mailto whitelist that TxtTask::isSafeUriScheme applies to
    // task rows. AppController::openUrlExternally must refuse other schemes.
    void testOpenUrlExternallyRejectsUnsafeSchemes() {
        AppController ctrl(QString(), m_testSandbox.filePath(QStringLiteral("kb24_urls.db")));
        UrlOpenSpy spy;
        const QStringList schemes = {QStringLiteral("file"), QStringLiteral("smb"), QStringLiteral("https")};
        for (const QString& scheme : schemes) {
            QDesktopServices::setUrlHandler(scheme, &spy, "handle");
        }
        ctrl.openUrlExternally(QUrl(QStringLiteral("https://example.com/issue/1")));
        ctrl.openUrlExternally(QUrl(QStringLiteral("file:///etc/passwd")));
        ctrl.openUrlExternally(QUrl(QStringLiteral("smb://attacker.example/share")));
        for (const QString& scheme : schemes) {
            QDesktopServices::unsetUrlHandler(scheme);
        }

        QVERIFY(spy.opened.contains(QUrl(QStringLiteral("https://example.com/issue/1"))));
        QCOMPARE(spy.opened.size(), 1);
    }

    // KB-33: notification bodies and titles must be escaped before being sent to
    // org.freedesktop.Notifications to prevent malicious markup or injection from
    // remote task descriptions and tracker issue titles.
    void testNotificationPayloadEscapesMarkup() {
        const QString rawTitle = QStringLiteral("Alert <script> & 'check'");
        const QString rawBody = QStringLiteral("Click <a href=\"x\">here</a> & win");

        QCOMPARE(NotificationService::notifyPayloadTitle(rawTitle), rawTitle);
        QCOMPARE(NotificationService::notifyPayloadBody(rawBody),
                 QStringLiteral("Click &lt;a href=&quot;x&quot;&gt;here&lt;/a&gt; &amp; win"));
    }

    // KB-35: the Desktop Notifications spec defines the summary (title) as plain text;
    // only the body may contain markup. 79cc64d escapes the title too, so list and
    // task names with '&', '<', '>' or '"' (e.g. "Updates in 'R&D'") are displayed with
    // literal entities ("R&amp;D") by GNOME Shell, KDE Plasma, dunst, etc.
    void testNotificationTitleIsNotHtmlEscaped() {
        const QString title = QStringLiteral("Updates in 'R&D <beta>'");
        QCOMPARE(NotificationService::notifyPayloadTitle(title), title);
        // The body must stay escaped (KB-33).
        QCOMPARE(NotificationService::notifyPayloadBody(QStringLiteral("<a href=\"x\">R&D</a>")),
                 QStringLiteral("&lt;a href=&quot;x&quot;&gt;R&amp;D&lt;/a&gt;"));
    }

    // KB-43: AmbientSoundService::setAmbientMode generates and plays
    // "/tmp/gofi_ambient_<mode>.wav", a predictable name in the shared world-writable /tmp,
    // and reuses an existing file at that path without checking its owner or content.
    // Another local user can pre-create /tmp/gofi_ambient_rain.wav (any audio, or a
    // malformed file fed to the media decoder) and the victim's app plays it; the generated
    // files are also shared between all users. The file is created even in test mode.
    // Expected: generate into a per-user location (CacheLocation/AppDataLocation).
    void testAmbientSoundIsNotGeneratedInSharedTmp() {
        const QString sharedPath = QStringLiteral("/tmp/gofi_ambient_kb43probe.wav");
        QFile::remove(sharedPath);
        {
            AmbientSoundService ambient(nullptr);
            ambient.setAmbientMode(QStringLiteral("kb43probe"));
        }
        const bool createdInSharedTmp = QFile::exists(sharedPath);
        QFile::remove(sharedPath);
        QVERIFY(!createdInSharedTmp);
    }

    // KB-55: user-visible strings added by recent fixes are missing from every translation
    // dictionary (data/translations/{uk,de,fr,es,it}.json), so they appear in English in all
    // five languages. JsonTranslator looks up exact source strings, so each new tr() text must
    // be added to all five files.
    void testRecentTrStringsAreTranslated() {
        const QStringList keys = {
            QStringLiteral("Failed to load Jira priorities: %1"),
            QStringLiteral("Failed to load Jira priorities (%1): %2"),
            QStringLiteral("Failed to load Redmine priorities (%1): %2"),
            QStringLiteral("Nextcloud returned non-CalDAV response (%1)."),
            QStringLiteral("Failed to post worklog to Jira (%1): %2"),
            QStringLiteral("Failed to post worklog to YouTrack (%1): %2"),
            QStringLiteral("Failed to post worklog to GitHub (%1): %2"),
            QStringLiteral("Failed to post worklog to GitLab (%1): %2"),
            QStringLiteral("Failed to post worklog to Redmine (%1): %2"),
            QStringLiteral("Failed to post worklog to Todoist (%1): %2"),
            QStringLiteral("Failed to post worklog to Nextcloud (%1): %2"),
            QStringLiteral("Refused to open unsafe URL scheme: %1")
        };
        QStringList missing;
        // Build-tree copy of data/translations (refreshed on cmake configure).
        const QString dir = QCoreApplication::applicationDirPath() + QStringLiteral("/data/translations/");
        for (const QString& lang : {QStringLiteral("uk"), QStringLiteral("de"), QStringLiteral("fr"),
                                    QStringLiteral("es"), QStringLiteral("it")}) {
            QFile f(dir + lang + QStringLiteral(".json"));
            QVERIFY2(f.open(QIODevice::ReadOnly), qPrintable(f.fileName()));
            const QJsonObject obj = QJsonDocument::fromJson(f.readAll()).object();
            QVERIFY(!obj.isEmpty());
            // Collect keys by iteration, as JsonTranslator::loadTranslationsFromJson does: with Qt 6.12,
            // QJsonObject::contains() misses existing keys near escaped ones (e.g. "Invalid number: \"%1\"…")
            // depending on unrelated insertions elsewhere in the file.
            QSet<QString> present;
            for (auto it = obj.begin(); it != obj.end(); ++it) present.insert(it.key());
            for (const QString& k : keys) {
                if (!present.contains(k)) missing << lang + QStringLiteral(": ") + k;
            }
        }
        QVERIFY2(missing.isEmpty(), qPrintable(QString::number(missing.size()) + QStringLiteral(" missing")));
    }

    // KB-69: the hook template written by ensureHooksDirectory (sample_hook.sh) documents
    //   GOFI_DURATION_SEC  "Configured duration in seconds"
    //   GOFI_REMAINING_SEC "Remaining time in seconds"
    // but SystemHookService::triggerHook never sets GOFI_REMAINING_SEC and fills
    // GOFI_DURATION_SEC with TaskTimer::remainingSeconds(). User hooks that follow the template
    // get an empty GOFI_REMAINING_SEC, and pomodoro_completed (fired when the time is up)
    // reports a "configured duration" of 0. The test runs a real hook process on work_start.
    void testHookEnvironmentMatchesDocumentedVariables() {
        const QString testDb = m_testSandbox.filePath(QStringLiteral("kb69_hook.db"));
        QFile::remove(testDb);
        AppController controller(QString(), testDb);
        SettingsManager* settings = controller.settings();
        SystemHookService* hooks = controller.systemHooks();

        // The documented contract comes from the template the app installs.
        const QString hooksDir = m_testSandbox.filePath(QStringLiteral("kb69_hooks"));
        QDir(hooksDir).removeRecursively();
        hooks->setCustomHooksDirectory(hooksDir);
        QFile tpl(QDir(hooksDir).filePath(QStringLiteral("sample_hook.sh")));
        QVERIFY(tpl.open(QIODevice::ReadOnly));
        const QString tplText = QString::fromUtf8(tpl.readAll());
        QVERIFY(tplText.contains(QStringLiteral("GOFI_REMAINING_SEC")));

        SystemHookService::setSystemIntegrationEnabled(true);
        const auto resetIntegration = qScopeGuard([]() {
            SystemHookService::setSystemIntegrationEnabled(false);
        });
        const bool oldHooks = settings->customHooksEnabled();
        const QString oldCmd = settings->hookWorkStartCommand();
        settings->setCustomHooksEnabled(true);
        settings->setHookWorkStartCommand(QStringLiteral("printf 'R=[%s] D=[%s]' \"$GOFI_REMAINING_SEC\" \"$GOFI_DURATION_SEC\""));

        controller.addNewTask(QStringLiteral("KB69 task"));
        controller.setActiveTodoRow(0);
        QSignalSpy spy(hooks, &SystemHookService::hookExecuted);
        controller.timer()->start();                     // emits workStarted -> work_start hook
        QVERIFY(spy.wait(3000));
        controller.timer()->stop();
        const QString out = spy.first().at(2).toString();

        settings->setHookWorkStartCommand(oldCmd);
        settings->setCustomHooksEnabled(oldHooks);
        QDir(hooksDir).removeRecursively();

        static const QRegularExpression remainingSet(QStringLiteral("R=\\[\\d+\\]"));
        QVERIFY2(remainingSet.match(out).hasMatch(), qPrintable(out));
        DatabaseManager::instance().close();
        QFile::remove(testDb);
    }

    // KB-94: user-visible strings added since 2.0.1 have no key in any translation dictionary
    // (data/translations/{uk,de,fr,es,it}.json), so they are shown in English in every language.
    // The TUI ambient-mode error was renamed in 846dbfe (", ocean" added), which orphaned its
    // existing translations. The heatmap row labels Mon/Wed/Fri were never translated.
    void testStringsAddedSince201AreTranslated() {
        const QStringList keys = {
            QStringLiteral("Unknown ambient mode. Available: none, white, rain, ocean, clock"),
            QStringLiteral("Double-click or press Enter to view description & comments"),
            QStringLiteral("No matching Jira transition to update status of %1; status was not changed on %2."),
            QStringLiteral("Invalid CalDAV VTODO response"),
            QStringLiteral("Invalid number: \"%1\" (value unchanged)"),
            QStringLiteral("Mon"),
            QStringLiteral("Wed"),
            QStringLiteral("Fri"),
            QStringLiteral("Switch list"),
            QStringLiteral("Manage lists…"),
            QStringLiteral("Keep the mini player on top of other windows"),
            QStringLiteral("Stop keeping the mini player on top"),
            QStringLiteral("Backup imported. Backups do not include API tokens; enter them again for: %1"),
            QStringLiteral("Waiting for the keyring to be unlocked...")
        };
        QStringList missing;
        // Build-tree copy of data/translations (refreshed on cmake configure).
        const QString dir = QCoreApplication::applicationDirPath() + QStringLiteral("/data/translations/");
        for (const QString& lang : {QStringLiteral("uk"), QStringLiteral("de"), QStringLiteral("fr"),
                                    QStringLiteral("es"), QStringLiteral("it")}) {
            QFile f(dir + lang + QStringLiteral(".json"));
            QVERIFY2(f.open(QIODevice::ReadOnly), qPrintable(f.fileName()));
            const QJsonObject obj = QJsonDocument::fromJson(f.readAll()).object();
            QVERIFY(!obj.isEmpty());
            // Collect keys by iteration, as JsonTranslator::loadTranslationsFromJson does: with Qt 6.12,
            // QJsonObject::contains() misses existing keys near escaped ones (e.g. "Invalid number: \"%1\"…")
            // depending on unrelated insertions elsewhere in the file.
            QSet<QString> present;
            for (auto it = obj.begin(); it != obj.end(); ++it) present.insert(it.key());
            for (const QString& k : keys) {
                if (!present.contains(k)) missing << lang + QStringLiteral(": ") + k;
            }
        }
        QVERIFY2(missing.isEmpty(), qPrintable(QString::number(missing.size()) + QStringLiteral(" missing: ")
                                               + missing.join(QStringLiteral(" | "))));
    }

    // Every user-visible source string (tr / qsTr / QCoreApplication::translate literal in src/ and qml/)
    // must be a key in all five dictionaries: a missing key shows English in the middle of a translated
    // UI, and nothing else notices it (strings used to be listed here by hand, which missed some).
    void testEverySourceStringIsTranslated() {
        const QString sourceDir = QString::fromUtf8(GOFI_SOURCE_DIR);
        static const QRegularExpression trCall(QStringLiteral(
            "\\b(?:qsTr|tr)\\(\\s*(?:QStringLiteral\\()?\"((?:[^\"\\\\]|\\\\.)*)\""
            "|QCoreApplication::translate\\(\\s*\"[^\"]*\"\\s*,\\s*\"((?:[^\"\\\\]|\\\\.)*)\""));
        const auto unescape = [](const QString& literal) {
            QString out;
            for (int i = 0; i < literal.size(); ++i) {
                QChar c = literal.at(i);
                if (c == QLatin1Char('\\') && i + 1 < literal.size()) {
                    const QChar n = literal.at(++i);
                    c = n == QLatin1Char('n') ? QChar(QLatin1Char('\n')) : n == QLatin1Char('t') ? QChar(QLatin1Char('\t')) : n;
                }
                out.append(c);
            }
            return out;
        };
        QMap<QString, QString> sourceStrings;  // string -> first file using it
        for (const QString& sub : {QStringLiteral("src"), QStringLiteral("qml")}) {
            QDirIterator it(sourceDir + QLatin1Char('/') + sub,
                            {QStringLiteral("*.cpp"), QStringLiteral("*.h"), QStringLiteral("*.qml")},
                            QDir::Files, QDirIterator::Subdirectories);
            while (it.hasNext()) {
                QFile f(it.next());
                QVERIFY2(f.open(QIODevice::ReadOnly), qPrintable(f.fileName()));
                const QString text = QString::fromUtf8(f.readAll());
                for (auto m = trCall.globalMatch(text); m.hasNext();) {
                    const auto match = m.next();
                    const QString key = unescape(match.captured(1).isNull() ? match.captured(2) : match.captured(1));
                    if (!key.isEmpty() && !sourceStrings.contains(key)) {
                        sourceStrings.insert(key, QDir(sourceDir).relativeFilePath(f.fileName()));
                    }
                }
            }
        }
        QVERIFY2(sourceStrings.size() > 300, qPrintable(QStringLiteral("only %1 source strings found").arg(sourceStrings.size())));

        QStringList missing;
        const QString dir = QCoreApplication::applicationDirPath() + QStringLiteral("/data/translations/");
        for (const QString& lang : {QStringLiteral("uk"), QStringLiteral("de"), QStringLiteral("fr"),
                                    QStringLiteral("es"), QStringLiteral("it")}) {
            QFile f(dir + lang + QStringLiteral(".json"));
            QVERIFY2(f.open(QIODevice::ReadOnly), qPrintable(f.fileName()));
            const QJsonObject obj = QJsonDocument::fromJson(f.readAll()).object();
            QSet<QString> present;  // by iteration, see testStringsAddedSince201AreTranslated
            for (auto it = obj.begin(); it != obj.end(); ++it) present.insert(it.key());
            for (auto it = sourceStrings.cbegin(); it != sourceStrings.cend(); ++it) {
                if (!present.contains(it.key())) {
                    missing << QStringLiteral("%1: \"%2\" (%3)").arg(lang, it.key(), it.value());
                }
            }
        }
        QVERIFY2(missing.isEmpty(), qPrintable(QString::number(missing.size()) + QStringLiteral(" missing: ")
                                               + missing.join(QStringLiteral(" | "))));
    }

    // KB-145: AppController::checkDueReminders remembered every notified task id for the whole
    // process lifetime. A task reminded as "due today" got no "overdue" reminder the next day, an
    // overdue task was reminded only once however long the app ran, and moving the due date gave no
    // reminder for the new date either. Now each (task, due date, kind) is reminded once per day.
    void testDueRemindersRepeatPerDayAndDueDate() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb145_due.db"));
        QFile::remove(dbPath);
        AppController ctrl(QString(), dbPath);
        const QString listId = ctrl.listManager()->addList(QStringLiteral("KB145"));
        ctrl.selectListById(listId);
        while (ctrl.todoProxyModel()->rowCount() > 0) QVERIFY(ctrl.removeTask(false, 0));
        // Far in the future, so the automatic check with the real date after each task change
        // (onTodoListCountChanged) never reminds about it and only the explicit days below count.
        const QDate day1(2099, 3, 10);
        ctrl.addNewTask(QStringLiteral("kb145 report due:%1").arg(day1.toString(Qt::ISODate)));
        QCOMPARE(ctrl.todoProxyModel()->rowCount(), 1);

        QSignalSpy spy(&ctrl, &AppController::notificationRequested);
        auto titles = [&]() {
            QStringList t;
            for (const QList<QVariant>& args : spy) t << args.at(0).toString();
            spy.clear();
            return t;
        };
        const QString dueToday = QCoreApplication::translate("AppController", "Task Due Today");
        const QString overdue = QCoreApplication::translate("AppController", "Task Overdue");

        ctrl.checkDueRemindersOn(day1);
        QCOMPARE(titles(), QStringList{dueToday});
        ctrl.checkDueRemindersOn(day1);  // every 15 minutes the same day: no repeat
        QCOMPARE(titles(), QStringList{});

        ctrl.checkDueRemindersOn(day1.addDays(1));  // next day it is overdue
        QCOMPARE(titles(), QStringList{overdue});
        ctrl.checkDueRemindersOn(day1.addDays(1));
        QCOMPARE(titles(), QStringList{});
        ctrl.checkDueRemindersOn(day1.addDays(2));  // still overdue: remind again once that day
        QCOMPARE(titles(), QStringList{overdue});

        // Postponed to the day after: reminded again when that day comes.
        const QDate day4 = day1.addDays(3);
        QVERIFY(ctrl.updateTaskText(false, 0, QStringLiteral("kb145 report due:%1").arg(day4.toString(Qt::ISODate))));
        ctrl.checkDueRemindersOn(day1.addDays(2));
        QCOMPARE(titles(), QStringList{});
        ctrl.checkDueRemindersOn(day4);
        QCOMPARE(titles(), QStringList{dueToday});
    }

    // KB-147: the ambient sound chosen in the timer view or mini player was lost on every restart.
    void testAmbientSoundChoiceSurvivesRestart() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb147_ambient.db"));
        QFile::remove(dbPath);
        {
            AppController ctrl(QString(), dbPath);
            QCOMPARE(ctrl.ambient()->ambientMode(), QStringLiteral("none"));
            ctrl.ambient()->setAmbientMode(QStringLiteral("rain"));
            ctrl.ambient()->setVolume(0.3);
        }
        DatabaseManager::instance().close();
        {
            AppController ctrl(QString(), dbPath);
            QCOMPARE(ctrl.ambient()->ambientMode(), QStringLiteral("rain"));
            QVERIFY(qFuzzyCompare(ctrl.ambient()->volume(), 0.3));
            ctrl.ambient()->setAmbientMode(QStringLiteral("none"));
            ctrl.ambient()->setVolume(0.5);
        }
        DatabaseManager::instance().close();
        {
            // An unknown stored value (hand-edited or from a future version) falls back to "none".
            AppController ctrl(QString(), dbPath);
            ctrl.settings()->setAmbientMode(QStringLiteral("whale_song"));
        }
        DatabaseManager::instance().close();
        {
            AppController ctrl(QString(), dbPath);
            QCOMPARE(ctrl.ambient()->ambientMode(), QStringLiteral("none"));
        }
    }

    void testJsonTranslatorPluralHandling() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("uk_plural.db"));
        QFile::remove(dbPath);
        AppController ctrl(QString(), dbPath);
        // Restore the language even when a QCOMPARE below returns early, so later slots keep English.
        const QString previousLanguage = ctrl.settings()->language();
        const auto restoreLanguage = qScopeGuard([&ctrl, &previousLanguage, &dbPath] {
            ctrl.settings()->setLanguage(previousLanguage);
            DatabaseManager::instance().close();
            QFile::remove(dbPath);
        });
        ctrl.settings()->setLanguage(QStringLiteral("uk"));

        // Heatmap title in Ukrainian must properly decline "день / дні / днів"
        auto title = [](int n) {
            return QCoreApplication::translate("TuiApp", "  ── %1-DAY ACTIVITY HEATMAP ──", nullptr, n).arg(n);
        };
        auto expected = [](int n, const char* word) {
            return QStringLiteral("  ── ТЕПЛОВА КАРТА АКТИВНОСТІ ЗА %1 %2 ──").arg(n).arg(QString::fromUtf8(word));
        };
        QCOMPARE(title(31), expected(31, "ДЕНЬ"));
        QCOMPARE(title(32), expected(32, "ДНІ"));
        QCOMPARE(title(28), expected(28, "ДНІВ"));
        // Slavic rules beyond the heatmap range: 11..14 take the "many" form, 21/22 do not.
        QCOMPARE(title(11), expected(11, "ДНІВ"));
        QCOMPARE(title(12), expected(12, "ДНІВ"));
        QCOMPARE(title(21), expected(21, "ДЕНЬ"));
        QCOMPARE(title(22), expected(22, "ДНІ"));
        QCOMPARE(title(25), expected(25, "ДНІВ"));
    }

    // QCoreApplication::translate is also called from Qt's own threads (QHostInfo's lookup thread
    // translates "Host not found"). ~QTranslator removes the translator from the application only
    // after JsonTranslator's dictionaries were destroyed, and reloadTranslations() rebuilt them
    // while installed: in both windows such a thread read freed or half-built hashes and crashed
    // tst_remote now and then when an AppController went away during a lookup.
    void testTranslatorIsSafeWhileAnotherThreadTranslates() {
        const QString dir = m_testSandbox.filePath(QStringLiteral("race_translations"));
        QVERIFY(QDir().mkpath(dir));
        QJsonObject dict;
        for (int i = 0; i < 2000; ++i) {  // big enough that clear() and rebuild take a while
            dict.insert(QStringLiteral("race key %1").arg(i), QStringLiteral("переклад %1").arg(i));
        }
        QFile file(dir + QStringLiteral("/uk.json"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QJsonDocument(dict).toJson(QJsonDocument::Compact));
        file.close();
        qputenv("GOFI_TRANSLATIONS_DIR", QFile::encodeName(dir));
        const auto restoreEnv = qScopeGuard([] { qunsetenv("GOFI_TRANSLATIONS_DIR"); });

        std::atomic<bool> stop{false};
        std::atomic<int> lookups{0};
        std::atomic<int> wrong{0};
        std::thread reader([&] {
            int i = 0;
            while (!stop.load()) {
                const QString key = QStringLiteral("race key %1").arg(i++ % 2000);
                const QString value = QCoreApplication::translate("Race", key.toUtf8().constData());
                if (value != key && !value.startsWith(QStringLiteral("переклад "))) {
                    ++wrong;
                }
                ++lookups;
            }
        });
        const auto joinReader = qScopeGuard([&] { stop = true; reader.join(); });

        const auto waitForLookups = [&lookups](int count) {
            const int target = lookups.load() + count;
            QElapsedTimer t;
            t.start();
            while (lookups.load() < target && t.elapsed() < 2000) std::this_thread::yield();
        };
        for (int round = 0; round < 40; ++round) {
            auto* translator = new JsonTranslator;
            translator->setLanguageCode(QStringLiteral("uk"));
            QVERIFY(QCoreApplication::installTranslator(translator));
            waitForLookups(50);
            for (int reload = 0; reload < 5; ++reload) {
                translator->reloadTranslations();
                waitForLookups(20);
            }
            delete translator;
        }
        QVERIFY(lookups.load() > 0);
        QCOMPARE(wrong.load(), 0);
    }

    // Arch consumers use .SRCINFO rather than evaluating PKGBUILD. Keep the checked-in metadata
    // synchronized so a release package cannot silently follow the moving main branch.
    void testArchSourceInfoMatchesPkgbuildReleaseTag() {
        const QString sourceDir = QString::fromUtf8(GOFI_SOURCE_DIR);
        for (const QString& relativeDir : {QString(), QStringLiteral("packaging/arch")}) {
            const QDir directory(relativeDir.isEmpty() ? sourceDir : sourceDir + QLatin1Char('/') + relativeDir);
            QFile pkgbuild(directory.filePath(QStringLiteral("PKGBUILD")));
            QFile sourceInfo(directory.filePath(QStringLiteral(".SRCINFO")));
            QVERIFY2(pkgbuild.open(QIODevice::ReadOnly | QIODevice::Text), qPrintable(pkgbuild.fileName()));
            QVERIFY2(sourceInfo.open(QIODevice::ReadOnly | QIODevice::Text), qPrintable(sourceInfo.fileName()));

            const QString recipe = QString::fromUtf8(pkgbuild.readAll());
            const QString metadata = QString::fromUtf8(sourceInfo.readAll());
            const QRegularExpression versionRe(QStringLiteral("(?m)^pkgver=([^\\r\\n]+)$"));
            const QRegularExpressionMatch match = versionRe.match(recipe);
            QVERIFY2(match.hasMatch(), qPrintable(pkgbuild.fileName()));
            const QString expectedSource = QStringLiteral("source = git+https://github.com/bladeroot/go-for-it-qt.git#tag=v%1")
                                               .arg(match.captured(1));
            QVERIFY2(metadata.contains(expectedSource),
                     qPrintable(sourceInfo.fileName() + QStringLiteral(" does not contain: ") + expectedSource));
        }
    }
};

QTEST_MAIN(TestSystem)
#include "tst_system.moc"
