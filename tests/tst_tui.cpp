#include "TestSupport.h"
#include <csignal>
#include "tui/TuiListManagerView.h"

#include "core/ActivityLog.h"
#include "core/AnalyticsService.h"
#include "core/AppController.h"
#include "core/DatabaseManager.h"
#include "core/IssueTrackerService.h"
#include "core/ListManagerModel.h"
#include "core/SettingsManager.h"
#include "tui/TuiApp.h"
#include "tui/TuiTaskListView.h"
#include "todotxt/TaskFilterProxyModel.h"
#include "todotxt/TaskStoreModel.h"
#include "todotxt/TxtTask.h"

#include <QCoreApplication>
#include <QDate>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QScopeGuard>
#include <tuple>
#include <utility>
#include <QFile>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QSqlQuery>
#include <QStringList>
#include <QTimeZone>
#include <QtTest>

#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

using namespace gofi;

class TestTui : public QObject {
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

    void testTerminalSanitization() {
        const QString osc52Attack = QStringLiteral("Normal Task\033]52;c;cGFzc3dvcmQ=\007 Title");
        const QString cleanOsc = TuiApp::sanitizeTerminalText(osc52Attack);
        QVERIFY(!cleanOsc.contains(QLatin1Char('\033')));
        QVERIFY(!cleanOsc.contains(QStringLiteral("52;c;")));
        QCOMPARE(cleanOsc, QStringLiteral("Normal Task Title"));

        const QString oscTitle = QStringLiteral("Task\033]0;Hacked Title\033\\ Done");
        const QString cleanTitle = TuiApp::sanitizeTerminalText(oscTitle);
        QVERIFY(!cleanTitle.contains(QStringLiteral("Hacked Title")));
        QCOMPARE(cleanTitle, QStringLiteral("Task Done"));

        const QString csiAttack = QStringLiteral("Before\033[2J\033[?25lAfter");
        const QString cleanCsi = TuiApp::sanitizeTerminalText(csiAttack);
        QCOMPARE(cleanCsi, QStringLiteral("BeforeAfter"));

        const QString controlChars = QStringLiteral("Line1\x01\x02\x07\x1bLine2");
        const QString cleanCtrl = TuiApp::sanitizeTerminalText(controlChars);
        QVERIFY(!cleanCtrl.contains(QLatin1Char('\x01')));
        QVERIFY(!cleanCtrl.contains(QLatin1Char('\x07')));
        QVERIFY(!cleanCtrl.contains(QLatin1Char('\x1b')));
    }

    // KB-38: the TUI edit commands (cw/cc/i/e in TuiApp::handleNormalKey) pre-fill the
    // input line with DescriptionRole, which excludes the "(A)" priority and the
    // "duration:" token, and save it via AppController::updateTaskText ->
    // TxtTask::updateFromSimpleTxt, which resets priority and duration from the text.
    // Opening the editor and pressing Enter without any change therefore silently drops
    // the task's priority and estimate. The GUI pre-fills SimpleTextRole and keeps both.
    void testTuiStyleTitleEditKeepsPriorityAndDuration() {
        AppController ctrl(QString(), m_testSandbox.filePath(QStringLiteral("kb38_tui_edit.db")));
        const QString listId = ctrl.listManager()->addList(QStringLiteral("KB38"));
        ctrl.selectListById(listId);
        while (ctrl.todoProxyModel()->rowCount() > 0) QVERIFY(ctrl.removeTask(false, 0));
        ctrl.addNewTask(QStringLiteral("(A) Write report duration:30m"));
        QCOMPARE(ctrl.todoProxyModel()->rowCount(), 1);

        auto* proxy = ctrl.todoProxyModel();
        const QModelIndex idx = proxy->index(0, 0);
        QCOMPARE(proxy->data(idx, TaskStoreModel::PriorityRole).toInt(), 0);
        QCOMPARE(proxy->data(idx, TaskStoreModel::DurationRole).toUInt(), 1800u);

        // Exactly what TuiApp does for "cw" followed by Enter without edits:
        const QString prefilled = proxy->data(idx, TaskStoreModel::SimpleTextRole).toString();
        QVERIFY(ctrl.updateTaskText(false, 0, prefilled));

        const QModelIndex after = proxy->index(0, 0);
        QCOMPARE(proxy->data(after, TaskStoreModel::PriorityRole).toInt(), 0);
        QCOMPARE(proxy->data(after, TaskStoreModel::DurationRole).toUInt(), 1800u);
    }

    // Status "review" (waiting for review/testing): the TUI status picker sets it with 6 or r, and the
    // task stays in the open list.
    void testTuiStatusPickerSetsReviewAndKeepsTaskOpen() {
        AppController ctrl(QString(), m_testSandbox.filePath(QStringLiteral("review_tui.db")));
        const QString listId = ctrl.listManager()->addList(QStringLiteral("Review"));
        ctrl.selectListById(listId);
        while (ctrl.todoProxyModel()->rowCount() > 0) QVERIFY(ctrl.removeTask(false, 0));
        ctrl.addNewTask(QStringLiteral("review me"));
        QCOMPARE(ctrl.todoProxyModel()->rowCount(), 1);

        int fds[2];
        QCOMPARE(::pipe(fds), 0);
        const int savedStdin = ::dup(STDIN_FILENO);
        const int savedStdout = ::dup(STDOUT_FILENO);
        const int devNull = ::open("/dev/null", O_WRONLY);
        QVERIFY(savedStdin >= 0 && savedStdout >= 0 && devNull >= 0);
        ::dup2(fds[0], STDIN_FILENO);
        ::dup2(devNull, STDOUT_FILENO);
        {
            TuiApp tui(&ctrl);
            auto feed = [&](const QByteArray& bytes) {
                QCOMPARE(::write(fds[1], bytes.constData(), static_cast<size_t>(bytes.size())),
                         static_cast<ssize_t>(bytes.size()));
                QMetaObject::invokeMethod(&tui, "onStdinActivated", Qt::DirectConnection);
            };
            feed("s");
            feed("r");
        }
        std::fflush(stdout);
        ::dup2(savedStdin, STDIN_FILENO);
        ::dup2(savedStdout, STDOUT_FILENO);
        ::close(savedStdin);
        ::close(savedStdout);
        ::close(devNull);
        ::close(fds[0]);
        ::close(fds[1]);

        // Open, but out of the To-Do tab: it is listed under Waiting.
        QCOMPARE(ctrl.todoProxyModel()->rowCount(), 0);
        QCOMPARE(ctrl.waitingProxyModel()->rowCount(), 1);
        QCOMPARE(ctrl.waitingProxyModel()->data(ctrl.waitingProxyModel()->index(0, 0), TaskStoreModel::StatusRole).toString(),
                 QStringLiteral("review"));
        QCOMPARE(ctrl.doneProxyModel()->rowCount(), 0);
    }

    // The preview pane lists the selected task's related issues ("is blocked by ..."), before the description.
    void testTuiPreviewShowsRelatedTasks() {
        AppController ctrl(QString(), m_testSandbox.filePath(QStringLiteral("tui_links.db")));
        const QString listId = ctrl.listManager()->addList(QStringLiteral("Links"));
        TxtTask task = TxtTask::fromSimpleTxt(QStringLiteral("LNK-1 Main"), false, false);
        task.setRemoteKey(QStringLiteral("LNK-1"));
        QVERIFY(DatabaseManager::instance().insertTask(listId, task, 0) > 0);
        QVERIFY(DatabaseManager::instance().tasks().setRemoteIssueLinks(listId, QStringLiteral("LNK-1"), {
            QVariantMap{{"kind", "link"}, {"relation", "is blocked by"}, {"key", "OPS-7"}, {"summary", "Firewall"}, {"status", "To Do"}},
            QVariantMap{{"kind", "parent"}, {"relation", ""}, {"key", "LNK-100"}, {"summary", "Epic"}, {"status", ""}}}));
        ctrl.selectListById(listId);
        while (ctrl.todoProxyModel()->rowCount() > 1) QVERIFY(ctrl.removeTask(AppController::TodoView, 1));
        QCOMPARE(ctrl.todoProxyModel()->data(ctrl.todoProxyModel()->index(0, 0), TaskStoreModel::RemoteKeyRole).toString(),
                 QStringLiteral("LNK-1"));

        TuiTaskListView view(&ctrl);
        view.setShowPreview(true);
        QString screen = view.renderTaskList(40, 120);
        static const QRegularExpression ansiRe(QStringLiteral("\x1b\\[[0-9;?]*[ -/]*[@-~]"));
        screen.remove(ansiRe);
        QVERIFY2(screen.contains(QCoreApplication::translate("TuiApp", "  ── Related (%1) ──").arg(2)), qPrintable(screen));
        QVERIFY2(screen.contains(QStringLiteral("is blocked by OPS-7 Firewall [To Do]")), qPrintable(screen));
        QVERIFY2(screen.contains(QCoreApplication::translate("TuiApp", "Parent") + QStringLiteral(" LNK-100 Epic")), qPrintable(screen));

        // The tracker issue type is shown next to the status.
        QVERIFY(DatabaseManager::instance().tasks().setRemoteIssueType(listId, QStringLiteral("LNK-1"), QStringLiteral("Bug")));
        ctrl.selectListById(listId);
        screen = view.renderTaskList(40, 120);
        screen.remove(ansiRe);
        QVERIFY2(screen.contains(QStringLiteral("‹Bug›")), qPrintable(screen));
    }

    // ":pending" lists what waits for the tracker in the Markdown viewer, ":pending drop <n>" drops entry n,
    // and the tab row shows the count.
    void testTuiPendingCommandListsAndDropsChanges() {
        AppController ctrl(QString(), m_testSandbox.filePath(QStringLiteral("tui_pending.db")));
        QVariantMap cfg = ctrl.listManager()->getListConfig(QString());
        cfg[QStringLiteral("name")] = QStringLiteral("Work");
        cfg[QStringLiteral("provider")] = QStringLiteral("Jira");
        cfg[QStringLiteral("serverUrl")] = QStringLiteral("https://jira.example.invalid");
        cfg[QStringLiteral("apiToken")] = QStringLiteral("token");
        const QString listId = ctrl.listManager()->saveListConfig(cfg);
        QVERIFY(!listId.isEmpty());
        const TodoListEntry entry = ctrl.listManager()->entry(ctrl.listManager()->indexOfId(listId));
        ctrl.issueTracker()->queueComment(entry, QStringLiteral("PEND-1"), QStringLiteral("First note"));
        ctrl.issueTracker()->queueComment(entry, QStringLiteral("PEND-2"), QStringLiteral("Second note"));
        QCOMPARE(ctrl.pendingRemoteCount(), 2);
        ctrl.selectListById(ctrl.listManager()->addList(QStringLiteral("Local")));  // shown list: no sync starts

        const int master = ::posix_openpt(O_RDWR | O_NOCTTY);
        QVERIFY(master >= 0);
        QCOMPARE(::grantpt(master), 0);
        QCOMPARE(::unlockpt(master), 0);
        const int slave = ::open(::ptsname(master), O_RDWR | O_NOCTTY);
        QVERIFY(slave >= 0);
        struct winsize ws {};
        ws.ws_row = 30;
        ws.ws_col = 120;
        ::ioctl(slave, TIOCSWINSZ, &ws);
        ::fcntl(master, F_SETFL, ::fcntl(master, F_GETFL) | O_NONBLOCK);
        QByteArray captured;
        auto drain = [&]() {
            char buf[8192];
            for (;;) {
                const ssize_t n = ::read(master, buf, sizeof(buf));
                if (n <= 0) break;
                captured.append(buf, static_cast<int>(n));
            }
        };
        static const QRegularExpression ansiRe(QStringLiteral("\x1b\\[[0-9;?]*[ -/]*[@-~]"));
        auto lastFrame = [&]() {
            QString screen = QString::fromUtf8(captured);
            const int frame = screen.lastIndexOf(QStringLiteral("\x1b[H"));
            if (frame >= 0) screen = screen.mid(frame);
            return screen.remove(ansiRe);
        };
        const int savedStdin = ::dup(STDIN_FILENO);
        const int savedStdout = ::dup(STDOUT_FILENO);
        std::fflush(stdout);
        ::dup2(slave, STDIN_FILENO);
        ::dup2(slave, STDOUT_FILENO);
        bool started = false;
        QString normalScreen, pendingScreen;
        {
            TuiApp tui(&ctrl);
            started = tui.start();
            drain();
            auto feed = [&](const QByteArray& bytes) {
                (void)::write(master, bytes.constData(), static_cast<size_t>(bytes.size()));
                QTest::qWait(20);
                int pending = 0;
                ::ioctl(STDIN_FILENO, FIONREAD, &pending);
                if (pending > 0) QMetaObject::invokeMethod(&tui, "onStdinActivated", Qt::DirectConnection);
                drain();
            };
            auto frame = [&]() {
                captured.clear();
                QMetaObject::invokeMethod(&tui, "render", Qt::DirectConnection);
                drain();
                return lastFrame();
            };
            if (started) {
                normalScreen = frame();
                feed(":pending\r");
                pendingScreen = frame();
                feed("q");
                feed(":pending drop 1\r");
            }
        }
        drain();
        ::dup2(savedStdin, STDIN_FILENO);
        ::dup2(savedStdout, STDOUT_FILENO);
        ::close(savedStdin);
        ::close(savedStdout);
        ::close(slave);
        ::close(master);
        QVERIFY(started);

        QVERIFY2(normalScreen.contains(QStringLiteral("⇡2")), qPrintable(normalScreen));
        QVERIFY2(pendingScreen.contains(QCoreApplication::translate("TuiApp", "Waiting for the tracker")), qPrintable(pendingScreen));
        QVERIFY2(pendingScreen.contains(QStringLiteral("PEND-1")) && pendingScreen.contains(QStringLiteral("PEND-2")), qPrintable(pendingScreen));
        QCOMPARE(ctrl.pendingRemoteCount(), 1);
        QCOMPARE(ctrl.pendingRemoteChanges().first().toMap().value("key").toString(), QStringLiteral("PEND-2"));
    }

    // :sort <field> [desc] orders the views through the shared setting, J / K then explain that a sorted list
    // has no manual order instead of moving, :sort off brings the manual order (and J) back, and a bad field
    // shows the usage.
    void testTuiSortCommandOrdersViewsAndBlocksManualMoves() {
        AppController ctrl(QString(), m_testSandbox.filePath(QStringLiteral("sort_tui.db")));
        ctrl.settings()->setTaskSortKey(QString());
        const QString listId = ctrl.listManager()->addList(QStringLiteral("Sorted"));
        ctrl.selectListById(listId);
        while (ctrl.todoProxyModel()->rowCount() > 0) QVERIFY(ctrl.removeTask(false, 0));
        ctrl.addNewTask(QStringLiteral("(C) first"));
        ctrl.addNewTask(QStringLiteral("(A) second"));
        ctrl.addNewTask(QStringLiteral("(B) third"));
        auto* proxy = ctrl.todoProxyModel();
        const auto order = [&]() {
            QStringList out;
            for (int r = 0; r < proxy->rowCount(); ++r) {
                out << proxy->data(proxy->index(r, 0), TaskStoreModel::DescriptionRole).toString().section(QLatin1Char(' '), -1);
            }
            return out;
        };
        const QStringList manual = order();
        QCOMPARE(manual.size(), 3);

        QStringList sortedOrder;
        QStringList afterJ;
        QString keyAfterSort;
        bool descAfterSort = false;
        QString keyAfterBad;
        QStringList afterOff;
        QString screen;
        QString usageScreen;
        {
            PtyTerminal term;
            QVERIFY(term.open(30, 120));
            TuiApp tui(&ctrl);
            QVERIFY(tui.start());
            QTest::qWait(100);
            term.takeOutput();
            term.type(":sort priority desc\r");
            QTest::qWait(200);
            keyAfterSort = ctrl.settings()->taskSortKey();
            descAfterSort = ctrl.settings()->taskSortDescending();
            sortedOrder = order();
            term.takeOutput();
            term.type("J");
            QTest::qWait(200);
            afterJ = order();
            screen = QString::fromUtf8(term.takeOutput());
            term.type(":sort bogus\r");
            QTest::qWait(200);
            keyAfterBad = ctrl.settings()->taskSortKey();
            usageScreen = QString::fromUtf8(term.takeOutput());
            term.type(":sort off\r");
            QTest::qWait(200);
            afterOff = order();
            term.type("J");
            QTest::qWait(200);
        }
        const QRegularExpression ansi(QStringLiteral("\x1b\\[[0-9;?]*[A-Za-z]"));
        screen.remove(ansi);
        usageScreen.remove(ansi);

        QCOMPARE(keyAfterSort, QStringLiteral("priority"));
        QVERIFY(descAfterSort);
        QCOMPARE(sortedOrder, (QStringList{QStringLiteral("first"), QStringLiteral("third"), QStringLiteral("second")}));
        QCOMPARE(afterJ, sortedOrder);
        const QString notice = QCoreApplication::translate("TuiTaskListView",
            "The list is sorted; :sort off restores the manual order to move tasks.");
        QVERIFY2(screen.contains(notice.left(30)), qPrintable(screen));
        QCOMPARE(keyAfterBad, QStringLiteral("priority"));
        const QString usage = QCoreApplication::translate("TuiCommandHandler",
            "Usage: :sort tracker|key|status|priority|due|title|type [desc], or :sort off");
        QVERIFY2(usageScreen.contains(usage.left(30)), qPrintable(usageScreen));
        QCOMPARE(afterOff, manual);
        QCOMPARE(ctrl.settings()->taskSortKey(), QString());
        QCOMPARE(order(), (QStringList{manual.at(1), manual.at(0), manual.at(2)}));  // J moved the first task down
    }

    // Waiting (review, waiting for a reply) and On Hold (blocked, paused) are tabs 4 and 5. The status picker
    // sets "waiting" with 7/w and "blocked" with 8/b; actions in those tabs reach the task shown there; the
    // tab row falls back to short names on an 80-column terminal instead of cutting off the last tabs.
    void testTuiWaitingAndOnHoldTabs() {
        AppController ctrl(QString(), m_testSandbox.filePath(QStringLiteral("tui_views.db")));
        const QString listId = ctrl.listManager()->addList(QStringLiteral("Views"));
        ctrl.selectListById(listId);
        while (ctrl.todoProxyModel()->rowCount() > 0) QVERIFY(ctrl.removeTask(AppController::TodoView, 0));
        ctrl.addNewTask(QStringLiteral("blocked one"));
        ctrl.addNewTask(QStringLiteral("waiting one"));
        QCOMPARE(ctrl.todoProxyModel()->rowCount(), 2);

        int fds[2];
        QCOMPARE(::pipe(fds), 0);
        const int savedStdin = ::dup(STDIN_FILENO);
        const int savedStdout = ::dup(STDOUT_FILENO);
        const int devNull = ::open("/dev/null", O_WRONLY);
        QVERIFY(savedStdin >= 0 && savedStdout >= 0 && devNull >= 0);
        ::dup2(fds[0], STDIN_FILENO);
        ::dup2(devNull, STDOUT_FILENO);
        QString firstTodo;
        {
            TuiApp tui(&ctrl);
            auto feed = [&](const QByteArray& bytes) {
                QCOMPARE(::write(fds[1], bytes.constData(), static_cast<size_t>(bytes.size())),
                         static_cast<ssize_t>(bytes.size()));
                QMetaObject::invokeMethod(&tui, "onStdinActivated", Qt::DirectConnection);
            };
            firstTodo = ctrl.todoProxyModel()->data(ctrl.todoProxyModel()->index(0, 0), TaskStoreModel::DescriptionRole).toString();
            feed("s");
            feed(firstTodo == QStringLiteral("waiting one") ? "w" : "b");
            feed("s");
            feed(firstTodo == QStringLiteral("waiting one") ? "8" : "7");
        }
        std::fflush(stdout);
        ::dup2(savedStdin, STDIN_FILENO);
        ::dup2(savedStdout, STDOUT_FILENO);
        ::close(savedStdin);
        ::close(savedStdout);
        ::close(devNull);
        ::close(fds[0]);
        ::close(fds[1]);

        QCOMPARE(ctrl.todoProxyModel()->rowCount(), 0);
        QCOMPARE(ctrl.waitingProxyModel()->rowCount(), 1);
        QCOMPARE(ctrl.waitingProxyModel()->data(ctrl.waitingProxyModel()->index(0, 0), TaskStoreModel::DescriptionRole).toString(),
                 QStringLiteral("waiting one"));
        QCOMPARE(ctrl.waitingProxyModel()->data(ctrl.waitingProxyModel()->index(0, 0), TaskStoreModel::StatusRole).toString(),
                 QStringLiteral("waiting"));
        QCOMPARE(ctrl.onHoldProxyModel()->rowCount(), 1);
        QCOMPARE(ctrl.onHoldProxyModel()->data(ctrl.onHoldProxyModel()->index(0, 0), TaskStoreModel::StatusRole).toString(),
                 QStringLiteral("blocked"));

        TuiTaskListView view(&ctrl);
        QString status;
        QString initial;
        view.handleKey("5", status, initial);  // On Hold
        QCOMPARE(view.currentProxy(), ctrl.onHoldProxyModel());
        view.handleKey("x", status, initial);  // done
        QCOMPARE(ctrl.onHoldProxyModel()->rowCount(), 0);
        QCOMPARE(ctrl.doneProxyModel()->rowCount(), 1);
        QCOMPARE(ctrl.doneProxyModel()->data(ctrl.doneProxyModel()->index(0, 0), TaskStoreModel::DescriptionRole).toString(),
                 QStringLiteral("blocked one"));
        view.handleKey("4", status, initial);  // Waiting
        QCOMPARE(view.currentProxy(), ctrl.waitingProxyModel());
        QCOMPARE(view.currentProxy()->rowCount(), 1);
        // Enter makes the selected task of this tab the active (timed) one.
        ctrl.addNewTask(QStringLiteral("fresh todo"));
        view.handleKey("\r", status, initial);
        QCOMPARE(ctrl.timer()->activeTaskDescription(), QStringLiteral("waiting one"));

        static const QRegularExpression ansiRe(QStringLiteral("\x1b\\[[0-9;?]*[ -/]*[@-~]"));
        const auto tr = [](const char* s) { return QCoreApplication::translate("TuiApp", s); };
        QString narrow = view.renderTabRow(80);
        narrow.remove(ansiRe);
        QVERIFY2(narrow.contains(tr(" 7:Canc ")) && !narrow.contains(QChar(0x2026)), qPrintable(narrow));
        QString wide = view.renderTabRow(140);
        wide.remove(ansiRe);
        QVERIFY2(wide.contains(tr(" 4:Waiting ")) && wide.contains(tr(" 5:On Hold ")) && wide.contains(tr(" 7:Canceled ")),
                 qPrintable(wide));
    }

    // KB-39: TuiApp::onStdinActivated reads stdin in 128-byte chunks and decodes each
    // chunk on its own, then feeds the text to the key handlers one QChar at a time:
    //  - a multi-byte UTF-8 character split across two reads (pasting a longer Cyrillic
    //    title) turns into U+FFFD replacement characters;
    //  - characters outside the BMP (emoji such as U+1F4DD) are split into lone UTF-16
    //    surrogates, which QString::toUtf8() turns into '?'.
    // The test drives the real TuiApp through a pipe on stdin: "a" (insert mode),
    // the title, Enter.
    void testTuiInputKeepsMultibyteAndNonBmpCharacters() {
        AppController ctrl(QString(), m_testSandbox.filePath(QStringLiteral("kb39_tui_input.db")));
        const QString listId = ctrl.listManager()->addList(QStringLiteral("KB39"));
        ctrl.selectListById(listId);
        while (ctrl.todoProxyModel()->rowCount() > 0) QVERIFY(ctrl.removeTask(false, 0));

        int fds[2];
        QCOMPARE(::pipe(fds), 0);
        const int savedStdin = ::dup(STDIN_FILENO);
        const int savedStdout = ::dup(STDOUT_FILENO);
        const int devNull = ::open("/dev/null", O_WRONLY);
        QVERIFY(savedStdin >= 0 && savedStdout >= 0 && devNull >= 0);
        ::dup2(fds[0], STDIN_FILENO);
        ::dup2(devNull, STDOUT_FILENO);   // TuiApp::render() writes ANSI frames to stdout

        // 127 ASCII bytes push the 2-byte Cyrillic "Ж" across the 128-byte read boundary.
        const QString title = QString(127, QLatin1Char('x')) + QStringLiteral("Ж звіт ")
                              + QString::fromUcs4(U"\U0001F4DD");
        QStringList added;
        {
            TuiApp tui(&ctrl);
            auto feed = [&](const QByteArray& bytes) {
                QCOMPARE(::write(fds[1], bytes.constData(), static_cast<size_t>(bytes.size())),
                         static_cast<ssize_t>(bytes.size()));
                // Drain everything currently in the pipe, one read per activation.
                for (int i = 0; i < 8; ++i) {
                    int pending = 0;
                    ::ioctl(STDIN_FILENO, FIONREAD, &pending);
                    if (pending <= 0) break;
                    QMetaObject::invokeMethod(&tui, "onStdinActivated", Qt::DirectConnection);
                }
            };
            feed("a");
            feed(title.toUtf8());
            feed("\r");
            for (int r = 0; r < ctrl.todoProxyModel()->rowCount(); ++r) {
                added << ctrl.todoProxyModel()->data(ctrl.todoProxyModel()->index(r, 0),
                                                     TaskStoreModel::DescriptionRole).toString();
            }
        }
        std::fflush(stdout);
        ::dup2(savedStdin, STDIN_FILENO);
        ::dup2(savedStdout, STDOUT_FILENO);
        ::close(savedStdin);
        ::close(savedStdout);
        ::close(devNull);
        ::close(fds[0]);
        ::close(fds[1]);

        QCOMPARE(added.size(), 1);
        QCOMPARE(added.first(), title);
    }

    // KB-40: TuiApp::onStdinActivated treats a read that starts with ESC as one single key
    // sequence and otherwise decodes it character by character, so an escape sequence that
    // shares a read with ordinary characters (fast typing, key repeat, SSH/tmux coalescing)
    // is mangled:
    //  - "\033[DX" (Left, then 'X') is passed as one unknown sequence: the cursor does not
    //    move and 'X' is lost;
    //  - "Y\033[D" sends 'Y', then a lone "\033" (cancels the input line), then '[' and 'D'.
    void testTuiSplitsEscapeSequencesFromTypedText() {
        AppController ctrl(QString(), m_testSandbox.filePath(QStringLiteral("kb40_tui_esc.db")));
        const QString listId = ctrl.listManager()->addList(QStringLiteral("KB40"));
        ctrl.selectListById(listId);
        while (ctrl.todoProxyModel()->rowCount() > 0) QVERIFY(ctrl.removeTask(false, 0));

        int fds[2];
        QCOMPARE(::pipe(fds), 0);
        const int savedStdin = ::dup(STDIN_FILENO);
        const int savedStdout = ::dup(STDOUT_FILENO);
        const int devNull = ::open("/dev/null", O_WRONLY);
        QVERIFY(savedStdin >= 0 && savedStdout >= 0 && devNull >= 0);
        ::dup2(fds[0], STDIN_FILENO);
        ::dup2(devNull, STDOUT_FILENO);

        // With the bug, the stray keys reach normal mode and 'C' opens the comment editor
        // ($VISUAL/$EDITOR) on our stdin; make that editor a no-op so the test cannot hang.
        const QByteArray oldVisual = qgetenv("VISUAL");
        const QByteArray oldEditor = qgetenv("EDITOR");
        qputenv("VISUAL", "true");
        qputenv("EDITOR", "true");

        QStringList added;
        {
            TuiApp tui(&ctrl);
            auto feed = [&](const QByteArray& bytes) {
                QCOMPARE(::write(fds[1], bytes.constData(), static_cast<size_t>(bytes.size())),
                         static_cast<ssize_t>(bytes.size()));
                for (int i = 0; i < 8; ++i) {
                    int pending = 0;
                    ::ioctl(STDIN_FILENO, FIONREAD, &pending);
                    if (pending <= 0) break;
                    QMetaObject::invokeMethod(&tui, "onStdinActivated", Qt::DirectConnection);
                }
            };
            feed("a");             // insert mode
            feed("ab");
            feed("\033[DX");       // Left + 'X' in one read  -> expected "aXb"
            feed("Y\033[C");       // 'Y' + Right in one read -> expected "aXYb"
            feed("\r");
            for (int r = 0; r < ctrl.todoProxyModel()->rowCount(); ++r) {
                added << ctrl.todoProxyModel()->data(ctrl.todoProxyModel()->index(r, 0),
                                                     TaskStoreModel::DescriptionRole).toString();
            }
        }
        if (oldVisual.isNull()) qunsetenv("VISUAL"); else qputenv("VISUAL", oldVisual);
        if (oldEditor.isNull()) qunsetenv("EDITOR"); else qputenv("EDITOR", oldEditor);
        std::fflush(stdout);
        ::dup2(savedStdin, STDIN_FILENO);
        ::dup2(savedStdout, STDOUT_FILENO);
        ::close(savedStdin);
        ::close(savedStdout);
        ::close(devNull);
        ::close(fds[0]);
        ::close(fds[1]);

        QCOMPARE(added, QStringList{QStringLiteral("aXYb")});
    }

    // the "Enter value:" line (and keeps it on screen while the user edits). Anyone looking at
    // the terminal, a screen share, or a tmux/asciinema recording gets the whole secret.
    // The test drives the real TuiApp and captures its terminal output.
    void testTuiListEditDoesNotPrintApiToken() {
        AppController ctrl(QString(), m_testSandbox.filePath(QStringLiteral("kb68_tui.db")));
        const QString secret = QStringLiteral("KB68secretTOKEN0123456789");
        QVariantMap cfg{
            {QStringLiteral("name"), QStringLiteral("KB68 Jira")},
            {QStringLiteral("provider"), QStringLiteral("Jira")},
            {QStringLiteral("serverUrl"), QStringLiteral("http://127.0.0.1:9")},
            {QStringLiteral("serverUser"), QStringLiteral("user@example.com")},
            {QStringLiteral("apiToken"), secret}
        };
        const QString listId = ctrl.listManager()->saveListConfig(cfg, QStringLiteral("keep"));
        QVERIFY(!listId.isEmpty());
        ctrl.selectListById(listId);

        // TuiApp only renders on a real terminal, so run it on a pseudo-terminal and read the
        // frames from the master side.
        const int master = ::posix_openpt(O_RDWR | O_NOCTTY);
        QVERIFY(master >= 0);
        QCOMPARE(::grantpt(master), 0);
        QCOMPARE(::unlockpt(master), 0);
        const char* slaveName = ::ptsname(master);
        QVERIFY(slaveName != nullptr);
        const int slave = ::open(slaveName, O_RDWR | O_NOCTTY);
        QVERIFY(slave >= 0);
        struct winsize ws {};
        ws.ws_row = 30;
        ws.ws_col = 120;
        ::ioctl(slave, TIOCSWINSZ, &ws);
        ::fcntl(master, F_SETFL, ::fcntl(master, F_GETFL) | O_NONBLOCK);

        QByteArray captured;
        auto drain = [&]() {
            char buf[8192];
            for (;;) {
                const ssize_t n = ::read(master, buf, sizeof(buf));
                if (n <= 0) break;
                captured.append(buf, static_cast<int>(n));
            }
        };
        const int savedStdin = ::dup(STDIN_FILENO);
        const int savedStdout = ::dup(STDOUT_FILENO);
        QVERIFY(savedStdin >= 0 && savedStdout >= 0);
        std::fflush(stdout);
        ::dup2(slave, STDIN_FILENO);
        ::dup2(slave, STDOUT_FILENO);
        {
            TuiApp tui(&ctrl);
            const bool started = tui.start();
            drain();
            auto feed = [&](const QByteArray& bytes) {
                (void)::write(master, bytes.constData(), static_cast<size_t>(bytes.size()));
                QTest::qWait(20);
                for (int i = 0; i < 8; ++i) {
                    int pending = 0;
                    ::ioctl(STDIN_FILENO, FIONREAD, &pending);
                    if (pending <= 0) break;
                    QMetaObject::invokeMethod(&tui, "onStdinActivated", Qt::DirectConnection);
                    drain();
                }
                drain();
            };
            if (started) {
                feed("L");                       // list picker (current list selected)
                feed("e");                       // edit list
                for (int i = 0; i < 4; ++i) feed("j");   // row 4: API token
                feed("\r");                      // start editing the token
                feed("\033");                    // cancel the edit
                QTest::qWait(80);                // let the ESC timer fire
                drain();
            }
        }
        drain();
        ::dup2(savedStdin, STDIN_FILENO);
        ::dup2(savedStdout, STDOUT_FILENO);
        ::close(savedStdin);
        ::close(savedStdout);
        ::close(slave);
        ::close(master);

        const QString screen = QString::fromUtf8(captured);
        QVERIFY2(screen.contains(QStringLiteral("KB68")), "TUI produced no list-edit output");
        QVERIFY(!screen.contains(secret));
        QTRY_VERIFY_WITH_TIMEOUT(!ctrl.issueTracker()->isSyncing(), 5000);
    }

    // KB-70: TuiApp::renderMarkdownToAnsi truncates code-block lines and word-wraps paragraphs,
    // but emits headings (`#`, `##`, ...) and table rows (`| ... |`) at full length, and the
    // MarkdownView branch of render() writes every line as is. A heading or table row wider than
    // the terminal is wrapped by the terminal onto extra rows, so the frame grows past the
    // screen height: the view scrolls, the header bar disappears and the status line is drawn
    // over the content. The test runs the real TuiApp on a 30x120 pseudo-terminal and opens a
    // task description with a 250-character heading.
    void testTuiMarkdownViewKeepsLongHeadingsInsideTerminalWidth() {
        AppController ctrl(QString(), m_testSandbox.filePath(QStringLiteral("kb70_tui.db")));
        const QString listId = ctrl.listManager()->addList(QStringLiteral("KB70"));
        ctrl.selectListById(listId);
        while (ctrl.todoProxyModel()->rowCount() > 0) QVERIFY(ctrl.removeTask(false, 0));
        ctrl.addNewTask(QStringLiteral("KB70 task"));
        QCOMPARE(ctrl.todoProxyModel()->rowCount(), 1);
        const QString longRun = QStringLiteral("KB70") + QString(246, QLatin1Char('h'));
        QVERIFY(ctrl.updateTaskDetails(false, 0, QStringLiteral("# ") + longRun + QStringLiteral("\n\nbody text")));

        const int master = ::posix_openpt(O_RDWR | O_NOCTTY);
        QVERIFY(master >= 0);
        QCOMPARE(::grantpt(master), 0);
        QCOMPARE(::unlockpt(master), 0);
        const int slave = ::open(::ptsname(master), O_RDWR | O_NOCTTY);
        QVERIFY(slave >= 0);
        struct winsize ws {};
        ws.ws_row = 30;
        ws.ws_col = 120;
        ::ioctl(slave, TIOCSWINSZ, &ws);
        ::fcntl(master, F_SETFL, ::fcntl(master, F_GETFL) | O_NONBLOCK);
        QByteArray captured;
        auto drain = [&]() {
            char buf[8192];
            for (;;) {
                const ssize_t n = ::read(master, buf, sizeof(buf));
                if (n <= 0) break;
                captured.append(buf, static_cast<int>(n));
            }
        };
        const int savedStdin = ::dup(STDIN_FILENO);
        const int savedStdout = ::dup(STDOUT_FILENO);
        std::fflush(stdout);
        ::dup2(slave, STDIN_FILENO);
        ::dup2(slave, STDOUT_FILENO);
        bool started = false;
        {
            TuiApp tui(&ctrl);
            started = tui.start();
            drain();
            if (started) {
                (void)::write(master, "v", 1);
                QTest::qWait(20);
                int pending = 0;
                ::ioctl(STDIN_FILENO, FIONREAD, &pending);
                if (pending > 0) QMetaObject::invokeMethod(&tui, "onStdinActivated", Qt::DirectConnection);
                drain();
                captured.clear();                       // keep only the markdown frame
                QMetaObject::invokeMethod(&tui, "render", Qt::DirectConnection);
                drain();
                (void)::write(master, "q", 1);
                QTest::qWait(20);
                ::ioctl(STDIN_FILENO, FIONREAD, &pending);
                if (pending > 0) QMetaObject::invokeMethod(&tui, "onStdinActivated", Qt::DirectConnection);
                drain();
            }
        }
        drain();
        ::dup2(savedStdin, STDIN_FILENO);
        ::dup2(savedStdout, STDOUT_FILENO);
        ::close(savedStdin);
        ::close(savedStdout);
        ::close(slave);
        ::close(master);
        QVERIFY(started);

        // Keep the last full frame (render() starts each frame with clear+home), strip ANSI
        // sequences, and check that the 250-character heading was not printed in one piece.
        QString screen = QString::fromUtf8(captured);
        const int lastFrame = screen.lastIndexOf(QStringLiteral("\x1b[H"));
        if (lastFrame >= 0) screen = screen.mid(lastFrame);
        static const QRegularExpression ansiRe(QStringLiteral("\x1b\\[[0-9;?]*[ -/]*[@-~]"));
        screen.remove(ansiRe);
        QVERIFY2(screen.contains(QStringLiteral("KB70")), "markdown view was not rendered");
        QVERIFY2(!screen.contains(longRun), "the 250-column heading was written in one line on a 120-column terminal");
    }

    // and the tab row appends the search query (" 🔍 /<query>") in full. Neither is truncated
    // to the terminal width (headerGap is clamped to 1 but the badge itself is not cut), so a
    // long list name or search query makes the terminal wrap that row and the whole frame
    // shifts down, just like KB-70. The test runs the real TuiApp on a 30x120 pseudo-terminal
    // with a 150-character list name.
    void testTuiHeaderKeepsLongListNameInsideTerminalWidth() {
        AppController ctrl(QString(), m_testSandbox.filePath(QStringLiteral("kb73_tui.db")));
        const QString longName = QStringLiteral("KB73") + QString(146, QLatin1Char('n'));
        const QString listId = ctrl.listManager()->addList(longName);
        ctrl.selectListById(listId);
        QCOMPARE(ctrl.currentFilterTitle(), longName);

        const int master = ::posix_openpt(O_RDWR | O_NOCTTY);
        QVERIFY(master >= 0);
        QCOMPARE(::grantpt(master), 0);
        QCOMPARE(::unlockpt(master), 0);
        const int slave = ::open(::ptsname(master), O_RDWR | O_NOCTTY);
        QVERIFY(slave >= 0);
        struct winsize ws {};
        ws.ws_row = 30;
        ws.ws_col = 120;
        ::ioctl(slave, TIOCSWINSZ, &ws);
        ::fcntl(master, F_SETFL, ::fcntl(master, F_GETFL) | O_NONBLOCK);
        QByteArray captured;
        auto drain = [&]() {
            char buf[8192];
            for (;;) {
                const ssize_t n = ::read(master, buf, sizeof(buf));
                if (n <= 0) break;
                captured.append(buf, static_cast<int>(n));
            }
        };
        const int savedStdin = ::dup(STDIN_FILENO);
        const int savedStdout = ::dup(STDOUT_FILENO);
        std::fflush(stdout);
        ::dup2(slave, STDIN_FILENO);
        ::dup2(slave, STDOUT_FILENO);
        bool started = false;
        {
            TuiApp tui(&ctrl);
            started = tui.start();
            drain();
            if (started) {
                captured.clear();
                QMetaObject::invokeMethod(&tui, "render", Qt::DirectConnection);
                drain();
            }
        }
        drain();
        ::dup2(savedStdin, STDIN_FILENO);
        ::dup2(savedStdout, STDOUT_FILENO);
        ::close(savedStdin);
        ::close(savedStdout);
        ::close(slave);
        ::close(master);
        QVERIFY(started);

        QString screen = QString::fromUtf8(captured);
        const int lastFrame = screen.lastIndexOf(QStringLiteral("\x1b[H"));
        if (lastFrame >= 0) screen = screen.mid(lastFrame);
        static const QRegularExpression ansiRe(QStringLiteral("\x1b\\[[0-9;?]*[ -/]*[@-~]"));
        screen.remove(ansiRe);
        QVERIFY2(screen.contains(QStringLiteral("KB73")), "TUI frame was not rendered");
        QVERIFY2(!screen.contains(longName), "the 150-column list name was written in one line on a 120-column terminal");
    }

    // KB-76: the KB-70/KB-73 fix (3fc5b46) passes already-coloured strings through
    // TuiApp::truncateVisible: the status tab row, every Markdown-view line and table rows.
    // truncateVisible measures with codepointDisplayWidth, which gives ESC width 0 but counts
    // every other byte of an SGR sequence ("[38;5;244m" = 10 columns) as visible text. A line is
    // therefore cut long before the terminal edge, gets a stray "…", and the cut can land inside
    // an escape sequence, leaving a broken SGR and no reset. On a normal 100-column terminal the
    // tab row (~78 visible columns, ~90 bytes of SGR codes) loses its last tabs. The test runs the
    // real TuiApp on a 30x100 pseudo-terminal and looks at the tab row.
    void testTuiTabRowIsNotTruncatedByAnsiCodes() {
        AppController ctrl(QString(), m_testSandbox.filePath(QStringLiteral("kb76_tui.db")));
        const QString listId = ctrl.listManager()->addList(QStringLiteral("KB76"));
        ctrl.selectListById(listId);

        const int master = ::posix_openpt(O_RDWR | O_NOCTTY);
        QVERIFY(master >= 0);
        QCOMPARE(::grantpt(master), 0);
        QCOMPARE(::unlockpt(master), 0);
        const int slave = ::open(::ptsname(master), O_RDWR | O_NOCTTY);
        QVERIFY(slave >= 0);
        struct winsize ws {};
        ws.ws_row = 30;
        ws.ws_col = 100;
        ::ioctl(slave, TIOCSWINSZ, &ws);
        ::fcntl(master, F_SETFL, ::fcntl(master, F_GETFL) | O_NONBLOCK);
        QByteArray captured;
        auto drain = [&]() {
            char buf[8192];
            for (;;) {
                const ssize_t n = ::read(master, buf, sizeof(buf));
                if (n <= 0) break;
                captured.append(buf, static_cast<int>(n));
            }
        };
        const int savedStdin = ::dup(STDIN_FILENO);
        const int savedStdout = ::dup(STDOUT_FILENO);
        std::fflush(stdout);
        ::dup2(slave, STDIN_FILENO);
        ::dup2(slave, STDOUT_FILENO);
        bool started = false;
        {
            TuiApp tui(&ctrl);
            started = tui.start();
            drain();
            if (started) {
                captured.clear();
                QMetaObject::invokeMethod(&tui, "render", Qt::DirectConnection);
                drain();
            }
        }
        drain();
        ::dup2(savedStdin, STDIN_FILENO);
        ::dup2(savedStdout, STDOUT_FILENO);
        ::close(savedStdin);
        ::close(savedStdout);
        ::close(slave);
        ::close(master);
        QVERIFY(started);

        QString screen = QString::fromUtf8(captured);
        const int lastFrame = screen.lastIndexOf(QStringLiteral("\x1b[H"));
        if (lastFrame >= 0) screen = screen.mid(lastFrame);
        const QStringList rows = screen.split(QStringLiteral("\r\n"));
        QVERIFY(rows.size() > 3);
        static const QRegularExpression ansiRe(QStringLiteral("\x1b\\[[0-9;?]*[ -/]*[@-~]"));
        QString tabRow = rows.at(2);
        tabRow.remove(ansiRe);
        QVERIFY2(tabRow.contains(tr(" 1:Active ")), qPrintable(tabRow));
        QVERIFY2(tabRow.contains(tr(" 7:Canceled ")) && !tabRow.contains(QChar(0x2026)), qPrintable(tabRow));
    }

    // KB-85: TUI duration input multiplies parsed minutes in int before qBound.
    // A large valid integer can wrap negative and select the one-minute minimum
    // instead of the documented 24-hour maximum.
    void testTuiLargeDurationInputClampsWithoutOverflow() {
        AppController controller(QString(), m_testSandbox.filePath(QStringLiteral("kb85_tui.db")));

        int fds[2];
        QCOMPARE(::pipe(fds), 0);
        const int savedStdin = ::dup(STDIN_FILENO);
        const int savedStdout = ::dup(STDOUT_FILENO);
        const int devNull = ::open("/dev/null", O_WRONLY);
        QVERIFY(savedStdin >= 0 && savedStdout >= 0 && devNull >= 0);
        ::dup2(fds[0], STDIN_FILENO);
        ::dup2(devNull, STDOUT_FILENO);

        {
            TuiApp tui(&controller);
            auto feed = [&](const QByteArray& bytes) {
                QCOMPARE(::write(fds[1], bytes.constData(), static_cast<size_t>(bytes.size())),
                         static_cast<ssize_t>(bytes.size()));
                for (int i = 0; i < 8; ++i) {
                    int pending = 0;
                    ::ioctl(STDIN_FILENO, FIONREAD, &pending);
                    if (pending <= 0) break;
                    QMetaObject::invokeMethod(&tui, "onStdinActivated", Qt::DirectConnection);
                }
            };
            feed("O");       // settings, row 0: task duration
            feed("\r");      // edit the value
            feed("\x15");    // clear the pre-filled minutes
            feed("50000000");
            feed("\r");
        }

        std::fflush(stdout);
        ::dup2(savedStdin, STDIN_FILENO);
        ::dup2(savedStdout, STDOUT_FILENO);
        ::close(savedStdin);
        ::close(savedStdout);
        ::close(devNull);
        ::close(fds[0]);
        ::close(fds[1]);

        QCOMPARE(controller.settings()->taskDuration(), 86400);
    }

    // KB-78: the TUI quit commands ("q", ":q", ":wq", ":x") call QCoreApplication::quit()
    // without stopping a running work session. The GUI stops the timer before quitting (Ctrl+Q,
    // tray "Close"), but AppController has no destructor/aboutToQuit handler that does it, so in
    // the TUI the session in progress is never passed to onTimerStopped: no activity record, no
    // CSV log line, no worklog, and the seconds since the last per-minute flush are lost.
    // The test drives the real TuiApp through a pipe on stdin and types ":q" while timing.
    void testTuiQuitLogsRunningSession() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb78_tui.db"));
        QFile::remove(dbPath);
        AppController ctrl(QString(), dbPath);
        const QString listId = ctrl.listManager()->addList(QStringLiteral("KB78"));
        ctrl.selectListById(listId);
        while (ctrl.todoProxyModel()->rowCount() > 0) QVERIFY(ctrl.removeTask(false, 0));
        ctrl.addNewTask(QStringLiteral("KB78 timed task"));
        ctrl.setActiveTodoRow(0);
        ctrl.timer()->start();
        QVERIFY(ctrl.timer()->isRunning());
        QTest::qWait(1600);

        int fds[2];
        QCOMPARE(::pipe(fds), 0);
        const int savedStdin = ::dup(STDIN_FILENO);
        const int savedStdout = ::dup(STDOUT_FILENO);
        const int devNull = ::open("/dev/null", O_WRONLY);
        ::dup2(fds[0], STDIN_FILENO);
        ::dup2(devNull, STDOUT_FILENO);
        {
            TuiApp tui(&ctrl);
            const QByteArray keys(":q\r");
            QCOMPARE(::write(fds[1], keys.constData(), static_cast<size_t>(keys.size())), static_cast<ssize_t>(keys.size()));
            for (int i = 0; i < 4; ++i) {
                int pending = 0;
                ::ioctl(STDIN_FILENO, FIONREAD, &pending);
                if (pending <= 0) break;
                QMetaObject::invokeMethod(&tui, "onStdinActivated", Qt::DirectConnection);
            }
        }
        std::fflush(stdout);
        ::dup2(savedStdin, STDIN_FILENO);
        ::dup2(savedStdout, STDOUT_FILENO);
        ::close(savedStdin);
        ::close(savedStdout);
        ::close(devNull);
        ::close(fds[0]);
        ::close(fds[1]);

        // At this point go-for-it-tui would leave app.exec() and destroy the controller.
        const bool stillRunning = ctrl.timer()->isRunning();
        bool logged = false;
        for (const ActivityRecord& r : DatabaseManager::instance().loadActivityLogs()) {
            if (r.taskDescription.contains(QStringLiteral("KB78 timed task"))) logged = true;
        }
        ctrl.timer()->stop();
        QVERIFY2(logged && !stillRunning, qPrintable(QStringLiteral("running=%1 logged=%2").arg(stillRunning).arg(logged)));
        DatabaseManager::instance().close();
        QFile::remove(dbPath);
    }

    // KB-79: TuiApp::openListPicker pre-checks the current list in m_selectedListIds, and
    // handleListPickerKey("Enter") applies m_selectedListIds before it looks at the highlighted
    // row. Moving the cursor to another list with j/k and pressing Enter (the obvious way to
    // switch lists; Space is only needed for multi-selection) therefore re-selects the list that
    // was already open instead of the highlighted one.
    void testTuiListPickerEnterOpensHighlightedList() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb79_tui.db"));
        QFile::remove(dbPath);
        AppController ctrl(QString(), dbPath);
        const QString listA = ctrl.listManager()->addList(QStringLiteral("KB79 A"));
        const QString listB = ctrl.listManager()->addList(QStringLiteral("KB79 B"));
        const int rowA = ctrl.listManager()->indexOfId(listA);
        const int rowB = ctrl.listManager()->indexOfId(listB);
        QCOMPARE(rowB, rowA + 1);
        ctrl.selectListById(listA);

        int fds[2];
        QCOMPARE(::pipe(fds), 0);
        const int savedStdin = ::dup(STDIN_FILENO);
        const int savedStdout = ::dup(STDOUT_FILENO);
        const int devNull = ::open("/dev/null", O_WRONLY);
        ::dup2(fds[0], STDIN_FILENO);
        ::dup2(devNull, STDOUT_FILENO);
        {
            TuiApp tui(&ctrl);
            auto feed = [&](const QByteArray& bytes) {
                QCOMPARE(::write(fds[1], bytes.constData(), static_cast<size_t>(bytes.size())), static_cast<ssize_t>(bytes.size()));
                for (int i = 0; i < 4; ++i) {
                    int pending = 0;
                    ::ioctl(STDIN_FILENO, FIONREAD, &pending);
                    if (pending <= 0) break;
                    QMetaObject::invokeMethod(&tui, "onStdinActivated", Qt::DirectConnection);
                }
            };
            feed("L");      // list picker, cursor on the current list A
            feed("j");      // highlight B
            feed("\r");     // open it
        }
        std::fflush(stdout);
        ::dup2(savedStdin, STDIN_FILENO);
        ::dup2(savedStdout, STDOUT_FILENO);
        ::close(savedStdin);
        ::close(savedStdout);
        ::close(devNull);
        ::close(fds[0]);
        ::close(fds[1]);

        QCOMPARE(ctrl.currentListId(), listB);
        DatabaseManager::instance().close();
        QFile::remove(dbPath);
    }

    // The TUI list picker (L) checks the lists the task view shows, so Space adds a list to the
    // current one or removes it, and Enter applies that; without changes Enter still opens the
    // highlighted list alone (KB-79).
    void testTuiListEditorTogglesTitleAndPrioritySending() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("tui_list_fields.db"));
        QFile::remove(dbPath);
        AppController ctrl(QString(), dbPath);
        QVariantMap cfg = ctrl.listManager()->getListConfig(QString());
        cfg[QStringLiteral("name")] = QStringLiteral("Work");
        cfg[QStringLiteral("provider")] = QStringLiteral("Jira");
        cfg[QStringLiteral("serverUrl")] = QStringLiteral("https://jira.example.invalid");
        cfg[QStringLiteral("apiToken")] = QStringLiteral("token");
        const QString jira = ctrl.listManager()->saveListConfig(cfg);
        QVERIFY(!jira.isEmpty());

        TuiListManagerView view(&ctrl);
        QString status;
        QString initial;
        view.openPicker();
        view.setPickerRow(ctrl.listManager()->indexOfId(jira));
        QCOMPARE(view.handlePickerKey("e", status), ListPickerKeyResult::EditList);
        const QString line = QCoreApplication::translate("TuiApp", "9. Send Title & Priority Edits  : %1");
        const QString on = QCoreApplication::translate("TuiApp", "[ON]");
        const QString off = QCoreApplication::translate("TuiApp", "[OFF]");
        QVERIFY(view.renderEdit(20, 200).contains(line.arg(on)));
        for (int i = 0; i < 8; ++i) view.handleEditKey("j", initial, status);
        QCOMPARE(view.editRow(), 8);
        QCOMPARE(view.handleEditKey(" ", initial, status), ListEditKeyResult::Handled);
        QVERIFY(view.renderEdit(20, 200).contains(line.arg(off)));
        view.handleEditKey("j", initial, status);
        view.handleEditKey("j", initial, status);
        QCOMPARE(view.editRow(), 9);  // the last row is Save
        QCOMPARE(view.handleEditKey("\r", initial, status), ListEditKeyResult::SavedAndActivated);
        QCOMPARE(ctrl.listManager()->entry(ctrl.listManager()->indexOfId(jira)).syncFieldsToRemote, false);
    }

    void testTuiListPickerCombinesListsWithCurrentView() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("tui_picker_multi.db"));
        QFile::remove(dbPath);
        AppController ctrl(QString(), dbPath);
        const QString listA = ctrl.listManager()->addList(QStringLiteral("Picker A"));
        const QString listB = ctrl.listManager()->addList(QStringLiteral("Picker B"));
        const QString listC = ctrl.listManager()->addList(QStringLiteral("Picker C"));
        const int rowA = ctrl.listManager()->indexOfId(listA);
        const int rowB = ctrl.listManager()->indexOfId(listB);
        const int rowC = ctrl.listManager()->indexOfId(listC);
        ctrl.selectListById(listA);

        TuiListManagerView picker(&ctrl);
        QString status;
        auto press = [&](const QByteArray& key) { return picker.handlePickerKey(key, status); };
        auto activeSet = [&]() {
            const QStringList ids = ctrl.activeListIds();
            return QSet<QString>(ids.begin(), ids.end());
        };

        // A is open; check B as well and apply: both are shown.
        picker.openPicker();
        QCOMPARE(picker.pickerRow(), rowA);
        picker.setPickerRow(rowB);
        press(" ");
        QCOMPARE(press("\r"), ListPickerKeyResult::Applied);
        QVERIFY(ctrl.isMultiListView());
        QCOMPARE(activeSet(), (QSet<QString>{listA, listB}));

        // Reopened: A and B are checked; add C, drop A.
        picker.openPicker();
        picker.setPickerRow(rowC);
        press(" ");
        picker.setPickerRow(rowA);
        press(" ");
        press("\r");
        QCOMPARE(activeSet(), (QSet<QString>{listB, listC}));

        // Unchecking all but one shows that list alone.
        picker.openPicker();
        picker.setPickerRow(rowB);
        press(" ");
        press("\r");
        QVERIFY(!ctrl.isMultiListView());
        QCOMPARE(ctrl.currentListId(), listC);

        // No checkbox changed: Enter opens the highlighted list alone.
        picker.openPicker();
        picker.setPickerRow(rowA);
        press("\r");
        QVERIFY(!ctrl.isMultiListView());
        QCOMPARE(ctrl.currentListId(), listA);

        // From "All Lists" (everything checked) unchecking one shows all the others.
        ctrl.showAllLists();
        picker.openPicker();
        picker.setPickerRow(rowB);
        press(" ");
        press("\r");
        QSet<QString> expected;
        for (int i = 0; i < ctrl.listManager()->rowCount(); ++i) expected.insert(ctrl.listManager()->entry(i).id);
        expected.remove(listB);
        QVERIFY(ctrl.isMultiListView());
        QCOMPARE(activeSet(), expected);

        // Checking everything again switches to the "All Lists" view.
        picker.openPicker();
        picker.setPickerRow(rowB);
        press(" ");
        press("\r");
        QVERIFY(ctrl.isMultiListView());
        QVERIFY(ctrl.activeListIds().isEmpty());

        DatabaseManager::instance().close();
        QFile::remove(dbPath);
    }

    // KB-80: the TUI preview pane (shown under the task list, toggled with "p") writes its
    // lines without truncating them to the terminal width: the first line prints the full task
    // title ("  <title>  [status]  [(A)]"), followed by the browser-URL line and the comment
    // author lines. The task list itself truncates the title, but a long title (a typical Jira
    // summary) makes the preview header wrap onto extra rows and the frame shifts, as in KB-70.
    // The test runs the real TuiApp on a 30x120 pseudo-terminal with a 200-character title.
    void testTuiPreviewPaneKeepsLongTitleInsideTerminalWidth() {
        AppController ctrl(QString(), m_testSandbox.filePath(QStringLiteral("kb80_tui.db")));
        const QString listId = ctrl.listManager()->addList(QStringLiteral("KB80"));
        ctrl.selectListById(listId);
        while (ctrl.todoProxyModel()->rowCount() > 0) QVERIFY(ctrl.removeTask(false, 0));
        const QString longTitle = QStringLiteral("KB80") + QString(196, QLatin1Char('t'));
        ctrl.addNewTask(longTitle);
        QCOMPARE(ctrl.todoProxyModel()->rowCount(), 1);

        const int master = ::posix_openpt(O_RDWR | O_NOCTTY);
        QVERIFY(master >= 0);
        QCOMPARE(::grantpt(master), 0);
        QCOMPARE(::unlockpt(master), 0);
        const int slave = ::open(::ptsname(master), O_RDWR | O_NOCTTY);
        QVERIFY(slave >= 0);
        struct winsize ws {};
        ws.ws_row = 30;
        ws.ws_col = 120;
        ::ioctl(slave, TIOCSWINSZ, &ws);
        ::fcntl(master, F_SETFL, ::fcntl(master, F_GETFL) | O_NONBLOCK);
        QByteArray captured;
        auto drain = [&]() {
            char buf[8192];
            for (;;) {
                const ssize_t n = ::read(master, buf, sizeof(buf));
                if (n <= 0) break;
                captured.append(buf, static_cast<int>(n));
            }
        };
        const int savedStdin = ::dup(STDIN_FILENO);
        const int savedStdout = ::dup(STDOUT_FILENO);
        std::fflush(stdout);
        ::dup2(slave, STDIN_FILENO);
        ::dup2(slave, STDOUT_FILENO);
        bool started = false;
        bool previewShown = false;
        {
            TuiApp tui(&ctrl);
            started = tui.start();
            drain();
            if (started) {
                auto frame = [&]() {
                    captured.clear();
                    QMetaObject::invokeMethod(&tui, "render", Qt::DirectConnection);
                    drain();
                    return QString::fromUtf8(captured);
                };
                QString f = frame();
                previewShown = f.contains(QStringLiteral("Preview")) || f.contains(QStringLiteral("──"));
                if (!f.contains(QStringLiteral("(p:"))) {
                    (void)::write(master, "p", 1);           // make sure the preview pane is on
                    QTest::qWait(20);
                    int pending = 0;
                    ::ioctl(STDIN_FILENO, FIONREAD, &pending);
                    if (pending > 0) QMetaObject::invokeMethod(&tui, "onStdinActivated", Qt::DirectConnection);
                    drain();
                    f = frame();
                }
                previewShown = f.contains(QStringLiteral("(p:"));
            }
        }
        drain();
        ::dup2(savedStdin, STDIN_FILENO);
        ::dup2(savedStdout, STDOUT_FILENO);
        ::close(savedStdin);
        ::close(savedStdout);
        ::close(slave);
        ::close(master);
        QVERIFY(started);
        QVERIFY2(previewShown, "preview pane is not visible");

        QString screen = QString::fromUtf8(captured);
        const int lastFrame = screen.lastIndexOf(QStringLiteral("\x1b[H"));
        if (lastFrame >= 0) screen = screen.mid(lastFrame);
        static const QRegularExpression ansiRe(QStringLiteral("\x1b\\[[0-9;?]*[ -/]*[@-~]"));
        screen.remove(ansiRe);
        QVERIFY2(!screen.contains(longTitle), "the 200-column title was written in one line on a 120-column terminal");
    }

    // KB-88: the KB-85 fix (f1d8af6) parses the TUI duration fields with toLongLong(&ok) and,
    // when parsing fails, falls back to the *maximum* (1440 min for work/break, 3600 s for the
    // reminder, 1440 min for auto-sync) unless the text starts with '-'. An empty field (the user
    // clears the pre-filled value with Ctrl+U and presses Enter) or a typo such as "25m" or "2 5"
    // therefore silently sets a 24-hour Pomodoro instead of being rejected.
    void testTuiEmptyDurationInputDoesNotSetMaximum() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb88_tui.db"));
        QFile::remove(dbPath);
        AppController ctrl(QString(), dbPath);
        SettingsManager* settings = ctrl.settings();
        const int oldTask = settings->taskDuration();
        settings->setTaskDuration(1500);

        int fds[2];
        QCOMPARE(::pipe(fds), 0);
        const int savedStdin = ::dup(STDIN_FILENO);
        const int savedStdout = ::dup(STDOUT_FILENO);
        const int devNull = ::open("/dev/null", O_WRONLY);
        ::dup2(fds[0], STDIN_FILENO);
        ::dup2(devNull, STDOUT_FILENO);
        {
            TuiApp tui(&ctrl);
            auto feed = [&](const QByteArray& bytes) {
                QCOMPARE(::write(fds[1], bytes.constData(), static_cast<size_t>(bytes.size())), static_cast<ssize_t>(bytes.size()));
                for (int i = 0; i < 4; ++i) {
                    int pending = 0;
                    ::ioctl(STDIN_FILENO, FIONREAD, &pending);
                    if (pending <= 0) break;
                    QMetaObject::invokeMethod(&tui, "onStdinActivated", Qt::DirectConnection);
                }
            };
            feed("O");       // settings, row 0 = work duration
            feed("\r");      // edit (pre-filled with "25")
            feed("\x15");    // Ctrl+U clears the field
            feed("\r");      // confirm the empty value
        }
        std::fflush(stdout);
        ::dup2(savedStdin, STDIN_FILENO);
        ::dup2(savedStdout, STDOUT_FILENO);
        ::close(savedStdin);
        ::close(savedStdout);
        ::close(devNull);
        ::close(fds[0]);
        ::close(fds[1]);

        const int after = settings->taskDuration();
        settings->setTaskDuration(oldTask);
        QCOMPARE(after, 1500);
        DatabaseManager::instance().close();
        QFile::remove(dbPath);
    }

    // percentage belongs, the percentage instead of the time, and drops the time.
    void testTuiDashboardProjectAndContextLinesAreFormatted() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb103_tui.db"));
        QFile::remove(dbPath);
        AppController ctrl(QString(), dbPath);
        const QString list = ctrl.listManager()->addList(QStringLiteral("KB103"));
        ctrl.selectListById(list);
        const QDateTime noon = QDateTime(QDate::currentDate(), QTime(12, 0, 0), QTimeZone::systemTimeZone()).toUTC();
        QVERIFY(DatabaseManager::instance().insertActivityLog(list, QStringLiteral("KB103"), -1, QString(),
                QStringLiteral("Write API +backend @office"), noon.addSecs(-3700), 3600, noon.addSecs(-100), false, false) > 0);

        QStringList projectLines;
        QStringList contextLines;
        QString screen;
        {
            PtyTerminal term;
            QVERIFY(term.open(60, 140));
            TuiApp tui(&ctrl);
            QVERIFY(tui.start());
            QTest::qWait(100);
            term.takeOutput();
            term.type("U");
            QTest::qWait(300);
            screen = QString::fromUtf8(term.takeOutput());
        }
        // Several frames may have been rendered; every frame starts with ESC[H. Keep the last one.
        const qsizetype lastFrame = screen.lastIndexOf(QStringLiteral("\x1b[H"));
        if (lastFrame >= 0) screen = screen.mid(lastFrame);
        screen.remove(QRegularExpression(QStringLiteral("\x1b\\[[0-9;?]*[A-Za-z]")));
        for (const QString& line : screen.split(QRegularExpression(QStringLiteral("[\r\n]+")))) {
            if (line.contains(QStringLiteral("Write API"))) continue; // the TOP TASKS line
            if (line.contains(QStringLiteral("backend"))) projectLines << line;
            if (line.contains(QStringLiteral("office"))) contextLines << line;
        }
        QVERIFY2(screen.contains(QStringLiteral("Write API +backend @office")), qPrintable(screen.left(2000)));
        QCOMPARE(projectLines.size(), 1);
        QCOMPARE(contextLines.size(), 1);
        for (const QString& line : {projectLines.first(), contextLines.first()}) {
            QVERIFY2(!line.contains(QLatin1Char('%') + QStringLiteral("-16s")), qPrintable(line));
            QVERIFY2(line.contains(QStringLiteral("+backend")) || line.contains(QStringLiteral("@office")), qPrintable(line));
            QVERIFY2(line.contains(QStringLiteral("100.0%")), qPrintable(line));
            QVERIFY2(line.contains(QStringLiteral("(1h 00m)")), qPrintable(line));
            QVERIFY2(line.contains(QStringLiteral("[") + QString(20, QChar(0x2588)) + QStringLiteral("]")), qPrintable(line));
        }
        DatabaseManager::instance().close();
        QFile::remove(dbPath);
    }

    // KB-120: the TUI half of testPostCommentDoesNotDisplayCommentWhenDbSaveFails ran on an empty list and
    // looked for a string the TUI never printed. This exercises a real DB write failure on an existing task.
    void testTuiCommentReportsDbFailureForExistingTask() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb120_tui_dbfail.db"));
        QFile::remove(dbPath);
        AppController ctrl(QString(), dbPath);
        const QString list = ctrl.listManager()->addList(QStringLiteral("KB120"));
        ctrl.selectListById(list);
        ctrl.addNewTask(QStringLiteral("Commented task"));
        QVERIFY(ctrl.todoProxyModel()->rowCount() >= 1);

        QSqlQuery trig(QSqlDatabase::database(QStringLiteral("gofi_sqlite_conn")));
        QVERIFY(trig.exec(QStringLiteral(
            "CREATE TRIGGER kb120_fail BEFORE UPDATE ON tasks "
            "BEGIN SELECT RAISE(ABORT, 'Simulated comment save failure'); END;")));

        QString screen;
        {
            PtyTerminal term;
            QVERIFY(term.open(30, 100));
            TuiApp tui(&ctrl);
            QVERIFY(tui.start());
            QTest::qWait(100);
            term.takeOutput();
            term.type(":comment Unsaved Comment\r");
            QTest::qWait(300);
            screen = QString::fromUtf8(term.takeOutput());
        }
        screen.remove(QRegularExpression(QStringLiteral("\x1b\\[[0-9;?]*[A-Za-z]")));
        const QString okMsg = QCoreApplication::translate("TuiApp", "Comment added & queued for Jira/YouTrack sync.");
        const QString failMsg = QCoreApplication::translate("TuiApp", "Failed to save comment to database.");
        QVERIFY2(!screen.contains(okMsg.left(20)), qPrintable(screen));
        QVERIFY2(screen.contains(failMsg.left(20)), qPrintable(screen));

        DatabaseManager::instance().close();
        QFile::remove(dbPath);
    }

    void testTuiCommentReportsNoTaskSelectedWhenListIsEmpty() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("comment_no_task.db"));
        QFile::remove(dbPath);
        AppController ctrl(QString(), dbPath);
        const QString list = ctrl.listManager()->addList(QStringLiteral("EmptyList"));
        ctrl.selectListById(list);
        while (ctrl.todoProxyModel()->rowCount() > 0) {
            QVERIFY(ctrl.removeTask(false, 0));
        }
        QCOMPARE(ctrl.todoProxyModel()->rowCount(), 0);

        QString screen;
        {
            PtyTerminal term;
            QVERIFY(term.open(30, 100));
            TuiApp tui(&ctrl);
            QVERIFY(tui.start());
            QTest::qWait(100);
            term.takeOutput();
            term.type(":comment Some comment\r");
            QTest::qWait(300);
            screen = QString::fromUtf8(term.takeOutput());
        }
        screen.remove(QRegularExpression(QStringLiteral("\x1b\\[[0-9;?]*[A-Za-z]")));
        const QString expectedMsg = QCoreApplication::translate("TuiApp", "No task selected.");
        const QString wrongMsg = QCoreApplication::translate("TuiApp", "Failed to save comment to database.");
        QVERIFY2(!screen.contains(wrongMsg), qPrintable(screen));
        QVERIFY2(screen.contains(expectedMsg), qPrintable(screen));

        // Also verify bare :comment command without text on empty list
        {
            PtyTerminal term;
            QVERIFY(term.open(30, 100));
            TuiApp tui(&ctrl);
            QVERIFY(tui.start());
            QTest::qWait(100);
            term.takeOutput();
            term.type(":comment\r");
            QTest::qWait(300);
            screen = QString::fromUtf8(term.takeOutput());
        }
        screen.remove(QRegularExpression(QStringLiteral("\x1b\\[[0-9;?]*[A-Za-z]")));
        QVERIFY2(!screen.contains(wrongMsg), qPrintable(screen));
        QVERIFY2(screen.contains(expectedMsg), qPrintable(screen));

        DatabaseManager::instance().close();
        QFile::remove(dbPath);
    }

    // KB-115: TUI dashboard "── 28-DAY ACTIVITY HEATMAP ──" hardcoded 28 days even though
    // getActivityHeatmap returns 28..34 days (Monday-aligned since KB-99), and on an 80-column
    // terminal (2 + 3*days cols = 86..104 cols) truncateVisible cut off the rightmost cells,
    // causing today's activity to be completely invisible.
    void testTuiDashboardHeatmapFitsStandardTerminalAndCountsDaysAccurately() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb115_tui.db"));
        QFile::remove(dbPath);
        AppController ctrl(QString(), dbPath);
        const QString list = ctrl.listManager()->addList(QStringLiteral("KB115"));
        ctrl.selectListById(list);

        // A fixed Wednesday: the Monday-aligned 28-day heatmap then has 31 days. With the real date
        // the count is 28 on Sundays, where a hardcoded "28-DAY" title would pass as well.
        const QDate today(2026, 11, 25);
        QCOMPARE(today.dayOfWeek(), 3);
        ctrl.analytics()->setReferenceDate(today);

        // Record 3 hours "today" so today's heatmap cell has highest intensity ([█])
        const QDateTime end = QDateTime(today, QTime(15, 0)).toUTC();
        QVERIFY(DatabaseManager::instance().insertActivityLog(list, QStringLiteral("KB115"), -1, QString(),
                QStringLiteral("Intensive Work Session"), end.addSecs(-10800), 10800, end, true, false) > 0);

        const QVariantList heatmap = ctrl.analytics()->getActivityHeatmap(28, ctrl.activeListFilter());
        const int actualDays = heatmap.size();
        QCOMPARE(actualDays, 31);

        QString screen;
        {
            PtyTerminal term;
            QVERIFY(term.open(30, 80)); // Standard 80-column terminal
            TuiApp tui(&ctrl);
            QVERIFY(tui.start());
            QTest::qWait(100);
            term.takeOutput();
            term.type("U"); // Open Dashboard
            QTest::qWait(300);
            screen = QString::fromUtf8(term.takeOutput());
        }

        const qsizetype lastFrame = screen.lastIndexOf(QStringLiteral("\x1b[H"));
        if (lastFrame >= 0) screen = screen.mid(lastFrame);
        screen.remove(QRegularExpression(QStringLiteral("\x1b\\[[0-9;?]*[A-Za-z]")));

        // Title must show the accurate day count, not hardcoded 28-DAY
        const QString expectedTitle = QCoreApplication::translate("TuiApp", "  ── %1-DAY ACTIVITY HEATMAP ──", nullptr, actualDays).arg(actualDays).trimmed();
        QVERIFY2(screen.contains(expectedTitle), qPrintable(screen.left(2000)));

        // Today's cell ([█]) must be visible on the 80-column terminal, not truncated away
        QVERIFY2(screen.contains(QStringLiteral("[█]")), qPrintable(screen));

        // Count all cells in heatmap rows: must equal actualDays
        int renderedCells = 0;
        for (const QString& line : screen.split(QRegularExpression(QStringLiteral("[\r\n]+")))) {
            if (line.contains(QLatin1Char('[')) && line.contains(QLatin1Char(']')) &&
                !line.contains(QStringLiteral("PROJECTS")) && !line.contains(QStringLiteral("CONTEXTS")) &&
                !line.contains(QStringLiteral("TOP TASKS")) && !line.contains(QStringLiteral("Focus"))) {
                renderedCells += line.count(QStringLiteral("[ ]"))
                               + line.count(QStringLiteral("[░]"))
                               + line.count(QStringLiteral("[▒]"))
                               + line.count(QStringLiteral("[▓]"))
                               + line.count(QStringLiteral("[█]"));
            }
        }
        QCOMPARE(renderedCells, actualDays);

        DatabaseManager::instance().close();
        QFile::remove(dbPath);
    }
    // KB-122: go-for-it-tui runs on QCoreApplication, and the PDF export (dashboard "p", ":export-pdf")
    // renders through QTextDocument/QPdfWriter, which needs QFontDatabase and therefore a
    // QGuiApplication: the process aborted (SIGABRT) and left the terminal in raw/alternate-screen
    // mode. The real binary is started in its own PTY. It does not run in test mode, so it gets an
    // unreachable session bus address and never touches the real desktop session or keyring.
    // KB-162: closing the terminal (SIGHUP) or stopping the session (SIGTERM) killed go-for-it-tui without
    // aboutToQuit: a running timer was never stopped, so the session got no activity_log record (nor worklog),
    // and the terminal stayed in raw mode on the alternate screen.
    // One TUI and one GUI per database, run as the real binaries: a second go-for-it-tui (and go-for-it-qt --tui)
    // for the database of a running TUI prints a warning naming its pid and exits with 1; a GUI still starts next
    // to it; a second GUI asks the first one to show its window and exits with 0 while the first keeps running;
    // a TUI for another database is not blocked.
    void testSecondTuiOrGuiForTheSameDatabaseDoesNotStart() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("single_instance.db"));
        const QString otherDb = m_testSandbox.filePath(QStringLiteral("single_instance_other.db"));
        QFile::remove(dbPath);
        QFile::remove(otherDb);
        const QString runtimeDir = m_testSandbox.filePath(QStringLiteral("single_instance_run"));
        QVERIFY(QDir().mkpath(runtimeDir));
        QVERIFY(QFile::setPermissions(runtimeDir, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("XDG_RUNTIME_DIR"), runtimeDir);
        env.insert(QStringLiteral("DBUS_SESSION_BUS_ADDRESS"),
                   QStringLiteral("unix:path=") + m_testSandbox.filePath(QStringLiteral("single-no-bus")));
        env.insert(QStringLiteral("GOFI_NO_SOUND"), QStringLiteral("1"));
        env.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("offscreen"));
        env.insert(QStringLiteral("TERM"), QStringLiteral("xterm-256color"));

        const int master = ::posix_openpt(O_RDWR | O_NOCTTY);
        QVERIFY(master >= 0);
        QVERIFY(::grantpt(master) == 0 && ::unlockpt(master) == 0);
        const QByteArray slaveName = ::ptsname(master);
        ::fcntl(master, F_SETFL, ::fcntl(master, F_GETFL) | O_NONBLOCK);
        const auto drain = [master](int ms) {
            QElapsedTimer t;
            t.start();
            char buf[65536];
            while (t.elapsed() < ms) {
                if (::read(master, buf, sizeof buf) <= 0) QTest::qWait(20);
            }
        };
        QProcess firstTui;
        firstTui.setProcessEnvironment(env);
        firstTui.setChildProcessModifier([slaveName]() {
            ::setsid();
            const int s = ::open(slaveName.constData(), O_RDWR);
            ::ioctl(s, TIOCSCTTY, 0);
            ::dup2(s, STDIN_FILENO);
            ::dup2(s, STDOUT_FILENO);
            ::dup2(s, STDERR_FILENO);
            if (s > STDERR_FILENO) ::close(s);
        });
        QProcess firstGui;
        firstGui.setProcessEnvironment(env);
        auto cleanup = qScopeGuard([&]() {
            for (QProcess* p : {&firstTui, &firstGui}) {
                if (p->state() != QProcess::NotRunning) {
                    p->terminate();
                    if (!p->waitForFinished(5000)) {
                        p->kill();
                        p->waitForFinished(2000);
                    }
                }
            }
            ::close(master);
        });
        firstTui.start(QStringLiteral(GOFI_TUI_BINARY), {QStringLiteral("--db"), dbPath});
        QVERIFY2(firstTui.waitForStarted(5000), qPrintable(firstTui.errorString()));
        drain(1500);
        QVERIFY2(firstTui.state() == QProcess::Running, "the first go-for-it-tui exited");

        // In a terminal of its own, so that a TUI which skipped the check would keep running.
        const int master2 = ::posix_openpt(O_RDWR | O_NOCTTY);
        QVERIFY(master2 >= 0);
        QVERIFY(::grantpt(master2) == 0 && ::unlockpt(master2) == 0);
        const QByteArray slave2 = ::ptsname(master2);
        auto closeMaster2 = qScopeGuard([master2]() { ::close(master2); });
        const auto runToEnd = [&](const QString& binary, const QStringList& args, bool inTerminal) {
            QProcess p;
            p.setProcessEnvironment(env);
            if (inTerminal) {
                p.setProcessChannelMode(QProcess::SeparateChannels);
                p.setChildProcessModifier([slave2]() {
                    ::setsid();
                    const int s = ::open(slave2.constData(), O_RDWR);
                    ::ioctl(s, TIOCSCTTY, 0);
                    ::dup2(s, STDIN_FILENO);
                    ::dup2(s, STDOUT_FILENO);  // stderr stays a pipe for the warning
                    if (s > STDERR_FILENO) ::close(s);
                });
            }
            p.start(binary, args);
            const bool finished = p.waitForStarted(5000) && p.waitForFinished(15000);
            if (!finished) {
                p.kill();
                p.waitForFinished(2000);
            }
            return std::make_tuple(finished, p.exitCode(), QString::fromUtf8(p.readAllStandardError()));
        };
        for (const auto& [binary, args] : {std::pair{QStringLiteral(GOFI_TUI_BINARY), QStringList{QStringLiteral("--db"), dbPath}},
                                           std::pair{QStringLiteral(GOFI_QT_BINARY), QStringList{QStringLiteral("--tui"), QStringLiteral("--db"), dbPath}}}) {
            const auto [finished, code, err] = runToEnd(binary, args, true);
            QVERIFY2(finished, qPrintable(binary + QStringLiteral(": the second TUI did not exit")));
            QCOMPARE(code, 1);
            QVERIFY2(err.contains(QStringLiteral("already running for this database (pid %1)").arg(firstTui.processId())), qPrintable(err));
        }
        {   // another database: past the check, it stops only for lack of a terminal
            const auto [finished, code, err] = runToEnd(QStringLiteral(GOFI_TUI_BINARY), {QStringLiteral("--db"), otherDb}, false);
            QVERIFY(finished);
            QVERIFY2(!err.contains(QStringLiteral("already running")) && err.contains(QStringLiteral("interactive terminal")), qPrintable(err));
        }

        firstGui.start(QStringLiteral(GOFI_QT_BINARY), {QStringLiteral("--db"), dbPath});
        QVERIFY2(firstGui.waitForStarted(5000), qPrintable(firstGui.errorString()));
        QDir run(runtimeDir);
        QTRY_VERIFY_WITH_TIMEOUT(!run.entryList({QStringLiteral("go-for-it-qt-gui-*.sock")}, QDir::System | QDir::Files).isEmpty(), 15000);
        QVERIFY2(firstGui.state() == QProcess::Running, "the GUI did not start next to the TUI");

        const auto [finished, code, err] = runToEnd(QStringLiteral(GOFI_QT_BINARY), {QStringLiteral("--db"), dbPath}, false);
        QVERIFY2(finished, "the second GUI did not exit");
        QVERIFY2(code == 0, qPrintable(QStringLiteral("exit code %1: %2").arg(code).arg(err)));
        QTest::qWait(500);
        QVERIFY2(firstGui.state() == QProcess::Running, "the first GUI exited after the second start");
        QVERIFY2(firstTui.state() == QProcess::Running, "the first TUI exited");
    }

    void testTuiBinaryLogsRunningTimerOnSigtermAndSighup() {
        for (const int sig : {SIGTERM, SIGHUP}) {
            const QString tag = sig == SIGTERM ? QStringLiteral("term") : QStringLiteral("hup");
            const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb162_%1.db").arg(tag));
            QFile::remove(dbPath);
            const QString listId = QStringLiteral("kb162_") + tag;
            {
                auto& db = DatabaseManager::instance();
                QVERIFY(db.initialize(dbPath));
                TodoListEntry entry;
                entry.id = listId;
                entry.name = QStringLiteral("KB162");
                entry.provider = QStringLiteral("SQLite");
                QVERIFY(db.saveList(entry, 0));
                QVERIFY(db.insertTask(listId, TxtTask::fromSimpleTxt(QStringLiteral("timed task"), false, false), 0) >= 0);
                QVERIFY(db.setOnboardingCompleted(listId));
                db.close();
            }

            const int master = ::posix_openpt(O_RDWR | O_NOCTTY);
            QVERIFY(master >= 0);
            QVERIFY(::grantpt(master) == 0 && ::unlockpt(master) == 0);
            const QByteArray slaveName = ::ptsname(master);
            {
                const int slave = ::open(slaveName.constData(), O_RDWR | O_NOCTTY);
                QVERIFY(slave >= 0);
                struct winsize ws {};
                ws.ws_row = 30;
                ws.ws_col = 100;
                ::ioctl(slave, TIOCSWINSZ, &ws);
                ::close(slave);
            }
            ::fcntl(master, F_SETFL, ::fcntl(master, F_GETFL) | O_NONBLOCK);
            QByteArray screen;
            auto pump = [&](int ms) {
                QElapsedTimer t;
                t.start();
                char buf[65536];
                while (t.elapsed() < ms) {
                    const ssize_t n = ::read(master, buf, sizeof buf);
                    if (n > 0) screen.append(buf, n);
                    else QTest::qWait(20);
                }
            };

            QProcess proc;
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.insert(QStringLiteral("DBUS_SESSION_BUS_ADDRESS"),
                       QStringLiteral("unix:path=") + m_testSandbox.filePath(QStringLiteral("kb162-no-bus")));
            env.insert(QStringLiteral("GOFI_NO_SOUND"), QStringLiteral("1"));
            env.insert(QStringLiteral("TERM"), QStringLiteral("xterm-256color"));
            proc.setProcessEnvironment(env);
            proc.setChildProcessModifier([slaveName]() {
                ::setsid();
                const int s = ::open(slaveName.constData(), O_RDWR);
                ::ioctl(s, TIOCSCTTY, 0);
                ::dup2(s, STDIN_FILENO);
                ::dup2(s, STDOUT_FILENO);
                ::dup2(s, STDERR_FILENO);
                if (s > STDERR_FILENO) ::close(s);
            });
            proc.start(QStringLiteral(GOFI_TUI_BINARY), {QStringLiteral("--db"), dbPath, QStringLiteral("--load"), listId});
            QVERIFY2(proc.waitForStarted(5000), qPrintable(proc.errorString()));
            pump(1500);
            QCOMPARE(::write(master, "t", 1), static_cast<ssize_t>(1));  // start the timer
            pump(2500);
            QVERIFY2(proc.state() == QProcess::Running, "go-for-it-tui exited before the signal");
            const qsizetype beforeSignal = screen.size();
            ::kill(static_cast<pid_t>(proc.processId()), sig);
            const bool finished = proc.waitForFinished(5000);
            pump(300);
            if (proc.state() != QProcess::NotRunning) {
                proc.kill();
                proc.waitForFinished(2000);
            }
            ::close(master);
            QVERIFY2(finished, qPrintable(tag + QStringLiteral(": go-for-it-tui did not exit")));

            int logged = 0;
            {
                auto& db = DatabaseManager::instance();
                QVERIFY(db.initialize(dbPath));
                for (const auto& record : db.loadActivityLogs()) {
                    if (record.runtimeSeconds >= 1) ++logged;
                }
                db.close();
            }
            QVERIFY2(logged == 1, qPrintable(tag + QStringLiteral(": %1 activity_log records for the running session").arg(logged)));
            QVERIFY2(screen.mid(beforeSignal).contains("\x1b[?1049l"),
                     qPrintable(tag + QStringLiteral(": the terminal was not restored (alternate screen left on)")));
        }
    }

    void testTuiBinarySurvivesPdfExport() {

        const int master = ::posix_openpt(O_RDWR | O_NOCTTY);
        QVERIFY(master >= 0);
        QVERIFY(::grantpt(master) == 0 && ::unlockpt(master) == 0);
        const QByteArray slaveName = ::ptsname(master);
        {
            const int slave = ::open(slaveName.constData(), O_RDWR | O_NOCTTY);
            QVERIFY(slave >= 0);
            struct winsize ws {};
            ws.ws_row = 30;
            ws.ws_col = 100;
            ::ioctl(slave, TIOCSWINSZ, &ws);
            ::close(slave);
        }
        ::fcntl(master, F_SETFL, ::fcntl(master, F_GETFL) | O_NONBLOCK);
        QByteArray screen;
        auto pump = [&](int ms) {
            QElapsedTimer t;
            t.start();
            char buf[65536];
            while (t.elapsed() < ms) {
                const ssize_t n = ::read(master, buf, sizeof buf);
                if (n > 0) screen.append(buf, n);
                else QTest::qWait(20);
            }
        };

        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb122.db"));
        const QString pdfPath = m_testSandbox.filePath(QStringLiteral("kb122.pdf"));
        QFile::remove(dbPath);
        QFile::remove(pdfPath);

        QProcess proc;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("DBUS_SESSION_BUS_ADDRESS"),
                   QStringLiteral("unix:path=") + m_testSandbox.filePath(QStringLiteral("kb122-no-bus")));
        env.insert(QStringLiteral("GOFI_NO_SOUND"), QStringLiteral("1"));
        env.insert(QStringLiteral("TERM"), QStringLiteral("xterm-256color"));
        proc.setProcessEnvironment(env);
        proc.setChildProcessModifier([slaveName]() {
            ::setsid();
            const int s = ::open(slaveName.constData(), O_RDWR);
            ::ioctl(s, TIOCSCTTY, 0);
            ::dup2(s, STDIN_FILENO);
            ::dup2(s, STDOUT_FILENO);
            ::dup2(s, STDERR_FILENO);
            if (s > STDERR_FILENO) ::close(s);
        });
        proc.start(QStringLiteral(GOFI_TUI_BINARY), {QStringLiteral("--db"), dbPath});
        QVERIFY2(proc.waitForStarted(5000), qPrintable(proc.errorString()));
        pump(1500);

        const QByteArray cmd = ":export-pdf " + pdfPath.toUtf8() + "\r";
        QCOMPARE(::write(master, cmd.constData(), cmd.size()), static_cast<ssize_t>(cmd.size()));
        pump(2500);
        const bool aliveAfterExport = proc.state() == QProcess::Running;
        const QString exitInfo = QStringLiteral("exitStatus=%1 exitCode=%2")
            .arg(proc.exitStatus() == QProcess::CrashExit ? QStringLiteral("crash") : QStringLiteral("normal"))
            .arg(proc.exitCode());

        if (aliveAfterExport) {
            QCOMPARE(::write(master, ":q\r", 3), static_cast<ssize_t>(3));
            pump(500);
            proc.waitForFinished(5000);
        } else {
            proc.waitForFinished(1000);
        }
        if (proc.state() != QProcess::NotRunning) {
            proc.kill();
            proc.waitForFinished(2000);
        }
        ::close(master);
        QFile::remove(dbPath);

        QVERIFY2(aliveAfterExport, qPrintable(QStringLiteral("go-for-it-tui died on :export-pdf (%1): %2")
                                             .arg(exitInfo, QString::fromUtf8(screen.right(400)))));
        QCOMPARE(proc.exitStatus(), QProcess::NormalExit);
        QVERIFY2(!screen.contains("QFontDatabase"), screen.right(400).constData());
        QVERIFY2(QFile::exists(pdfPath), "PDF file must be successfully exported by :export-pdf in TUI");
        QVERIFY2(QFileInfo(pdfPath).size() > 0, "Exported PDF must not be empty");
        QFile::remove(pdfPath);
    }

};

QTEST_MAIN(TestTui)
#include "tst_tui.moc"
