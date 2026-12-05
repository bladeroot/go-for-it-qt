// The task timer, Pomodoro schedule and activity logging.
#include "TestSupport.h"
#include "core/ActivityLog.h"
#include "core/AmbientSoundService.h"
#include "core/AnalyticsService.h"
#include "core/AppController.h"
#include "core/CredentialStore.h"
#include <QSet>
#include "core/DesktopIntegration.h"
#include "core/IssueTrackerService.h"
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

class TestTimer : public QObject {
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

    void testSchedule() {
        Schedule sched({1500, 300, 1500, 900});
        QVERIFY(sched.isValid());
        QCOMPARE(sched.length(), 2);
        QCOMPARE(sched.taskDuration(0), 1500);
        QCOMPARE(sched.breakDuration(0), 300);
        QCOMPARE(sched.taskDuration(1), 1500);
        QCOMPARE(sched.breakDuration(1), 900);
        QCOMPARE(sched.breakDuration(2), 300);
    }

    // KB-83: qAbs(INT_MIN) cannot be represented by int and leaves a negative
    // duration in the schedule. Schedule inputs can come from persisted settings
    // and QVariant lists, so normalization must handle the full int domain.
    void testScheduleNormalizesMinimumIntegerDurations() {
        const int minimum = std::numeric_limits<int>::min();
        if (qEnvironmentVariableIsSet("GOFI_KB83_CHILD")) {
            Schedule imported({minimum, minimum});
            Schedule appended;
            appended.append(minimum, minimum);
            QVERIFY(imported.taskDuration(0) >= 0);
            QVERIFY(imported.breakDuration(0) >= 0);
            QVERIFY(appended.taskDuration(0) >= 0);
            QVERIFY(appended.breakDuration(0) >= 0);
            return;
        }

        QProcess child;
        QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
        environment.insert(QStringLiteral("GOFI_KB83_CHILD"), QStringLiteral("1"));
        environment.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("offscreen"));
        child.setProcessEnvironment(environment);
        child.start(QCoreApplication::applicationFilePath(),
                    {QStringLiteral("testScheduleNormalizesMinimumIntegerDurations"), QStringLiteral("-silent")});
        QVERIFY(child.waitForStarted());
        QVERIFY(child.waitForFinished(30000));

        const bool normalizedWithoutCrash = child.exitStatus() == QProcess::NormalExit
            && child.exitCode() == 0;

        QVERIFY(normalizedWithoutCrash);
    }

    void testTaskTimerTrackingAndDatabaseSafety() {
        // 1. Timer distinguishes tasks with identical descriptions via taskId
        {
            SettingsManager sm;
            TaskTimer timer(&sm);
            timer.setActiveTask(101, QStringLiteral("Duplicate Description"), 0, 0);
            timer.start();
            QVERIFY(timer.isRunning());
            QCOMPARE(timer.activeTaskId(), 101);

            // Switching to another task with the same description must stop timer
            timer.setActiveTask(102, QStringLiteral("Duplicate Description"), 0, 0);
            QVERIFY(!timer.isRunning());
            QCOMPARE(timer.activeTaskId(), 102);

            // Setting the same task must keep state
            timer.start();
            QVERIFY(timer.isRunning());
            timer.setActiveTask(102, QStringLiteral("Duplicate Description"), timer.activeTaskTimerValue(), 0);
            QVERIFY(timer.isRunning());
            timer.stop();
        }

        // 2. Short sessions do not inflate time to whole seconds
        {
            SettingsManager sm;
            TaskTimer timer(&sm);
            timer.setActiveTask(201, QStringLiteral("Short Session Task"), 0, 0);
            // Run a few 50ms sessions
            for (int i = 0; i < 4; ++i) {
                timer.start();
                QThread::msleep(40);
                timer.stop();
            }
            // 4 * 40ms = ~160ms, which must be 0 seconds accumulated, NOT 4 seconds!
            QCOMPARE(timer.activeTaskTimerValue(), 0u);
        }

        // 3. Database initialization failure does not silently open default database
        {
            DatabaseManager& db = DatabaseManager::instance();
            db.close();
            const bool failed = db.initialize(QStringLiteral("/proc/gofi-review/blocked.db"));
            QVERIFY(!failed);
            QVERIFY(!db.isOpen());
            db.close();
        }

        // 4. Task reordering and row removal keeps active task locked by taskId
        {
            const QString testDb = m_testSandbox.filePath(QStringLiteral("reorder_safety.db"));
            QFile::remove(testDb);
            {
                AppController ctrl(QString(), testDb);
                while (ctrl.todoProxyModel()->rowCount() > 0) {
                    ctrl.removeTask(false, 0);
                }

                ctrl.addNewTask(QStringLiteral("Task 0"));
                ctrl.addNewTask(QStringLiteral("Task 1"));
                ctrl.addNewTask(QStringLiteral("Task 2"));

                ctrl.setActiveTodoRow(2); // Select Task 2
                QCOMPARE(ctrl.activeTodoRow(), 2);
                QCOMPARE(ctrl.timer()->activeTaskDescription(), QStringLiteral("Task 2"));

                // Move Task 0 to Row 1
                ctrl.moveTaskRow(false, 0, 1);
                // Active task was at index 2, still at index 2
                QCOMPARE(ctrl.activeTodoRow(), 2);
                QCOMPARE(ctrl.timer()->activeTaskDescription(), QStringLiteral("Task 2"));

                // Move Task 2 to Row 0
                ctrl.moveTaskRow(false, 2, 0);
                QCOMPARE(ctrl.activeTodoRow(), 0);
                QCOMPARE(ctrl.timer()->activeTaskDescription(), QStringLiteral("Task 2"));

                // Delete Task 1 (which is at index 1, after active task)
                ctrl.removeTask(false, 1);
                QCOMPARE(ctrl.activeTodoRow(), 0);
                QCOMPARE(ctrl.timer()->activeTaskDescription(), QStringLiteral("Task 2"));

                // Create a task at index 0 (prepend) or move row 1 before row 0
                ctrl.moveTaskRow(false, 1, 0);
                // Task 2 moved to row 1!
                QCOMPARE(ctrl.activeTodoRow(), 1);
                QCOMPARE(ctrl.timer()->activeTaskDescription(), QStringLiteral("Task 2"));
            }
            DatabaseManager::instance().close();
            QFile::remove(testDb);
        }

        // 5. Multi-list activity CSV routing
        {
            const QString testDb = m_testSandbox.filePath(QStringLiteral("multilist_csv.db"));
            const QString csvA = m_testSandbox.filePath(QStringLiteral("listA_activity.csv"));
            const QString csvB = m_testSandbox.filePath(QStringLiteral("listB_activity.csv"));
            QFile::remove(testDb);
            QFile::remove(csvA);
            QFile::remove(csvB);

            {
                AppController ctrl(QString(), testDb);
                const QString listA = ctrl.listManager()->addList(QStringLiteral("List A"));
                const QString listB = ctrl.listManager()->addList(QStringLiteral("List B"));

                QVariantMap cfgA = ctrl.listManager()->getListConfig(listA);
                cfgA[QStringLiteral("activityLogPath")] = csvA;
                ctrl.listManager()->saveListConfig(cfgA);

                QVariantMap cfgB = ctrl.listManager()->getListConfig(listB);
                cfgB[QStringLiteral("activityLogPath")] = csvB;
                ctrl.listManager()->saveListConfig(cfgB);

                // Add task in List B
                ctrl.selectListById(listB);
                ctrl.addNewTask(QStringLiteral("Task in List B"));
                ctrl.setActiveTodoRow(0);

                // Switch to All Lists view
                ctrl.showAllLists();
                for (int r = 0; r < ctrl.todoProxyModel()->rowCount(); ++r) {
                    if (ctrl.todoProxyModel()->data(ctrl.todoProxyModel()->index(r, 0), TaskStoreModel::DescriptionRole).toString().contains(QStringLiteral("Task in List B"))) {
                        ctrl.setActiveTodoRow(r);
                        break;
                    }
                }
                // Trigger timer stop
                ctrl.timer()->start();
                QThread::msleep(1050);
                ctrl.timer()->stop();

                // Check that activity was written to csvB, not csvA!
                QVERIFY(QFile::exists(csvB));
                QFile f(csvB);
                QVERIFY(f.open(QIODevice::ReadOnly | QIODevice::Text));
                const QString content = QString::fromUtf8(f.readAll());
                f.close();
                QVERIFY(content.contains(QStringLiteral("Task in List B")));
                QVERIFY(!QFile::exists(csvA));
            }

            DatabaseManager::instance().close();
            QFile::remove(testDb);
            QFile::remove(csvA);
            QFile::remove(csvB);
        }
    }

    void testTaskTimerSwitchingAndDatabaseAtomicity() {
        // 1. isDatabaseReady check
        {
            AppController invalidCtrl(QString(), QStringLiteral("/proc/gofi-review-blocked/db.sqlite"));
            QVERIFY(!invalidCtrl.isDatabaseReady());
        }

        const QString testDb = m_testSandbox.filePath(QStringLiteral("gofi-timer-switch-test.db"));
        QFile::remove(testDb);

        {
            AppController ctrl(QString(), testDb);
            QVERIFY(ctrl.isDatabaseReady());

            const QString listId = ctrl.listManager()->addList(QStringLiteral("Timer Switch List"));
            ctrl.selectListById(listId);

            // Remove any default tasks created by addDefaultsIfEmpty
            while (ctrl.todoProxyModel()->rowCount() > 0) {
                ctrl.removeTask(false, 0);
            }

            ctrl.addNewTask(QStringLiteral("Task Alpha"));
            ctrl.addNewTask(QStringLiteral("Task Beta"));
            QCOMPARE(ctrl.todoProxyModel()->rowCount(), 2);

            // Select Task Alpha (row 0) and start timer
            ctrl.setActiveTodoRow(0);
            QCOMPARE(ctrl.activeTodoRow(), 0);
            ctrl.timer()->start();
            QVERIFY(ctrl.timer()->isRunning());
            QThread::msleep(1050);

            // Switch to Task Beta (row 1) while timer is running
            ctrl.setActiveTodoRow(1);
            QCOMPARE(ctrl.activeTodoRow(), 1);
            QVERIFY(!ctrl.timer()->isRunning());

            // Task Alpha (row 0) must have recorded >= 1 second
            const uint alphaSeconds = ctrl.todoProxyModel()->data(
                ctrl.todoProxyModel()->index(0, 0), TaskStoreModel::TimerValueRole
            ).toUInt();
            QVERIFY(alphaSeconds >= 1);

            // Task Beta (row 1) must still have 0 seconds (time of Task Alpha not leaked to Task Beta)
            const uint betaSeconds = ctrl.todoProxyModel()->data(
                ctrl.todoProxyModel()->index(1, 0), TaskStoreModel::TimerValueRole
            ).toUInt();
            QCOMPARE(betaSeconds, 0u);

            // 2. DatabaseManager batch ordering transaction atomicity with failure & rollback verification
            DatabaseManager& db = DatabaseManager::instance();
            ctrl.addNewTask(QStringLiteral("Task Gamma"));
            QCOMPARE(ctrl.todoProxyModel()->rowCount(), 3);

            QVector<TxtTask> initialTasks = db.loadTasks(listId, false);
            QCOMPARE(initialTasks.size(), 3);

            const QSqlDatabase testDbConn = QSqlDatabase::database(QStringLiteral("gofi_sqlite_conn"));
            QSqlQuery initialQuery(testDbConn);
            initialQuery.exec(QStringLiteral("SELECT id, sort_order FROM tasks WHERE list_id = '") + listId + QStringLiteral("' ORDER BY id ASC"));
            QMap<qint64, int> originalOrders;
            while (initialQuery.next()) {
                originalOrders[initialQuery.value(0).toLongLong()] = initialQuery.value(1).toInt();
            }

            // Invert the tasks order
            QVector<TxtTask> reversedTasks = { initialTasks[2], initialTasks[1], initialTasks[0] };

            // Create a trigger that fails when sort_order = 1
            QSqlQuery triggerQuery(testDbConn);
            QVERIFY(triggerQuery.exec(QStringLiteral(
                "CREATE TRIGGER test_abort_sort_order BEFORE UPDATE OF sort_order ON tasks "
                "WHEN NEW.sort_order = 1 "
                "BEGIN SELECT RAISE(ABORT, 'Simulated batch failure on second item'); END;"
            )));

            // Attempt batch update - must fail and rollback!
            const bool batchResult = db.replaceListTasksOrders(listId, false, reversedTasks);
            QVERIFY(!batchResult);

            // Verify that sort_order for all tasks is STILL their original value (item 0 rolled back!)
            QSqlQuery checkQuery(testDbConn);
            checkQuery.exec(QStringLiteral("SELECT id, sort_order FROM tasks WHERE list_id = '") + listId + QStringLiteral("' ORDER BY id ASC"));
            while (checkQuery.next()) {
                const qint64 id = checkQuery.value(0).toLongLong();
                const int sortOrder = checkQuery.value(1).toInt();
                QCOMPARE(sortOrder, originalOrders[id]);
            }

            // Drop trigger and verify success
            triggerQuery.exec(QStringLiteral("DROP TRIGGER test_abort_sort_order"));
            QVERIFY(db.replaceListTasksOrders(listId, false, reversedTasks));

            // 3. Regression: Active task completed via toggleTaskDone while timer is running
            ctrl.addNewTask(QStringLiteral("Task Delta"));
            int deltaRow = -1;
            for (int r = 0; r < ctrl.todoProxyModel()->rowCount(); ++r) {
                if (ctrl.todoProxyModel()->data(ctrl.todoProxyModel()->index(r, 0), TaskStoreModel::DescriptionRole).toString() == QStringLiteral("Task Delta")) {
                    deltaRow = r;
                    break;
                }
            }
            QVERIFY(deltaRow >= 0);
            ctrl.setActiveTodoRow(deltaRow);
            ctrl.timer()->start();
            QVERIFY(ctrl.timer()->isRunning());
            QThread::msleep(1050);

            // Toggle done while timer running
            ctrl.toggleTaskDone(false, deltaRow);
            QVERIFY(!ctrl.timer()->isRunning());

            // Task Delta in doneModel must have >= 1 second
            bool deltaFoundInDone = false;
            for (int r = 0; r < ctrl.doneProxyModel()->rowCount(); ++r) {
                const QString d = ctrl.doneProxyModel()->data(ctrl.doneProxyModel()->index(r, 0), TaskStoreModel::DescriptionRole).toString();
                if (d == QStringLiteral("Task Delta")) {
                    const uint secs = ctrl.doneProxyModel()->data(ctrl.doneProxyModel()->index(r, 0), TaskStoreModel::TimerValueRole).toUInt();
                    QVERIFY(secs >= 1);
                    deltaFoundInDone = true;
                    break;
                }
            }
            QVERIFY(deltaFoundInDone);

            // Remaining active task in todoModel must NOT have received Delta's time
            if (ctrl.activeTodoRow() >= 0 && ctrl.activeTodoRow() < ctrl.todoProxyModel()->rowCount()) {
                const QString activeDesc = ctrl.todoProxyModel()->data(ctrl.todoProxyModel()->index(ctrl.activeTodoRow(), 0), TaskStoreModel::DescriptionRole).toString();
                if (activeDesc != QStringLiteral("Task Alpha")) {
                    const uint currentSecs = ctrl.todoProxyModel()->data(ctrl.todoProxyModel()->index(ctrl.activeTodoRow(), 0), TaskStoreModel::TimerValueRole).toUInt();
                    QCOMPARE(currentSecs, 0u);
                }
            }

            // 4. Regression: Active task removed via removeTask while timer is running
            ctrl.addNewTask(QStringLiteral("Task Epsilon"));
            ctrl.addNewTask(QStringLiteral("Task Zeta"));
            int epsRow = -1;
            for (int r = 0; r < ctrl.todoProxyModel()->rowCount(); ++r) {
                if (ctrl.todoProxyModel()->data(ctrl.todoProxyModel()->index(r, 0), TaskStoreModel::DescriptionRole).toString() == QStringLiteral("Task Epsilon")) {
                    epsRow = r;
                    break;
                }
            }
            QVERIFY(epsRow >= 0);
            ctrl.setActiveTodoRow(epsRow);
            ctrl.timer()->start();
            QVERIFY(ctrl.timer()->isRunning());
            QThread::msleep(1050);

            int deleteDatabaseErrorCount = 0;
            const QMetaObject::Connection deleteErrorConnection = QObject::connect(
                &ctrl, &AppController::databaseError, [&deleteDatabaseErrorCount](const QString&) {
                    ++deleteDatabaseErrorCount;
                });
            ctrl.removeTask(false, epsRow);
            QVERIFY(!ctrl.timer()->isRunning());
            QCOMPARE(deleteDatabaseErrorCount, 0);
            QObject::disconnect(deleteErrorConnection);

            // Verify Task Zeta has 0 seconds
            for (int r = 0; r < ctrl.todoProxyModel()->rowCount(); ++r) {
                if (ctrl.todoProxyModel()->data(ctrl.todoProxyModel()->index(r, 0), TaskStoreModel::DescriptionRole).toString() == QStringLiteral("Task Zeta")) {
                    const uint zSecs = ctrl.todoProxyModel()->data(ctrl.todoProxyModel()->index(r, 0), TaskStoreModel::TimerValueRole).toUInt();
                    QCOMPARE(zSecs, 0u);
                    break;
                }
            }

            // 5. Regression: Deleting the very last task while timer is running
            while (ctrl.todoProxyModel()->rowCount() > 1) {
                ctrl.removeTask(false, 0);
            }
            QCOMPARE(ctrl.todoProxyModel()->rowCount(), 1);
            ctrl.setActiveTodoRow(0);
            ctrl.timer()->start();
            QVERIFY(ctrl.timer()->isRunning());
            QThread::msleep(1050);

            ctrl.removeTask(false, 0);
            QCOMPARE(ctrl.todoProxyModel()->rowCount(), 0);
            QCOMPARE(ctrl.activeTodoRow(), -1);
            QVERIFY(!ctrl.timer()->isRunning());
        }

        DatabaseManager::instance().close();
        QFile::remove(testDb);
    }

    void testDatabaseErrorHandlingAndNonFinalStatusTimer() {
        const QString testDb = m_testSandbox.filePath(QStringLiteral("gofi-dberr-test.db"));
        QFile::remove(testDb);

        {
            AppController ctrl(QString(), testDb);
            const QSqlDatabase dbConn = QSqlDatabase::database(QStringLiteral("gofi_sqlite_conn"));

            // 1. Non-final status change does NOT stop timer
            const QString listId = ctrl.listManager()->addList(QStringLiteral("Status Timer List"));
            ctrl.selectListById(listId);
            while (ctrl.todoProxyModel()->rowCount() > 0) {
                ctrl.removeTask(false, 0);
            }
            ctrl.addNewTask(QStringLiteral("Work in progress task"));
            ctrl.setActiveTodoRow(0);
            ctrl.timer()->start();
            QVERIFY(ctrl.timer()->isRunning());

            // Change to 'in_progress' - timer must CONTINUE running
            ctrl.changeTaskStatus(false, 0, QStringLiteral("in_progress"));
            QVERIFY(ctrl.timer()->isRunning());

            // Setting same status again - timer must CONTINUE running
            ctrl.changeTaskStatus(false, 0, QStringLiteral("in_progress"));
            QVERIFY(ctrl.timer()->isRunning());

            // Only completing to 'done' stops the timer
            ctrl.changeTaskStatus(false, 0, QStringLiteral("done"));
            QVERIFY(!ctrl.timer()->isRunning());

            // 2. addList database failure handling
            QSqlQuery trig(dbConn);
            QVERIFY(trig.exec(QStringLiteral(
                "CREATE TRIGGER test_fail_add_list BEFORE INSERT ON lists "
                "BEGIN SELECT RAISE(ABORT, 'Simulated addList error'); END;"
            )));

            bool errReceived = false;
            QObject errReceivedScope;  // ends the connection before errReceived goes out of scope
            QObject::connect(&ctrl, &AppController::databaseError, &errReceivedScope, [&errReceived](const QString&) {
                errReceived = true;
            });

            const QString failedId = ctrl.listManager()->addList(QStringLiteral("Will Fail"));
            QVERIFY(failedId.isEmpty());
            QVERIFY(errReceived);
            trig.exec(QStringLiteral("DROP TRIGGER test_fail_add_list"));

            // 3. clearDoneList database failure handling
            QVERIFY(ctrl.doneProxyModel()->rowCount() > 0);
            const int doneCountBefore = ctrl.doneProxyModel()->rowCount();
            QVERIFY(trig.exec(QStringLiteral(
                "CREATE TRIGGER test_fail_clear_done BEFORE DELETE ON tasks "
                "BEGIN SELECT RAISE(ABORT, 'Simulated clearDone error'); END;"
            )));

            errReceived = false;
            ctrl.clearDoneTasks();
            QVERIFY(errReceived);
            // Done tasks must NOT be cleared from UI when database delete failed
            QCOMPARE(ctrl.doneProxyModel()->rowCount(), doneCountBefore);
            trig.exec(QStringLiteral("DROP TRIGGER test_fail_clear_done"));

            // Now clean clear succeeds
            ctrl.clearDoneTasks();
            QCOMPARE(ctrl.doneProxyModel()->rowCount(), 0);

            // 4. Remote sync write error stops reconciliation and reports syncFailed
            TodoListEntry entry = ctrl.listManager()->entry(ctrl.listManager()->indexOfId(listId));
            QVector<RemoteIssueItem> items;
            RemoteIssueItem it;
            it.key = QStringLiteral("ERR-1");
            it.description = QStringLiteral("Sync error task");
            items.append(it);

            QVERIFY(trig.exec(QStringLiteral(
                "CREATE TRIGGER test_fail_upsert BEFORE INSERT ON tasks "
                "BEGIN SELECT RAISE(ABORT, 'Simulated upsert error'); END;"
            )));

            bool syncFailedCalled = false;
            QObject::connect(ctrl.issueTracker(), &IssueTrackerService::syncFailed, [&syncFailedCalled](const QString&, const QString&) {
                syncFailedCalled = true;
            });

            ctrl.issueTracker()->processSyncedItems(entry, items, QStringLiteral("Jira"), false, false, false);
            QVERIFY(syncFailedCalled);
            trig.exec(QStringLiteral("DROP TRIGGER test_fail_upsert"));
        }

        DatabaseManager::instance().close();
        QFile::remove(testDb);
    }

    void testTaskTimerNoDoubleCountingOnFlush() {
        SettingsManager settings;
        TaskTimer timer(&settings);
        timer.setActiveTask(QStringLiteral("Test Task"), 0, 3600);
        timer.start();
        QVERIFY(timer.isRunning());
        QTest::qWait(1100);
        const uint flushedSec = timer.flushActiveTaskSeconds();
        QCOMPARE(flushedSec, 1u);
        QTest::qWait(300);
        timer.stop();
        QCOMPARE(timer.activeTaskTimerValue(), 1u);
    }

    // KB-56: TaskTimer::skipIteration() is used both for the natural end of an iteration
    // (updateState when the time is up) and for the "Skip" button ("Skip to the break").
    // It always emits timerFinished(m_breakActive) first, so skipping a work session after a
    // minute is treated exactly like finishing it: AppController sets
    // m_lastSessionCompletedPomodoro and logs the session with is_pomodoro_completed = 1
    // (inflating "completed pomodoros" in the dashboard and reports), and SystemHookService
    // runs the pomodoro_completed hook.
    void testSkippedWorkSessionIsNotACompletedPomodoro() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb56.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);
        controller.addNewTask(QStringLiteral("KB56 skipped task"));
        bool selected = false;
        for (int r = 0; r < 200 && !selected; ++r) {
            controller.setActiveTodoRow(r);
            selected = controller.timer()->activeTaskDescription().contains(QStringLiteral("KB56"));
        }
        QVERIFY(selected);
        QVERIFY(!controller.timer()->isBreakActive());
        QSignalSpy finishedSpy(controller.timer(), &TaskTimer::timerFinished);

        controller.timer()->start();
        QTest::qWait(1600);
        QVERIFY(controller.timer()->remainingSeconds() > 60); // far from the natural end
        controller.timer()->skipIteration();                   // user presses "Skip"
        controller.timer()->stop();

        bool loggedAsCompleted = false;
        bool logged = false;
        for (const ActivityRecord& r : DatabaseManager::instance().loadActivityLogs()) {
            if (r.taskDescription.contains(QStringLiteral("KB56"))) {
                logged = true;
                loggedAsCompleted = loggedAsCompleted || r.isPomodoroCompleted;
            }
        }
        QVERIFY(logged);
        QVERIFY(!loggedAsCompleted);
        QCOMPARE(finishedSpy.count(), 0);
        DatabaseManager::instance().close();
        QFile::remove(dbPath);
    }

    // KB-59: saving the properties of the current list (TxtListEditDialog::onAccepted ->
    // ListManagerModel::saveListConfig + AppController::selectListById) runs the full list
    // selection again: ListManagerModel emits listUpdated, AppController's handler calls
    // selectListById(id), and the dialog calls it a second time. selectListById ends with
    // setActiveTodoRow(0), which stops a running work session and makes the first task active.
    // So editing anything (name, CSV log path, "Record creation date", a mapping) while the
    // timer runs on another task silently ends the session and switches the timed task.
    // KB-1 avoided exactly this side effect for updateListStatusMapping only.
    void testEditingCurrentListKeepsRunningTimerTask() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb59.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);
        const QString listId = controller.listManager()->addList(QStringLiteral("KB59 list"));
        QVERIFY(!listId.isEmpty());
        controller.selectListById(listId);
        controller.addNewTask(QStringLiteral("KB59 first"));
        controller.addNewTask(QStringLiteral("KB59 second"));
        bool selected = false;
        for (int r = 0; r < 10 && !selected; ++r) {
            controller.setActiveTodoRow(r);
            selected = controller.timer()->activeTaskDescription().contains(QStringLiteral("KB59 second"));
        }
        QVERIFY(selected);
        controller.timer()->start();
        QVERIFY(controller.timer()->isRunning());

        // Exactly what TxtListEditDialog::onAccepted does after the user edits one field.
        QVariantMap cfg = controller.listManager()->getListConfig(listId);
        cfg.insert(QStringLiteral("addCreationDates"), !cfg.value(QStringLiteral("addCreationDates")).toBool());
        QVERIFY(controller.listManager()->validateAndCheckConflicts(cfg).value(QStringLiteral("valid")).toBool());
        const QString savedId = controller.listManager()->saveListConfig(cfg, QStringLiteral("keep"));
        QCOMPARE(savedId, listId);
        controller.selectListById(savedId);

        const bool running = controller.timer()->isRunning();
        const QString activeTask = controller.timer()->activeTaskDescription();
        controller.timer()->stop();
        QVERIFY(running);
        QVERIFY2(activeTask.contains(QStringLiteral("KB59 second")), qPrintable(activeTask));
        DatabaseManager::instance().close();
        QFile::remove(dbPath);
    }

    // KB-67: AppController::selectListById always calls TaskTimer::setListTimerOverrides, which
    // sets m_iteration = 0, also when the list being "selected" is already the current one -
    // clicking it again in the overview, saving its properties (listUpdated), or any other
    // re-selection. In Pomodoro mode m_iteration is the position in the work/break cycle, so
    // every such re-selection restarts the cycle: the long break after N pomodoros is
    // postponed (or never reached for a user who often re-opens the list).
    void testReselectingCurrentListKeepsPomodoroCycle() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb67.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);
        SettingsManager* settings = controller.settings();
        const int oldMode = settings->timerMode();
        const int oldPeriod = settings->pomodoroPeriod();
        const int oldTask = settings->taskDuration();
        const int oldBreak = settings->breakDuration();
        const int oldLong = settings->longBreakDuration();
        const bool oldResume = settings->resumeTasksAfterBreak();
        settings->setTaskDuration(1500);
        settings->setBreakDuration(300);
        settings->setLongBreakDuration(900);
        settings->setPomodoroPeriod(2);   // work, short break, work, LONG break
        settings->setTimerMode(1);        // Pomodoro
        settings->setResumeTasksAfterBreak(false);

        const QString listId = controller.listManager()->addList(QStringLiteral("KB67 list"));
        controller.selectListById(listId);
        controller.addNewTask(QStringLiteral("KB67 task"));
        controller.setActiveTodoRow(0);
        QVERIFY(controller.timer()->hasActiveTask());

        TaskTimer* timer = controller.timer();
        timer->skipIteration();                 // pomodoro 1 -> short break (starts)
        QVERIFY(timer->isBreakActive());
        QVERIFY(qAbs(int(timer->remainingSeconds()) - 300) <= 2);
        timer->skipIteration();                 // short break -> pomodoro 2
        QVERIFY(!timer->isBreakActive());
        timer->stop();

        controller.selectListById(listId);      // user clicks the current list again
        timer->skipIteration();                 // pomodoro 2 -> should be the LONG break
        QVERIFY(timer->isBreakActive());
        const int breakSec = int(timer->remainingSeconds());
        timer->stop();

        settings->setTimerMode(oldMode);
        settings->setPomodoroPeriod(oldPeriod);
        settings->setTaskDuration(oldTask);
        settings->setBreakDuration(oldBreak);
        settings->setLongBreakDuration(oldLong);
        settings->setResumeTasksAfterBreak(oldResume);

        QVERIFY2(qAbs(breakSec - 900) <= 2, qPrintable(QString::number(breakSec)));
        DatabaseManager::instance().close();
        QFile::remove(dbPath);
    }
};

QTEST_MAIN(TestTimer)
#include "tst_timer.moc"
