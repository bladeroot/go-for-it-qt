// Tasks, lists, filters, views and the task models.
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

class TestCore : public QObject {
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

    void testParseTodoTxtFullLine() {
        const QString line = QStringLiteral("x (B) 2026-11-05 2026-11-01 Write unit tests +GoForItQt @coding timer:1h-15m-30s duration:2h");
        TxtTask task = TxtTask::fromTodoTxt(line, false);

        QVERIFY(task.isValid());
        QVERIFY(task.isDone());
        QCOMPARE(task.priority(), static_cast<quint8>(1)); // 'B' -> 1
        QCOMPARE(task.priorityString(), QStringLiteral("(B)"));
        QCOMPARE(task.completionDate(), QDate(2026, 11, 5));
        QCOMPARE(task.creationDate(), QDate(2026, 11, 1));
        QCOMPARE(task.description(), QStringLiteral("Write unit tests +GoForItQt @coding"));
        QCOMPARE(task.timerValue(), 4530U);
        QCOMPARE(task.duration(), 7200U);
        QCOMPARE(task.toTodoTxt(true), line);
    }

    // KB-29: duration components that do not fit in quint32 seconds must remain
    // ordinary text. Silently wrapping them produces an unrelated, plausible
    // timer value and removes the user's original token from the description.
    void testDurationTokensRejectArithmeticOverflow() {
        const QString hugeHours = QStringLiteral("1193047h");
        const TxtTask durationTask = TxtTask::fromSimpleTxt(
            QStringLiteral("Estimate duration:") + hugeHours, false, false);
        const TxtTask timerTask = TxtTask::fromTodoTxt(
            QStringLiteral("Track timer:") + hugeHours, false);

        const bool durationRejected = durationTask.duration() == 0
            && durationTask.description().contains(QStringLiteral("duration:") + hugeHours);
        const bool timerRejected = timerTask.timerValue() == 0
            && timerTask.description().contains(QStringLiteral("timer:") + hugeHours);

        QVERIFY(durationRejected && timerRejected);
    }

    void testSimpleTxtAndComparison() {
        TxtTask tA = TxtTask::fromSimpleTxt(QStringLiteral("(A) Urgent task @work duration:25m"), false, false);
        TxtTask tC = TxtTask::fromSimpleTxt(QStringLiteral("(C) Later task +home"), false, false);
        TxtTask tNone = TxtTask::fromSimpleTxt(QStringLiteral("Unprioritized task"), false, false);

        QCOMPARE(tA.priority(), static_cast<quint8>(0));
        QCOMPARE(tA.duration(), 1500U);
        QVERIFY(tA.compare(tC) < 0);
        QVERIFY(tC.compare(tNone) < 0);
    }

    void testFilterProxyModelAndPriorityConstraints() {
        TaskStoreModel store(false);
        store.appendTask(TxtTask::fromSimpleTxt(QStringLiteral("(A) Fix bug +GoForIt @desk"), false, false));
        store.appendTask(TxtTask::fromSimpleTxt(QStringLiteral("(C) Buy groceries @market"), false, false));
        store.appendTask(TxtTask::fromSimpleTxt(QStringLiteral("Read book @home"), false, false));

        TaskFilterProxyModel proxy;
        proxy.setSourceModel(&store);
        QCOMPARE(proxy.rowCount(), 3);

        proxy.setFilterQuery(QStringLiteral("+goforit"));
        QCOMPARE(proxy.rowCount(), 1);
        QCOMPARE(proxy.data(proxy.index(0, 0), TaskStoreModel::DescriptionRole).toString(),
                 QStringLiteral("Fix bug +GoForIt @desk"));

        proxy.setFilterQuery(QStringLiteral("priority:a"));
        QCOMPARE(proxy.rowCount(), 1);

        proxy.setFilterQuery(QStringLiteral("priority:a-c"));
        QCOMPARE(proxy.rowCount(), 2);
    }

    void testAppControllerAndSqlitePersistence() {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        const QString dbPath = tempDir.filePath(QStringLiteral("test_goforit.db"));
        const QString csvPath = tempDir.filePath(QStringLiteral("activity.csv"));

        QString listId;
        int initialCount = 0;
        {
            AppController ctrl(csvPath, dbPath);
            listId = ctrl.listManager()->addList(QStringLiteral("SQLiteTestList"));
            ctrl.selectListById(listId);
            QCOMPARE(ctrl.currentListId(), listId);

            initialCount = ctrl.todoProxyModel()->rowCount();
            ctrl.addNewTask(QStringLiteral("(A) Port Go-For-It to SQLite +QtPort @dev duration:30m"));
            QCOMPARE(ctrl.todoProxyModel()->rowCount(), initialCount + 1);

            // Move task row and persist sort_order in SQLite
            ctrl.setActiveTodoRow(0);
            ctrl.moveActiveTaskByOffset(1);
            QCOMPARE(ctrl.activeTodoRow(), 1);

            QVERIFY(ctrl.timer()->hasActiveTask());
            ctrl.markActiveTaskDone();
            QCOMPARE(ctrl.todoProxyModel()->rowCount(), initialCount);
            QCOMPARE(ctrl.doneProxyModel()->rowCount(), 1);
        }

        // Verify persistence by reloading from the same SQLite database
        const QVector<TxtTask> reloadedTodo = DatabaseManager::instance().loadTasks(listId, false);
        const QVector<TxtTask> reloadedDone = DatabaseManager::instance().loadTasks(listId, true);
        QCOMPARE(reloadedTodo.size(), initialCount);
        QCOMPARE(reloadedDone.size(), 1);
    }

    void testMultiListDatabaseLoading() {
        DatabaseManager& db = DatabaseManager::instance();
        db.initialize(QStringLiteral(":memory:"));

        TodoListEntry l1;
        l1.id = QStringLiteral("list_gh");
        l1.name = QStringLiteral("GitHub Repo");
        l1.provider = QStringLiteral("GitHub");
        db.saveList(l1, 0);

        TodoListEntry l2;
        l2.id = QStringLiteral("list_local");
        l2.name = QStringLiteral("Personal");
        l2.provider = QStringLiteral("SQLite");
        db.saveList(l2, 1);

        TxtTask t1 = TxtTask::fromSimpleTxt(QStringLiteral("PR#1 Fix bug"), false, false);
        db.insertTask(l1.id, t1, 0);

        TxtTask t2 = TxtTask::fromSimpleTxt(QStringLiteral("Buy milk"), false, false);
        db.insertTask(l2.id, t2, 0);

        // Load specific list
        const QVector<TxtTask> ghTasks = db.loadTasks(l1.id, false);
        QCOMPARE(ghTasks.size(), 1);
        QCOMPARE(ghTasks[0].listName(), QStringLiteral("GitHub Repo"));
        QCOMPARE(ghTasks[0].listProvider(), QStringLiteral("GitHub"));

        // Load multiple lists
        const QVector<TxtTask> bothTasks = db.loadTasks(QStringList{l1.id, l2.id}, false);
        QCOMPARE(bothTasks.size(), 2);

        // Load all lists with "__ALL__"
        const QVector<TxtTask> allTasks = db.loadTasks(QStringList{QStringLiteral("__ALL__")}, false);
        QCOMPARE(allTasks.size(), 2);
    }

    void testUnviewedAndTotalCounters() {
        TaskStoreModel store(false);
        TxtTask t1 = TxtTask::fromSimpleTxt(QStringLiteral("Task 1"), false, false);
        t1.setViewed(false);
        t1.setStatus(QStringLiteral("todo"));

        TxtTask t2 = TxtTask::fromSimpleTxt(QStringLiteral("Task 2"), false, false);
        t2.setViewed(true);
        t2.setStatus(QStringLiteral("todo"));

        TxtTask t3 = TxtTask::fromSimpleTxt(QStringLiteral("Task 3"), false, false);
        t3.setViewed(false);
        t3.setStatus(QStringLiteral("in_progress")); // not "todo" status

        store.appendTask(t1);
        store.appendTask(t2);
        store.appendTask(t3);

        QCOMPARE(store.totalTodoCount(), 2);    // t1 and t2
        QCOMPARE(store.unviewedTodoCount(), 1); // only t1

        store.markTaskViewed(0);
        QCOMPARE(store.unviewedTodoCount(), 0);
        QCOMPARE(store.totalTodoCount(), 2);
    }

    void testDueDatesAndSmartFilters() {
        const QDate refDate(2026, 11, 7);
        const QDate yesterday = refDate.addDays(-1);
        const QDate inThreeDays = refDate.addDays(3);
        const QDate nextMonth = refDate.addMonths(1);

        TxtTask taskOverdue = TxtTask::fromSimpleTxt(
            QStringLiteral("Fix critical bug due:%1 +security").arg(yesterday.toString(Qt::ISODate)), false, false
        );
        QVERIFY(taskOverdue.dueDate().isValid());
        QCOMPARE(taskOverdue.dueDate(), yesterday);
        QVERIFY(taskOverdue.isOverdue(refDate));
        QVERIFY(!taskOverdue.isDueToday(refDate));
        QVERIFY(!taskOverdue.isDueThisWeek(refDate));

        TxtTask taskToday = TxtTask::fromSimpleTxt(
            QStringLiteral("Ship release v2 due:%1 @release").arg(refDate.toString(Qt::ISODate)), false, false
        );
        QVERIFY(taskToday.dueDate().isValid());
        QCOMPARE(taskToday.dueDate(), refDate);
        QVERIFY(!taskToday.isOverdue(refDate));
        QVERIFY(taskToday.isDueToday(refDate));
        QVERIFY(taskToday.isDueThisWeek(refDate));

        TxtTask taskWeek = TxtTask::fromSimpleTxt(
            QStringLiteral("Weekly meeting due:%1 +sync").arg(inThreeDays.toString(Qt::ISODate)), false, false
        );
        QVERIFY(taskWeek.dueDate().isValid());
        QVERIFY(!taskWeek.isOverdue(refDate));
        QVERIFY(!taskWeek.isDueToday(refDate));
        QVERIFY(taskWeek.isDueThisWeek(refDate));

        TxtTask taskFar = TxtTask::fromSimpleTxt(
            QStringLiteral("Future planning due:%1").arg(nextMonth.toString(Qt::ISODate)), false, false
        );
        QVERIFY(taskFar.dueDate().isValid());
        QVERIFY(!taskFar.isOverdue(refDate));
        QVERIFY(!taskFar.isDueToday(refDate));
        QVERIFY(!taskFar.isDueThisWeek(refDate));

        // Model & Proxy filtering tests
        TaskStoreModel model;
        model.appendTask(taskOverdue);
        model.appendTask(taskToday);
        model.appendTask(taskWeek);
        model.appendTask(taskFar);
        QCOMPARE(model.rowCount(), 4);

        TaskFilterProxyModel proxy;
        proxy.setReferenceDate(refDate);
        proxy.setSourceModel(&model);
        QCOMPARE(proxy.rowCount(), 4);

        // Filter: overdue
        proxy.setDueFilter(QStringLiteral("overdue"));
        QCOMPARE(proxy.rowCount(), 1);
        QCOMPARE(proxy.data(proxy.index(0, 0), TaskStoreModel::DueDateStringRole).toString(), yesterday.toString(Qt::ISODate));

        // Filter: today
        proxy.setDueFilter(QStringLiteral("today"));
        QCOMPARE(proxy.rowCount(), 1);
        QCOMPARE(proxy.data(proxy.index(0, 0), TaskStoreModel::DueDateStringRole).toString(), refDate.toString(Qt::ISODate));

        // Filter: week
        proxy.setDueFilter(QStringLiteral("week"));
        QCOMPARE(proxy.rowCount(), 2); // today + inThreeDays

        // Reset filter
        proxy.setDueFilter(QString());
        QCOMPARE(proxy.rowCount(), 4);

        // Filter via query string "due:today"
        proxy.setFilterQuery(QStringLiteral("due:today"));
        QCOMPARE(proxy.rowCount(), 1);

        proxy.setFilterQuery(QStringLiteral("due:overdue"));
        QCOMPARE(proxy.rowCount(), 1);

        proxy.setFilterQuery(QStringLiteral("due:week"));
        QCOMPARE(proxy.rowCount(), 2);
    }

    void testListManagerModelEntryAtAndGet() {
        const QString testDb = m_testSandbox.filePath(QStringLiteral("test_list_mgr.db"));
        QFile::remove(testDb);

        AppController controller(QString(), testDb);
        ListManagerModel* mgr = controller.listManager();
        QVERIFY(mgr != nullptr);
        QVERIFY(mgr->rowCount() > 0);

        // Test Q_INVOKABLE entryAt and get returning QVariantMap for QML
        const QVariantMap entry0 = mgr->entryAt(0);
        QVERIFY(!entry0.isEmpty());
        QVERIFY(entry0.contains(QStringLiteral("id")));
        QVERIFY(entry0.contains(QStringLiteral("name")));
        QVERIFY(entry0.contains(QStringLiteral("provider")));
        QCOMPARE(entry0.value(QStringLiteral("provider")).toString(), QStringLiteral("SQLite"));

        const QVariantMap get0 = mgr->get(0);
        QCOMPARE(get0.value(QStringLiteral("id")).toString(), entry0.value(QStringLiteral("id")).toString());

        // Out of bounds check
        const QVariantMap outOfBounds = mgr->entryAt(999);
        QVERIFY(outOfBounds.isEmpty());

        // C++ entry() method check
        const TodoListEntry cppEntry = mgr->entry(0);
        QCOMPARE(cppEntry.id, entry0.value(QStringLiteral("id")).toString());

        QFile::remove(testDb);
    }

    // "All Trackers" (GUI menu and list page) shows every list that is not local, and only those.
    void testAllTrackersViewShowsOnlyTrackerLists() {
        const QString testDb = m_testSandbox.filePath(QStringLiteral("provider_views.db"));
        QFile::remove(testDb);
        DatabaseManager& db = DatabaseManager::instance();
        QVERIFY(db.initialize(testDb));
        const QList<QPair<QString, QString>> lists = {{QStringLiteral("local"), QStringLiteral("SQLite")},
                                                      {QStringLiteral("local2"), QStringLiteral("SQLite")},
                                                      {QStringLiteral("jira"), QStringLiteral("Jira")},
                                                      {QStringLiteral("gh"), QStringLiteral("GitHub")}};
        for (int i = 0; i < lists.size(); ++i) {
            TodoListEntry e;
            e.id = lists.at(i).first;
            e.name = lists.at(i).first;
            e.provider = lists.at(i).second;
            QVERIFY(db.saveList(e, i));
        }
        db.close();

        AppController controller(QString(), testDb);
        controller.showRemoteTrackerLists();
        QVERIFY(controller.isMultiListView());
        QStringList ids = controller.activeListIds();
        ids.sort();
        QCOMPARE(ids, QStringList({QStringLiteral("gh"), QStringLiteral("jira")}));

        controller.showProviderLists(QStringLiteral("SQLite"));
        ids = controller.activeListIds();
        ids.sort();
        QCOMPARE(ids, QStringList({QStringLiteral("local"), QStringLiteral("local2")}));

        controller.showProviderLists(QStringLiteral("Jira"));  // a single list is simply selected
        QVERIFY(!controller.isMultiListView());
    }

    void testMultiListOperationsAndCommentPreservation() {
        const QString testDb = m_testSandbox.filePath(QStringLiteral("multilist_test.db"));
        QFile::remove(testDb);
        DatabaseManager& db = DatabaseManager::instance();
        QVERIFY(db.initialize(testDb));

        TodoListEntry list1;
        list1.id = QStringLiteral("list1");
        list1.name = QStringLiteral("List One");
        QVERIFY(db.saveList(list1, 0));

        TodoListEntry list2;
        list2.id = QStringLiteral("list2");
        list2.name = QStringLiteral("List Two");
        QVERIFY(db.saveList(list2, 1));

        // Insert tasks in list1 and list2
        TxtTask t1 = TxtTask::fromSimpleTxt(QStringLiteral("Task 1 in List 1"), false, false);
        const qint64 id1 = db.insertTask(list1.id, t1, 0);
        QVERIFY(id1 >= 0);

        TxtTask t2 = TxtTask::fromSimpleTxt(QStringLiteral("x Done task in List 1"), false, false);
        t2.setDone(true);
        const qint64 id2 = db.insertTask(list1.id, t2, 1);
        QVERIFY(id2 >= 0);

        TxtTask t3 = TxtTask::fromSimpleTxt(QStringLiteral("x Done task in List 2"), false, false);
        t3.setDone(true);
        const qint64 id3 = db.insertTask(list2.id, t3, 0);
        QVERIFY(id3 >= 0);

        // Test multi-list clearDoneList via TaskManager
        TaskManager mgr;
        mgr.setActiveLists(QStringList{list1.id, list2.id});
        QCOMPARE(mgr.doneModel()->rowCount(), 2);
        mgr.clearDoneList();
        QCOMPARE(mgr.doneModel()->rowCount(), 0);

        // Verify done tasks were deleted in BOTH list1 and list2 in the database
        const auto remainingList1Done = db.loadTasks(list1.id, true);
        const auto remainingList2Done = db.loadTasks(list2.id, true);
        QCOMPARE(remainingList1Done.size(), 0);
        QCOMPARE(remainingList2Done.size(), 0);

        // But todo task in list1 remains
        const auto remainingList1Todo = db.loadTasks(list1.id, false);
        QCOMPARE(remainingList1Todo.size(), 1);

        // Test TaskManager::addNewTask failing safely when DB insertion fails (foreign key violation)
        TaskManager invalidDbMgr;
        invalidDbMgr.setActiveList(QStringLiteral("non_existent_list_id"));
        QSignalSpy errorSpy(&invalidDbMgr, &TaskManager::errorOccurred);
        invalidDbMgr.addNewTask(QStringLiteral("Phantom task"), false, false);
        QCOMPARE(invalidDbMgr.todoModel()->rowCount(), 0);
        QCOMPARE(errorSpy.count(), 1);

        // Test remote issue comments preservation
        QVariantList initialComments;
        initialComments.append(QVariantMap{
            {QStringLiteral("author"), QStringLiteral("Alice")},
            {QStringLiteral("body"), QStringLiteral("Initial comment")},
            {QStringLiteral("created"), QStringLiteral("2026-11-08T00:00:00Z")}
        });

        bool isNew = false;
        QString oldStatus;
        QVERIFY(db.upsertRemoteIssueTask(list1.id, QStringLiteral("TEST-100"), QStringLiteral("Test issue"),
                                         QStringLiteral("todo"), 2, 60, QStringLiteral("Details"),
                                         initialComments, &isNew, &oldStatus));
        QVERIFY(isNew);

        // Verify comments saved
        auto loadedTasks = db.loadTasks(list1.id, false);
        TxtTask savedTask;
        for (const auto& t : loadedTasks) {
            if (t.remoteKey() == QStringLiteral("TEST-100")) {
                savedTask = t;
                break;
            }
        }
        QVERIFY(savedTask.isValid());
        QCOMPARE(savedTask.comments().size(), 1);

        // Update task with empty comments (simulating issue list sync where comments are omitted)
        QVariantList emptyComments;
        QVERIFY(db.upsertRemoteIssueTask(list1.id, QStringLiteral("TEST-100"), QStringLiteral("Updated description"),
                                         QStringLiteral("todo"), 2, 120, QStringLiteral("Updated details"),
                                         emptyComments, &isNew, &oldStatus));
        QVERIFY(!isNew);

        // Verify existing comments were preserved
        loadedTasks = db.loadTasks(list1.id, false);
        for (const auto& t : loadedTasks) {
            if (t.remoteKey() == QStringLiteral("TEST-100")) {
                savedTask = t;
                break;
            }
        }
        QCOMPARE(savedTask.comments().size(), 1);
        QCOMPARE(savedTask.description(), QStringLiteral("Updated description"));
        QCOMPARE(savedTask.details(), QStringLiteral("Updated details"));

        // Verify unique constraint idx_tasks_list_remote_key prevents duplicates on raw insert
        TxtTask duplicateTask = TxtTask::fromSimpleTxt(QStringLiteral("Duplicate TEST-100"), false, false);
        duplicateTask.setRemoteKey(QStringLiteral("TEST-100"));
        const qint64 dupId = db.insertTask(list1.id, duplicateTask, 99);
        QCOMPARE(dupId, -1);

        // Test deduplication consolidating timer_seconds, duration_seconds, and worklog_synced_seconds
        {
            {
                QSqlDatabase testSqlDb = QSqlDatabase::database(QStringLiteral("gofi_sqlite_conn"));
                QSqlQuery q(testSqlDb);
                q.exec(QStringLiteral("DROP INDEX IF EXISTS idx_tasks_list_remote_key;"));
                q.exec(QStringLiteral(
                    "INSERT INTO tasks (list_id, description, done, status, priority, duration_seconds, timer_seconds, remote_key, worklog_synced_seconds) "
                    "VALUES ('list1', 'Dup Task 1', 0, 'todo', 2, 500, 1000, 'DEDUP-1', 400);"
                ));
                q.exec(QStringLiteral(
                    "INSERT INTO tasks (list_id, description, done, status, priority, duration_seconds, timer_seconds, remote_key, worklog_synced_seconds) "
                    "VALUES ('list1', 'Dup Task 2', 0, 'todo', 2, 1200, 4400, 'DEDUP-1', 600);"
                ));
            }

            // Re-initialize which runs consolidation and re-creates unique index
            db.close();
            QVERIFY(db.initialize(testDb));

            QSqlQuery qVerify(QSqlDatabase::database(QStringLiteral("gofi_sqlite_conn")));
            qVerify.prepare(QStringLiteral("SELECT count(*), timer_seconds, duration_seconds, worklog_synced_seconds FROM tasks WHERE list_id = 'list1' AND remote_key = 'DEDUP-1'"));
            QVERIFY(qVerify.exec() && qVerify.next());
            QCOMPARE(qVerify.value(0).toInt(), 1); // Only 1 survivor
            QCOMPARE(qVerify.value(1).toUInt(), 5400U); // 1000 + 4400 = 5400
            QCOMPARE(qVerify.value(2).toUInt(), 1200U); // max(500, 1200) = 1200
            QCOMPARE(qVerify.value(3).toUInt(), 1000U); // 400 + 600 = 1000
        }

        // Test GitHub sync without token and without repo fails cleanly
        {
            TodoListEntry ghList;
            ghList.id = QStringLiteral("gh_public");
            ghList.provider = QStringLiteral("GitHub");
            ghList.serverUrl = QStringLiteral("https://github.com");
            ghList.apiToken = QString();
            ghList.remoteQuery = QString();

            IssueTrackerService svc;
            QSignalSpy failSpy(&svc, &IssueTrackerService::syncFailed);
            svc.syncListIssues(ghList);
            QCOMPARE(failSpy.count(), 1);
        }

        db.close();
        QFile::remove(testDb);
    }

    void testAllListsClearDoneAndStatusSideEffectsSafety() {
        const QString testDb = m_testSandbox.filePath(QStringLiteral("gofi-alllists-safety-test.db"));
        QFile::remove(testDb);

        {
            AppController ctrl(QString(), testDb);
            const QSqlDatabase dbConn = QSqlDatabase::database(QStringLiteral("gofi_sqlite_conn"));

            // 1. "Clear Done" in All Lists (__ALL__) mode deletes done tasks across all lists
            const QString list1Id = ctrl.listManager()->addList(QStringLiteral("List 1"));
            const QString list2Id = ctrl.listManager()->addList(QStringLiteral("List 2"));
            QVERIFY(!list1Id.isEmpty() && !list2Id.isEmpty());

            ctrl.selectListById(list1Id);
            while (ctrl.todoProxyModel()->rowCount() > 0) {
                ctrl.removeTask(false, 0);
            }
            while (ctrl.doneProxyModel()->rowCount() > 0) {
                ctrl.removeTask(true, 0);
            }
            ctrl.addNewTask(QStringLiteral("Task 1 in List 1"));
            ctrl.toggleTaskDone(false, 0);

            ctrl.selectListById(list2Id);
            while (ctrl.todoProxyModel()->rowCount() > 0) {
                ctrl.removeTask(false, 0);
            }
            while (ctrl.doneProxyModel()->rowCount() > 0) {
                ctrl.removeTask(true, 0);
            }
            ctrl.addNewTask(QStringLiteral("Task 2 in List 2"));
            ctrl.toggleTaskDone(false, 0);

            // Directly verify SQLite has 2 completed tasks
            QSqlQuery countQ(QStringLiteral("SELECT COUNT(*) FROM tasks WHERE done = 1"), dbConn);
            QVERIFY(countQ.next());
            QCOMPARE(countQ.value(0).toInt(), 2);

            // Switch to All Lists mode
            ctrl.showAllLists();
            QCOMPARE(ctrl.doneProxyModel()->rowCount(), 2);

            // Clear done tasks in All Lists mode
            ctrl.clearDoneTasks();
            QCOMPARE(ctrl.doneProxyModel()->rowCount(), 0);

            // Verify SQLite has 0 completed tasks
            countQ.exec(QStringLiteral("SELECT COUNT(*) FROM tasks WHERE done = 1"));
            QVERIFY(countQ.next());
            QCOMPARE(countQ.value(0).toInt(), 0);

            // Re-check individual lists to ensure done tasks are gone permanently
            ctrl.selectListById(list1Id);
            QCOMPARE(ctrl.doneProxyModel()->rowCount(), 0);
            ctrl.selectListById(list2Id);
            QCOMPARE(ctrl.doneProxyModel()->rowCount(), 0);

            // 2. Atomic deletion across multiple lists with rollback on failure
            ctrl.addNewTask(QStringLiteral("Done task A"));
            ctrl.toggleTaskDone(false, 0);
            ctrl.selectListById(list1Id);
            ctrl.addNewTask(QStringLiteral("Done task B"));
            ctrl.toggleTaskDone(false, 0);

            countQ.exec(QStringLiteral("SELECT COUNT(*) FROM tasks WHERE done = 1"));
            QVERIFY(countQ.next());
            QCOMPARE(countQ.value(0).toInt(), 2);

            QSqlQuery trig(dbConn);
            QVERIFY(trig.exec(QStringLiteral(
                "CREATE TRIGGER test_fail_multi_delete BEFORE DELETE ON tasks "
                "BEGIN SELECT RAISE(ABORT, 'Simulated delete error'); END;"
            )));

            // deleteDoneTasks on list IDs should fail and rollback
            const bool delOk = DatabaseManager::instance().deleteDoneTasks(QStringList{list1Id, list2Id});
            QVERIFY(!delOk);

            // Both tasks must still exist in DB due to atomic rollback
            countQ.exec(QStringLiteral("SELECT COUNT(*) FROM tasks WHERE done = 1"));
            QVERIFY(countQ.next());
            QCOMPARE(countQ.value(0).toInt(), 2);
            trig.exec(QStringLiteral("DROP TRIGGER test_fail_multi_delete"));

            ctrl.showAllLists();
            ctrl.clearDoneTasks();
            QCOMPARE(ctrl.doneProxyModel()->rowCount(), 0);

            // 3. Status side-effects blocked on SQLite persistence failure
            ctrl.selectListById(list1Id);
            while (ctrl.todoProxyModel()->rowCount() > 0) {
                ctrl.removeTask(false, 0);
            }
            while (ctrl.doneProxyModel()->rowCount() > 0) {
                ctrl.removeTask(true, 0);
            }
            ctrl.addNewTask(QStringLiteral("Side effect test task"));
            QCOMPARE(ctrl.todoProxyModel()->rowCount(), 1);

            QVERIFY(trig.exec(QStringLiteral(
                "CREATE TRIGGER test_fail_status_update BEFORE UPDATE ON tasks "
                "BEGIN SELECT RAISE(ABORT, 'Simulated update error'); END;"
            )));

            bool statusChangedNotifReceived = false;
            QObject statusChangedNotifReceivedScope;  // ends the connection before statusChangedNotifReceived goes out of scope
            QObject::connect(&ctrl, &AppController::notificationRequested, &statusChangedNotifReceivedScope, [&statusChangedNotifReceived](const QString& title, const QString&) {
                if (title == QObject::tr("Task status changed")) {
                    statusChangedNotifReceived = true;
                }
            });

            // Attempt toggleTaskDone: must fail, suppress "Task status changed" notification, and keep task in todo
            ctrl.toggleTaskDone(false, 0);
            QVERIFY(!statusChangedNotifReceived);
            QCOMPARE(ctrl.todoProxyModel()->rowCount(), 1);
            QCOMPARE(ctrl.doneProxyModel()->rowCount(), 0);

            // Attempt changeTaskStatus: must fail, suppress "Task status changed" notification, and keep task in todo
            ctrl.changeTaskStatus(false, 0, QStringLiteral("done"));
            QVERIFY(!statusChangedNotifReceived);
            QCOMPARE(ctrl.todoProxyModel()->rowCount(), 1);
            QCOMPARE(ctrl.doneProxyModel()->rowCount(), 0);
            trig.exec(QStringLiteral("DROP TRIGGER test_fail_status_update"));

            // 4. Status 'canceled' is treated as closed and handled consistently
            ctrl.setActiveTodoRow(0);
            ctrl.timer()->start();
            QVERIFY(ctrl.timer()->isRunning());

            ctrl.changeTaskStatus(false, 0, QStringLiteral("canceled"));
            // Timer must be stopped when transitioning to 'canceled'
            QVERIFY(!ctrl.timer()->isRunning());
            // Task moves from todo to done
            QCOMPARE(ctrl.todoProxyModel()->rowCount(), 0);
            QCOMPARE(ctrl.doneProxyModel()->rowCount(), 1);

            // Check SQLite state for 'canceled'
            QSqlQuery checkStatus(dbConn);
            checkStatus.prepare(QStringLiteral("SELECT done, status FROM tasks WHERE list_id = :lid"));
            checkStatus.bindValue(QStringLiteral(":lid"), list1Id);
            QVERIFY(checkStatus.exec() && checkStatus.next());
            QCOMPARE(checkStatus.value(0).toInt(), 1);
            QCOMPARE(checkStatus.value(1).toString(), QStringLiteral("canceled"));

            // Reopen from 'canceled' to 'todo'
            ctrl.changeTaskStatus(true, 0, QStringLiteral("todo"));
            QCOMPARE(ctrl.todoProxyModel()->rowCount(), 1);
            QCOMPARE(ctrl.doneProxyModel()->rowCount(), 0);

            checkStatus.bindValue(QStringLiteral(":lid"), list1Id);
            QVERIFY(checkStatus.exec() && checkStatus.next());
            QCOMPARE(checkStatus.value(0).toInt(), 0);
            QCOMPARE(checkStatus.value(1).toString(), QStringLiteral("todo"));

            // 5. Remote sync transaction atomic rollback on SQLite error
            TodoListEntry entry = ctrl.listManager()->entry(ctrl.listManager()->indexOfId(list1Id));
            QVector<RemoteIssueItem> syncItems;
            RemoteIssueItem item1;
            item1.key = QStringLiteral("TX-1");
            item1.description = QStringLiteral("First item");
            syncItems.append(item1);

            RemoteIssueItem item2;
            item2.key = QStringLiteral("TX-FAIL");
            item2.description = QStringLiteral("Second item fails");
            syncItems.append(item2);

            QVERIFY(trig.exec(QStringLiteral(
                "CREATE TRIGGER test_fail_tx_item BEFORE INSERT ON tasks "
                "WHEN NEW.remote_key = 'TX-FAIL' "
                "BEGIN SELECT RAISE(ABORT, 'Simulated second item failure'); END;"
            )));

            bool syncFailedCalled = false;
            QObject::connect(ctrl.issueTracker(), &IssueTrackerService::syncFailed, [&syncFailedCalled](const QString&, const QString&) {
                syncFailedCalled = true;
            });

            ctrl.issueTracker()->processSyncedItems(entry, syncItems, QStringLiteral("Jira"), false, false, false);
            QVERIFY(syncFailedCalled);
            trig.exec(QStringLiteral("DROP TRIGGER test_fail_tx_item"));

            // Because transaction rolled back, item1 (TX-1) must NOT be present in database
            QSqlQuery txCheck(QStringLiteral("SELECT COUNT(*) FROM tasks WHERE remote_key = 'TX-1'"), dbConn);
            QVERIFY(txCheck.next());
            QCOMPARE(txCheck.value(0).toInt(), 0);
        }

        DatabaseManager::instance().close();
        QFile::remove(testDb);
    }

    void testStatusNormalizationAndAtomicReorderAndSyncTx() {
        // 1. TxtTask::isClosedStatus and normalizeStatus handles unnormalized cases
        QVERIFY(TxtTask::isClosedStatus(QStringLiteral("DONE")));
        QVERIFY(TxtTask::isClosedStatus(QStringLiteral("Canceled")));
        QVERIFY(TxtTask::isClosedStatus(QStringLiteral("  done  ")));
        QVERIFY(TxtTask::isClosedStatus(QStringLiteral("  CANCELED  ")));
        QVERIFY(!TxtTask::isClosedStatus(QStringLiteral("TODO")));
        QVERIFY(!TxtTask::isClosedStatus(QStringLiteral("in_progress")));
        QCOMPARE(TxtTask::normalizeStatus(QStringLiteral("  DONE  ")), QStringLiteral("done"));
        QCOMPARE(TxtTask::normalizeStatus(QStringLiteral(" Canceled ")), QStringLiteral("canceled"));
        QCOMPARE(TxtTask::normalizeStatus(QStringLiteral("   ")), QStringLiteral("todo"));

        const QString testDb = m_testSandbox.filePath(QStringLiteral("gofi-reorder-atomic-test.db"));
        QFile::remove(testDb);

        {
            AppController ctrl(QString(), testDb);
            const QSqlDatabase dbConn = QSqlDatabase::database(QStringLiteral("gofi_sqlite_conn"));

            const QString listId = ctrl.listManager()->addList(QStringLiteral("Atomic List"));
            ctrl.selectListById(listId);
            while (ctrl.todoProxyModel()->rowCount() > 0) {
                ctrl.removeTask(false, 0);
            }
            while (ctrl.doneProxyModel()->rowCount() > 0) {
                ctrl.removeTask(true, 0);
            }

            ctrl.addNewTask(QStringLiteral("Task 1"));
            ctrl.addNewTask(QStringLiteral("Task 2"));
            ctrl.setActiveTodoRow(0);
            ctrl.timer()->start();
            QVERIFY(ctrl.timer()->isRunning());

            // 2. Change status with unnormalized string " DONE "
            ctrl.changeTaskStatus(false, 0, QStringLiteral("  DONE  "));
            QVERIFY(!ctrl.timer()->isRunning());
            QCOMPARE(ctrl.todoProxyModel()->rowCount(), 1);
            QCOMPARE(ctrl.doneProxyModel()->rowCount(), 1);
            QCOMPARE(ctrl.doneProxyModel()->data(ctrl.doneProxyModel()->index(0, 0), TaskStoreModel::StatusRole).toString(), QStringLiteral("done"));

            // 3. Atomic move and reorder rollback when reorder update fails
            ctrl.addNewTask(QStringLiteral("Task 3"));
            QCOMPARE(ctrl.todoProxyModel()->rowCount(), 2);

            QSqlQuery trig(dbConn);
            // Trigger failure on updating sort_order of remaining tasks
            QVERIFY(trig.exec(QStringLiteral(
                "CREATE TRIGGER test_fail_reorder BEFORE UPDATE OF sort_order ON tasks "
                "WHEN OLD.done = 0 AND NEW.done = 0 "
                "BEGIN SELECT RAISE(ABORT, 'Simulated reorder error'); END;"
            )));

            // Attempt toggleTaskDone: reordering remaining tasks fails, so entire transaction must rollback
            ctrl.toggleTaskDone(false, 0);
            // Task must NOT have moved because transaction rolled back
            QCOMPARE(ctrl.todoProxyModel()->rowCount(), 2);
            QCOMPARE(ctrl.doneProxyModel()->rowCount(), 1);

            trig.exec(QStringLiteral("DROP TRIGGER test_fail_reorder"));

            // 4. Remote sync aborts immediately if transaction cannot start
            TodoListEntry entry = ctrl.listManager()->entry(ctrl.listManager()->indexOfId(listId));
            QVector<RemoteIssueItem> syncItems;
            RemoteIssueItem it;
            it.key = QStringLiteral("NO-TX-1");
            it.description = QStringLiteral("No tx task");
            syncItems.append(it);

            // Intentionally hold open a transaction so beginTransaction inside processSyncedItems fails
            QVERIFY(DatabaseManager::instance().beginTransaction());
            bool syncFailedCalled = false;
            QObject::connect(ctrl.issueTracker(), &IssueTrackerService::syncFailed, [&syncFailedCalled](const QString&, const QString&) {
                syncFailedCalled = true;
            });

            ctrl.issueTracker()->processSyncedItems(entry, syncItems, QStringLiteral("Jira"), false, false, false);
            QVERIFY(syncFailedCalled);
            DatabaseManager::instance().rollbackTransaction();

            // 5. Default tasks insertion fails cleanly if transaction fails
            const QString emptyListId = ctrl.listManager()->addList(QStringLiteral("Empty List"));
            QVERIFY(trig.exec(QStringLiteral(
                "CREATE TRIGGER test_fail_default_insert BEFORE INSERT ON tasks "
                "BEGIN SELECT RAISE(ABORT, 'Simulated default insert error'); END;"
            )));

            bool dbErr = false;
            QObject dbErrScope;  // ends the connection before dbErr goes out of scope
            QObject::connect(&ctrl, &AppController::databaseError, &dbErrScope, [&dbErr](const QString&) {
                dbErr = true;
            });
            ctrl.selectListById(emptyListId);
            QVERIFY(dbErr);
            QCOMPARE(ctrl.todoProxyModel()->rowCount(), 0);
            trig.exec(QStringLiteral("DROP TRIGGER test_fail_default_insert"));
        }

        DatabaseManager::instance().close();
        QFile::remove(testDb);
    }

    void testSyncCompletionDateTimerRestorationAndMultiListOrder() {
        const QString testDb = m_testSandbox.filePath(QStringLiteral("gofi-sync-timer-order-test.db"));
        QFile::remove(testDb);

        {
            AppController ctrl(QString(), testDb);
            const QSqlDatabase dbConn = QSqlDatabase::database(QStringLiteral("gofi_sqlite_conn"));

            // 1. Remote-sync completion_date for existing tasks
            const QString list1Id = ctrl.listManager()->addList(QStringLiteral("List 1"));
            const QString list2Id = ctrl.listManager()->addList(QStringLiteral("List 2"));

            TodoListEntry entry1 = ctrl.listManager()->entry(ctrl.listManager()->indexOfId(list1Id));
            QVector<RemoteIssueItem> syncItems;
            RemoteIssueItem it;
            it.key = QStringLiteral("REM-1");
            it.description = QStringLiteral("Remote task 1");
            it.remoteStatus = QStringLiteral("todo");
            syncItems.append(it);

            ctrl.issueTracker()->processSyncedItems(entry1, syncItems, QStringLiteral("Jira"), false, false, false);
            QSqlQuery checkDate(QStringLiteral("SELECT done, completion_date FROM tasks WHERE remote_key = 'REM-1'"), dbConn);
            QVERIFY(checkDate.next());
            QCOMPARE(checkDate.value(0).toInt(), 0);
            QVERIFY(checkDate.value(1).toString().isEmpty());

            // Transition existing task to 'done' remotely
            syncItems[0].remoteStatus = QStringLiteral("done");
            ctrl.issueTracker()->processSyncedItems(entry1, syncItems, QStringLiteral("Jira"), false, false, false);
            checkDate.exec(QStringLiteral("SELECT done, completion_date FROM tasks WHERE remote_key = 'REM-1'"));
            QVERIFY(checkDate.next());
            QCOMPARE(checkDate.value(0).toInt(), 1);
            QCOMPARE(checkDate.value(1).toString(), QDate::currentDate().toString(Qt::ISODate));

            // Reopen existing task to 'todo' remotely
            syncItems[0].remoteStatus = QStringLiteral("todo");
            ctrl.issueTracker()->processSyncedItems(entry1, syncItems, QStringLiteral("Jira"), false, false, false);
            checkDate.exec(QStringLiteral("SELECT done, completion_date FROM tasks WHERE remote_key = 'REM-1'"));
            QVERIFY(checkDate.next());
            QCOMPARE(checkDate.value(0).toInt(), 0);
            QVERIFY(checkDate.value(1).toString().isEmpty());

            // 2. Failed Done toggle restores running timer
            ctrl.selectListById(list1Id);
            while (ctrl.todoProxyModel()->rowCount() > 0) {
                ctrl.removeTask(false, 0);
            }
            while (ctrl.doneProxyModel()->rowCount() > 0) {
                ctrl.removeTask(true, 0);
            }
            ctrl.addNewTask(QStringLiteral("Timer test task"));
            ctrl.setActiveTodoRow(0);
            ctrl.timer()->start();
            QVERIFY(ctrl.timer()->isRunning());

            QSqlQuery trig(dbConn);
            QVERIFY(trig.exec(QStringLiteral(
                "CREATE TRIGGER test_fail_timer_toggle BEFORE UPDATE ON tasks "
                "BEGIN SELECT RAISE(ABORT, 'Simulated update failure'); END;"
            )));

            // Attempt toggle: fails, so timer must be restored to running
            ctrl.toggleTaskDone(false, 0);
            QVERIFY(ctrl.timer()->isRunning());

            // Attempt status change to done: fails, so timer must be restored to running
            ctrl.changeTaskStatus(false, 0, QStringLiteral("done"));
            QVERIFY(ctrl.timer()->isRunning());
            trig.exec(QStringLiteral("DROP TRIGGER test_fail_timer_toggle"));

            // 3. Multi-list sort_order isolation for new done tasks
            QSqlQuery cleanAll(dbConn);
            cleanAll.exec(QStringLiteral("DELETE FROM tasks"));

            // List 1 gets 3 done tasks
            ctrl.selectListById(list1Id);
            while (ctrl.todoProxyModel()->rowCount() > 0) {
                ctrl.removeTask(false, 0);
            }
            while (ctrl.doneProxyModel()->rowCount() > 0) {
                ctrl.removeTask(true, 0);
            }
            ctrl.addNewTask(QStringLiteral("L1 Done 1"));
            ctrl.toggleTaskDone(false, 0);
            ctrl.addNewTask(QStringLiteral("L1 Done 2"));
            ctrl.toggleTaskDone(false, 0);
            ctrl.addNewTask(QStringLiteral("L1 Done 3"));
            ctrl.toggleTaskDone(false, 0);

            // List 2 has 0 done tasks, 1 todo task
            ctrl.selectListById(list2Id);
            while (ctrl.todoProxyModel()->rowCount() > 0) {
                ctrl.removeTask(false, 0);
            }
            while (ctrl.doneProxyModel()->rowCount() > 0) {
                ctrl.removeTask(true, 0);
            }
            ctrl.addNewTask(QStringLiteral("L2 Task 1"));

            // Switch to All Lists view (shows 3 done tasks from L1, 1 todo from L2)
            ctrl.showAllLists();
            QCOMPARE(ctrl.doneProxyModel()->rowCount(), 3);
            QCOMPARE(ctrl.todoProxyModel()->rowCount(), 1);

            // Toggle L2 Task 1 to done from All Lists view
            ctrl.toggleTaskDone(false, 0);

            // In SQLite, L2 Task 1's sort_order must be 0 (isolated to List 2), NOT 3!
            QSqlQuery orderCheck(dbConn);
            orderCheck.prepare(QStringLiteral("SELECT sort_order FROM tasks WHERE list_id = :lid AND description LIKE '%L2 Task 1%'"));
            orderCheck.bindValue(QStringLiteral(":lid"), list2Id);
            QVERIFY(orderCheck.exec() && orderCheck.next());
            QCOMPARE(orderCheck.value(0).toInt(), 0);

            // 4. numRowsAffected check on non-existent task ID
            TxtTask nonExistentTask = TxtTask::fromSimpleTxt(QStringLiteral("Ghost"), false, false);
            nonExistentTask.setId(999999);
            QVERIFY(!DatabaseManager::instance().updateTask(nonExistentTask));
            QVERIFY(!DatabaseManager::instance().deleteTask(999999));
            QVERIFY(!DatabaseManager::instance().markTaskViewed(999999));
        }

        DatabaseManager::instance().close();
        QFile::remove(testDb);
    }

    void testAtomicDoneAndWorklogSyncAndOrderCompaction() {
        const QString testDb = m_testSandbox.filePath(QStringLiteral("gofi_atomic_done_test.db"));
        QFile::remove(testDb);

        {
            const QString logPath = m_testSandbox.filePath(QStringLiteral("gofi_atomic_ctrl.log"));
            QFile::remove(logPath);
            AppController ctrl(logPath, testDb);
            const QSqlDatabase dbConn = QSqlDatabase::database(QStringLiteral("gofi_sqlite_conn"));
            const QString listId = ctrl.listManager()->addList(QStringLiteral("Atomic Done Test"));
            ctrl.selectListById(listId);
            while (ctrl.todoProxyModel()->rowCount() > 0) {
                ctrl.removeTask(false, 0);
            }

            // 1. Direct TaskStoreModel::setData(DoneRole) atomic move & rollback
            {
                ctrl.addNewTask(QStringLiteral("Task 1"));
                ctrl.addNewTask(QStringLiteral("Task 2"));
                ctrl.addNewTask(QStringLiteral("Task 3"));
                QCOMPARE(ctrl.todoProxyModel()->rowCount(), 3);
                QCOMPARE(ctrl.doneProxyModel()->rowCount(), 0);

                // Toggle Task 2 to done directly via TaskStoreModel::setData (simulates QML toggle)
                auto* todoStore = qobject_cast<TaskStoreModel*>(ctrl.todoProxyModel()->sourceModel());
                auto* doneStore = qobject_cast<TaskStoreModel*>(ctrl.doneProxyModel()->sourceModel());
                QVERIFY(todoStore && doneStore);
                QModelIndex idx = todoStore->index(1, 0);
                QVERIFY(todoStore->setData(idx, true, TaskStoreModel::DoneRole));
                QCOMPARE(ctrl.todoProxyModel()->rowCount(), 2);
                QCOMPARE(ctrl.doneProxyModel()->rowCount(), 1);
                QCOMPARE(doneStore->taskAt(0).description(), QStringLiteral("Task 2"));

                // Check SQLite orders: Todo tasks 1 and 3 should have orders 0 and 1
                auto todoTasks = DatabaseManager::instance().loadTasks(listId, false);
                QCOMPARE(todoTasks.size(), 2);
                QCOMPARE(todoTasks[0].description(), QStringLiteral("Task 1"));
                QCOMPARE(todoTasks[1].description(), QStringLiteral("Task 3"));
                auto doneTasks = DatabaseManager::instance().loadTasks(listId, true);
                QCOMPARE(doneTasks.size(), 1);
                QCOMPARE(doneTasks[0].description(), QStringLiteral("Task 2"));

                // Toggle back to todo via setData on doneModel
                QModelIndex doneIdx = doneStore->index(0, 0);
                QVERIFY(doneStore->setData(doneIdx, false, TaskStoreModel::DoneRole));
                QCOMPARE(ctrl.todoProxyModel()->rowCount(), 3);
                QCOMPARE(ctrl.doneProxyModel()->rowCount(), 0);

                // Failure path with trigger on UPDATE tasks
                QSqlQuery triggerQ(dbConn);
                triggerQ.exec(QStringLiteral(
                    "CREATE TRIGGER test_fail_done BEFORE UPDATE OF done ON tasks "
                    "WHEN NEW.description LIKE '%Task 1%' "
                    "BEGIN "
                    "  SELECT RAISE(ABORT, 'Simulated DB failure on done'); "
                    "END;"
                ));

                bool errorEmitted = false;
                QObject errorEmittedScope;  // ends the connection before errorEmitted goes out of scope
                QObject::connect(&ctrl, &AppController::databaseError, &errorEmittedScope, [&errorEmitted](const QString&) {
                    errorEmitted = true;
                });

                // Trying to mark Task 1 done must trigger DB failure, loadFromDatabase rollback, and return false
                QModelIndex idx1 = todoStore->index(0, 0);
                QVERIFY(!todoStore->setData(idx1, true, TaskStoreModel::DoneRole));
                QVERIFY(errorEmitted);
                QCOMPARE(ctrl.todoProxyModel()->rowCount(), 3);
                QCOMPARE(ctrl.doneProxyModel()->rowCount(), 0);

                triggerQ.exec(QStringLiteral("DROP TRIGGER test_fail_done"));

                // Test appendTaskComment & markTaskViewed failure handling and persistence
                QSqlQuery failCommentTrigger(dbConn);
                failCommentTrigger.exec(QStringLiteral(
                    "CREATE TRIGGER test_fail_comment BEFORE UPDATE OF comments_json ON tasks "
                    "BEGIN "
                    "  SELECT RAISE(ABORT, 'Simulated comment failure'); "
                    "END;"
                ));
                QVERIFY(!todoStore->appendTaskComment(0, QStringLiteral("Alice"), QStringLiteral("Test comment")));
                QCOMPARE(todoStore->taskAt(0).comments().size(), 0);
                failCommentTrigger.exec(QStringLiteral("DROP TRIGGER test_fail_comment"));

                // Successful comment
                QVERIFY(todoStore->appendTaskComment(0, QStringLiteral("Alice"), QStringLiteral("Test comment")));
                QCOMPARE(todoStore->taskAt(0).comments().size(), 1);

                QSqlQuery resetView(dbConn);
                QVERIFY(resetView.exec(QStringLiteral("UPDATE tasks SET is_viewed = 0")));
                ctrl.selectListById(listId);
                QCOMPARE(todoStore->taskAt(1).isViewed(), false);

                QSqlQuery failViewedTrigger(dbConn);
                failViewedTrigger.exec(QStringLiteral(
                    "CREATE TRIGGER test_fail_viewed BEFORE UPDATE OF is_viewed ON tasks "
                    "BEGIN "
                    "  SELECT RAISE(ABORT, 'Simulated view failure'); "
                    "END;"
                ));
                QVERIFY(!todoStore->markTaskViewed(1));
                failViewedTrigger.exec(QStringLiteral("DROP TRIGGER test_fail_viewed"));
                QVERIFY(todoStore->markTaskViewed(1));
                QCOMPARE(todoStore->taskAt(1).isViewed(), true);

                // Controller level updateTaskDetails, addTaskComment, and updateTaskText error return
                QSqlQuery failDetailsTrigger(dbConn);
                failDetailsTrigger.exec(QStringLiteral(
                    "CREATE TRIGGER test_fail_details BEFORE UPDATE OF details ON tasks "
                    "BEGIN "
                    "  SELECT RAISE(ABORT, 'Simulated details failure'); "
                    "END;"
                ));
                QVERIFY(!ctrl.updateTaskDetails(false, 0, QStringLiteral("Remote details")));
                failDetailsTrigger.exec(QStringLiteral("DROP TRIGGER test_fail_details"));
                QVERIFY(ctrl.updateTaskDetails(false, 0, QStringLiteral("Valid details")));

                QSqlQuery failCommentCtrlTrigger(dbConn);
                failCommentCtrlTrigger.exec(QStringLiteral(
                    "CREATE TRIGGER test_fail_comm_ctrl BEFORE UPDATE OF comments_json ON tasks "
                    "BEGIN "
                    "  SELECT RAISE(ABORT, 'Simulated comment ctrl failure'); "
                    "END;"
                ));
                QVERIFY(!ctrl.addTaskComment(false, 0, QStringLiteral("Ctrl comment")));
                failCommentCtrlTrigger.exec(QStringLiteral("DROP TRIGGER test_fail_comm_ctrl"));
                QVERIFY(ctrl.addTaskComment(false, 0, QStringLiteral("Ctrl comment")));

                QSqlQuery failTextTrigger(dbConn);
                failTextTrigger.exec(QStringLiteral(
                    "CREATE TRIGGER test_fail_text BEFORE UPDATE OF description ON tasks "
                    "BEGIN "
                    "  SELECT RAISE(ABORT, 'Simulated text failure'); "
                    "END;"
                ));
                QVERIFY(!ctrl.updateTaskText(false, 0, QStringLiteral("Failed update text")));
                failTextTrigger.exec(QStringLiteral("DROP TRIGGER test_fail_text"));
                QVERIFY(ctrl.updateTaskText(false, 0, QStringLiteral("Success update text")));
            }

            // 2. Adding a task on top must roll back the INSERT if reordering fails
            {
                TaskManager isolatedManager;
                isolatedManager.setActiveList(listId, false, false);
                const int initialTaskCount = DatabaseManager::instance().countAllTasksInList(listId);

                QSqlQuery triggerQ(dbConn);
                QVERIFY(triggerQ.exec(QStringLiteral(
                    "CREATE TRIGGER test_fail_add_on_top_reorder BEFORE UPDATE OF sort_order ON tasks "
                    "BEGIN "
                    "  SELECT RAISE(ABORT, 'Simulated add-on-top reorder failure'); "
                    "END;"
                )));

                isolatedManager.addNewTask(QStringLiteral("Atomic top insert"), true, false);
                QCOMPARE(DatabaseManager::instance().countAllTasksInList(listId), initialTaskCount);

                QVERIFY(triggerQ.exec(QStringLiteral("DROP TRIGGER test_fail_add_on_top_reorder")));
                QSqlQuery cleanupQ(dbConn);
                cleanupQ.prepare(QStringLiteral("DELETE FROM tasks WHERE list_id = :list_id AND description = :description"));
                cleanupQ.bindValue(QStringLiteral(":list_id"), listId);
                cleanupQ.bindValue(QStringLiteral(":description"), QStringLiteral("Atomic top insert"));
                QVERIFY(cleanupQ.exec());
                ctrl.selectListById(listId);
            }

            // 3. Appending in a multi-list model must use the target list's order, not the global row count
            {
                const QString orderListA = ctrl.listManager()->addList(QStringLiteral("Append Order A"));
                const QString orderListB = ctrl.listManager()->addList(QStringLiteral("Append Order B"));
                QVERIFY(DatabaseManager::instance().insertTask(
                    orderListA, TxtTask::fromSimpleTxt(QStringLiteral("A existing"), false, false), 0) >= 0);
                QVERIFY(DatabaseManager::instance().insertTask(
                    orderListB, TxtTask::fromSimpleTxt(QStringLiteral("B existing"), false, false), 0) >= 0);

                TaskManager multiListManager;
                multiListManager.setActiveLists({orderListA, orderListB}, orderListA, false);
                multiListManager.addNewTask(QStringLiteral("A appended"), false, false);

                QSqlQuery orderQ(dbConn);
                orderQ.prepare(QStringLiteral(
                    "SELECT sort_order FROM tasks WHERE list_id = :list_id AND description = :description"
                ));
                orderQ.bindValue(QStringLiteral(":list_id"), orderListA);
                orderQ.bindValue(QStringLiteral(":description"), QStringLiteral("A appended"));
                QVERIFY(orderQ.exec() && orderQ.next());
                QCOMPARE(orderQ.value(0).toInt(), 1);
            }

            // 4. Prepend reorder must reject stale model rows that update no database record
            {
                const QString staleListId = ctrl.listManager()->addList(QStringLiteral("Stale Prepend Order"));
                TaskManager staleManager;
                staleManager.setActiveList(staleListId, false, false);
                staleManager.addNewTask(QStringLiteral("Stale A"), false, false);
                staleManager.addNewTask(QStringLiteral("Stale B"), false, false);
                QCOMPARE(staleManager.todoModel()->rowCount(), 2);

                const qint64 staleTaskId = staleManager.todoModel()->taskAt(0).id();
                QVERIFY(DatabaseManager::instance().deleteTask(staleTaskId));
                staleManager.addNewTask(QStringLiteral("Stale prepended"), true, false);

                QSqlQuery orderQ(dbConn);
                orderQ.prepare(QStringLiteral(
                    "SELECT sort_order FROM tasks WHERE list_id = :list_id AND description = :description"
                ));
                orderQ.bindValue(QStringLiteral(":list_id"), staleListId);
                orderQ.bindValue(QStringLiteral(":description"), QStringLiteral("Stale B"));
                QVERIFY(orderQ.exec() && orderQ.next());
                QCOMPARE(orderQ.value(0).toInt(), 1);
            }

            // 5. Deleting a task must compact orders before a subsequent append
            {
                const QString deleteOrderListId = ctrl.listManager()->addList(QStringLiteral("Delete Order Compaction"));
                TaskManager deleteOrderManager;
                deleteOrderManager.setActiveList(deleteOrderListId, false, false);
                deleteOrderManager.addNewTask(QStringLiteral("Delete order A"), false, false);
                deleteOrderManager.addNewTask(QStringLiteral("Delete order B"), false, false);
                deleteOrderManager.addNewTask(QStringLiteral("Delete order C"), false, false);
                QCOMPARE(deleteOrderManager.todoModel()->rowCount(), 3);

                QVERIFY(deleteOrderManager.todoModel()->removeAt(0));
                deleteOrderManager.addNewTask(QStringLiteral("Delete order D"), false, false);

                QSqlQuery orderQ(dbConn);
                orderQ.prepare(QStringLiteral(
                    "SELECT COUNT(*), COUNT(DISTINCT sort_order), MIN(sort_order), MAX(sort_order) "
                    "FROM tasks WHERE list_id = :list_id AND done = 0"
                ));
                orderQ.bindValue(QStringLiteral(":list_id"), deleteOrderListId);
                QVERIFY(orderQ.exec() && orderQ.next());
                QCOMPARE(orderQ.value(0).toInt(), 3);
                QCOMPARE(orderQ.value(1).toInt(), 3);
                QCOMPARE(orderQ.value(2).toInt(), 0);
                QCOMPARE(orderQ.value(3).toInt(), 2);
            }

            // 6. Delete reorder must reject stale remaining rows that update no database record
            {
                const QString staleDeleteListId = ctrl.listManager()->addList(QStringLiteral("Stale Delete Reorder"));
                TaskManager staleDeleteManager;
                staleDeleteManager.setActiveList(staleDeleteListId, false, false);
                staleDeleteManager.addNewTask(QStringLiteral("Delete stale A"), false, false);
                staleDeleteManager.addNewTask(QStringLiteral("Delete stale B"), false, false);
                staleDeleteManager.addNewTask(QStringLiteral("Delete stale C"), false, false);
                QCOMPARE(staleDeleteManager.todoModel()->rowCount(), 3);

                const qint64 externallyDeletedId = staleDeleteManager.todoModel()->taskAt(1).id();
                QVERIFY(DatabaseManager::instance().deleteTask(externallyDeletedId));
                const bool removed = staleDeleteManager.todoModel()->removeAt(0);
                QVERIFY(!removed);
            }

            // 7. Batch task reorder must reject stale task IDs
            {
                const QString staleBatchListId = ctrl.listManager()->addList(QStringLiteral("Stale Batch Reorder"));
                QVERIFY(DatabaseManager::instance().insertTask(
                    staleBatchListId, TxtTask::fromSimpleTxt(QStringLiteral("Batch A"), false, false), 0) >= 0);
                QVERIFY(DatabaseManager::instance().insertTask(
                    staleBatchListId, TxtTask::fromSimpleTxt(QStringLiteral("Batch B"), false, false), 1) >= 0);

                QVector<TxtTask> batchTasks = DatabaseManager::instance().loadTasks(staleBatchListId, false);
                QCOMPARE(batchTasks.size(), 2);
                const qint64 originalFirstTaskId = batchTasks.at(0).id();
                const qint64 originalSecondTaskId = batchTasks.at(1).id();
                std::reverse(batchTasks.begin(), batchTasks.end());
                TxtTask staleTask = TxtTask::fromSimpleTxt(QStringLiteral("Missing batch task"), false, false);
                staleTask.setId(99999999);
                batchTasks.insert(1, staleTask);

                QVERIFY(!DatabaseManager::instance().replaceListTasksOrders(staleBatchListId, false, batchTasks));
                const QVector<TxtTask> tasksAfterFailedReorder =
                    DatabaseManager::instance().loadTasks(staleBatchListId, false);
                QCOMPARE(tasksAfterFailedReorder.size(), 2);
                QCOMPARE(tasksAfterFailedReorder.at(0).id(), originalFirstTaskId);
                QCOMPARE(tasksAfterFailedReorder.at(1).id(), originalSecondTaskId);
            }

            // 8. Batch list reorder must reject stale list IDs
            {
                const QString staleListA = ctrl.listManager()->addList(QStringLiteral("Stale List Order A"));
                const QString staleListB = ctrl.listManager()->addList(QStringLiteral("Stale List Order B"));
                TodoListEntry listA = ctrl.listManager()->entry(ctrl.listManager()->indexOfId(staleListA));
                TodoListEntry listB = ctrl.listManager()->entry(ctrl.listManager()->indexOfId(staleListB));
                TodoListEntry missingList;
                missingList.id = QStringLiteral("missing-list-order-id");
                missingList.name = QStringLiteral("Missing list order");

                QSqlQuery orderBefore(dbConn);
                orderBefore.prepare(QStringLiteral("SELECT id, sort_order FROM lists WHERE id IN (:a, :b)"));
                orderBefore.bindValue(QStringLiteral(":a"), staleListA);
                orderBefore.bindValue(QStringLiteral(":b"), staleListB);
                QVERIFY(orderBefore.exec());
                QHash<QString, int> originalOrders;
                while (orderBefore.next()) {
                    originalOrders.insert(orderBefore.value(0).toString(), orderBefore.value(1).toInt());
                }
                QCOMPARE(originalOrders.size(), 2);

                const QVector<TodoListEntry> entries{listB, missingList, listA};
                QVERIFY(!DatabaseManager::instance().updateListsOrder(entries));

                QSqlQuery orderAfter(dbConn);
                orderAfter.prepare(QStringLiteral("SELECT id, sort_order FROM lists WHERE id IN (:a, :b)"));
                orderAfter.bindValue(QStringLiteral(":a"), staleListA);
                orderAfter.bindValue(QStringLiteral(":b"), staleListB);
                QVERIFY(orderAfter.exec());
                int verifiedLists = 0;
                while (orderAfter.next()) {
                    const QString id = orderAfter.value(0).toString();
                    QCOMPARE(orderAfter.value(1).toInt(), originalOrders.value(id));
                    ++verifiedLists;
                }
                QCOMPARE(verifiedLists, 2);
            }

            // 9. Moving a task must reject stale remaining rows and roll back the move
            {
                const QString staleMoveListId = ctrl.listManager()->addList(QStringLiteral("Stale Move Reorder"));
                QVERIFY(DatabaseManager::instance().insertTask(
                    staleMoveListId, TxtTask::fromSimpleTxt(QStringLiteral("Move A"), false, false), 0) >= 0);
                QVERIFY(DatabaseManager::instance().insertTask(
                    staleMoveListId, TxtTask::fromSimpleTxt(QStringLiteral("Move B"), false, false), 1) >= 0);
                QVector<TxtTask> moveTasks = DatabaseManager::instance().loadTasks(staleMoveListId, false);
                QCOMPARE(moveTasks.size(), 2);
                TxtTask taskToMove = moveTasks.at(0);
                taskToMove.setDone(true);
                taskToMove.setStatus(QStringLiteral("done"));
                taskToMove.setId(moveTasks.at(0).id());
                TxtTask staleRemaining = moveTasks.at(1);
                staleRemaining.setId(99999998);
                QMap<QString, QVector<TxtTask>> remaining;
                remaining.insert(staleMoveListId, QVector<TxtTask>{staleRemaining});

                const bool moveRejected = !DatabaseManager::instance().moveTaskDoneAndReorder(taskToMove, 0, remaining, false);

                QSqlQuery moveState(dbConn);
                moveState.prepare(QStringLiteral("SELECT done, status FROM tasks WHERE id = :id"));
                moveState.bindValue(QStringLiteral(":id"), moveTasks.at(0).id());
                QVERIFY(moveState.exec() && moveState.next());
                const bool moveRolledBack = moveState.value(0).toInt() == 0
                    && moveState.value(1).toString() == QStringLiteral("todo");
                QVERIFY(moveRejected && moveRolledBack);
            }

            // 10. Timer side-effects rollback safety: no activity log or worklog on failed toggleTaskDone
            {
                ctrl.setActiveTodoRow(0);
                ctrl.timer()->start();
                QVERIFY(ctrl.timer()->isRunning());
                QThread::msleep(1050);

                // Count existing activity logs
                QSqlQuery countQ(dbConn);
                QVERIFY(countQ.exec(QStringLiteral("SELECT COUNT(*) FROM activity_log")));
                QVERIFY(countQ.next());
                const int initialActivityCount = countQ.value(0).toInt();

                // Setup abort trigger
                QSqlQuery triggerQ(dbConn);
                triggerQ.exec(QStringLiteral(
                    "CREATE TRIGGER test_fail_timer_toggle BEFORE UPDATE OF done ON tasks "
                    "BEGIN "
                    "  SELECT RAISE(ABORT, 'Simulated toggleTaskDone failure'); "
                    "END;"
                ));

                // Attempt to toggle done while timer running - must fail
                ctrl.toggleTaskDone(false, 0);

                // Timer MUST still be running!
                QVERIFY(ctrl.timer()->isRunning());

                // NO new activity log must have been inserted
                QVERIFY(countQ.exec(QStringLiteral("SELECT COUNT(*) FROM activity_log")));
                QVERIFY(countQ.next());
                QCOMPARE(countQ.value(0).toInt(), initialActivityCount);

                // Drop trigger and complete task successfully
                triggerQ.exec(QStringLiteral("DROP TRIGGER test_fail_timer_toggle"));
                ctrl.toggleTaskDone(false, 0);
                QVERIFY(!ctrl.timer()->isRunning());

                // Now exactly 1 activity log entry must be created
                QVERIFY(countQ.exec(QStringLiteral("SELECT COUNT(*) FROM activity_log")));
                QVERIFY(countQ.next());
                QCOMPARE(countQ.value(0).toInt(), initialActivityCount + 1);
            }

            // 11. Timer persistence failure must not stop/log the active session or duplicate errors
            {
                ctrl.selectListById(listId);
                ctrl.setActiveTodoRow(0);
                ctrl.timer()->start();
                QVERIFY(ctrl.timer()->isRunning());
                QThread::msleep(1050);

                QSqlQuery countQ(dbConn);
                QVERIFY(countQ.exec(QStringLiteral("SELECT COUNT(*) FROM activity_log")));
                QVERIFY(countQ.next());
                const int initialActivityCount = countQ.value(0).toInt();

                QSqlQuery triggerQ(dbConn);
                QVERIFY(triggerQ.exec(QStringLiteral(
                    "CREATE TRIGGER test_fail_timer_progress BEFORE UPDATE OF timer_seconds ON tasks "
                    "BEGIN "
                    "  SELECT RAISE(ABORT, 'Simulated timer progress failure'); "
                    "END;"
                )));

                int databaseErrorCount = 0;
                const QMetaObject::Connection errorConnection = QObject::connect(
                    &ctrl, &AppController::databaseError, [&databaseErrorCount](const QString&) {
                        ++databaseErrorCount;
                    });

                QVERIFY(QMetaObject::invokeMethod(
                    &ctrl,
                    "onActiveTaskTimeUpdated",
                    Qt::DirectConnection,
                    Q_ARG(uint, ctrl.timer()->activeTaskTimerValue() + 1U)));

                QVERIFY(ctrl.timer()->isRunning());
                QVERIFY(countQ.exec(QStringLiteral("SELECT COUNT(*) FROM activity_log")));
                QVERIFY(countQ.next());
                QCOMPARE(countQ.value(0).toInt(), initialActivityCount);
                QCOMPARE(databaseErrorCount, 1);

                QObject::disconnect(errorConnection);
                QVERIFY(triggerQ.exec(QStringLiteral("DROP TRIGGER test_fail_timer_progress")));
                if (ctrl.timer()->isRunning()) {
                    ctrl.timer()->stop();
                }
            }

            // 12. Failed deletion of the active task must not stop/log its timer
            {
                ctrl.selectListById(listId);
                ctrl.setActiveTodoRow(0);
                ctrl.timer()->start();
                QVERIFY(ctrl.timer()->isRunning());
                QThread::msleep(1050);

                const int initialTodoCount = ctrl.todoProxyModel()->rowCount();
                QSqlQuery countQ(dbConn);
                QVERIFY(countQ.exec(QStringLiteral("SELECT COUNT(*) FROM activity_log")));
                QVERIFY(countQ.next());
                const int initialActivityCount = countQ.value(0).toInt();

                QSqlQuery triggerQ(dbConn);
                QVERIFY(triggerQ.exec(QStringLiteral(
                    "CREATE TRIGGER test_fail_active_delete BEFORE DELETE ON tasks "
                    "BEGIN "
                    "  SELECT RAISE(ABORT, 'Simulated active task deletion failure'); "
                    "END;"
                )));

                ctrl.removeTask(false, 0);
                QCOMPARE(ctrl.todoProxyModel()->rowCount(), initialTodoCount);
                QVERIFY(ctrl.timer()->isRunning());
                QVERIFY(countQ.exec(QStringLiteral("SELECT COUNT(*) FROM activity_log")));
                QVERIFY(countQ.next());
                QCOMPARE(countQ.value(0).toInt(), initialActivityCount);

                QVERIFY(triggerQ.exec(QStringLiteral("DROP TRIGGER test_fail_active_delete")));
                if (ctrl.timer()->isRunning()) {
                    ctrl.timer()->stop();
                }
            }

            // 13. Remote open <-> closed sort_order updates and list compaction in upsertRemoteIssueTask
            {
                auto& db = DatabaseManager::instance();
                const QString remListId = ctrl.listManager()->addList(QStringLiteral("Remote Sort Test"));

                bool isNew = false;
                QString oldStatus;
                QVERIFY(db.upsertRemoteIssueTask(remListId, QStringLiteral("KEY-1"), QStringLiteral("Task 1"), QStringLiteral("todo"), 0, 0, QString(), {}, &isNew, &oldStatus));
                QVERIFY(db.upsertRemoteIssueTask(remListId, QStringLiteral("KEY-2"), QStringLiteral("Task 2"), QStringLiteral("todo"), 0, 0, QString(), {}, &isNew, &oldStatus));
                QVERIFY(db.upsertRemoteIssueTask(remListId, QStringLiteral("KEY-3"), QStringLiteral("Task 3"), QStringLiteral("todo"), 0, 0, QString(), {}, &isNew, &oldStatus));

                // Verify initial sort orders: 0, 1, 2
                auto loadOrder = [&](const QString& key) -> int {
                    QSqlQuery q(dbConn);
                    q.prepare(QStringLiteral("SELECT sort_order FROM tasks WHERE list_id = :lid AND remote_key = :k"));
                    q.bindValue(QStringLiteral(":lid"), remListId);
                    q.bindValue(QStringLiteral(":k"), key);
                    if (q.exec() && q.next()) return q.value(0).toInt();
                    return -1;
                };
                QCOMPARE(loadOrder(QStringLiteral("KEY-1")), 0);
                QCOMPARE(loadOrder(QStringLiteral("KEY-2")), 1);
                QCOMPARE(loadOrder(QStringLiteral("KEY-3")), 2);

                // Close KEY-2 via remote sync
                QVERIFY(db.upsertRemoteIssueTask(remListId, QStringLiteral("KEY-2"), QStringLiteral("Task 2"), QStringLiteral("done"), 0, 0, QString(), {}, &isNew, &oldStatus));

                // KEY-2 in done list should have sort_order 0
                QCOMPARE(loadOrder(QStringLiteral("KEY-2")), 0);
                // In todo list: KEY-1 should still have 0, KEY-3 compacted from 2 to 1!
                QCOMPARE(loadOrder(QStringLiteral("KEY-1")), 0);
                QCOMPARE(loadOrder(QStringLiteral("KEY-3")), 1);

                // Reopen KEY-2 via remote sync
                QVERIFY(db.upsertRemoteIssueTask(remListId, QStringLiteral("KEY-2"), QStringLiteral("Task 2"), QStringLiteral("todo"), 0, 0, QString(), {}, &isNew, &oldStatus));

                // In todo list: KEY-2 should now be at end (sort_order 2)
                QCOMPARE(loadOrder(QStringLiteral("KEY-1")), 0);
                QCOMPARE(loadOrder(QStringLiteral("KEY-3")), 1);
                QCOMPARE(loadOrder(QStringLiteral("KEY-2")), 2);

                // Compaction failure rollback in upsertRemoteIssueTask
                QSqlQuery failCompactTrigger(dbConn);
                failCompactTrigger.exec(QStringLiteral(
                    "CREATE TRIGGER test_fail_compact BEFORE UPDATE OF sort_order ON tasks "
                    "WHEN NEW.description LIKE '%Task 3%' "
                    "BEGIN "
                    "  SELECT RAISE(ABORT, 'Simulated compaction failure'); "
                    "END;"
                ));

                // Moving KEY-1 from todo to done should fail and rollback because compacting KEY-3's sort_order aborts
                QVERIFY(!db.upsertRemoteIssueTask(remListId, QStringLiteral("KEY-1"), QStringLiteral("Task 1"), QStringLiteral("done"), 0, 0, QString(), {}, &isNew, &oldStatus));

                // KEY-1 must still be open in SQLite, sort orders must remain unchanged
                QCOMPARE(loadOrder(QStringLiteral("KEY-1")), 0);
                QCOMPARE(loadOrder(QStringLiteral("KEY-3")), 1);
                QCOMPARE(loadOrder(QStringLiteral("KEY-2")), 2);

                failCompactTrigger.exec(QStringLiteral("DROP TRIGGER test_fail_compact"));
            }

            // 14. markActivityWorklogSynced() validation
            {
                auto& db = DatabaseManager::instance();
                // Invalid IDs or non-existent log IDs must return false
                QVERIFY(!db.markActivityWorklogSynced(-1));
                QVERIFY(!db.markActivityWorklogSynced(999999));
            }

            // 15. loadTask distinction between not-found and query failure
            {
                auto& db = DatabaseManager::instance();
                bool queryError = true;
                // Non-existent task ID returns nullopt and sets queryError = false
                auto resNotFound = db.loadTask(999999, &queryError);
                QVERIFY(!resNotFound.has_value());
                QCOMPARE(queryError, false);

                // Negative task ID returns nullopt and sets queryError = false
                queryError = true;
                auto resNegative = db.loadTask(-1, &queryError);
                QVERIFY(!resNegative.has_value());
                QCOMPARE(queryError, false);
            }
        }

        DatabaseManager::instance().close();
        QFile::remove(testDb);
    }

    // KB-23: TaskManager::loadFromDatabase inserts the three onboarding tasks whenever a
    // local list has zero tasks. setActiveList is called with addDefaultTodosIfNew = true
    // on every selection of a local list, so a user who deletes all tasks gets the
    // defaults back the next time the list is opened.
    void testDefaultTasksNotReaddedAfterUserEmptiesList() {
        AppController ctrl(QString(), m_testSandbox.filePath(QStringLiteral("kb23_defaults.db")));
        const QString listId = ctrl.listManager()->addList(QStringLiteral("KB23 Local"));
        QVERIFY(!listId.isEmpty());
        ctrl.selectListById(listId);
        const int initial = ctrl.todoProxyModel()->rowCount();
        QVERIFY(initial > 0);   // onboarding tasks for a brand-new list are fine

        while (ctrl.todoProxyModel()->rowCount() > 0) {
            QVERIFY(ctrl.removeTask(false, 0));
        }
        QCOMPARE(DatabaseManager::instance().countAllTasksInList(listId), 0);

        ctrl.selectListById(listId);   // user re-opens the now empty list
        QCOMPARE(DatabaseManager::instance().countAllTasksInList(listId), 0);
    }

    // KB-27: mutating a row that no longer exists must not be reported as a
    // successful persistence operation. Callers otherwise keep stale in-memory
    // list state after an external deletion or race.
    void testListMutationsRejectMissingRows() {
        DatabaseManager& db = DatabaseManager::instance();
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb27_missing_lists.db"));
        QFile::remove(dbPath);
        QVERIFY(db.initialize(dbPath));

        TodoListEntry entry;
        entry.id = QStringLiteral("kb27-list");
        entry.name = QStringLiteral("KB27 list");
        QVERIFY(db.saveList(entry, 0));
        QVERIFY(db.removeList(entry.id));

        const bool missingDeleteRejected = !db.removeList(entry.id);
        const bool missingMappingUpdateRejected =
            !db.updateListStatusMapping(entry.id, {{QStringLiteral("todo"), QStringLiteral("Open")}});
        const bool missingOnboardingUpdateRejected = !db.setOnboardingCompleted(entry.id);

        QVERIFY(missingDeleteRejected && missingMappingUpdateRejected && missingOnboardingUpdateRejected);
    }

    // KB-28: since c816a12 removeList() returns false when the row is already gone, and
    // ListManagerModel::removeListById then keeps the entry in memory. A list deleted by
    // another process on the same database (GUI and TUI side by side) can no longer be
    // removed from the UI until restart.
    void testRemovingListAlreadyDeletedElsewhereDropsItFromModel() {
        AppController ctrl(QString(), m_testSandbox.filePath(QStringLiteral("kb28_ghost_list.db")));
        ListManagerModel* lm = ctrl.listManager();
        const QString listId = lm->addList(QStringLiteral("KB28 Ghost"));
        QVERIFY(!listId.isEmpty());
        const int before = lm->rowCount();

        // Another process deletes the list directly in the shared database.
        QVERIFY(DatabaseManager::instance().removeList(listId));

        lm->removeListById(listId);

        QCOMPARE(lm->indexOfId(listId), -1);
        QCOMPARE(lm->rowCount(), before - 1);
    }

    // KB-32: TxtTask::updateFromSimpleTxt resets priority and duration but keeps the old
    // m_dueDate. Removing "due:YYYY-MM-DD" from a task's text (UI edit, TUI edit,
    // TaskStoreModel::setData(DescriptionRole)) leaves the task overdue / due today until
    // the list is reloaded, so the overdue badge, smart filters and due reminders
    // (AppController::checkDueReminders) still fire for a task that no longer has a due date.
    void testEditingTextRemovesDueDate() {
        TxtTask task = TxtTask::fromSimpleTxt(QStringLiteral("Pay bills due:2020-01-01"), false, false);
        QVERIFY(task.dueDate().isValid());
        QVERIFY(task.isOverdue(QDate(2026, 1, 1)));

        task.updateFromSimpleTxt(QStringLiteral("Pay bills"));
        QCOMPARE(task.description(), QStringLiteral("Pay bills"));
        QVERIFY(!task.dueDate().isValid());
        QVERIFY(!task.isOverdue(QDate(2026, 1, 1)));
    }

    // KB-74: TaskFilterProxyModel::setFilterQuery turns every search token that contains a
    // colon into a Tag needle (name before the first ':', value after it), and
    // filterAcceptsRow then only compares it with TxtPart's of type Tag. TxtTask stores
    // http(s)/mailto links as TxtPartType::Uri and tokens with more than one colon (times like
    // 10:30:00, "a:b:c") as Word, so searching for a pasted link or such a token finds nothing,
    // although the text is right there in the task description.
    void testSearchFindsTasksByUrlAndColonWords() {
        TaskStoreModel store(false);
        store.setTasks({
            TxtTask::fromSimpleTxt(QStringLiteral("Review https://example.com/pr/1 today"), false, false),
            TxtTask::fromSimpleTxt(QStringLiteral("Standup at 10:30:00 sharp"), false, false),
            TxtTask::fromSimpleTxt(QStringLiteral("Unrelated task"), false, false)
        });
        TaskFilterProxyModel proxy;
        proxy.setSourceModel(&store);
        QCOMPARE(proxy.rowCount(), 3);

        proxy.setFilterQuery(QStringLiteral("review"));        // plain word works
        QCOMPARE(proxy.rowCount(), 1);

        QStringList notFound;
        proxy.setFilterQuery(QStringLiteral("https://example.com/pr/1"));
        if (proxy.rowCount() != 1) notFound << QStringLiteral("https://example.com/pr/1");
        proxy.setFilterQuery(QStringLiteral("10:30:00"));
        if (proxy.rowCount() != 1) notFound << QStringLiteral("10:30:00");
        QCOMPARE(notFound, QStringList());
    }

    // KB-165: GUI and TUI may run on one database. Saving a task wrote the whole row from the process's own
    // (possibly stale) copy, so changing the priority in one process silently undid a title the other one had
    // just saved, and adding a comment dropped a comment the other one had added. Only the changed fields
    // are written now, and a comment is appended to what the database holds.
    void testTaskSavesDoNotOverwriteChangesFromAnotherProcess() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb165_lost_update.db"));
        QFile::remove(dbPath);
        AppController ctrl(QString(), dbPath);
        const QString listId = ctrl.listManager()->addList(QStringLiteral("KB165"));
        ctrl.selectListById(listId);
        while (ctrl.todoProxyModel()->rowCount() > 0) QVERIFY(ctrl.removeTask(false, 0));
        ctrl.addNewTask(QStringLiteral("original title"));
        QCOMPARE(ctrl.todoProxyModel()->rowCount(), 1);
        const qint64 taskId = ctrl.getTaskIdAt(false, 0);

        // The other process (its own connection) renames the task and adds a comment.
        const QString conn = QStringLiteral("kb165_other_process");
        {
            QSqlDatabase other = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
            other.setDatabaseName(dbPath);
            QVERIFY(other.open());
            QSqlQuery q(other);
            q.prepare(QStringLiteral("UPDATE tasks SET description = 'renamed elsewhere', "
                                     "comments_json = :c WHERE id = :id"));
            q.bindValue(QStringLiteral(":c"), QStringLiteral("[{\"author\":\"TUI\",\"created\":\"2026-12-03 10:00\",\"body\":\"from the other process\"}]"));
            q.bindValue(QStringLiteral(":id"), taskId);
            QVERIFY(q.exec());
        }
        QSqlDatabase::removeDatabase(conn);

        // This process still shows the old copy and changes other fields.
        QVERIFY(ctrl.changeTaskPriority(false, 0, QStringLiteral("B")));
        QVERIFY(ctrl.changeTaskStatus(false, 0, QStringLiteral("in_progress")));
        QVERIFY(ctrl.addTaskComment(false, 0, QStringLiteral("from this process")));

        const auto stored = DatabaseManager::instance().loadTask(taskId);
        QVERIFY(stored.has_value());
        QCOMPARE(stored->description(), QStringLiteral("renamed elsewhere"));
        QCOMPARE(stored->priority(), static_cast<quint8>(1));
        QCOMPARE(stored->status(), QStringLiteral("in_progress"));
        QStringList bodies;
        for (const QVariant& c : stored->comments()) bodies << c.toMap().value(QStringLiteral("body")).toString();
        QCOMPARE(bodies, (QStringList{QStringLiteral("from the other process"), QStringLiteral("from this process")}));
    }

    // One GUI and one TUI per database: a second instance of the same kind and database is told apart from
    // the first, can ask it to show its window (with the activation token) and learns its pid; another kind
    // or another database is not blocked, and the lock is free again once the owner is gone, also after a crash.
    void testSecondInstanceOfTheSameDatabaseIsDetected() {
        const QString runtimeDir = m_testSandbox.filePath(QStringLiteral("single_instance_runtime"));
        QVERIFY(QDir().mkpath(runtimeDir));
        const QString dbA = m_testSandbox.filePath(QStringLiteral("single_a.db"));
        const QString dbB = m_testSandbox.filePath(QStringLiteral("single_b.db"));
        using SI = SingleInstance;
        {
            SI first(SI::Kind::Gui, dbA, runtimeDir);
            QCOMPARE(first.claim(), SI::Role::Primary);
            QSignalSpy activated(&first, &SI::activationRequested);

            SI second(SI::Kind::Gui, dbA, runtimeDir);
            QCOMPARE(second.claim(), SI::Role::Secondary);
            QCOMPARE(second.ownerPid(), QCoreApplication::applicationPid());
            // The same file through another spelling of its path is the same database.
            SI viaDots(SI::Kind::Gui, m_testSandbox.filePath(QStringLiteral("single_instance_runtime/../single_a.db")), runtimeDir);
            QCOMPARE(viaDots.socketPath(), second.socketPath());

            // The primary answers from its event loop, so ask from another thread.
            std::atomic<int> answered{-1};
            std::thread asker([&]() {
                SI client(SI::Kind::Gui, dbA, runtimeDir);
                answered = client.activatePrimary(QByteArrayLiteral("token-123"), 5000) ? 1 : 0;
            });
            QTRY_COMPARE_WITH_TIMEOUT(activated.size(), 1, 5000);
            asker.join();
            QCOMPARE(answered.load(), 1);
            QCOMPARE(activated.at(0).at(0).toString(), QStringLiteral("token-123"));

            SI tui(SI::Kind::Tui, dbA, runtimeDir);
            QCOMPARE(tui.claim(), SI::Role::Primary);
            SI otherDb(SI::Kind::Gui, dbB, runtimeDir);
            QCOMPARE(otherDb.claim(), SI::Role::Primary);
        }
        {
            SI again(SI::Kind::Gui, dbA, runtimeDir);
            QCOMPARE(again.claim(), SI::Role::Primary);
            QVERIFY(QFileInfo::exists(again.socketPath()));
        }
        // A crashed owner leaves its lock file (and socket) behind.
        QProcess gone;
        gone.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exit 0")});
        QVERIFY(gone.waitForStarted(5000));
        const qint64 deadPid = gone.processId();
        QVERIFY(gone.waitForFinished(5000));
        QVERIFY(deadPid > 0);
        SI crashed(SI::Kind::Tui, dbB, runtimeDir);
        {
            QFile lock(crashed.lockPath());
            QVERIFY(lock.open(QIODevice::WriteOnly));
            lock.write(QByteArray::number(deadPid) + "\nsh\n" + QSysInfo::machineHostName().toUtf8() + "\n");
        }
        {   // a bound socket whose process is gone: the file stays, nobody accepts
            const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
            QVERIFY(fd >= 0);
            sockaddr_un addr {};
            addr.sun_family = AF_UNIX;
            const QByteArray path = QFile::encodeName(crashed.socketPath());
            QVERIFY(size_t(path.size()) < sizeof addr.sun_path);
            std::memcpy(addr.sun_path, path.constData(), size_t(path.size()));
            QCOMPARE(::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr), 0);
            ::close(fd);
            QVERIFY(QFileInfo::exists(crashed.socketPath()));
        }
        QCOMPARE(crashed.claim(), SI::Role::Primary);
        QLocalSocket probe;  // listening again on the socket path the crashed owner left
        probe.connectToServer(crashed.socketPath());
        QVERIFY(probe.waitForConnected(2000));
    }

    // The task views can be sorted by tracker, key (numbers in numeric order), status, priority, due date, title
    // and type, in both directions; tasks without a value stay last, ties keep the manual order, the setting is
    // shared by all views, a sorted view ignores manual moves, and "off" restores the manual order.
    void testTaskViewsSortByTrackerKeyStatusAndMore() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("task_sort.db"));
        QFile::remove(dbPath);
        AppController ctrl(QString(), dbPath);
        ctrl.settings()->setTaskSortKey(QString());
        ctrl.settings()->setTaskSortDescending(false);
        DatabaseManager& db = DatabaseManager::instance();
        const auto addList = [&](const QString& name, const QString& provider) {
            QVariantMap cfg = ctrl.listManager()->getListConfig(QString());
            cfg[QStringLiteral("name")] = name;
            cfg[QStringLiteral("provider")] = provider;
            if (provider != QLatin1String("SQLite")) {
                cfg[QStringLiteral("serverUrl")] = QStringLiteral("https://%1.example.invalid").arg(provider.toLower());
                cfg[QStringLiteral("apiToken")] = QStringLiteral("token");
            }
            const QString id = ctrl.listManager()->saveListConfig(cfg);
            [&] { QVERIFY(!id.isEmpty()); }();
            return id;
        };
        const QString jira = addList(QStringLiteral("Work"), QStringLiteral("Jira"));
        const QString gitlab = addList(QStringLiteral("Code"), QStringLiteral("GitLab"));
        const QString local = addList(QStringLiteral("Home"), QStringLiteral("SQLite"));
        // YouTrack sorts after "SQLite" by name: only the local-lists-last rule puts the local task after it.
        const QString youtrack = addList(QStringLiteral("Board"), QStringLiteral("YouTrack"));
        int position = 0;
        // Manual order (insertion): the order every tie and "off" must come back to.
        const auto add = [&](const QString& listId, const QString& key, const QString& text, const QString& status,
                             const QString& type) {
            TxtTask t = TxtTask::fromSimpleTxt(text, false, false);
            t.setRemoteKey(key);
            t.setStatus(status);
            const qint64 id = db.insertTask(listId, t, position++);
            [&] { QVERIFY(id > 0); }();
            if (!type.isEmpty()) [&] { QVERIFY(db.tasks().setRemoteIssueType(listId, key, type)); }();
        };
        add(jira, QStringLiteral("HQD-10"), QStringLiteral("(B) HQD-10 zeta due:2026-03-01"), QStringLiteral("in_progress"), QStringLiteral("Story"));
        add(local, QString(), QStringLiteral("alpha chores"), QStringLiteral("todo"), QString());
        add(jira, QStringLiteral("HQD-9"), QStringLiteral("HQD-9 beta due:2026-01-15"), QStringLiteral("todo"), QStringLiteral("Bug"));
        add(gitlab, QStringLiteral("MR!grp/app!3"), QStringLiteral("(A) [MR] gamma"), QStringLiteral("in_progress"), QStringLiteral("Merge request"));
        add(gitlab, QStringLiteral("GL#grp/app#12"), QStringLiteral("(B) GL#grp/app#12 delta"), QStringLiteral("todo"), QStringLiteral("Issue"));
        add(jira, QStringLiteral("ABC-2"), QStringLiteral("ABC-2 epsilon due:2026-02-01"), QStringLiteral("todo"), QString());
        add(youtrack, QStringLiteral("YT-1"), QStringLiteral("YT-1 eta"), QStringLiteral("todo"), QString());
        ctrl.showAllLists();
        auto* proxy = ctrl.todoProxyModel();
        const auto titles = [&]() {
            QStringList out;
            for (int r = 0; r < proxy->rowCount(); ++r) {
                const QString text = proxy->data(proxy->index(r, 0), TaskStoreModel::DescriptionRole).toString();
                out << text.split(QLatin1Char(' ')).filter(QRegularExpression(QStringLiteral("^(alpha|beta|gamma|delta|epsilon|zeta|eta)$"))).value(0);
            }
            return out;
        };
        for (int r = proxy->rowCount() - 1; r >= 0; --r) {  // the new lists' sample tasks
            if (titles().at(r).isEmpty()) QVERIFY(ctrl.removeTask(AppController::TodoView, r));
        }
        const QStringList manual{QStringLiteral("zeta"), QStringLiteral("alpha"), QStringLiteral("beta"),
                                 QStringLiteral("gamma"), QStringLiteral("delta"), QStringLiteral("epsilon"), QStringLiteral("eta")};
        QCOMPARE(titles(), manual);
        const auto sortedBy = [&](const QString& key, bool descending) {
            ctrl.settings()->setTaskSortDescending(descending);
            ctrl.settings()->setTaskSortKey(key);
            return titles();
        };
        // Number: project first, then the number as a number (HQD-9 before HQD-10); no key last both ways.
        QCOMPARE(sortedBy(QStringLiteral("key"), false), (QStringList{QStringLiteral("epsilon"), QStringLiteral("delta"), QStringLiteral("beta"), QStringLiteral("zeta"), QStringLiteral("gamma"), QStringLiteral("eta"), QStringLiteral("alpha")}));
        QCOMPARE(sortedBy(QStringLiteral("key"), true), (QStringList{QStringLiteral("eta"), QStringLiteral("gamma"), QStringLiteral("zeta"), QStringLiteral("beta"), QStringLiteral("delta"), QStringLiteral("epsilon"), QStringLiteral("alpha")}));
        // Tracker: GitLab before Jira, local lists after the trackers; within a list by key.
        QCOMPARE(sortedBy(QStringLiteral("tracker"), false), (QStringList{QStringLiteral("delta"), QStringLiteral("gamma"), QStringLiteral("epsilon"), QStringLiteral("beta"), QStringLiteral("zeta"), QStringLiteral("eta"), QStringLiteral("alpha")}));
        // Status: workflow order, ties in manual order.
        QCOMPARE(sortedBy(QStringLiteral("status"), false), (QStringList{QStringLiteral("alpha"), QStringLiteral("beta"), QStringLiteral("delta"), QStringLiteral("epsilon"), QStringLiteral("eta"), QStringLiteral("zeta"), QStringLiteral("gamma")}));
        // Priority: A, B (manual order between the two Bs), then no priority; descending keeps "none" last.
        QCOMPARE(sortedBy(QStringLiteral("priority"), false), (QStringList{QStringLiteral("gamma"), QStringLiteral("zeta"), QStringLiteral("delta"), QStringLiteral("alpha"), QStringLiteral("beta"), QStringLiteral("epsilon"), QStringLiteral("eta")}));
        QCOMPARE(sortedBy(QStringLiteral("priority"), true), (QStringList{QStringLiteral("zeta"), QStringLiteral("delta"), QStringLiteral("gamma"), QStringLiteral("alpha"), QStringLiteral("beta"), QStringLiteral("epsilon"), QStringLiteral("eta")}));
        QCOMPARE(sortedBy(QStringLiteral("due"), false), (QStringList{QStringLiteral("beta"), QStringLiteral("epsilon"), QStringLiteral("zeta"), QStringLiteral("alpha"), QStringLiteral("gamma"), QStringLiteral("delta"), QStringLiteral("eta")}));
        // Title without the key prefix and the [MR] marker.
        QCOMPARE(sortedBy(QStringLiteral("title"), false), (QStringList{QStringLiteral("alpha"), QStringLiteral("beta"), QStringLiteral("delta"), QStringLiteral("epsilon"), QStringLiteral("eta"), QStringLiteral("gamma"), QStringLiteral("zeta")}));
        QCOMPARE(sortedBy(QStringLiteral("type"), false), (QStringList{QStringLiteral("beta"), QStringLiteral("delta"), QStringLiteral("gamma"), QStringLiteral("zeta"), QStringLiteral("alpha"), QStringLiteral("epsilon"), QStringLiteral("eta")}));

        // All views follow the setting; manual moves are ignored while sorted.
        QCOMPARE(ctrl.doneProxyModel()->sortKey(), QStringLiteral("type"));
        QCOMPARE(ctrl.waitingProxyModel()->sortKey(), QStringLiteral("type"));
        const QStringList beforeMove = titles();
        ctrl.moveTaskRow(AppController::TodoView, 0, 1);
        QCOMPARE(titles(), beforeMove);

        ctrl.settings()->setTaskSortKey(QStringLiteral("bogus"));
        QCOMPARE(ctrl.settings()->taskSortKey(), QString());
        QCOMPARE(titles(), manual);
        ctrl.settings()->setTaskSortKey(QStringLiteral("due"));
        ctrl.settings()->setTaskSortKey(QString());
        QCOMPARE(titles(), manual);
        ctrl.moveTaskRow(AppController::TodoView, 0, 1);  // manual order again: moves work
        QCOMPARE(titles().first(), QStringLiteral("alpha"));
    }

    // Open tasks are split over three views by status: To-Do (todo, in_progress), Waiting (review, waiting)
    // and On Hold (blocked, paused). Tasks are addressed by (view, proxy row), so every action must reach
    // the task shown in that view, and a task changed to a status of another view moves there.
    void testWaitingAndOnHoldTasksHaveTheirOwnViews() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("task_views.db"));
        QFile::remove(dbPath);
        AppController ctrl(QString(), dbPath);
        const QString listId = ctrl.listManager()->addList(QStringLiteral("Views"));
        ctrl.selectListById(listId);
        while (ctrl.todoProxyModel()->rowCount() > 0) QVERIFY(ctrl.removeTask(AppController::TodoView, 0));
        for (const char* text : {"plain", "answer", "vendor", "later", "review"}) ctrl.addNewTask(QString::fromLatin1(text));
        auto* todo = ctrl.todoProxyModel();
        auto* waiting = ctrl.waitingProxyModel();
        auto* onHold = ctrl.onHoldProxyModel();
        const auto rowOf = [](TaskFilterProxyModel* proxy, const QString& text) {
            for (int r = 0; r < proxy->rowCount(); ++r) {
                if (proxy->data(proxy->index(r, 0), TaskStoreModel::DescriptionRole).toString() == text) return r;
            }
            return -1;
        };
        const auto texts = [](TaskFilterProxyModel* proxy) {
            QStringList t;
            for (int r = 0; r < proxy->rowCount(); ++r) t << proxy->data(proxy->index(r, 0), TaskStoreModel::DescriptionRole).toString();
            t.sort();
            return t;
        };
        QVERIFY(ctrl.changeTaskStatus(AppController::TodoView, rowOf(todo, QStringLiteral("answer")), QStringLiteral("waiting")));
        QVERIFY(ctrl.changeTaskStatus(AppController::TodoView, rowOf(todo, QStringLiteral("vendor")), QStringLiteral("blocked")));
        QVERIFY(ctrl.changeTaskStatus(AppController::TodoView, rowOf(todo, QStringLiteral("later")), QStringLiteral("paused")));
        QVERIFY(ctrl.changeTaskStatus(AppController::TodoView, rowOf(todo, QStringLiteral("review")), QStringLiteral("review")));
        QCOMPARE(texts(todo), QStringList{QStringLiteral("plain")});
        QCOMPARE(texts(waiting), (QStringList{QStringLiteral("answer"), QStringLiteral("review")}));
        QCOMPARE(texts(onHold), (QStringList{QStringLiteral("later"), QStringLiteral("vendor")}));
        QCOMPARE(ctrl.doneProxyModel()->rowCount(), 0);

        // The sub-status filter works inside a view.
        waiting->setStatusFilter(QStringLiteral("waiting"));
        QCOMPARE(texts(waiting), QStringList{QStringLiteral("answer")});
        waiting->setStatusFilter(QString());

        // Actions by (view, row) reach the task shown in that view.
        const int answerRow = rowOf(waiting, QStringLiteral("answer"));
        const qint64 answerId = waiting->data(waiting->index(answerRow, 0), TaskStoreModel::IdRole).toLongLong();
        QCOMPARE(ctrl.getTaskIdAt(AppController::WaitingView, answerRow), answerId);
        QCOMPARE(ctrl.findProxyRowByTaskId(AppController::WaitingView, answerId), answerRow);
        QCOMPARE(ctrl.getTaskDetailsAt(AppController::WaitingView, answerRow).value(QStringLiteral("description")).toString(),
                 QStringLiteral("answer"));
        QVERIFY(ctrl.updateTaskText(AppController::WaitingView, answerRow, QStringLiteral("answer received")));
        QVERIFY(rowOf(waiting, QStringLiteral("answer received")) >= 0);
        QVERIFY(ctrl.addTaskComment(AppController::OnHoldView, rowOf(onHold, QStringLiteral("vendor")), QStringLiteral("asked again")));
        QCOMPARE(ctrl.getTaskDetailsAt(AppController::OnHoldView, rowOf(onHold, QStringLiteral("vendor")))
                     .value(QStringLiteral("comments")).toList().size(), 1);

        // Back to work: the task returns to To-Do; done from On Hold goes to Done.
        QVERIFY(ctrl.changeTaskStatus(AppController::WaitingView, rowOf(waiting, QStringLiteral("answer received")), QStringLiteral("in_progress")));
        QCOMPARE(texts(todo), (QStringList{QStringLiteral("answer received"), QStringLiteral("plain")}));
        QVERIFY(ctrl.toggleTaskDone(AppController::OnHoldView, rowOf(onHold, QStringLiteral("later"))));
        QCOMPARE(texts(onHold), QStringList{QStringLiteral("vendor")});
        QCOMPARE(texts(ctrl.doneProxyModel()), QStringList{QStringLiteral("later")});
        QVERIFY(ctrl.removeTask(AppController::OnHoldView, 0));
        QCOMPARE(onHold->rowCount(), 0);

        // A waiting task can still be made the active (timed) task: the active row is a source row.
        const int reviewSource = waiting->mapToSourceRow(rowOf(waiting, QStringLiteral("review")));
        ctrl.setActiveTodoRow(reviewSource);
        QCOMPARE(ctrl.timer()->activeTaskDescription(), QStringLiteral("review"));
    }

    // The "today"/"overdue" filters were evaluated once: a task due tomorrow stayed hidden under "today" after
    // midnight, and one due today did not move to "overdue", until the filter or the list was changed by hand.
    void testDueFiltersFollowTheDateAtMidnight() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("due_midnight.db"));
        QFile::remove(dbPath);
        AppController ctrl(QString(), dbPath);
        const QString listId = ctrl.listManager()->addList(QStringLiteral("Due"));
        ctrl.selectListById(listId);
        while (ctrl.todoProxyModel()->rowCount() > 0) QVERIFY(ctrl.removeTask(false, 0));
        const QDate evening(2030, 1, 1);
        ctrl.addNewTask(QStringLiteral("call back due:%1").arg(evening.addDays(1).toString(Qt::ISODate)));
        auto* proxy = ctrl.todoProxyModel();
        ctrl.followCurrentDate(evening);
        proxy->setDueFilter(QStringLiteral("today"));
        QCOMPARE(proxy->rowCount(), 0);

        ctrl.followCurrentDate(evening.addDays(1));  // midnight
        QCOMPARE(proxy->rowCount(), 1);
        proxy->setDueFilter(QStringLiteral("overdue"));
        QCOMPARE(proxy->rowCount(), 0);
        ctrl.followCurrentDate(evening.addDays(2));
        QCOMPARE(proxy->rowCount(), 1);
    }

    void testChangesFromAnotherProcessAreShown() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("external_changes.db"));
        QFile::remove(dbPath);
        AppController ctrl(QString(), dbPath);
        const QString listId = ctrl.listManager()->addList(QStringLiteral("Shared"));
        ctrl.selectListById(listId);
        while (ctrl.todoProxyModel()->rowCount() > 0) QVERIFY(ctrl.removeTask(false, 0));
        ctrl.addNewTask(QStringLiteral("first"));
        ctrl.addNewTask(QStringLiteral("second"));
        ctrl.setActiveTodoRow(0);
        const qint64 activeId = ctrl.timer()->activeTaskId();
        QVERIFY(activeId >= 0);
        QVERIFY(!ctrl.checkForExternalChanges());  // nothing changed by anyone else

        const QString conn = QStringLiteral("external_changes_other");
        auto otherProcess = [&](const QString& sql) {
            {
                QSqlDatabase other = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
                other.setDatabaseName(dbPath);
                QVERIFY(other.open());
                QSqlQuery q(other);
                QVERIFY2(q.exec(sql), qPrintable(q.lastError().text()));
            }
            QSqlDatabase::removeDatabase(conn);
        };
        auto descriptions = [&]() {
            QStringList d;
            auto* m = ctrl.todoProxyModel();
            for (int r = 0; r < m->rowCount(); ++r) d << m->data(m->index(r, 0), TaskStoreModel::DescriptionRole).toString();
            return d;
        };

        auto* source = qobject_cast<TaskStoreModel*>(ctrl.todoProxyModel()->sourceModel());
        QSignalSpy resets(source, &QAbstractItemModel::modelReset);
        otherProcess(QStringLiteral("UPDATE tasks SET description = 'first renamed' WHERE id = %1").arg(activeId));
        QVERIFY(ctrl.checkForExternalChanges());
        QVERIFY2(descriptions().contains(QStringLiteral("first renamed")), qPrintable(descriptions().join(QLatin1Char('|'))));
        QCOMPARE(resets.size(), 0);
        QCOMPARE(ctrl.timer()->activeTaskId(), activeId);
        QCOMPARE(ctrl.timer()->activeTaskDescription(), QStringLiteral("first renamed"));

        otherProcess(QStringLiteral("INSERT INTO tasks (list_id, description, sort_order) VALUES ('%1', 'added elsewhere', 9)").arg(listId));
        QVERIFY(ctrl.checkForExternalChanges());
        QVERIFY(descriptions().contains(QStringLiteral("added elsewhere")));
        QCOMPARE(ctrl.timer()->activeTaskId(), activeId);

        const int lists = ctrl.listManager()->rowCount();
        otherProcess(QStringLiteral("INSERT INTO lists (id, name, provider, sort_order) VALUES ('ext_list', 'From TUI', 'SQLite', 5)"));
        QVERIFY(ctrl.checkForExternalChanges());
        QCOMPARE(ctrl.listManager()->rowCount(), lists + 1);
    }

    // KB-143: switchToNextTask/switchToPreviousTask (Alt+Down/Up, tray, mini player) stepped through
    // the unfiltered source rows, so with a filter active they made hidden tasks the active one.
    void testNextAndPreviousTaskFollowTheFilteredList() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb143_switch.db"));
        QFile::remove(dbPath);
        AppController ctrl(QString(), dbPath);
        const QString listId = ctrl.listManager()->addList(QStringLiteral("KB143"));
        ctrl.selectListById(listId);
        while (ctrl.todoProxyModel()->rowCount() > 0) QVERIFY(ctrl.removeTask(false, 0));
        for (const char* text : {"kb143 one +shown", "kb143 two +hidden", "kb143 three +hidden", "kb143 four +shown",
                                 "kb143 five +hidden"}) {
            ctrl.addNewTask(QString::fromUtf8(text));
        }
        auto* source = qobject_cast<TaskStoreModel*>(ctrl.todoProxyModel()->sourceModel());
        QVERIFY(source);
        QCOMPARE(source->rowCount(), 5);
        auto sourceRowOf = [&](const QString& text) {
            for (int i = 0; i < source->rowCount(); ++i) {
                if (source->taskAt(i).description().startsWith(text)) return i;
            }
            return -1;
        };
        auto activeText = [&]() { return source->taskAt(ctrl.activeTodoRow()).description(); };

        ctrl.todoProxyModel()->setFilterQuery(QStringLiteral("+shown"));
        QCOMPARE(ctrl.todoProxyModel()->rowCount(), 2);
        ctrl.setActiveTodoRow(sourceRowOf(QStringLiteral("kb143 one")));
        QVERIFY(ctrl.hasNextTask());
        QVERIFY(!ctrl.hasPreviousTask());

        ctrl.switchToNextTask();
        QVERIFY2(activeText().startsWith(QStringLiteral("kb143 four")), qPrintable(activeText()));
        QVERIFY(!ctrl.hasNextTask());
        QVERIFY(ctrl.hasPreviousTask());
        ctrl.switchToNextTask();  // already the last visible task
        QVERIFY2(activeText().startsWith(QStringLiteral("kb143 four")), qPrintable(activeText()));

        ctrl.switchToPreviousTask();
        QVERIFY2(activeText().startsWith(QStringLiteral("kb143 one")), qPrintable(activeText()));

        // The active task itself is filtered out: step to the nearest visible one in that direction.
        ctrl.todoProxyModel()->setFilterQuery(QString());
        ctrl.setActiveTodoRow(sourceRowOf(QStringLiteral("kb143 two")));
        ctrl.todoProxyModel()->setFilterQuery(QStringLiteral("+shown"));
        QVERIFY(ctrl.hasNextTask());
        QVERIFY(ctrl.hasPreviousTask());
        ctrl.switchToNextTask();
        QVERIFY2(activeText().startsWith(QStringLiteral("kb143 four")), qPrintable(activeText()));
        ctrl.todoProxyModel()->setFilterQuery(QString());
        ctrl.setActiveTodoRow(sourceRowOf(QStringLiteral("kb143 three")));
        ctrl.todoProxyModel()->setFilterQuery(QStringLiteral("+shown"));
        ctrl.switchToPreviousTask();
        QVERIFY2(activeText().startsWith(QStringLiteral("kb143 one")), qPrintable(activeText()));

        // Nothing visible: nothing to switch to.
        ctrl.todoProxyModel()->setFilterQuery(QStringLiteral("+nomatch"));
        QVERIFY(!ctrl.hasNextTask());
        QVERIFY(!ctrl.hasPreviousTask());
        const int before = ctrl.activeTodoRow();
        ctrl.switchToNextTask();
        ctrl.switchToPreviousTask();
        QCOMPARE(ctrl.activeTodoRow(), before);
        ctrl.todoProxyModel()->setFilterQuery(QString());
    }
};

QTEST_MAIN(TestCore)
#include "tst_core.moc"
