// Tracker features on the controller side: links, pending changes, queued edits.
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

class TestRemote : public QObject {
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

    // GUI and TUI on one database: each process showed its own copy until it reloaded the list by hand.
    // Changes committed by another process (PRAGMA data_version) are picked up now: changed tasks are updated
    // in place (no model reset, so scrolling, editing and the active task stay), new or removed tasks reload
    // the list, and the lists are reloaded only when they changed themselves.
    // The details dialog gets a task's related issues with a browser URL, a translated label for parent and
    // sub-task, and whether the related issue is a task of the same list (and closed there).
    void testTaskLinksCarryUrlsAndLocalState() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("task_links.db"));
        QFile::remove(dbPath);
        AppController ctrl(QString(), dbPath);
        QVariantMap cfg = ctrl.listManager()->getListConfig(QString());
        cfg[QStringLiteral("name")] = QStringLiteral("Links");
        cfg[QStringLiteral("provider")] = QStringLiteral("Jira");
        cfg[QStringLiteral("serverUrl")] = QStringLiteral("https://jira.example.invalid");
        const QString listId = ctrl.listManager()->saveListConfig(cfg);
        QVERIFY(!listId.isEmpty());
        const TodoListEntry entry = ctrl.listManager()->entry(ctrl.listManager()->indexOfId(listId));

        RemoteIssueItem main;
        main.key = QStringLiteral("LNK-1");
        main.description = QStringLiteral("LNK-1 Main");
        main.remoteStatus = QStringLiteral("Blocked");
        main.linksFetched = true;
        main.links = {
            QVariantMap{{"kind", "parent"}, {"relation", ""}, {"key", "LNK-100"}, {"summary", "Epic"}, {"status", "In Progress"}},
            QVariantMap{{"kind", "link"}, {"relation", "is blocked by"}, {"key", "LNK-2"}, {"summary", "Dependency"}, {"status", "Done"}},
        };
        RemoteIssueItem dependency;
        dependency.key = QStringLiteral("LNK-2");
        dependency.description = QStringLiteral("LNK-2 Dependency");
        dependency.remoteStatus = QStringLiteral("Done");
        ctrl.issueTracker()->processSyncedItems(entry, {main, dependency}, QStringLiteral("Jira"), false, false, false);

        qint64 mainId = -1;
        for (const TxtTask& t : DatabaseManager::instance().loadTasks(listId, false)) {
            if (t.remoteKey() == QStringLiteral("LNK-1")) mainId = t.id();
        }
        QVERIFY(mainId > 0);
        const QVariantList links = ctrl.getTaskLinksById(mainId);
        QCOMPARE(links.size(), 2);
        const QVariantMap parent = links.at(0).toMap();
        QCOMPARE(parent.value("label").toString(), QCoreApplication::translate("gofi::AppController", "Parent"));
        QCOMPARE(parent.value("url").toString(), QStringLiteral("https://jira.example.invalid/browse/LNK-100"));
        QCOMPARE(parent.value("inList").toBool(), false);
        const QVariantMap blocker = links.at(1).toMap();
        QCOMPARE(blocker.value("label").toString(), QStringLiteral("is blocked by"));
        QCOMPARE(blocker.value("inList").toBool(), true);
        QCOMPARE(blocker.value("closedInList").toBool(), true);
        QVERIFY(ctrl.getTaskLinksById(-1).isEmpty());
    }

    // Moving a tracker task between open statuses (e.g. To-Do -> Blocked) queues the change for trackers
    // that can express it (Jira); for GitHub, which only knows open and closed, nothing is queued and the
    // status stays local.
    void testOpenStatusChangeIsQueuedOnlyWhereTheTrackerCanTakeIt() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("open_status_queue.db"));
        QFile::remove(dbPath);
        AppController ctrl(QString(), dbPath);
        DatabaseManager& db = DatabaseManager::instance();
        const auto addList = [&](const QString& provider) {
            QVariantMap cfg = ctrl.listManager()->getListConfig(QString());
            cfg[QStringLiteral("name")] = provider;
            cfg[QStringLiteral("provider")] = provider;
            cfg[QStringLiteral("serverUrl")] = QStringLiteral("https://%1.example.invalid").arg(provider.toLower());
            cfg[QStringLiteral("apiToken")] = QStringLiteral("token");
            cfg[QStringLiteral("syncStatusToRemote")] = true;
            return ctrl.listManager()->saveListConfig(cfg);
        };
        for (const QString& provider : {QStringLiteral("Jira"), QStringLiteral("GitHub")}) {
            const QString listId = addList(provider);
            QVERIFY(!listId.isEmpty());
            const QString key = provider == QLatin1String("Jira") ? QStringLiteral("J-1") : QStringLiteral("GH#o/r#1");
            TxtTask t = TxtTask::fromSimpleTxt(key + QStringLiteral(" Task"), false, false);
            t.setRemoteKey(key);
            QVERIFY(db.insertTask(listId, t, 0) > 0);
            ctrl.selectListById(listId);
            int row = -1;
            for (int r = 0; r < ctrl.todoProxyModel()->rowCount(); ++r) {
                if (ctrl.todoProxyModel()->data(ctrl.todoProxyModel()->index(r, 0), TaskStoreModel::RemoteKeyRole).toString() == key) row = r;
            }
            QVERIFY(row >= 0);
            QVERIFY(ctrl.changeTaskStatus(AppController::TodoView, row, QStringLiteral("blocked")));
            const QVector<OutboxEntry> queued = db.outbox().loadOutbox(listId);
            if (provider == QLatin1String("Jira")) {
                QCOMPARE(queued.size(), 1);
                QCOMPARE(queued.first().payload, QStringLiteral("blocked"));
                QCOMPARE(queued.first().done, false);
            } else {
                QVERIFY(queued.isEmpty());
            }
            QCOMPARE(ctrl.onHoldProxyModel()->rowCount(), 1);
        }
    }

    // The other side of reported links is shown too: the merge request that closes an issue, the sub-tasks
    // of a parent, the issue a task blocks. Redmine relations name only the issue number, so a key with
    // another project still finds the task of the list.
    void testReverseLinksAndRedmineNumbersAreRelated() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("reverse_links.db"));
        QFile::remove(dbPath);
        AppController ctrl(QString(), dbPath);
        DatabaseManager& db = DatabaseManager::instance();
        const auto addList = [&](const QString& name, const QString& provider) {
            QVariantMap cfg = ctrl.listManager()->getListConfig(QString());
            cfg[QStringLiteral("name")] = name;
            cfg[QStringLiteral("provider")] = provider;
            cfg[QStringLiteral("serverUrl")] = QStringLiteral("https://%1.example.invalid").arg(provider.toLower());
            const QString id = ctrl.listManager()->saveListConfig(cfg);
            [&] { QVERIFY(!id.isEmpty()); }();
            return id;
        };
        const auto addTask = [&](const QString& listId, const QString& key, const QString& text, const QVariantList& links) {
            TxtTask t = TxtTask::fromSimpleTxt(text, false, false);
            t.setRemoteKey(key);
            const qint64 id = db.insertTask(listId, t, 0);
            [&] { QVERIFY(id > 0); }();
            if (!links.isEmpty()) [&] { QVERIFY(db.tasks().setRemoteIssueLinks(listId, key, links)); }();
            return id;
        };
        const auto link = [](const QString& kind, const QString& relation, const QString& key) {
            return QVariantMap{{"kind", kind}, {"relation", relation}, {"key", key}, {"summary", ""}, {"status", ""}};
        };
        const auto labels = [&](qint64 taskId) {
            QStringList got;
            for (const QVariant& v : ctrl.getTaskLinksById(taskId)) {
                got << v.toMap().value("label").toString() + QLatin1Char('|') + v.toMap().value("key").toString();
            }
            got.sort();
            return got;
        };
        const auto trc = [](const char* s) { return QCoreApplication::translate("gofi::AppController", s); };
        const auto sorted = [](QStringList l) { l.sort(); return l; };  // translated labels sort differently per language

        const QString gitlab = addList(QStringLiteral("GL"), QStringLiteral("GitLab"));
        const qint64 issue = addTask(gitlab, QStringLiteral("GL#grp/proj#12"), QStringLiteral("GL#12 Login broken"), {});
        addTask(gitlab, QStringLiteral("MR!grp/proj!5"), QStringLiteral("[MR] MR!5 Fix login"), {link("link", "closes", "GL#grp/proj#12")});
        addTask(gitlab, QStringLiteral("MR!grp/proj!6"), QStringLiteral("[MR] MR!6 Other"), {link("link", "closes", "GL#grp/proj#99")});
        QCOMPARE(labels(issue), (QStringList{trc("Merge request") + QStringLiteral("|MR!grp/proj!5")}));

        const QString redmine = addList(QStringLiteral("RM"), QStringLiteral("Redmine"));
        const qint64 parent = addTask(redmine, QStringLiteral("RM#web#7"), QStringLiteral("RM#7 Epic"), {});
        // Issue 10 reports its parent and that it blocks issue 11, which is stored under project "ops".
        const qint64 child = addTask(redmine, QStringLiteral("RM#web#10"), QStringLiteral("RM#10 Main"),
                                     {link("parent", "", "RM#web#7"), link("link", "blocks", "RM#web#11")});
        const qint64 blocked = addTask(redmine, QStringLiteral("RM#ops#11"), QStringLiteral("RM#11 Ops work"), {});
        QCOMPARE(labels(child), sorted({QStringLiteral("blocks|RM#ops#11"), trc("Parent") + QStringLiteral("|RM#web#7")}));
        QCOMPARE(labels(parent), (QStringList{trc("Sub-task") + QStringLiteral("|RM#web#10")}));
        QCOMPARE(labels(blocked), (QStringList{QStringLiteral("is blocked by|RM#web#10")}));
    }

    // Editing a tracker task's title or priority queues the change for its tracker, where the tracker can take
    // it; editing only a tag does not, and local lists never queue anything.
    // Title / priority edits go to the tracker only while the list's setting allows it; status
    // changes have their own setting and are not affected.
    void testListSettingDecidesWhetherTitleAndPriorityEditsAreSent() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("field_edits_setting.db"));
        QFile::remove(dbPath);
        AppController ctrl(QString(), dbPath);
        DatabaseManager& db = DatabaseManager::instance();
        QVariantMap cfg = ctrl.listManager()->getListConfig(QString());
        QCOMPARE(cfg.value(QStringLiteral("syncFieldsToRemote")).toBool(), true);  // on for a new list
        cfg[QStringLiteral("name")] = QStringLiteral("Work");
        cfg[QStringLiteral("provider")] = QStringLiteral("Jira");
        cfg[QStringLiteral("serverUrl")] = QStringLiteral("https://jira.example.invalid");
        cfg[QStringLiteral("apiToken")] = QStringLiteral("token");
        cfg[QStringLiteral("syncStatusToRemote")] = true;
        cfg[QStringLiteral("syncFieldsToRemote")] = false;
        const QString jira = ctrl.listManager()->saveListConfig(cfg);
        QVERIFY(!jira.isEmpty());
        QCOMPARE(ctrl.listManager()->getListConfig(jira).value(QStringLiteral("syncFieldsToRemote")).toBool(), false);
        QCOMPARE(ctrl.listManager()->entry(ctrl.listManager()->indexOfId(jira)).syncFieldsToRemote, false);
        ctrl.listManager()->reloadFromDatabase();  // read back from the database, not the cached entry
        QCOMPARE(ctrl.listManager()->entry(ctrl.listManager()->indexOfId(jira)).syncFieldsToRemote, false);

        TxtTask t = TxtTask::fromSimpleTxt(QStringLiteral("HQD-7 Fix export +hqd"), false, false);
        t.setRemoteKey(QStringLiteral("HQD-7"));
        QVERIFY(db.insertTask(jira, t, 0) > 0);
        ctrl.selectListById(jira);
        const auto row = [&] {
            for (int r = 0; r < ctrl.todoProxyModel()->rowCount(); ++r) {
                if (ctrl.todoProxyModel()->data(ctrl.todoProxyModel()->index(r, 0), TaskStoreModel::RemoteKeyRole).toString() == QLatin1String("HQD-7")) return r;
            }
            return -1;
        };
        const auto queuedKinds = [&] {
            QStringList out;
            for (const OutboxEntry& e : db.outbox().loadOutbox(jira)) out << e.kind;
            out.sort();
            return out;
        };
        QVERIFY(row() >= 0);
        QVERIFY(ctrl.updateTaskText(AppController::TodoView, row(), QStringLiteral("HQD-7 Fix CSV export +hqd")));
        QVERIFY(ctrl.changeTaskPriority(AppController::TodoView, row(), QStringLiteral("A")));
        QCOMPARE(queuedKinds(), QStringList());
        QVERIFY(ctrl.changeTaskStatus(AppController::TodoView, row(), QStringLiteral("done")));
        QCOMPARE(queuedKinds(), QStringList{QString::fromLatin1(OutboxRepository::StatusKind)});

        // Switched on again (and kept across a reload of the lists): edits are queued.
        const QString before = db.listsSignature();
        cfg = ctrl.listManager()->getListConfig(jira);
        cfg[QStringLiteral("syncFieldsToRemote")] = true;
        QCOMPARE(ctrl.listManager()->saveListConfig(cfg), jira);
        QVERIFY(db.listsSignature() != before);  // the other process (GUI / TUI) notices the change
        ctrl.listManager()->reloadFromDatabase();
        QCOMPARE(ctrl.listManager()->entry(ctrl.listManager()->indexOfId(jira)).syncFieldsToRemote, true);
        ctrl.selectListById(jira);
        TxtTask t2 = TxtTask::fromSimpleTxt(QStringLiteral("HQD-8 Second +hqd"), false, false);
        t2.setRemoteKey(QStringLiteral("HQD-8"));
        QVERIFY(db.insertTask(jira, t2, 0) > 0);
        ctrl.selectListById(jira);
        int r8 = -1;
        for (int r = 0; r < ctrl.todoProxyModel()->rowCount(); ++r) {
            if (ctrl.todoProxyModel()->data(ctrl.todoProxyModel()->index(r, 0), TaskStoreModel::RemoteKeyRole).toString() == QLatin1String("HQD-8")) r8 = r;
        }
        QVERIFY(r8 >= 0);
        QVERIFY(ctrl.changeTaskPriority(AppController::TodoView, r8, QStringLiteral("B")));
        QVERIFY(queuedKinds().contains(QString::fromLatin1(OutboxRepository::PriorityKind)));
    }

    void testTitleAndPriorityEditsAreQueued() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("field_edits.db"));
        QFile::remove(dbPath);
        AppController ctrl(QString(), dbPath);
        DatabaseManager& db = DatabaseManager::instance();
        const auto addList = [&](const QString& provider) {
            QVariantMap cfg = ctrl.listManager()->getListConfig(QString());
            cfg[QStringLiteral("name")] = provider;
            cfg[QStringLiteral("provider")] = provider;
            if (provider != QLatin1String("SQLite")) {
                cfg[QStringLiteral("serverUrl")] = QStringLiteral("https://%1.example.invalid").arg(provider.toLower());
                cfg[QStringLiteral("apiToken")] = QStringLiteral("token");
            }
            const QString id = ctrl.listManager()->saveListConfig(cfg);
            [&] { QVERIFY(!id.isEmpty()); }();
            return id;
        };
        const auto rowOf = [&](const QString& key) {
            for (int r = 0; r < ctrl.todoProxyModel()->rowCount(); ++r) {
                if (ctrl.todoProxyModel()->data(ctrl.todoProxyModel()->index(r, 0), TaskStoreModel::RemoteKeyRole).toString() == key) return r;
            }
            return -1;
        };
        const auto queued = [&](const QString& listId) {
            QStringList out;
            for (const OutboxEntry& e : db.outbox().loadOutbox(listId)) out << e.kind + QLatin1Char('=') + e.payload;
            return out;
        };

        const QString jira = addList(QStringLiteral("Jira"));
        TxtTask t = TxtTask::fromSimpleTxt(QStringLiteral("HQD-1 Fix billing +hqd @todo"), false, false);
        t.setRemoteKey(QStringLiteral("HQD-1"));
        QVERIFY(db.insertTask(jira, t, 0) > 0);
        ctrl.selectListById(jira);
        QVERIFY(rowOf(QStringLiteral("HQD-1")) >= 0);
        QVERIFY(ctrl.updateTaskText(AppController::TodoView, rowOf(QStringLiteral("HQD-1")), QStringLiteral("HQD-1 Fix billing +hqd +urgent @todo")));
        QCOMPARE(queued(jira), QStringList());  // a tag only
        QVERIFY(ctrl.updateTaskText(AppController::TodoView, rowOf(QStringLiteral("HQD-1")), QStringLiteral("HQD-1 Fix billing rounding +hqd @todo")));
        QCOMPARE(queued(jira), (QStringList{QStringLiteral("title=Fix billing rounding")}));
        QVERIFY(ctrl.changeTaskPriority(AppController::TodoView, rowOf(QStringLiteral("HQD-1")), QStringLiteral("B")));
        QCOMPARE(queued(jira), (QStringList{QStringLiteral("title=Fix billing rounding"), QStringLiteral("priority=B")}));
        const qint64 taskId = ctrl.getTaskIdAt(AppController::TodoView, rowOf(QStringLiteral("HQD-1")));
        QVERIFY(ctrl.changeTaskPriorityById(taskId, QStringLiteral("A")));
        QCOMPARE(queued(jira), (QStringList{QStringLiteral("title=Fix billing rounding"), QStringLiteral("priority=A")}));  // replaces
        // A sync before the tracker confirms keeps the queued priority instead of the tracker's old one.
        RemoteIssueItem item;
        item.key = QStringLiteral("HQD-1");
        item.description = QStringLiteral("HQD-1 Fix billing +hqd @todo");
        item.remoteStatus = QStringLiteral("To Do");
        item.remotePriority = QStringLiteral("Low");
        item.priority = 3;
        const TodoListEntry jiraEntry = ctrl.listManager()->entry(ctrl.listManager()->indexOfId(jira));
        ctrl.issueTracker()->processSyncedItems(jiraEntry, {item}, QStringLiteral("Jira"), false, false, false);
        quint8 synced = TxtTask::NoPriority;
        for (const TxtTask& task : db.loadTasks(jira, false)) if (task.remoteKey() == QLatin1String("HQD-1")) synced = task.priority();
        QCOMPARE(synced, static_cast<quint8>(0));
        bool listed = false;
        for (const QVariant& v : ctrl.pendingRemoteChanges()) {
            if (v.toMap().value("text").toString() == QCoreApplication::translate("gofi::AppController", "Title → %1").arg(QStringLiteral("Fix billing rounding"))) listed = true;
        }
        QVERIFY(listed);

        const QString github = addList(QStringLiteral("GitHub"));
        TxtTask g = TxtTask::fromSimpleTxt(QStringLiteral("GH#4 Crash on start +r @open"), false, false);
        g.setRemoteKey(QStringLiteral("GH#o/r#4"));
        QVERIFY(db.insertTask(github, g, 0) > 0);
        ctrl.selectListById(github);
        QVERIFY(ctrl.changeTaskPriority(AppController::TodoView, rowOf(QStringLiteral("GH#o/r#4")), QStringLiteral("A")));
        QCOMPARE(queued(github), QStringList());  // GitHub priorities are labels
        QVERIFY(ctrl.updateTaskText(AppController::TodoView, rowOf(QStringLiteral("GH#o/r#4")), QStringLiteral("GH#4 Crash on start-up +r @open")));
        QCOMPARE(queued(github), (QStringList{QStringLiteral("title=Crash on start-up")}));

        const QString local = addList(QStringLiteral("SQLite"));
        TxtTask l = TxtTask::fromSimpleTxt(QStringLiteral("LOC-1 Local"), false, false);
        l.setRemoteKey(QStringLiteral("LOC-1"));
        QVERIFY(db.insertTask(local, l, 0) > 0);
        ctrl.selectListById(local);
        QVERIFY(ctrl.updateTaskText(AppController::TodoView, rowOf(QStringLiteral("LOC-1")), QStringLiteral("LOC-1 Local renamed")));
        QCOMPARE(queued(local), QStringList());
    }

    // Changes and worklogs that have not reached their tracker are listed (all lists, oldest first) and
    // counted; an entry can be dropped, and a confirmed change leaves the list.
    void testPendingRemoteChangesAreListedAndCanBeDropped() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("pending_remote.db"));
        QFile::remove(dbPath);
        AppController ctrl(QString(), dbPath);
        DatabaseManager& db = DatabaseManager::instance();
        QCOMPARE(ctrl.pendingRemoteCount(), 0);
        QVariantMap cfg = ctrl.listManager()->getListConfig(QString());
        cfg[QStringLiteral("name")] = QStringLiteral("Work");
        cfg[QStringLiteral("provider")] = QStringLiteral("Jira");
        cfg[QStringLiteral("serverUrl")] = QStringLiteral("https://jira.example.invalid");
        cfg[QStringLiteral("apiToken")] = QStringLiteral("token");
        cfg[QStringLiteral("syncStatusToRemote")] = true;
        const QString listId = ctrl.listManager()->saveListConfig(cfg);
        QVERIFY(!listId.isEmpty());
        const TodoListEntry entry = ctrl.listManager()->entry(ctrl.listManager()->indexOfId(listId));
        TxtTask t = TxtTask::fromSimpleTxt(QStringLiteral("J-1 Task"), false, false);
        t.setRemoteKey(QStringLiteral("J-1"));
        const qint64 taskId = db.insertTask(listId, t, 0);
        QVERIFY(taskId > 0);

        // Worklogs: one from 20 days ago (no longer retried), one from an hour ago; a confirmed one is not listed.
        const QDateTime now = QDateTime::currentDateTimeUtc();
        const qint64 oldLog = db.insertActivityLog(listId, QStringLiteral("Work"), taskId, QStringLiteral("J-1"), QStringLiteral("Task"),
                                                   now.addDays(-20), 1500, now.addDays(-20).addSecs(1500), false);
        const qint64 newLog = db.insertActivityLog(listId, QStringLiteral("Work"), taskId, QStringLiteral("J-1"), QStringLiteral("Task"),
                                                   now.addSecs(-3600), 3900, now.addSecs(-3600 + 3900), false);
        db.insertActivityLog(listId, QStringLiteral("Work"), taskId, QStringLiteral("J-1"), QStringLiteral("Task"),
                             now.addSecs(-7200), 600, now.addSecs(-6600), true);
        QVERIFY(db.markActivityWorklogPending(oldLog));
        QVERIFY(db.markActivityWorklogPending(newLog));

        QSignalSpy countSpy(&ctrl, &AppController::pendingRemoteCountChanged);
        ctrl.issueTracker()->queueStatusChange(entry, QStringLiteral("J-1"), false, QStringLiteral("blocked"));
        ctrl.issueTracker()->queueComment(entry, QStringLiteral("J-1"), QStringLiteral("Deployed to staging\nsecond line"));
        QVERIFY(countSpy.count() >= 1);  // queueing alone updates the count, without waiting for the 2 s poll
        QCOMPARE(ctrl.pendingRemoteCount(), 4);

        QVariantList pending = ctrl.pendingRemoteChanges();
        QStringList got;
        for (const QVariant& v : pending) {
            const QVariantMap m = v.toMap();
            got << QStringLiteral("%1|%2|%3|%4|%5").arg(m.value("type").toString(), m.value("key").toString(), m.value("text").toString(),
                                                        m.value("listName").toString(), m.value("stale").toBool() ? QStringLiteral("stale") : QString());
        }
        const auto trc = [](const char* s) { return QCoreApplication::translate("gofi::AppController", s); };
        QCOMPARE(got, (QStringList{
            QStringLiteral("worklog|J-1|%1|Work|stale").arg(trc("Worklog %1").arg(QStringLiteral("25m"))),
            QStringLiteral("worklog|J-1|%1|Work|").arg(trc("Worklog %1").arg(QStringLiteral("1h 05m"))),
            QStringLiteral("status|J-1|%1|Work|").arg(trc("Status → %1").arg(trc("Blocked"))),
            QStringLiteral("comment|J-1|%1|Work|").arg(trc("Comment: %1").arg(QStringLiteral("Deployed to staging")))}));

        // Dropping: the comment leaves the outbox, the old worklog goes back to "not posted".
        QVERIFY(ctrl.discardPendingRemoteChange(QStringLiteral("comment"), pending.at(3).toMap().value("id").toLongLong()));
        QVERIFY(ctrl.discardPendingRemoteChange(QStringLiteral("worklog"), oldLog));
        QCOMPARE(ctrl.pendingRemoteCount(), 2);
        QCOMPARE(db.outbox().loadOutbox(listId).size(), 1);
        bool oldLogReset = false;
        for (const ActivityRecord& r : db.loadActivityLogs({}, {}, listId)) {
            if (r.id == oldLog) oldLogReset = !r.worklogPending && !r.worklogSynced;
        }
        QVERIFY(oldLogReset);

        // The tracker confirms the status: it leaves the list.
        emit ctrl.issueTracker()->remoteChangeConfirmed(listId, QStringLiteral("J-1"), QStringLiteral("status"));
        QCOMPARE(ctrl.pendingRemoteCount(), 1);
        QCOMPARE(ctrl.pendingRemoteChanges().size(), 1);
        QCOMPARE(ctrl.pendingRemoteChanges().first().toMap().value("type").toString(), QStringLiteral("worklog"));
    }

    // Tasks often point to their merge requests, and those merge requests may be tasks of a GitLab / GitHub
    // list. MR and PR URLs in a task's description and comments, and MR / PR tasks whose title or description
    // names the task's key, are shown as related, with the state they have in their list; an MR task shows
    // the tasks it names.
    void testMergeRequestsAreRelatedAcrossLists() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("mr_links.db"));
        QFile::remove(dbPath);
        AppController ctrl(QString(), dbPath);
        DatabaseManager& db = DatabaseManager::instance();
        const auto addList = [&](const QString& name, const QString& provider) {
            QVariantMap cfg = ctrl.listManager()->getListConfig(QString());
            cfg[QStringLiteral("name")] = name;
            cfg[QStringLiteral("provider")] = provider;
            cfg[QStringLiteral("serverUrl")] = QStringLiteral("https://%1.example.invalid").arg(provider.toLower());
            const QString id = ctrl.listManager()->saveListConfig(cfg);
            [&] { QVERIFY(!id.isEmpty()); }();
            return id;
        };
        const QString jiraList = addList(QStringLiteral("Work"), QStringLiteral("Jira"));
        const QString gitlabList = addList(QStringLiteral("Reviews"), QStringLiteral("GitLab"));
        const auto addTask = [&](const QString& listId, const QString& key, const QString& text, const QString& details, bool done) {
            TxtTask t = TxtTask::fromSimpleTxt(text, false, false);
            t.setRemoteKey(key);
            t.setDetails(details);
            if (done) t.setStatus(QStringLiteral("done"));
            const qint64 id = db.insertTask(listId, t, 0);
            [&] { QVERIFY(id > 0); }();
            return id;
        };
        const qint64 issue = addTask(jiraList, QStringLiteral("HQD-1"), QStringLiteral("HQD-1 Fix billing"),
            QStringLiteral("See https://gitlab.example.invalid/group/sub/proj/-/merge_requests/12 and "
                           "https://github.com/acme/tool/pull/7"), false);
        addTask(jiraList, QStringLiteral("HQD-10"), QStringLiteral("HQD-10 Other"), QString(), false);
        // !12 is found only through the URL, !13 only because it names HQD-1.
        addTask(gitlabList, QStringLiteral("MR!group/sub/proj!12"),
            QStringLiteral("[MR] MR!12 Fix rounding"), QString(), true);
        const qint64 mr13 = addTask(gitlabList, QStringLiteral("MR!group/sub/proj!13"), QStringLiteral("[MR] MR!13 Follow-up"),
            QStringLiteral("Part of HQD-1."), false);
        addTask(gitlabList, QStringLiteral("MR!group/sub/proj!14"), QStringLiteral("[MR] MR!14 HQD-10 only"), QString(), false);

        QMap<QString, QVariantMap> byKey;
        for (const QVariant& v : ctrl.getTaskLinksById(issue)) byKey.insert(v.toMap().value("key").toString(), v.toMap());
        QCOMPARE(byKey.keys(), (QStringList{QStringLiteral("MR!group/sub/proj!12"), QStringLiteral("MR!group/sub/proj!13"),
                                            QStringLiteral("PR#acme/tool#7")}));
        const QVariantMap viaUrl = byKey.value(QStringLiteral("MR!group/sub/proj!12"));
        QCOMPARE(viaUrl.value("label").toString(), QCoreApplication::translate("gofi::AppController", "Merge request"));
        QCOMPARE(viaUrl.value("url").toString(), QStringLiteral("https://gitlab.example.invalid/group/sub/proj/-/merge_requests/12"));
        QCOMPARE(viaUrl.value("inList").toBool(), true);
        QCOMPARE(viaUrl.value("listName").toString(), QStringLiteral("Reviews"));
        QCOMPARE(viaUrl.value("closedInList").toBool(), true);
        QCOMPARE(viaUrl.value("summary").toString(), QStringLiteral("[MR] MR!12 Fix rounding"));
        QCOMPARE(byKey.value(QStringLiteral("MR!group/sub/proj!13")).value("inList").toBool(), true);  // names HQD-1
        const QVariantMap pr = byKey.value(QStringLiteral("PR#acme/tool#7"));
        QCOMPARE(pr.value("label").toString(), QCoreApplication::translate("gofi::AppController", "Pull request"));
        QCOMPARE(pr.value("inList").toBool(), false);
        QCOMPARE(pr.value("url").toString(), QStringLiteral("https://github.com/acme/tool/pull/7"));

        // The merge request shows the task it names, not HQD-10.
        const QVariantList fromMr = ctrl.getTaskLinksById(mr13);
        QCOMPARE(fromMr.size(), 1);
        QCOMPARE(fromMr.first().toMap().value("key").toString(), QStringLiteral("HQD-1"));
        QCOMPARE(fromMr.first().toMap().value("label").toString(), QCoreApplication::translate("gofi::AppController", "Task"));
        QCOMPARE(fromMr.first().toMap().value("listName").toString(), QStringLiteral("Work"));
    }

    // A worklog that could not be posted (offline, server error) was never sent again: activity_log kept
    // worklog_synced = 0 like sessions that were never meant to be posted. Now a posted session is marked
    // pending until the tracker confirms it, and after a successful sync of its list the pending sessions of
    // the last 14 days are posted again, each at most once per run.
    void testFailedWorklogsAreRetriedAfterSync() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("worklog_retry.db"));
        QFile::remove(dbPath);
        AppController ctrl(QString(), dbPath);
        auto& db = DatabaseManager::instance();
        TodoListEntry entry;
        entry.id = QStringLiteral("wl_jira");
        entry.name = QStringLiteral("WL Jira");
        entry.provider = QStringLiteral("Jira");
        entry.serverUrl = QStringLiteral("https://example.invalid");
        entry.apiToken = QStringLiteral("token");
        entry.autoWorklog = true;
        QString savedId = ctrl.listManager()->saveListConfig(QVariantMap{
            {QStringLiteral("name"), entry.name}, {QStringLiteral("provider"), entry.provider},
            {QStringLiteral("serverUrl"), entry.serverUrl}, {QStringLiteral("apiToken"), entry.apiToken},
            {QStringLiteral("autoWorklog"), true}});
        QVERIFY(!savedId.isEmpty());
        QVERIFY(db.upsertRemoteIssueTask(savedId, QStringLiteral("WL-1"), QStringLiteral("WL-1 Work"), QStringLiteral("todo"),
                                         TxtTask::NoPriority, 0, QString(), {}, nullptr, nullptr));
        ctrl.selectListById(savedId);
        ctrl.setActiveTodoRow(0);
        QCOMPARE(ctrl.timer()->activeTaskId() >= 0, true);

        QSignalSpy requested(ctrl.issueTracker(), &IssueTrackerService::worklogPostRequested);
        // A finished session is posted and stays pending until the tracker confirms it.
        const QDateTime now = QDateTime::currentDateTimeUtc();
        emit ctrl.timer()->timerStopped(now.addSecs(-120), 120);
        QCOMPARE(requested.size(), 1);
        const qint64 sessionId = requested.takeFirst().at(1).toLongLong();
        const auto pendingOf = [&](qint64 id) {
            for (const auto& r : db.loadActivityLogs()) if (r.id == id) return r.worklogPending;
            return false;
        };
        QVERIFY(pendingOf(sessionId));

        const qint64 old = db.insertActivityLog(savedId, entry.name, -1, QStringLiteral("WL-1"), QStringLiteral("old"),
                                                now.addDays(-20), 300, now.addDays(-20).addSecs(300));
        const qint64 recent = db.insertActivityLog(savedId, entry.name, -1, QStringLiteral("WL-1"), QStringLiteral("recent"),
                                                   now.addDays(-1), 300, now.addDays(-1).addSecs(300));
        const qint64 neverPosted = db.insertActivityLog(savedId, entry.name, -1, QStringLiteral("WL-1"), QStringLiteral("off"),
                                                        now.addDays(-1), 300, now.addDays(-1).addSecs(300));
        const qint64 synced = db.insertActivityLog(savedId, entry.name, -1, QStringLiteral("WL-1"), QStringLiteral("done"),
                                                   now.addDays(-1), 300, now.addDays(-1).addSecs(300), true);
        QVERIFY(old > 0 && recent > 0 && neverPosted > 0 && synced > 0);
        QVERIFY(db.markActivityWorklogPending(old));
        QVERIFY(db.markActivityWorklogPending(recent));
        QVERIFY(!db.markActivityWorklogPending(synced));  // a confirmed worklog never becomes pending again

        emit ctrl.issueTracker()->listIssuesSynced(savedId, 1);
        QStringList retried;
        for (const auto& args : std::as_const(requested)) retried << args.at(1).toString();
        // The session posted a moment ago is still in flight and is not posted twice.
        QCOMPARE(retried, QStringList{QString::number(recent)});
        // GUI and TUI on one database: the retry claimed it, so the other process cannot post it as well.
        QVERIFY(!db.claimActivityWorklog(recent, 120));

        requested.clear();
        emit ctrl.issueTracker()->listIssuesSynced(savedId, 1);
        QCOMPARE(requested.size(), 0);  // once per run

        QVERIFY(db.markActivityWorklogSynced(recent));
        QVERIFY(!pendingOf(recent));
        for (const auto& r : db.loadActivityLogs()) {
            if (r.id == recent) QVERIFY(r.worklogSynced);
            if (r.id == old) QVERIFY(!r.worklogSynced);  // pending is not synced
        }
    }
};

QTEST_MAIN(TestRemote)
#include "tst_remote.moc"
