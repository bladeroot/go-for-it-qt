// Syncing: pagination, reconciliation of closed issues, Todoist and GitLab/GitHub queries.
#include "TestSupport.h"
#include "core/ActivityLog.h"
#include "core/AmbientSoundService.h"
#include "core/AnalyticsService.h"
#include "core/AppController.h"
#include "core/CredentialStore.h"
#include "core/DesktopIntegration.h"
#include "core/IssueTrackerService.h"
#include "trackers/IssueTrackerProvider.h"
#include "trackers/TrackerPaginator.h"
#include "trackers/GitHubProvider.h"
#include "trackers/GitLabProvider.h"
#include "trackers/JiraProvider.h"
#include "trackers/NextcloudProvider.h"
#include "trackers/RedmineProvider.h"
#include "trackers/TodoistProvider.h"
#include "trackers/YouTrackProvider.h"
#include "core/NotificationService.h"
#include "core/Schedule.h"
#include "core/ShortcutManager.h"
#include "core/SystemHookService.h"
#include "todotxt/TaskFilterProxyModel.h"
#include "todotxt/TaskManager.h"
#include "todotxt/TaskStoreModel.h"
#include "todotxt/TxtTask.h"

#include <QDate>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QSignalSpy>
#include <QSqlDatabase>
#include <QJsonDocument>
#include <QJsonObject>
#include <QObject>
#include <QSettings>
#include <QSqlQuery>
#include <QString>
#include <QStringList>
#include <QStringLiteral>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTest>
#include <QTimeZone>
#include <QUrl>
#include <QUrlQuery>
#include <QtTest>

using namespace gofi;

// Local stand-in for the Todoist API (see testTodoist*): records requests, answers by path.
struct TodoistFake {
    QStringList requests;  // "METHOD target"
    QHash<QByteArray, QByteArray> routes;  // path (without query) -> JSON body
    QByteArray lastBody;
};
static void serveTodoist(QTcpServer& server, TodoistFake& fake) {
    serveHttpFull(server, [&fake](const QByteArray& method, const QByteArray& target, const QByteArray&, const QByteArray& body) {
        fake.requests << QString::fromUtf8(method + ' ' + target);
        fake.lastBody = body;
        const QByteArray path = target.split('?').first();
        if (path.startsWith("/rest/v2")) {
            return httpResponse("410 Gone", "application/json", "{\"error\":\"gone\"}");
        }
        if (fake.routes.contains(path + '?' + target.split('?').value(1))) {
            return httpResponse("200 OK", "application/json", fake.routes.value(path + '?' + target.split('?').value(1)));
        }
        if (fake.routes.contains(path)) {
            return httpResponse("200 OK", "application/json", fake.routes.value(path));
        }
        if (method == "POST") {
            return httpResponse("204 No Content", "application/json", "");
        }
        return httpResponse("404 Not Found", "application/json", "{\"error\":\"not found\"}");
    });
}
static TodoListEntry todoistEntry(const QTcpServer& server, const QString& id, const QString& query = QString()) {
    TodoListEntry entry;
    entry.id = id;
    entry.name = id;
    entry.provider = QStringLiteral("Todoist");
    entry.serverUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
    entry.apiToken = QStringLiteral("token");
    entry.remoteQuery = query;
    return entry;
}

class TestTrackerSync : public QObject {
    Q_OBJECT

private:
    TestSandbox m_testSandbox;

    // Shared scenario for KB-22: 150 open YouTrack issues, local YT-1..YT-150.
    // statefulShift=false reproduces the KB-15 test server (only $skip=100 requests see
    // YT-5 closed). statefulShift=true is a realistic server: YT-5 closes right after the
    // first page-1 request, and every later request sees it closed.
    QSet<QString> runYouTrackShiftScenario(const QString& listId, bool statefulShift) {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            return {};
        }
        auto firstPageServed = std::make_shared<bool>(false);
        serveHttp(server, [statefulShift, firstPageServed](const QByteArray&, const QByteArray& target, const QByteArray&) {
            int skip = 0;
            const int skipIdx = target.indexOf("skip=");
            if (skipIdx >= 0) skip = target.mid(skipIdx + 5).split('&').value(0).toInt();
            const bool closed = statefulShift ? *firstPageServed : (skip == 100);
            QVector<int> open;
            for (int n = 1; n <= 150; ++n) {
                if (closed && n == 5) continue;
                open.append(n);
            }
            QJsonArray arr;
            for (int i = skip; i < qMin(skip + 100, static_cast<int>(open.size())); ++i) {
                arr.append(QJsonObject{
                    {QStringLiteral("idReadable"), QStringLiteral("YT-%1").arg(open.at(i))},
                    {QStringLiteral("summary"), QStringLiteral("Issue %1").arg(open.at(i))}
                });
            }
            if (skip == 0) *firstPageServed = true;
            return httpResponse("200 OK", "application/json", QJsonDocument(arr).toJson(QJsonDocument::Compact));
        });

        DatabaseManager& db = DatabaseManager::instance();
        db.close();
        const QString dbPath = m_testSandbox.filePath(listId + QStringLiteral(".db"));
        QFile::remove(dbPath);
        if (!db.initialize(dbPath)) return {};
        TodoListEntry entry;
        entry.id = listId;
        entry.name = listId;
        entry.provider = QStringLiteral("YouTrack");
        entry.serverUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
        entry.apiToken = QStringLiteral("token");
        if (!db.saveList(entry, 0)) return {};
        for (int n = 1; n <= 150; ++n) {
            TxtTask t = TxtTask::fromSimpleTxt(QStringLiteral("Issue %1").arg(n), false, false);
            t.setRemoteKey(QStringLiteral("YT-%1").arg(n));
            if (db.insertTask(entry.id, t, n - 1) < 0) return {};
        }

        IssueTrackerService svc;
        svc.syncListIssues(entry);
        if (!QTest::qWaitFor([&svc]() { return !svc.isSyncing(); }, 5000)) return {};

        QSet<QString> openKeys;
        for (const TxtTask& t : db.loadTasks(entry.id, false)) openKeys.insert(t.remoteKey());
        server.close();
        db.close();
        return openKeys;
    }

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

    void testTrackerPaginatorLifecycleAndSafety() {
        // 1. Single-page complete sync
        {
            TrackerPaginator paginator(10);
            paginator.recordPage(5, 5, false);
            QCOMPARE(paginator.pagesFetched(), 1);
            QVERIFY(!paginator.isLimitReached());
            QVERIFY(!paginator.hasError());
            QVERIFY(!paginator.isExplicitZeroTotal());
            QVERIFY(!paginator.shouldFetchMore(false));

            QVector<RemoteIssueItem> items(5);
            const auto outcome = paginator.finalize(items);
            QVERIFY(outcome.canReconcile());
            QVERIFY(!outcome.limitReached);
            QVERIFY(!outcome.hasError);
        }

        // 2. Multi-page pagination reaching ceiling
        {
            TrackerPaginator paginator(2);
            paginator.recordPage(10, 30, false);
            QVERIFY(paginator.shouldFetchMore(true));
            paginator.recordPage(10, 30, false);
            QVERIFY(!paginator.shouldFetchMore(true));
            QVERIFY(paginator.isLimitReached());

            QVector<RemoteIssueItem> items(20);
            const auto outcome = paginator.finalize(items);
            QVERIFY(!outcome.canReconcile());
            QVERIFY(outcome.limitReached);
        }

        // 3. Server total shift detection (e.g. 100 on page 1, 105 on page 2)
        {
            TrackerPaginator paginator(10);
            paginator.recordPage(50, 100, false);
            QVERIFY(!paginator.isLimitReached());
            paginator.recordPage(50, 105, false);
            QVERIFY(paginator.isLimitReached());

            QVector<RemoteIssueItem> items(100);
            const auto outcome = paginator.finalize(items);
            QVERIFY(!outcome.canReconcile());
            QVERIFY(outcome.limitReached);
        }

        // 4. Incomplete results flag (e.g. GitHub timeout / truncated index)
        {
            TrackerPaginator paginator(10);
            paginator.recordPage(25, 25, true /* incompleteResults */);
            QVERIFY(paginator.isLimitReached());
            QVector<RemoteIssueItem> items(25);
            const auto outcome = paginator.finalize(items);
            QVERIFY(!outcome.canReconcile());
            QVERIFY(outcome.limitReached);
        }

        // 5. Explicit zero total
        {
            TrackerPaginator paginator(10);
            paginator.recordPage(0, 0, false);
            QVERIFY(paginator.isExplicitZeroTotal());
            QVERIFY(!paginator.isLimitReached());
            QVERIFY(!paginator.hasError());
            const auto outcome = paginator.finalize({});
            QVERIFY(outcome.canReconcile());
            QVERIFY(outcome.explicitZeroTotal);
        }

        // 6. Mid-stream network/parse error
        {
            TrackerPaginator paginator(10);
            paginator.recordPage(20, 50, false);
            paginator.recordError();
            QVERIFY(paginator.hasError());
            QVERIFY(!paginator.shouldFetchMore(true));
            QVector<RemoteIssueItem> items(20);
            const auto outcome = paginator.finalize(items);
            QVERIFY(!outcome.canReconcile());
            QVERIFY(outcome.hasError);
        }

        // 7. Fewer items accumulated than reported server total
        {
            TrackerPaginator paginator(10);
            paginator.recordPage(20, 100, false);
            QVector<RemoteIssueItem> items(20);
            const auto outcome = paginator.finalize(items);
            QVERIFY(outcome.limitReached);
            QVERIFY(!outcome.canReconcile());
        }
    }

    void testTrackerReconciliationFlagsForAllProviders() {
        const QString testDb = m_testSandbox.filePath(QStringLiteral("reconcile_all_providers.db"));
        QFile::remove(testDb);
        DatabaseManager& db = DatabaseManager::instance();
        QVERIFY(db.initialize(testDb));

        const QStringList providers = {
            QStringLiteral("GitHub"),
            QStringLiteral("GitLab"),
            QStringLiteral("Jira"),
            QStringLiteral("Redmine"),
            QStringLiteral("YouTrack"),
            QStringLiteral("Todoist"),
            QStringLiteral("Nextcloud")
        };

        IssueTrackerService svc;

        for (const QString& providerName : providers) {
            TodoListEntry entry;
            entry.id = QStringLiteral("list_%1").arg(providerName);
            entry.name = QStringLiteral("%1 List").arg(providerName);
            entry.provider = providerName;
            entry.serverUrl = QStringLiteral("https://example.com");
            entry.apiToken = QStringLiteral("secret");
            QVERIFY(db.saveList(entry, 0));

            const QString k1 = QStringLiteral("%1-KEY-1").arg(providerName);
            const QString k2 = QStringLiteral("%1-KEY-2").arg(providerName);
            const QString k3 = QStringLiteral("%1-KEY-3").arg(providerName);

            TxtTask t1 = TxtTask::fromSimpleTxt(QStringLiteral("Task 1"), false, false);
            t1.setRemoteKey(k1);
            QVERIFY(db.insertTask(entry.id, t1, 0) >= 0);

            TxtTask t2 = TxtTask::fromSimpleTxt(QStringLiteral("Task 2"), false, false);
            t2.setRemoteKey(k2);
            QVERIFY(db.insertTask(entry.id, t2, 1) >= 0);

            TxtTask t3 = TxtTask::fromSimpleTxt(QStringLiteral("Task 3"), false, false);
            t3.setRemoteKey(k3);
            QVERIFY(db.insertTask(entry.id, t3, 2) >= 0);

            QCOMPARE(db.loadTasks(entry.id, false).size(), 3);

            RemoteIssueItem remoteK1;
            remoteK1.key = k1;
            remoteK1.description = QStringLiteral("Task 1 remote");
            remoteK1.remoteStatus = QStringLiteral("open");

            // Flag 1: limitReached == true -> MUST NOT close missing k2 or k3
            svc.processSyncedItems(entry, {remoteK1}, providerName, true /* limitReached */, false, false);
            QCOMPARE(db.loadTasks(entry.id, false).size(), 3);
            QCOMPARE(db.loadTasks(entry.id, true).size(), 0);

            // Flag 2: hasError == true -> MUST NOT close missing k2 or k3
            svc.processSyncedItems(entry, {remoteK1}, providerName, false, true /* hasError */, false);
            QCOMPARE(db.loadTasks(entry.id, false).size(), 3);
            QCOMPARE(db.loadTasks(entry.id, true).size(), 0);

            // Flag 3: explicitZeroTotal == false with empty items -> MUST NOT close open tasks
            svc.processSyncedItems(entry, {}, providerName, false, false, false /* explicitZeroTotal */);
            QCOMPARE(db.loadTasks(entry.id, false).size(), 3);
            QCOMPARE(db.loadTasks(entry.id, true).size(), 0);

            // Flag 4: normal sync with remoteK1 only -> reconciles and closes k2 and k3!
            svc.processSyncedItems(entry, {remoteK1}, providerName, false, false, false);
            QCOMPARE(db.loadTasks(entry.id, false).size(), 1);
            QCOMPARE(db.loadTasks(entry.id, true).size(), 2);

            // Flag 5: explicitZeroTotal == true with empty items -> reconciles and closes remaining k1!
            svc.processSyncedItems(entry, {}, providerName, false, false, true /* explicitZeroTotal */);
            QCOMPARE(db.loadTasks(entry.id, false).size(), 0);
            QCOMPARE(db.loadTasks(entry.id, true).size(), 3);
        }

        db.close();
        QFile::remove(testDb);
    }

    // KB-146: processSyncedItems kept a task's old details (and comments) whenever a sync returned
    // them empty, so a description or comments removed on the tracker stayed in the app forever.
    // Every parser reads the description from the response, so an empty one is authoritative;
    // comments only where the sync request returns them (Jira, YouTrack, Nextcloud).
    void testSyncClearsDetailsAndCommentsRemovedOnTracker() {
        const QString testDb = m_testSandbox.filePath(QStringLiteral("kb146_stale.db"));
        QFile::remove(testDb);
        DatabaseManager& db = DatabaseManager::instance();
        QVERIFY(db.initialize(testDb));
        IssueTrackerService svc;
        auto taskFor = [&](const QString& listId, const QString& key) {
            for (const TxtTask& t : db.loadTasks(listId, false)) {
                if (t.remoteKey() == key) return t;
            }
            return TxtTask();
        };
        auto makeList = [&](const QString& provider) {
            TodoListEntry entry;
            entry.id = QStringLiteral("kb146_%1").arg(provider.toLower());
            entry.name = provider;
            entry.provider = provider;
            entry.serverUrl = QStringLiteral("https://example.com");
            [&] { QVERIFY(db.saveList(entry, 0)); }();
            return entry;
        };

        // Jira: description and comments come with every sync.
        const TodoListEntry jira = makeList(QStringLiteral("Jira"));
        const QByteArray jiraWith = R"({"issues":[{"key":"KB146-1","fields":{"summary":"Spec",
            "description":"Old description","comment":{"comments":[{"author":{"displayName":"Alice"},
            "created":"2026-11-05T14:20:00.000+0000","body":"Old comment"}]},"status":{"name":"To Do"}}}]})";
        const QByteArray jiraWithout = R"({"issues":[{"key":"KB146-1","fields":{"summary":"Spec",
            "description":null,"comment":{"comments":[]},"status":{"name":"To Do"}}}]})";
        svc.processSyncedItems(jira, IssueTrackerService::parseJiraIssuesJson(jiraWith), QStringLiteral("Jira"));
        QCOMPARE(taskFor(jira.id, QStringLiteral("KB146-1")).details(), QStringLiteral("Old description"));
        QCOMPARE(taskFor(jira.id, QStringLiteral("KB146-1")).comments().size(), 1);
        svc.processSyncedItems(jira, IssueTrackerService::parseJiraIssuesJson(jiraWithout), QStringLiteral("Jira"));
        QCOMPARE(taskFor(jira.id, QStringLiteral("KB146-1")).details(), QString());
        QCOMPARE(taskFor(jira.id, QStringLiteral("KB146-1")).comments().size(), 0);

        // GitHub: the body comes with every sync, comments never do, so stored comments stay.
        const TodoListEntry gh = makeList(QStringLiteral("GitHub"));
        auto ghJson = [](const char* body) {
            const char* tmpl = R"({"total_count":1,"items":[{"number":7,"title":"Bug","body":%1,"state":"open",
                "repository_url":"https://api.github.com/repos/owner/repo"}]})";
            return QString::fromUtf8(tmpl).arg(QString::fromUtf8(body)).toUtf8();
        };
        QVector<RemoteIssueItem> ghItems = IssueTrackerService::parseGitHubIssuesJson(ghJson("\"Old body\""));
        QCOMPARE(ghItems.size(), 1);
        const QString ghKey = ghItems.first().key;
        ghItems.first().comments = {QVariantMap{{QStringLiteral("author"), QStringLiteral("me")},
                                                {QStringLiteral("body"), QStringLiteral("Kept comment")}}};
        svc.processSyncedItems(gh, ghItems, QStringLiteral("GitHub"));
        QCOMPARE(taskFor(gh.id, ghKey).details(), QStringLiteral("Old body"));
        QCOMPARE(taskFor(gh.id, ghKey).comments().size(), 1);
        svc.processSyncedItems(gh, IssueTrackerService::parseGitHubIssuesJson(ghJson("null")), QStringLiteral("GitHub"));
        QCOMPARE(taskFor(gh.id, ghKey).details(), QString());
        QCOMPARE(taskFor(gh.id, ghKey).comments().size(), 1);

        // Which parsers report details / comments as complete.
        QVERIFY(IssueTrackerService::parseJiraIssuesJson(jiraWithout).first().detailsFetched);
        QVERIFY(IssueTrackerService::parseJiraIssuesJson(jiraWithout).first().commentsFetched);
        QVERIFY(IssueTrackerService::parseGitHubIssuesJson(ghJson("null")).first().detailsFetched);
        QVERIFY(!IssueTrackerService::parseGitHubIssuesJson(ghJson("null")).first().commentsFetched);
        DatabaseManager::instance().close();
    }

    void testTodoistTasksParser() {
        const QByteArray tdJson = QByteArray(
            "["
            "  {"
            "    \"id\": \"7723910\","
            "    \"content\": \"Refactor database migration\","
            "    \"description\": \"Clean up old columns\","
            "    \"is_completed\": false,"
            "    \"priority\": 4,"
            "    \"labels\": [\"backend\", \"p1\"]"
            "  }"
            "]"
        );

        const QVector<RemoteIssueItem> items = IssueTrackerService::parseTodoistTasksJson(tdJson);
        QCOMPARE(items.size(), 1);
        QCOMPARE(items[0].key, QStringLiteral("TD#7723910"));
        QVERIFY(items[0].description.contains(QStringLiteral("TD#7723910 Refactor database migration")));
        QVERIFY(items[0].description.contains(QStringLiteral("+backend")));
        QVERIFY(items[0].description.contains(QStringLiteral("@open")));
        QCOMPARE(items[0].priority, 0);
        QCOMPARE(items[0].details, QStringLiteral("Clean up old columns"));
        QCOMPARE(items[0].remoteStatus, QStringLiteral("open"));
    }

    // KB-151: Todoist shut down REST v2 (its endpoints answer 410 Gone); the integration still
    // called https://api.todoist.com/rest/v2/... and ignored the list's server URL. API v1 lists
    // tasks page by page as {"results": [...], "next_cursor": ...} with string ids and "checked".
    void testTodoistSyncUsesApiV1WithPagination() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) QSKIP("Cannot bind to loopback port in restricted sandbox");
        TodoistFake fake;
        fake.routes.insert("/api/v1/tasks?limit=200", R"({"results":[
            {"id":"6XGgmFVcrG5RRjVr","content":"Write report","description":"Q3 numbers","checked":false,"priority":4,"labels":["work"]}
          ],"next_cursor":"page-2"})");
        fake.routes.insert("/api/v1/tasks?limit=200&cursor=page-2", R"({"results":[
            {"id":"6XGgmFVcrG5RRjVs","content":"Book flights","description":"","checked":false,"priority":1,"labels":[]}
          ],"next_cursor":null})");
        serveTodoist(server, fake);

        const QString testDb = m_testSandbox.filePath(QStringLiteral("kb151_sync.db"));
        QFile::remove(testDb);
        DatabaseManager& db = DatabaseManager::instance();
        QVERIFY(db.initialize(testDb));
        const TodoListEntry entry = todoistEntry(server, QStringLiteral("kb151_sync"));
        QVERIFY(db.saveList(entry, 0));

        IssueTrackerService svc;
        QSignalSpy failSpy(&svc, &IssueTrackerService::syncFailed);
        svc.syncListIssues(entry);
        QTRY_VERIFY_WITH_TIMEOUT(!svc.isSyncing(), 10000);
        QVERIFY2(failSpy.isEmpty(), qPrintable(failSpy.isEmpty() ? QString() : failSpy.first().at(1).toString()));
        QCOMPARE(fake.requests, (QStringList{QStringLiteral("GET /api/v1/tasks?limit=200"),
                                             QStringLiteral("GET /api/v1/tasks?limit=200&cursor=page-2")}));
        QStringList keys;
        for (const TxtTask& t : db.loadTasks(entry.id, false)) keys << t.remoteKey();
        keys.sort();
        QCOMPARE(keys, (QStringList{QStringLiteral("TD#6XGgmFVcrG5RRjVr"), QStringLiteral("TD#6XGgmFVcrG5RRjVs")}));

        // The task closed on Todoist disappears from the next sync and is reconciled locally.
        fake.requests.clear();
        fake.routes.insert("/api/v1/tasks?limit=200", R"({"results":[
            {"id":"6XGgmFVcrG5RRjVs","content":"Book flights","description":"","checked":false,"priority":1,"labels":[]}
          ],"next_cursor":null})");
        svc.syncListIssues(entry);
        QTRY_VERIFY_WITH_TIMEOUT(!svc.isSyncing(), 10000);
        QCOMPARE(db.loadTasks(entry.id, false).size(), 1);
        QCOMPARE(db.loadTasks(entry.id, true).size(), 1);
        DatabaseManager::instance().close();
        server.close();
    }

    void testTodoistFilterQueryUsesFilterEndpoint() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) QSKIP("Cannot bind to loopback port in restricted sandbox");
        TodoistFake fake;
        fake.routes.insert("/api/v1/tasks/filter", R"({"results":[],"next_cursor":null})");
        fake.routes.insert("/api/v1/tasks", R"({"results":[],"next_cursor":null})");
        serveTodoist(server, fake);
        const QString testDb = m_testSandbox.filePath(QStringLiteral("kb151_filter.db"));
        QFile::remove(testDb);
        QVERIFY(DatabaseManager::instance().initialize(testDb));

        IssueTrackerService svc;
        auto syncWith = [&](const QString& query) {
            fake.requests.clear();
            const TodoListEntry entry = todoistEntry(server, QStringLiteral("kb151_filter"), query);
            svc.syncListIssues(entry);
            QTRY_VERIFY_WITH_TIMEOUT(!svc.isSyncing(), 10000);
        };
        // The list dialog suggests "filter=today | overdue" (REST v2 syntax).
        syncWith(QStringLiteral("filter=today | overdue"));
        QCOMPARE(fake.requests.size(), 1);
        QCOMPARE(QUrl(fake.requests.first().section(QLatin1Char(' '), 1)).path(), QStringLiteral("/api/v1/tasks/filter"));
        QCOMPARE(QUrlQuery(QUrl(fake.requests.first().section(QLatin1Char(' '), 1))).queryItemValue(QStringLiteral("query"), QUrl::FullyDecoded),
                 QStringLiteral("today | overdue"));
        // A bare filter expression works too.
        syncWith(QStringLiteral("p1 & today"));
        QCOMPARE(QUrlQuery(QUrl(fake.requests.first().section(QLatin1Char(' '), 1))).queryItemValue(QStringLiteral("query"), QUrl::FullyDecoded),
                 QStringLiteral("p1 & today"));
        // Other parameters stay on /tasks.
        syncWith(QStringLiteral("label=work"));
        QCOMPARE(fake.requests.first(), QStringLiteral("GET /api/v1/tasks?label=work&limit=200"));
        DatabaseManager::instance().close();
        server.close();
    }

    // KB-151: API v1 rejects the old numeric ids. Stored keys "TD#<old id>" are translated with
    // /api/v1/id_mappings before the first sync, so the tasks keep their rows instead of being
    // re-created under the new ids while the old ones are closed as "removed on the tracker".
    void testTodoistTranslatesOldNumericIds() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) QSKIP("Cannot bind to loopback port in restricted sandbox");
        TodoistFake fake;
        fake.routes.insert("/api/v1/id_mappings/tasks/7723910", R"([{"old_id":"7723910","new_id":"6Xnew1"}])");
        fake.routes.insert("/api/v1/id_mappings/projects/2203306141", R"([{"old_id":"2203306141","new_id":"6Xproj"}])");
        fake.routes.insert("/api/v1/tasks?project_id=6Xproj&limit=200", R"({"results":[
            {"id":"6Xnew1","content":"Refactor database migration","description":"","checked":false,"priority":4,"labels":[]}
          ],"next_cursor":null})");
        serveTodoist(server, fake);

        const QString testDb = m_testSandbox.filePath(QStringLiteral("kb151_ids.db"));
        QFile::remove(testDb);
        DatabaseManager& db = DatabaseManager::instance();
        QVERIFY(db.initialize(testDb));
        const TodoListEntry entry = todoistEntry(server, QStringLiteral("kb151_ids"), QStringLiteral("project_id=2203306141"));
        QVERIFY(db.saveList(entry, 0));
        TxtTask old = TxtTask::fromSimpleTxt(QStringLiteral("TD#7723910 Refactor database migration"), false, false);
        old.setRemoteKey(QStringLiteral("TD#7723910"));
        const qint64 rowId = db.insertTask(entry.id, old, 0);
        QVERIFY(rowId >= 0);

        IssueTrackerService svc;
        QSignalSpy failSpy(&svc, &IssueTrackerService::syncFailed);
        svc.syncListIssues(entry);
        QTRY_VERIFY_WITH_TIMEOUT(!svc.isSyncing(), 10000);
        QVERIFY2(failSpy.isEmpty(), qPrintable(failSpy.isEmpty() ? QString() : failSpy.first().at(1).toString()));
        QVERIFY2(fake.requests.contains(QStringLiteral("GET /api/v1/tasks?project_id=6Xproj&limit=200")), qPrintable(fake.requests.join(QLatin1Char('\n'))));

        const QVector<TxtTask> open = db.loadTasks(entry.id, false);
        QCOMPARE(open.size(), 1);
        QCOMPARE(open.first().remoteKey(), QStringLiteral("TD#6Xnew1"));
        QCOMPARE(open.first().id(), rowId);  // same row, not a new task
        QCOMPARE(db.loadTasks(entry.id, true).size(), 0);
        DatabaseManager::instance().close();
        server.close();
    }

    // A task deleted before the switch to API v1 has no new id: /id_mappings leaves it out, the task is closed
    // and keeps its old key. Every later sync asked /id_mappings about it again (and stopped if that failed).
    void testTodoistDoesNotAskAgainForUntranslatableIds() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) QSKIP("Cannot bind to loopback port in restricted sandbox");
        TodoistFake fake;
        fake.routes.insert("/api/v1/id_mappings/tasks/111,222", R"([{"old_id":"111","new_id":"6Xkept"}])");
        fake.routes.insert("/api/v1/tasks", R"({"results":[
            {"id":"6Xkept","content":"Kept task","description":"","checked":false,"priority":4,"labels":[]}
          ],"next_cursor":null})");
        serveTodoist(server, fake);

        const QString testDb = m_testSandbox.filePath(QStringLiteral("todoist_untranslatable.db"));
        QFile::remove(testDb);
        DatabaseManager& db = DatabaseManager::instance();
        QVERIFY(db.initialize(testDb));
        const TodoListEntry entry = todoistEntry(server, QStringLiteral("todoist_untranslatable"));
        QVERIFY(db.saveList(entry, 0));
        for (const QString& id : {QStringLiteral("111"), QStringLiteral("222")}) {
            TxtTask old = TxtTask::fromSimpleTxt(QStringLiteral("TD#%1 Old task %1").arg(id), false, false);
            old.setRemoteKey(QStringLiteral("TD#") + id);
            QVERIFY(db.insertTask(entry.id, old, 0) >= 0);
        }

        IssueTrackerService svc;
        QSignalSpy failSpy(&svc, &IssueTrackerService::syncFailed);
        svc.syncListIssues(entry);
        QTRY_VERIFY_WITH_TIMEOUT(!svc.isSyncing(), 10000);
        QVERIFY(failSpy.isEmpty());
        QCOMPARE(db.loadTasks(entry.id, true).size(), 1);
        QCOMPARE(db.loadTasks(entry.id, true).first().remoteKey(), QStringLiteral("TD#222"));

        fake.requests.clear();
        svc.syncListIssues(entry);
        QTRY_VERIFY_WITH_TIMEOUT(!svc.isSyncing(), 10000);
        QVERIFY2(failSpy.isEmpty(), qPrintable(failSpy.isEmpty() ? QString() : failSpy.first().at(1).toString()));
        QCOMPARE(fake.requests, QStringList{QStringLiteral("GET /api/v1/tasks?limit=200")});
        DatabaseManager::instance().close();
        server.close();
    }

    // If the old ids cannot be translated the sync stops before touching any task.
    void testTodoistSyncStopsWhenIdsCannotBeTranslated() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) QSKIP("Cannot bind to loopback port in restricted sandbox");
        TodoistFake fake;  // no id_mappings route: 404
        fake.routes.insert("/api/v1/tasks", R"({"results":[],"next_cursor":null})");
        serveTodoist(server, fake);
        const QString testDb = m_testSandbox.filePath(QStringLiteral("kb151_idfail.db"));
        QFile::remove(testDb);
        DatabaseManager& db = DatabaseManager::instance();
        QVERIFY(db.initialize(testDb));
        const TodoListEntry entry = todoistEntry(server, QStringLiteral("kb151_idfail"));
        QVERIFY(db.saveList(entry, 0));
        TxtTask old = TxtTask::fromSimpleTxt(QStringLiteral("TD#555 Old task"), false, false);
        old.setRemoteKey(QStringLiteral("TD#555"));
        QVERIFY(db.insertTask(entry.id, old, 0) >= 0);

        IssueTrackerService svc;
        QSignalSpy failSpy(&svc, &IssueTrackerService::syncFailed);
        svc.syncListIssues(entry);
        QTRY_VERIFY_WITH_TIMEOUT(!svc.isSyncing(), 10000);
        QCOMPARE(failSpy.size(), 1);
        QVERIFY(!fake.requests.contains(QStringLiteral("GET /api/v1/tasks?limit=200")));
        QCOMPARE(db.loadTasks(entry.id, false).size(), 1);
        QCOMPARE(db.loadTasks(entry.id, false).first().remoteKey(), QStringLiteral("TD#555"));
        DatabaseManager::instance().close();
        server.close();
    }

    void testTodoistWritesUseApiV1() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) QSKIP("Cannot bind to loopback port in restricted sandbox");
        TodoistFake fake;
        fake.routes.insert("/api/v1/comments", R"({"id":"c1"})");
        fake.routes.insert("/api/v1/tasks/6Xabc", R"({"id":"6Xabc"})");
        serveTodoist(server, fake);
        RemoteWritesEnabled enabled;
        IssueTrackerService svc;
        TodoListEntry entry = todoistEntry(server, QStringLiteral("kb151_writes"));
        entry.syncStatusToRemote = true;

        svc.updateIssueStatusRemote(entry, QStringLiteral("TD#6Xabc"), true, QStringLiteral("done"));
        QTRY_VERIFY_WITH_TIMEOUT(fake.requests.contains(QStringLiteral("POST /api/v1/tasks/6Xabc/close")), 5000);
        svc.updateIssueStatusRemote(entry, QStringLiteral("TD#6Xabc"), false, QStringLiteral("todo"));
        QTRY_VERIFY_WITH_TIMEOUT(fake.requests.contains(QStringLiteral("POST /api/v1/tasks/6Xabc/reopen")), 5000);
        svc.updateIssueDescription(entry, QStringLiteral("TD#6Xabc"), QStringLiteral("New notes"));
        QTRY_VERIFY_WITH_TIMEOUT(fake.requests.contains(QStringLiteral("POST /api/v1/tasks/6Xabc")), 5000);
        QCOMPARE(QJsonDocument::fromJson(fake.lastBody).object().value(QStringLiteral("description")).toString(), QStringLiteral("New notes"));
        svc.postIssueComment(entry, QStringLiteral("TD#6Xabc"), QStringLiteral("Looks good"));
        QTRY_VERIFY_WITH_TIMEOUT(fake.requests.contains(QStringLiteral("POST /api/v1/comments")), 5000);
        const QJsonObject comment = QJsonDocument::fromJson(fake.lastBody).object();
        QCOMPARE(comment.value(QStringLiteral("task_id")).toString(), QStringLiteral("6Xabc"));
        QCOMPARE(comment.value(QStringLiteral("content")).toString(), QStringLiteral("Looks good"));
        for (const QString& r : std::as_const(fake.requests)) {
            QVERIFY2(!r.contains(QStringLiteral("/rest/v2")), qPrintable(r));
        }
        server.close();
    }

    void testRemoteClosedIssuesReconciliation() {
        const QString testDb = m_testSandbox.filePath(QStringLiteral("reconcile_test.db"));
        QFile::remove(testDb);
        DatabaseManager& db = DatabaseManager::instance();
        QVERIFY(db.initialize(testDb));

        TodoListEntry ghList;
        ghList.id = QStringLiteral("gh_reconcile");
        ghList.name = QStringLiteral("GitHub Reconcile");
        ghList.provider = QStringLiteral("GitHub");
        ghList.serverUrl = QStringLiteral("https://github.com");
        ghList.apiToken = QStringLiteral("token");
        ghList.remoteQuery = QStringLiteral("repo:test/proj");
        QVERIFY(db.saveList(ghList, 0));

        // Insert two open remote tasks
        TxtTask t1 = TxtTask::fromSimpleTxt(QStringLiteral("Issue 1"), false, false);
        t1.setRemoteKey(QStringLiteral("TEST#test/proj#1"));
        QVERIFY(db.insertTask(ghList.id, t1, 0) >= 0);

        TxtTask t2 = TxtTask::fromSimpleTxt(QStringLiteral("Issue 2"), false, false);
        t2.setRemoteKey(QStringLiteral("TEST#test/proj#2"));
        QVERIFY(db.insertTask(ghList.id, t2, 1) >= 0);

        QCOMPARE(db.loadTasks(ghList.id, false).size(), 2);
        QCOMPARE(db.loadTasks(ghList.id, true).size(), 0);

        // Simulate incoming sync where only Issue 2 is returned (Issue 1 was closed remotely)
        QVector<RemoteIssueItem> remoteItems;
        RemoteIssueItem item2;
        item2.key = QStringLiteral("TEST#test/proj#2");
        item2.description = QStringLiteral("Issue 2 updated");
        item2.remoteStatus = QStringLiteral("open");
        item2.priority = 2;
        remoteItems.append(item2);

        IssueTrackerService svc;
        QSignalSpy changesSpy(&svc, &IssueTrackerService::trackerChangesDetected);
        svc.processSyncedItems(ghList, remoteItems, QStringLiteral("GitHub"), false);

        // Verify Issue 1 was marked done locally because it was no longer in the open issues returned
        const auto openTasks = db.loadTasks(ghList.id, false);
        const auto doneTasks = db.loadTasks(ghList.id, true);
        QCOMPARE(openTasks.size(), 1);
        QCOMPARE(openTasks.first().remoteKey(), QStringLiteral("TEST#test/proj#2"));
        QCOMPARE(doneTasks.size(), 1);
        QCOMPARE(doneTasks.first().remoteKey(), QStringLiteral("TEST#test/proj#1"));
        QVERIFY(doneTasks.first().isDone());
        QCOMPARE(doneTasks.first().status(), QStringLiteral("done"));
        QCOMPARE(changesSpy.count(), 1);

        // Test 1: Truncated page / limit reached (>= 100 items) must NOT close any remaining open tasks
        {
            // Insert another task 3
            TxtTask t3 = TxtTask::fromSimpleTxt(QStringLiteral("Issue 3"), false, false);
            t3.setRemoteKey(QStringLiteral("TEST#test/proj#3"));
            QVERIFY(db.insertTask(ghList.id, t3, 2) >= 0);

            QVector<RemoteIssueItem> pageOf100;
            for (int i = 0; i < 100; ++i) {
                RemoteIssueItem r;
                r.key = QStringLiteral("TEST#test/proj#%1").arg(100 + i);
                r.description = QStringLiteral("Page item %1").arg(i);
                r.remoteStatus = QStringLiteral("open");
                pageOf100.append(r);
            }
            // Neither item 2 nor item 3 are in pageOf100, but because size >= 100, reconciliation must NOT close them!
            svc.processSyncedItems(ghList, pageOf100, QStringLiteral("GitHub"), true);
            const auto remainingOpen = db.loadTasks(ghList.id, false);
            bool hasItem2 = false;
            bool hasItem3 = false;
            for (const auto& t : remainingOpen) {
                if (t.remoteKey() == QStringLiteral("TEST#test/proj#2")) hasItem2 = true;
                if (t.remoteKey() == QStringLiteral("TEST#test/proj#3")) hasItem3 = true;
            }
            QVERIFY(hasItem2);
            QVERIFY(hasItem3);
        }

        // Test 2: Empty response (items.isEmpty()) must NOT close any local open tasks
        {
            const auto openBeforeEmpty = db.loadTasks(ghList.id, false);
            QVERIFY(!openBeforeEmpty.isEmpty());
            svc.processSyncedItems(ghList, {}, QStringLiteral("GitHub"), false);
            const auto openAfterEmpty = db.loadTasks(ghList.id, false);
            QCOMPARE(openAfterEmpty.size(), openBeforeEmpty.size());
        }

        // Test 3: Error during sync (hasError == true) must NOT close any open tasks
        {
            const auto openBeforeError = db.loadTasks(ghList.id, false);
            QVector<RemoteIssueItem> partialItems;
            RemoteIssueItem r;
            r.key = QStringLiteral("TEST#test/proj#9999");
            r.description = QStringLiteral("Unrelated item");
            r.remoteStatus = QStringLiteral("open");
            partialItems.append(r);
            svc.processSyncedItems(ghList, partialItems, QStringLiteral("GitHub"), false, true /* hasError */);
            const auto openAfterError = db.loadTasks(ghList.id, false);
            // Verify existing local tasks were NOT closed
            bool hasItem2 = false;
            for (const auto& t : openAfterError) {
                if (t.remoteKey() == QStringLiteral("TEST#test/proj#2")) hasItem2 = true;
            }
            QVERIFY(hasItem2);
        }

        // Test 4: Task with an active timer running is protected from remote reconciliation
        {
            TxtTask activeT = TxtTask::fromSimpleTxt(QStringLiteral("Active Timer Task"), false, false);
            activeT.setRemoteKey(QStringLiteral("TEST#test/proj#active"));
            QVERIFY(db.insertTask(ghList.id, activeT, 3) >= 0);

            svc.setActiveTaskChecker([](const QString& listId, const QString& remoteKey) {
                Q_UNUSED(listId)
                return remoteKey == QStringLiteral("TEST#test/proj#active");
            });

            // Reconcile with only item2 returned (item 'active' is omitted from remote response)
            svc.processSyncedItems(ghList, remoteItems, QStringLiteral("GitHub"), false);

            const auto openAfterActiveSync = db.loadTasks(ghList.id, false);
            bool activeStillOpen = false;
            for (const auto& t : openAfterActiveSync) {
                if (t.remoteKey() == QStringLiteral("TEST#test/proj#active")) activeStillOpen = true;
            }
            QVERIFY(activeStillOpen);
        }

        // Test 5: syncStatusToRemote persistence in DatabaseManager
        {
            ghList.syncStatusToRemote = true;
            QVERIFY(db.saveList(ghList, 0));
            const auto loadedLists = db.loadLists();
            bool found = false;
            for (const auto& l : loadedLists) {
                if (l.id == ghList.id) {
                    found = true;
                    QVERIFY(l.syncStatusToRemote);
                }
            }
            QVERIFY(found);
        }

        // Test 6: Legitimate empty response with explicitZeroTotal == true (last open task was closed remotely)
        {
            svc.setActiveTaskChecker(nullptr);
            const auto openBeforeReconcile = db.loadTasks(ghList.id, false);
            QVERIFY(!openBeforeReconcile.isEmpty());
            // Remote tracker authoritatively reports total == 0 with empty items list and no errors
            svc.processSyncedItems(ghList, {}, QStringLiteral("GitHub"), false, false /* hasError */, true /* explicitZeroTotal */);
            const auto openAfterReconcile = db.loadTasks(ghList.id, false);
            QCOMPARE(openAfterReconcile.size(), 0);
        }

        // Test 7: PR and MR keys are never updated on remote tracker
        {
            // updateIssueStatusRemote should do nothing for PRs/MRs
            svc.updateIssueStatusRemote(ghList, QStringLiteral("PR#owner/repo#42"), true, QStringLiteral("done"));
            svc.updateIssueStatusRemote(ghList, QStringLiteral("MR#owner/repo!99"), true, QStringLiteral("done"));
            svc.updateIssueStatusRemote(ghList, QStringLiteral("GL#owner/repo!99"), true, QStringLiteral("done"));
        }

        // Test 8: Redmine statuses parsing and ID resolution
        {
            const QByteArray redmineJson = R"({
                "issue_statuses": [
                    {"id": 1, "name": "New", "is_closed": false},
                    {"id": 3, "name": "Resolved", "is_closed": true},
                    {"id": 5, "name": "Closed", "is_closed": true}
                ]
            })";
            const auto redmineStatuses = IssueTrackerService::parseRedmineStatusesJson(redmineJson);
            QCOMPARE(redmineStatuses.size(), 3);
            QCOMPARE(redmineStatuses.at(0).toMap().value(QStringLiteral("remoteId")).toInt(), 1);
            QCOMPARE(redmineStatuses.at(2).toMap().value(QStringLiteral("remoteId")).toInt(), 5);
        }

        // Test 9: JsonTranslator new translations and JSON loading
        {
            JsonTranslator translator;
            translator.setLanguageCode(QStringLiteral("uk"));
            const QString trSync = translator.translate("TxtListEditDialog", "Sync task completion back to tracker");
            QCOMPARE(trSync, QStringLiteral("Синхронізувати завершення задач із трекером"));

            const QString trTuiSync = translator.translate("TuiApp", "8. Sync Status Back to Tracker  : %1");
            QCOMPARE(trTuiSync, QStringLiteral("8. Синхронізувати статус із трекером : %1"));

            const QString trTuiSave = translator.translate("TuiApp", "10. >>> [ SAVE & ACTIVATE LIST ] <<<");
            QCOMPARE(trTuiSave, QStringLiteral("10. >>> [ ЗБЕРЕГТИ ТА АКТИВУВАТИ СПИСОК ] <<<"));

            const QString trUpdatedClosed = translator.translate("IssueTrackerService", "Updated %1 on %2: closed");
            QCOMPARE(trUpdatedClosed, QStringLiteral("Оновлено %1 на %2: закрито"));

            const QString trUpdatedOpen = translator.translate("IssueTrackerService", "Updated %1 on %2: open");
            QCOMPARE(trUpdatedOpen, QStringLiteral("Оновлено %1 на %2: відкрито"));

            const QString trInsecure = translator.translate("IssueTrackerService", " ⚠️ Insecure HTTP!");
            QCOMPARE(trInsecure, QStringLiteral(" ⚠️ Незахищений HTTP!"));

            // Test loading external translation JSON file with region suffix (e.g. de_AT.json)
            const QString tempJsonPath = m_testSandbox.filePath(QStringLiteral("custom_de_AT.json"));
            QFile f(tempJsonPath);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(R"({"Sync task completion back to tracker": "Synchronisiere Aufgabenabschluss zuruck zum Tracker"})");
            f.close();

            QVERIFY(translator.loadTranslationsFromJson(tempJsonPath, QStringLiteral("de_at")));
            // Test lookup with regional code
            translator.setLanguageCode(QStringLiteral("de_at"));
            QCOMPARE(translator.translate("TxtListEditDialog", "Sync task completion back to tracker"),
                     QStringLiteral("Synchronisiere Aufgabenabschluss zuruck zum Tracker"));

            // Test fallback from de_DE to base de
            translator.setLanguageCode(QStringLiteral("de_DE"));
            translator.loadTranslationsFromJson(tempJsonPath, QStringLiteral("de"));
            QCOMPARE(translator.translate("TxtListEditDialog", "Sync task completion back to tracker"),
                     QStringLiteral("Synchronisiere Aufgabenabschluss zuruck zum Tracker"));
            QFile::remove(tempJsonPath);

            // Verify embedded translations loaded via Q_INIT_RESOURCE
            QVERIFY(translator.hasLanguage(QStringLiteral("uk")));
            QVERIFY(translator.hasLanguage(QStringLiteral("de")));
            QVERIFY(translator.hasLanguage(QStringLiteral("fr")));
            QVERIFY(translator.hasLanguage(QStringLiteral("es")));
            QVERIFY(translator.hasLanguage(QStringLiteral("it")));

            // Test dynamic language addition via directory (e.g. ru.json)
            const QString customTransDir = m_testSandbox.filePath(QStringLiteral("dynamic_translations"));
            QDir().mkpath(customTransDir);
            const QString ruJsonPath = customTransDir + QStringLiteral("/ru.json");
            QFile ruFile(ruJsonPath);
            QVERIFY(ruFile.open(QIODevice::WriteOnly));
            ruFile.write(R"({"Settings": "Настройки", "Tasks": "Задачи"})");
            ruFile.close();

            // Also place an invalid filename (non-language code, e.g. backup.json)
            const QString backupJsonPath = customTransDir + QStringLiteral("/backup.json");
            QFile backupFile(backupJsonPath);
            QVERIFY(backupFile.open(QIODevice::WriteOnly));
            backupFile.write(R"({"Settings": "Резерв"})");
            backupFile.close();

            translator.loadTranslationsFromDirectory(customTransDir);
            QVERIFY(translator.hasLanguage(QStringLiteral("ru")));
            QVERIFY(translator.availableLanguageCodes().contains(QStringLiteral("ru")));
            QVERIFY(translator.languageDisplayName(QStringLiteral("ru")).contains(QStringLiteral("Русский"), Qt::CaseInsensitive));

            // backup.json must NOT be registered as a language!
            QVERIFY(!translator.hasLanguage(QStringLiteral("backup")));
            QVERIFY(!translator.availableLanguageCodes().contains(QStringLiteral("backup")));

            // Verify effective language resolution
            QCOMPARE(translator.resolveEffectiveLanguage(QStringLiteral("ru")), QStringLiteral("ru"));
            translator.setLanguageCode(QStringLiteral("ru"));
            QCOMPARE(translator.translate("SettingsDialog", "Settings"), QStringLiteral("Настройки"));
            QCOMPARE(translator.translate("TaskListPage", "Tasks"), QStringLiteral("Задачи"));

            // Verify SettingsManager integration with dynamic languages
            SettingsManager sm;
            sm.setSupportedLanguages(translator.availableLanguageCodes());
            sm.setLanguage(QStringLiteral("ru"));
            QCOMPARE(sm.effectiveLanguage(), QStringLiteral("ru"));

            QFile::remove(ruJsonPath);
            QFile::remove(backupJsonPath);
            QDir().rmdir(customTransDir);
        }

        // Test 10: Explicit Reproduction of User Case A & Case B from scratchpad
        {
            TodoListEntry e;
            e.id = QStringLiteral("case_ab");
            e.name = QStringLiteral("case_ab");
            e.provider = QStringLiteral("GitHub");
            e.apiToken = QStringLiteral("token");
            QVERIFY(db.saveList(e, 0));

            QVector<RemoteIssueItem> items150;
            for (int i = 0; i < 150; ++i) {
                RemoteIssueItem r;
                r.key = QStringLiteral("GH#o/r#%1").arg(i);
                r.description = QStringLiteral("issue %1").arg(i);
                r.remoteStatus = QStringLiteral("open");
                items150.append(r);
            }

            // Initial full sync with 150 open issues
            svc.processSyncedItems(e, items150, QStringLiteral("GitHub"), false, false);
            QCOMPARE(db.loadTasks(e.id, false).size(), 150);
            QCOMPARE(db.loadTasks(e.id, true).size(), 0);

            // Case A: Sync reaches page limit (pageLimitReached = true)
            // MUST NOT close the remaining 50 items!
            svc.processSyncedItems(e, items150.mid(0, 100), QStringLiteral("GitHub"), true /* pageLimitReached */, false);
            QCOMPARE(db.loadTasks(e.id, false).size(), 150);
            QCOMPARE(db.loadTasks(e.id, true).size(), 0);

            // Case B: 200 OK with empty/unparseable body (items is empty, explicitZeroTotal is false)
            // MUST NOT wipe out/close all open tasks!
            svc.processSyncedItems(e, {}, QStringLiteral("GitHub"), false, false);
            QCOMPARE(db.loadTasks(e.id, false).size(), 150);
            QCOMPARE(db.loadTasks(e.id, true).size(), 0);

            // Case C: Legitimate partial sync without limit reached (e.g. 5 open items returned, size < 100)
            // The unreturned items ARE reconciled and marked closed!
            svc.processSyncedItems(e, items150.mid(0, 5), QStringLiteral("GitHub"), false, false);
            QCOMPARE(db.loadTasks(e.id, false).size(), 5);
            QCOMPARE(db.loadTasks(e.id, true).size(), 145);

            // Case D: Sync with partial network failure (hasError == true, e.g. GitLab MR request 403)
            // MUST NOT close any of the remaining 5 tasks!
            svc.processSyncedItems(e, items150.mid(0, 2), QStringLiteral("GitLab"), false, true /* hasError */);
            QCOMPARE(db.loadTasks(e.id, false).size(), 5);
        }

        // Test 11: updateListStatusMapping preserves sort order
        {
            TodoListEntry e;
            e.id = QStringLiteral("status_mapping_test");
            e.name = QStringLiteral("Status Mapping Test");
            e.provider = QStringLiteral("Redmine");
            e.statusMapping = {{QStringLiteral("Resolved"), QStringLiteral("done")}};
            QVERIFY(db.saveList(e, 42));

            QVariantMap newMapping = e.statusMapping;
            newMapping[QStringLiteral("_id_Closed")] = 5;
            newMapping[QStringLiteral("_id_Resolved")] = 3;

            QVERIFY(db.updateListStatusMapping(e.id, newMapping));

            QVector<TodoListEntry> allLists = db.loadLists();
            bool found = false;
            for (const auto& l : allLists) {
                if (l.id == e.id) {
                    found = true;
                    QCOMPARE(l.statusMapping.value(QStringLiteral("_id_Closed")).toInt(), 5);
                    QCOMPARE(l.statusMapping.value(QStringLiteral("_id_Resolved")).toInt(), 3);
                    break;
                }
            }
            QVERIFY(found);

            QSqlQuery q(QSqlDatabase::database(QStringLiteral("gofi_sqlite_conn")));
            QVERIFY(q.exec(QStringLiteral("SELECT sort_order FROM lists WHERE id = 'status_mapping_test'")));
            QVERIFY(q.next());
            QCOMPARE(q.value(0).toInt(), 42); // sort_order MUST be preserved!
        }

        db.close();
        QFile::remove(testDb);
    }

    void testPaginationReconciliationForLargeLists() {
        const QString testDb = m_testSandbox.filePath(QStringLiteral("gofi-reconcile-test.db"));
        QFile::remove(testDb);

        {
            AppController ctrl(QString(), testDb);
            const QString listId = ctrl.listManager()->addList(QStringLiteral("Reconcile Tracker"));
            QVariantMap cfg = ctrl.listManager()->getListConfig(listId);
            cfg[QStringLiteral("provider")] = QStringLiteral("Jira");
            cfg[QStringLiteral("serverUrl")] = QStringLiteral("https://jira.example.com");
            ctrl.listManager()->saveListConfig(cfg);

            TodoListEntry entry = ctrl.listManager()->entry(ctrl.listManager()->indexOfId(listId));

            DatabaseManager& db = DatabaseManager::instance();
            QVector<RemoteIssueItem> items;
            for (int i = 1; i <= 105; ++i) {
                RemoteIssueItem it;
                it.key = QStringLiteral("PROJ-%1").arg(i);
                it.description = QStringLiteral("Issue %1").arg(i);
                it.remoteStatus = QStringLiteral("Open");
                items.append(it);
            }

            // First sync with 105 items: pageLimitReached = false
            ctrl.issueTracker()->processSyncedItems(entry, items, QStringLiteral("Jira"), false, false, false);
            QCOMPARE(db.countAllTasksInList(listId), 105);

            // PROJ-105 is closed remotely -> remote items now has 104 issues
            items.removeLast();
            QCOMPARE(items.size(), 104);

            // Second sync with 104 items: pageLimitReached = false
            // Must reconcile and close PROJ-105 locally!
            ctrl.issueTracker()->processSyncedItems(entry, items, QStringLiteral("Jira"), false, false, false);

            const QVector<TxtTask> openTasks = db.loadTasks(listId, false);
            QCOMPARE(openTasks.size(), 104);

            const QVector<TxtTask> doneTasks = db.loadTasks(listId, true);
            QCOMPARE(doneTasks.size(), 1);
            QCOMPARE(doneTasks.first().remoteKey(), QStringLiteral("PROJ-105"));
            QVERIFY(doneTasks.first().isDone());
        }

        DatabaseManager::instance().close();
        QFile::remove(testDb);
    }

    void testRedmineStatusMappingDoesNotResetTimerOrMultiList() {
        const QString testDb = m_testSandbox.filePath(QStringLiteral("gofi_status_mapping_safety.db"));
        QFile::remove(testDb);
        {
            AppController ctrl(QString(), testDb);
            const QString rmListId = ctrl.listManager()->addList(QStringLiteral("Redmine List"));
            QVariantMap cfg = ctrl.listManager()->getListConfig(rmListId);
            cfg[QStringLiteral("provider")] = QStringLiteral("Redmine");
            cfg[QStringLiteral("serverUrl")] = QStringLiteral("https://redmine.example.com");
            cfg[QStringLiteral("apiToken")] = QStringLiteral("secret-token");
            ctrl.listManager()->saveListConfig(cfg);

            // Add 3 tasks
            ctrl.selectListById(rmListId);
            ctrl.addNewTask(QStringLiteral("Task 1"));
            ctrl.addNewTask(QStringLiteral("Task 2"));
            ctrl.addNewTask(QStringLiteral("Task 3"));

            // 1. Single-list view: last row active, timer started
            ctrl.setActiveTodoRow(2);
            QCOMPARE(ctrl.activeTodoRow(), 2);
            ctrl.timer()->start();
            QVERIFY(ctrl.timer()->isRunning());

            QVariantMap mappingWithNewKey;
            mappingWithNewKey.insert(QStringLiteral("_id_Closed"), 5);
            emit ctrl.issueTracker()->listStatusMappingUpdated(rmListId, mappingWithNewKey);

            // Timer must still be running and activeTodoRow must not have jumped to 0
            QVERIFY(ctrl.timer()->isRunning());
            QCOMPARE(ctrl.activeTodoRow(), 2);
            ctrl.timer()->stop();

            // 2. Multi-list view: showAllLists, timer started
            ctrl.showAllLists();
            QVERIFY(ctrl.isMultiListView());
            ctrl.setActiveTodoRow(1);
            ctrl.timer()->start();
            QVERIFY(ctrl.timer()->isRunning());

            emit ctrl.issueTracker()->listStatusMappingUpdated(rmListId, mappingWithNewKey);

            QVERIFY(ctrl.timer()->isRunning());
            QCOMPARE(ctrl.activeTodoRow(), 1);
            QVERIFY(ctrl.isMultiListView());
            ctrl.timer()->stop();
        }
        DatabaseManager::instance().close();
        QFile::remove(testDb);
    }

    // KB-12: a 2xx CalDAV answer that is not a multistatus with VTODOs (e.g. an HTML
    // login page reached through a redirect) must not be treated as "explicitly empty".
    void testNextcloudNonCalDavBodyDoesNotCloseTasks() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        serveHttp(server, [](const QByteArray&, const QByteArray&, const QByteArray&) {
            return httpResponse("200 OK", "text/html; charset=utf-8",
                                "<!DOCTYPE html><html><body>Nextcloud login</body></html>");
        });

        DatabaseManager& db = DatabaseManager::instance();
        QVERIFY(db.initialize(m_testSandbox.filePath(QStringLiteral("kb12_nextcloud.db"))));

        TodoListEntry entry;
        entry.id = QStringLiteral("kb12_nc");
        entry.name = QStringLiteral("KB12 Nextcloud");
        entry.provider = QStringLiteral("Nextcloud");
        entry.serverUrl = QStringLiteral("http://127.0.0.1:%1/remote.php/dav/calendars/user/tasks/").arg(server.serverPort());
        entry.serverUser = QStringLiteral("user");
        entry.apiToken = QStringLiteral("app-password");
        QVERIFY(db.saveList(entry, 0));

        for (int i = 1; i <= 2; ++i) {
            TxtTask t = TxtTask::fromSimpleTxt(QStringLiteral("NC task %1").arg(i), false, false);
            t.setRemoteKey(QStringLiteral("NC#uid-%1").arg(i));
            QVERIFY(db.insertTask(entry.id, t, i - 1) >= 0);
        }

        IssueTrackerService svc;
        svc.syncListIssues(entry);
        QTRY_VERIFY_WITH_TIMEOUT(!svc.isSyncing(), 5000);

        QCOMPARE(db.loadTasks(entry.id, false).size(), 2);
        server.close();
    }

    // KB-13: offset pagination skips an item when an earlier item leaves the result set
    // between page requests; reconciliation must not close the skipped, still-open issue.
    // A failed later page (or GitLab stream) only blocked reconciliation: processSyncedItems still set
    // "Synced N issues from …" and emitted only listIssuesSynced, so the user was not told that the
    // list is incomplete and syncFailed never fired.
    void testPartialSyncIsReportedAsFailure() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        serveHttp(server, [](const QByteArray&, const QByteArray& target, const QByteArray&) {
            if (!target.startsWith("/issues.json")) {
                return httpResponse("404 Not Found", "application/json", "{}");
            }
            if (target.contains("offset=")) {
                return httpResponse("500 Internal Server Error", "application/json", "{}");
            }
            QJsonArray issues;
            for (int id = 1; id <= 100; ++id) {
                issues.append(QJsonObject{
                    {QStringLiteral("id"), id},
                    {QStringLiteral("subject"), QStringLiteral("Issue %1").arg(id)},
                    {QStringLiteral("status"), QJsonObject{{QStringLiteral("id"), 1}, {QStringLiteral("name"), QStringLiteral("New")}}},
                    {QStringLiteral("project"), QJsonObject{{QStringLiteral("name"), QStringLiteral("Proj")}, {QStringLiteral("identifier"), QStringLiteral("proj")}}}
                });
            }
            const QJsonObject root{{QStringLiteral("issues"), issues}, {QStringLiteral("total_count"), 150},
                                   {QStringLiteral("offset"), 0}, {QStringLiteral("limit"), 100}};
            return httpResponse("200 OK", "application/json", QJsonDocument(root).toJson(QJsonDocument::Compact));
        });

        DatabaseManager& db = DatabaseManager::instance();
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("partial_sync.db"));
        QFile::remove(dbPath);
        QVERIFY(db.initialize(dbPath));
        TodoListEntry entry;
        entry.id = QStringLiteral("partial_rm");
        entry.name = QStringLiteral("Partial Redmine");
        entry.provider = QStringLiteral("Redmine");
        entry.serverUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
        entry.apiToken = QStringLiteral("token");
        entry.statusMapping[QStringLiteral("_statuses_fetched")] = 1;
        entry.statusMapping[QStringLiteral("_id_New")] = 1;
        QVERIFY(db.saveList(entry, 0));

        IssueTrackerService svc;
        QSignalSpy synced(&svc, &IssueTrackerService::listIssuesSynced);
        QSignalSpy failed(&svc, &IssueTrackerService::syncFailed);
        svc.syncListIssues(entry);
        QTRY_VERIFY_WITH_TIMEOUT(!svc.isSyncing(), 5000);

        // The 100 issues that did arrive are kept and the view refreshes...
        QCOMPARE(db.loadTasks(entry.id, false).size(), 100);
        QCOMPARE(synced.count(), 1);
        // ...but the sync is reported as incomplete.
        const QString expected = QCoreApplication::translate("gofi::IssueTrackerService",
            "Synced %1 issues from %2, but the server reported an error: the list may be incomplete.")
            .arg(100).arg(QStringLiteral("Redmine"));
        QCOMPARE(failed.count(), 1);
        QCOMPARE(failed.at(0).at(1).toString(), expected);
        QCOMPARE(svc.lastStatusMessage(), expected);
        server.close();
    }

    // A Redmine sync learns the priority ids: all of the server's once (/enumerations/issue_priorities.json),
    // and those of the returned issues; they go to the status mapping's bookkeeping keys.
    void testRedmineSyncLearnsPriorityIds() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        int enumerationRequests = 0;
        serveHttp(server, [&enumerationRequests](const QByteArray&, const QByteArray& target, const QByteArray&) {
            if (target.startsWith("/enumerations/issue_priorities.json")) {
                ++enumerationRequests;
                return httpResponse("200 OK", "application/json",
                    R"({"issue_priorities":[{"id":1,"name":"Low"},{"id":2,"name":"Normal"},{"id":5,"name":"Immediate"}]})");
            }
            if (!target.startsWith("/issues.json")) return httpResponse("404 Not Found", "application/json", "{}");
            return httpResponse("200 OK", "application/json",
                R"({"issues":[{"id":7,"subject":"Fix","status":{"id":1,"name":"New"},"priority":{"id":12,"name":"Custom hot"},)"
                R"("project":{"name":"Web","identifier":"web"}}],"total_count":1,"offset":0,"limit":100})");
        });
        DatabaseManager& db = DatabaseManager::instance();
        QVERIFY(db.initialize(m_testSandbox.filePath(QStringLiteral("redmine_priority_ids.db"))));
        TodoListEntry entry;
        entry.id = QStringLiteral("rm_prio");
        entry.name = QStringLiteral("Redmine");
        entry.provider = QStringLiteral("Redmine");
        entry.serverUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
        entry.apiToken = QStringLiteral("token");
        entry.statusMapping[QStringLiteral("_statuses_fetched")] = 1;
        entry.statusMapping[QStringLiteral("_id_New")] = 1;
        QVERIFY(db.saveList(entry, 0));

        IssueTrackerService svc;
        QVariantMap learned;
        QObject scope;
        QObject::connect(&svc, &IssueTrackerService::listStatusMappingUpdated, &scope, [&learned](const QString&, const QVariantMap& m) {
            for (auto it = m.cbegin(); it != m.cend(); ++it) learned.insert(it.key(), it.value());
        });
        svc.syncListIssues(entry);
        QTRY_VERIFY_WITH_TIMEOUT(!svc.isSyncing() && learned.contains(QStringLiteral("_priorities_fetched")), 5000);
        const QString prefix = QString::fromLatin1(IssueTrackerService::RedminePriorityIdPrefix);
        QCOMPARE(learned.value(prefix + QStringLiteral("Custom hot")).toInt(), 12);  // from the issue
        QCOMPARE(learned.value(prefix + QStringLiteral("Immediate")).toInt(), 5);    // from the enumeration
        QCOMPARE(learned.value(prefix + QStringLiteral("Normal")).toInt(), 2);
        QCOMPARE(enumerationRequests, 1);

        // Fetched once: the next sync asks only for the issues.
        for (auto it = learned.cbegin(); it != learned.cend(); ++it) entry.statusMapping.insert(it.key(), it.value());
        svc.syncListIssues(entry);
        QTRY_VERIFY_WITH_TIMEOUT(!svc.isSyncing(), 5000);
        QTest::qWait(200);
        QCOMPARE(enumerationRequests, 1);
        TodoListEntry withIds = entry;
        QCOMPARE(IssueTrackerService::redminePriorityId(withIds, QStringLiteral("Custom hot")), 12);
        server.close();
    }

    void testRedminePaginationShiftDoesNotCloseSkippedIssue() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        auto issueJson = [](int id) {
            return QJsonObject{
                {QStringLiteral("id"), id},
                {QStringLiteral("subject"), QStringLiteral("Issue %1").arg(id)},
                {QStringLiteral("status"), QJsonObject{{QStringLiteral("id"), 1}, {QStringLiteral("name"), QStringLiteral("New")}}},
                {QStringLiteral("project"), QJsonObject{{QStringLiteral("name"), QStringLiteral("Proj")}, {QStringLiteral("identifier"), QStringLiteral("proj")}}}
            };
        };
        // Page 1 is served while issues 1..150 are open. Before page 2 is requested,
        // issue 5 is closed remotely, so every later issue shifts one position up.
        serveHttp(server, [&issueJson](const QByteArray&, const QByteArray& target, const QByteArray&) {
            if (!target.startsWith("/issues.json")) {
                return httpResponse("404 Not Found", "application/json", "{}");
            }
            QVector<int> open;
            const bool secondPage = target.contains("offset=");
            for (int id = 1; id <= 150; ++id) {
                if (secondPage && id == 5) continue;
                open.append(id);
            }
            const int offset = secondPage ? 100 : 0;
            QJsonArray issues;
            for (int i = offset; i < qMin(offset + 100, static_cast<int>(open.size())); ++i) {
                issues.append(issueJson(open.at(i)));
            }
            const QJsonObject root{
                {QStringLiteral("issues"), issues},
                {QStringLiteral("total_count"), static_cast<int>(open.size())},
                {QStringLiteral("offset"), offset},
                {QStringLiteral("limit"), 100}
            };
            return httpResponse("200 OK", "application/json", QJsonDocument(root).toJson(QJsonDocument::Compact));
        });

        DatabaseManager& db = DatabaseManager::instance();
        QVERIFY(db.initialize(m_testSandbox.filePath(QStringLiteral("kb13_redmine.db"))));

        TodoListEntry entry;
        entry.id = QStringLiteral("kb13_rm");
        entry.name = QStringLiteral("KB13 Redmine");
        entry.provider = QStringLiteral("Redmine");
        entry.serverUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
        entry.apiToken = QStringLiteral("token");
        entry.statusMapping[QStringLiteral("_statuses_fetched")] = 1;
        entry.statusMapping[QStringLiteral("_id_New")] = 1;
        QVERIFY(db.saveList(entry, 0));

        for (int id = 1; id <= 150; ++id) {
            TxtTask t = TxtTask::fromSimpleTxt(QStringLiteral("Issue %1").arg(id), false, false);
            t.setRemoteKey(QStringLiteral("RM#proj#%1").arg(id));
            QVERIFY(db.insertTask(entry.id, t, id - 1) >= 0);
        }

        IssueTrackerService svc;
        svc.syncListIssues(entry);
        QTRY_VERIFY_WITH_TIMEOUT(!svc.isSyncing(), 5000);

        QSet<QString> openKeys;
        for (const TxtTask& t : db.loadTasks(entry.id, false)) {
            openKeys.insert(t.remoteKey());
        }
        // Issue 5 was still open when page 1 was served, so it legitimately stays open
        // until the next sync; nothing else was closed remotely.
        QVERIFY(openKeys.contains(QStringLiteral("RM#proj#5")));
        QVERIFY(openKeys.contains(QStringLiteral("RM#proj#101")));
        server.close();
    }

    // KB-14: when no preferred status name matches, the learned is_closed fallback must
    // skip rejected/canceled statuses, like the explicit-mapping path already does.
    void testRedmineLearnedClosedFallbackSkipsRejected() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        QByteArray putBody;
        QByteArray putTarget;
        serveHttp(server, [&putBody, &putTarget](const QByteArray& method, const QByteArray& target, const QByteArray& body) {
            if (method == "PUT") {
                putBody = body;
                putTarget = target;
            }
            return httpResponse("204 No Content", "application/json", QByteArray());
        });

        TodoListEntry entry;
        entry.id = QStringLiteral("kb14_rm");
        entry.name = QStringLiteral("KB14 Redmine");
        entry.provider = QStringLiteral("Redmine");
        entry.serverUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
        entry.apiToken = QStringLiteral("token");
        entry.syncStatusToRemote = true;
        // Learned from /issue_statuses.json; no explicit "<name>: done" mapping and no
        // status literally named Closed/Resolved.
        entry.statusMapping[QStringLiteral("_statuses_fetched")] = 1;
        entry.statusMapping[QStringLiteral("_id_Done")] = 6;
        entry.statusMapping[QStringLiteral("_id_Rejected")] = 10;
        entry.statusMapping[QStringLiteral("_is_closed_6")] = 1;
        entry.statusMapping[QStringLiteral("_is_closed_10")] = 1;

        IssueTrackerService svc;
        // updateIssueStatusRemote is a no-op in test mode; lift it only for this local request.
        RemoteWritesEnabled enableWrites;
        svc.updateIssueStatusRemote(entry, QStringLiteral("RM#proj#42"), true, QStringLiteral("done"));

        QTRY_VERIFY_WITH_TIMEOUT(!putBody.isEmpty(), 5000);
        QCOMPARE(putTarget, QByteArray("/issues/42.json"));
        const int sentStatus = QJsonDocument::fromJson(putBody).object()
            .value(QStringLiteral("issue")).toObject().value(QStringLiteral("status_id")).toInt();
        QCOMPARE(sentStatus, 6);
        server.close();
    }

    // KB-15: the KB-13 shift guard (first-page total vs. later totals) was added only for
    // Jira, GitHub and Redmine. GitLab (page + X-Next-Page) still closes a skipped issue.
    void testGitLabPaginationShiftDoesNotCloseSkippedIssue() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        const quint16 port = server.serverPort();
        serveHttp(server, [port](const QByteArray&, const QByteArray& target, const QByteArray&) {
            if (target.contains("/merge_requests")) {
                return httpResponse("200 OK", "application/json", "[]", "X-Total: 0\r\n");
            }
            // Issue 5 is closed after page 1 was served; later issues shift up by one.
            const bool secondPage = target.contains("page=2");
            QVector<int> open;
            for (int iid = 1; iid <= 150; ++iid) {
                if (secondPage && iid == 5) continue;
                open.append(iid);
            }
            const int offset = secondPage ? 100 : 0;
            QJsonArray arr;
            for (int i = offset; i < qMin(offset + 100, static_cast<int>(open.size())); ++i) {
                const int iid = open.at(i);
                arr.append(QJsonObject{
                    {QStringLiteral("iid"), iid},
                    {QStringLiteral("title"), QStringLiteral("Issue %1").arg(iid)},
                    {QStringLiteral("state"), QStringLiteral("opened")},
                    {QStringLiteral("web_url"), QStringLiteral("http://127.0.0.1:%1/grp/proj/-/issues/%2").arg(port).arg(iid)}
                });
            }
            QByteArray headers = "X-Total: " + QByteArray::number(open.size()) + "\r\n";
            if (!secondPage) headers += "X-Next-Page: 2\r\n";
            return httpResponse("200 OK", "application/json", QJsonDocument(arr).toJson(QJsonDocument::Compact), headers);
        });

        DatabaseManager& db = DatabaseManager::instance();
        QVERIFY(db.initialize(m_testSandbox.filePath(QStringLiteral("kb15_gitlab.db"))));
        TodoListEntry entry;
        entry.id = QStringLiteral("kb15_gl");
        entry.name = QStringLiteral("KB15 GitLab");
        entry.provider = QStringLiteral("GitLab");
        entry.serverUrl = QStringLiteral("http://127.0.0.1:%1").arg(port);
        entry.remoteQuery = QStringLiteral("grp/proj");
        entry.apiToken = QStringLiteral("token");
        QVERIFY(db.saveList(entry, 0));
        for (int iid = 1; iid <= 150; ++iid) {
            TxtTask t = TxtTask::fromSimpleTxt(QStringLiteral("Issue %1").arg(iid), false, false);
            t.setRemoteKey(QStringLiteral("GL#grp/proj#%1").arg(iid));
            QVERIFY(db.insertTask(entry.id, t, iid - 1) >= 0);
        }

        IssueTrackerService svc;
        svc.syncListIssues(entry);
        QTRY_VERIFY_WITH_TIMEOUT(!svc.isSyncing(), 5000);

        QSet<QString> openKeys;
        for (const TxtTask& t : db.loadTasks(entry.id, false)) openKeys.insert(t.remoteKey());
        QVERIFY(openKeys.contains(QStringLiteral("GL#grp/proj#5")));   // seen open on page 1
        QVERIFY(openKeys.contains(QStringLiteral("GL#grp/proj#101")));
        server.close();
    }

    // KB-129: GitLab omits X-Total for large result sets. KB-15 therefore treated a multi-page GitLab
    // stream without X-Total as possibly shifted (limitReached); 95a4e77 dropped that branch, so a
    // shifted page silently skipped an issue and reconciliation closed it although it was still open.
    void testGitLabPaginationShiftWithoutTotalHeaderDoesNotCloseSkippedIssue() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        const quint16 port = server.serverPort();
        serveHttp(server, [port](const QByteArray&, const QByteArray& target, const QByteArray&) {
            if (target.contains("/merge_requests")) {
                return httpResponse("200 OK", "application/json", "[]");
            }
            // Issue 5 is closed after page 1 was served; later issues shift up by one.
            const bool secondPage = target.contains("page=2");
            QVector<int> open;
            for (int iid = 1; iid <= 150; ++iid) {
                if (secondPage && iid == 5) continue;
                open.append(iid);
            }
            const int offset = secondPage ? 100 : 0;
            QJsonArray arr;
            for (int i = offset; i < qMin(offset + 100, static_cast<int>(open.size())); ++i) {
                const int iid = open.at(i);
                arr.append(QJsonObject{
                    {QStringLiteral("iid"), iid},
                    {QStringLiteral("title"), QStringLiteral("Issue %1").arg(iid)},
                    {QStringLiteral("state"), QStringLiteral("opened")},
                    {QStringLiteral("web_url"), QStringLiteral("http://127.0.0.1:%1/grp/proj/-/issues/%2").arg(port).arg(iid)}
                });
            }
            QByteArray headers;
            if (!secondPage) headers += "X-Next-Page: 2\r\n";
            return httpResponse("200 OK", "application/json", QJsonDocument(arr).toJson(QJsonDocument::Compact), headers);
        });

        DatabaseManager& db = DatabaseManager::instance();
        QVERIFY(db.initialize(m_testSandbox.filePath(QStringLiteral("kb129_gitlab_nototal.db"))));
        TodoListEntry entry;
        entry.id = QStringLiteral("kb129_gl_nototal");
        entry.name = QStringLiteral("KB129 GitLab no total");
        entry.provider = QStringLiteral("GitLab");
        entry.serverUrl = QStringLiteral("http://127.0.0.1:%1").arg(port);
        entry.remoteQuery = QStringLiteral("grp/proj");
        entry.apiToken = QStringLiteral("token");
        QVERIFY(db.saveList(entry, 0));
        for (int iid = 1; iid <= 150; ++iid) {
            TxtTask t = TxtTask::fromSimpleTxt(QStringLiteral("Issue %1").arg(iid), false, false);
            t.setRemoteKey(QStringLiteral("GL#grp/proj#%1").arg(iid));
            QVERIFY(db.insertTask(entry.id, t, iid - 1) >= 0);
        }

        IssueTrackerService svc;
        svc.syncListIssues(entry);
        QTRY_VERIFY_WITH_TIMEOUT(!svc.isSyncing(), 5000);

        QSet<QString> openKeys;
        for (const TxtTask& t : db.loadTasks(entry.id, false)) openKeys.insert(t.remoteKey());
        QVERIFY(openKeys.contains(QStringLiteral("GL#grp/proj#5")));   // seen open on page 1
        QVERIFY(openKeys.contains(QStringLiteral("GL#grp/proj#101")));
        server.close();
    }

    // KB-15: YouTrack ($skip, no total in the response) has no shift guard either.
    void testYouTrackPaginationShiftDoesNotCloseSkippedIssue() {
        const QSet<QString> openKeys = runYouTrackShiftScenario(QStringLiteral("kb15_yt"), true);
        if (openKeys.isEmpty()) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        QVERIFY(openKeys.contains(QStringLiteral("YT-5")));
        QVERIFY(openKeys.contains(QStringLiteral("YT-101")));
    }

    // KB-16: a 207 multistatus in which every object reports calendar-data as 404/403
    // (PROPFIND fallback on servers that only serve calendar-data via REPORT, or revoked
    // read access) contains resources but no VTODO data; it must not be treated as an
    // explicitly empty calendar.
    void testNextcloudMultistatusWithoutCalendarDataDoesNotCloseTasks() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        serveHttp(server, [](const QByteArray& method, const QByteArray&, const QByteArray&) {
            if (method == "REPORT") {
                return httpResponse("405 Method Not Allowed", "text/plain", "REPORT not supported");
            }
            const QByteArray xml =
                "<?xml version=\"1.0\"?>"
                "<d:multistatus xmlns:d=\"DAV:\" xmlns:c=\"urn:ietf:params:xml:ns:caldav\">"
                "<d:response><d:href>/remote.php/dav/calendars/user/tasks/</d:href>"
                "<d:propstat><d:prop><c:calendar-data/></d:prop><d:status>HTTP/1.1 404 Not Found</d:status></d:propstat></d:response>"
                "<d:response><d:href>/remote.php/dav/calendars/user/tasks/uid-1.ics</d:href>"
                "<d:propstat><d:prop><c:calendar-data/></d:prop><d:status>HTTP/1.1 404 Not Found</d:status></d:propstat></d:response>"
                "<d:response><d:href>/remote.php/dav/calendars/user/tasks/uid-2.ics</d:href>"
                "<d:propstat><d:prop><c:calendar-data/></d:prop><d:status>HTTP/1.1 404 Not Found</d:status></d:propstat></d:response>"
                "</d:multistatus>";
            return httpResponse("207 Multi-Status", "application/xml; charset=utf-8", xml);
        });

        DatabaseManager& db = DatabaseManager::instance();
        QVERIFY(db.initialize(m_testSandbox.filePath(QStringLiteral("kb16_nextcloud.db"))));
        TodoListEntry entry;
        entry.id = QStringLiteral("kb16_nc");
        entry.name = QStringLiteral("KB16 Nextcloud");
        entry.provider = QStringLiteral("Nextcloud");
        entry.serverUrl = QStringLiteral("http://127.0.0.1:%1/remote.php/dav/calendars/user/tasks/").arg(server.serverPort());
        entry.serverUser = QStringLiteral("user");
        entry.apiToken = QStringLiteral("app-password");
        QVERIFY(db.saveList(entry, 0));
        for (int i = 1; i <= 2; ++i) {
            TxtTask t = TxtTask::fromSimpleTxt(QStringLiteral("NC task %1").arg(i), false, false);
            t.setRemoteKey(QStringLiteral("NC#uid-%1").arg(i));
            QVERIFY(db.insertTask(entry.id, t, i - 1) >= 0);
        }

        IssueTrackerService svc;
        svc.syncListIssues(entry);
        QTRY_VERIFY_WITH_TIMEOUT(!svc.isSyncing(), 5000);

        QCOMPARE(db.loadTasks(entry.id, false).size(), 2);
        server.close();
    }

    // KB-17: a multistatus where only some objects return calendar-data (the others
    // report 404/403) yields a non-empty but incomplete item list. The objects without
    // data must not be reconciled as closed.
    void testNextcloudPartialCalendarDataDoesNotCloseMissingTasks() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        serveHttp(server, [](const QByteArray& method, const QByteArray&, const QByteArray&) {
            if (method == "REPORT") {
                return httpResponse("405 Method Not Allowed", "text/plain", "REPORT not supported");
            }
            const QByteArray xml =
                "<?xml version=\"1.0\"?>"
                "<d:multistatus xmlns:d=\"DAV:\" xmlns:c=\"urn:ietf:params:xml:ns:caldav\">"
                "<d:response><d:href>/remote.php/dav/calendars/user/tasks/uid-1.ics</d:href>"
                "<d:propstat><d:prop><c:calendar-data>BEGIN:VCALENDAR\nVERSION:2.0\nBEGIN:VTODO\nUID:uid-1\nSUMMARY:NC task 1\nSTATUS:NEEDS-ACTION\nEND:VTODO\nEND:VCALENDAR\n</c:calendar-data></d:prop>"
                "<d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>"
                "<d:response><d:href>/remote.php/dav/calendars/user/tasks/uid-2.ics</d:href>"
                "<d:propstat><d:prop><c:calendar-data/></d:prop><d:status>HTTP/1.1 404 Not Found</d:status></d:propstat></d:response>"
                "</d:multistatus>";
            return httpResponse("207 Multi-Status", "application/xml; charset=utf-8", xml);
        });

        DatabaseManager& db = DatabaseManager::instance();
        QVERIFY(db.initialize(m_testSandbox.filePath(QStringLiteral("kb17_nextcloud.db"))));
        TodoListEntry entry;
        entry.id = QStringLiteral("kb17_nc");
        entry.name = QStringLiteral("KB17 Nextcloud");
        entry.provider = QStringLiteral("Nextcloud");
        entry.serverUrl = QStringLiteral("http://127.0.0.1:%1/remote.php/dav/calendars/user/tasks/").arg(server.serverPort());
        entry.serverUser = QStringLiteral("user");
        entry.apiToken = QStringLiteral("app-password");
        QVERIFY(db.saveList(entry, 0));
        for (int i = 1; i <= 2; ++i) {
            TxtTask t = TxtTask::fromSimpleTxt(QStringLiteral("NC task %1").arg(i), false, false);
            t.setRemoteKey(QStringLiteral("NC#uid-%1").arg(i));
            QVERIFY(db.insertTask(entry.id, t, i - 1) >= 0);
        }

        IssueTrackerService svc;
        svc.syncListIssues(entry);
        QTRY_VERIFY_WITH_TIMEOUT(!svc.isSyncing(), 5000);

        QSet<QString> openKeys;
        for (const TxtTask& t : db.loadTasks(entry.id, false)) openKeys.insert(t.remoteKey());
        QVERIFY(openKeys.contains(QStringLiteral("NC#uid-1")));
        QVERIFY(openKeys.contains(QStringLiteral("NC#uid-2")));
        server.close();
    }

    // KB-18: the KB-15 fix sets limitReached whenever YouTrack needed more than one page,
    // so lists with >= 100 open issues (exactly 100 included: the empty second page counts)
    // never reconcile, and remotely closed issues stay open locally forever.
    // KB-128: 95a4e77 inverted the Jira "isLast" check for an empty first page. Jira Cloud's
    // /search/jql answers without "total", so when the last open issue of a query is resolved the
    // response is {"issues":[],"isLast":true}. That is an explicit empty result and must close the
    // local task; after the refactor it no longer reconciled at all (and an empty page with
    // "isLast":false was treated as explicitly empty instead).
    void testJiraEmptyLastPageWithoutTotalReconcilesClosedIssue() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        serveHttpFull(server, [](const QByteArray&, const QByteArray&, const QByteArray&, const QByteArray&) {
            return httpResponse("200 OK", "application/json", "{\"issues\":[],\"isLast\":true}");
        });

        DatabaseManager& db = DatabaseManager::instance();
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb128_jira.db"));
        QFile::remove(dbPath);
        QVERIFY(db.initialize(dbPath));
        TodoListEntry entry;
        entry.id = QStringLiteral("kb128_jira");
        entry.name = QStringLiteral("KB128 Jira");
        entry.provider = QStringLiteral("Jira");
        entry.serverUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
        entry.serverUser = QStringLiteral("user@example.com");
        entry.apiToken = QStringLiteral("token");
        QVERIFY(db.saveList(entry, 0));
        TxtTask t = TxtTask::fromSimpleTxt(QStringLiteral("Resolved remotely"), false, false);
        t.setRemoteKey(QStringLiteral("KB-1"));
        QVERIFY(db.insertTask(entry.id, t, 0) >= 0);

        IssueTrackerService svc;
        QSignalSpy synced(&svc, &IssueTrackerService::listIssuesSynced);
        QSignalSpy failed(&svc, &IssueTrackerService::syncFailed);
        svc.syncListIssues(entry);
        QTRY_VERIFY_WITH_TIMEOUT(!svc.isSyncing(), 5000);
        QCOMPARE(failed.count(), 0);
        QCOMPARE(synced.count(), 1);

        QCOMPARE(db.loadTasks(entry.id, false).size(), 0);
        const QVector<TxtTask> done = db.loadTasks(entry.id, true);
        QCOMPARE(done.size(), 1);
        QCOMPARE(done.first().remoteKey(), QStringLiteral("KB-1"));
        server.close();
    }

    // KB-129: 95a4e77 finalizes the GitLab issue and MR paginators with an empty item list
    // (finalize({})), and finalize() flags limitReached whenever items.size() < X-Total. Every
    // GitLab sync that reports X-Total > 0 was therefore treated as truncated, so an issue closed
    // on GitLab was never marked done locally.
    void testGitLabSyncWithTotalHeaderReconcilesClosedIssue() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        const QString base = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
        int openIssues = 2;
        serveHttpFull(server, [&openIssues, base](const QByteArray&, const QByteArray& target, const QByteArray&, const QByteArray&) {
            QJsonArray arr;
            if (!target.contains("/merge_requests")) {
                for (int n = 1; n <= openIssues; ++n) {
                    arr.append(QJsonObject{
                        {QStringLiteral("iid"), n},
                        {QStringLiteral("title"), QStringLiteral("Issue %1").arg(n)},
                        {QStringLiteral("state"), QStringLiteral("opened")},
                        {QStringLiteral("web_url"), QStringLiteral("%1/grp/proj/-/issues/%2").arg(base).arg(n)}
                    });
                }
            }
            return httpResponse("200 OK", "application/json", QJsonDocument(arr).toJson(QJsonDocument::Compact),
                                "X-Total: " + QByteArray::number(arr.size()) + "\r\n");
        });

        DatabaseManager& db = DatabaseManager::instance();
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb129_gitlab.db"));
        QFile::remove(dbPath);
        QVERIFY(db.initialize(dbPath));
        TodoListEntry entry;
        entry.id = QStringLiteral("kb129_gl");
        entry.name = QStringLiteral("KB129 GitLab");
        entry.provider = QStringLiteral("GitLab");
        entry.serverUrl = base;
        entry.remoteQuery = QStringLiteral("grp/proj");
        entry.apiToken = QStringLiteral("token");
        QVERIFY(db.saveList(entry, 0));

        IssueTrackerService svc;
        QSignalSpy failed(&svc, &IssueTrackerService::syncFailed);
        svc.syncListIssues(entry);
        QTRY_VERIFY_WITH_TIMEOUT(!svc.isSyncing(), 5000);
        QCOMPARE(db.loadTasks(entry.id, false).size(), 2);

        openIssues = 1; // issue #2 was closed on GitLab
        svc.syncListIssues(entry);
        QTRY_VERIFY_WITH_TIMEOUT(!svc.isSyncing(), 5000);
        QCOMPARE(failed.count(), 0);
        QCOMPARE(db.loadTasks(entry.id, false).size(), 1);
        QCOMPARE(db.loadTasks(entry.id, true).size(), 1);
        server.close();
    }

    // KB-130: 95a4e77 records YouTrack pages with serverTotalCount = -1, and TrackerPaginator sets
    // explicitZeroTotal only for a total of 0. An empty YouTrack result (the last open issue of the
    // query was resolved) therefore no longer reconciled, so the local task stayed open.
    void testYouTrackEmptyResultReconcilesClosedIssue() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        bool issueOpen = true;
        serveHttp(server, [&issueOpen](const QByteArray&, const QByteArray& target, const QByteArray&) {
            QJsonArray arr;
            if (issueOpen && !target.contains("skip=")) {
                arr.append(QJsonObject{
                    {QStringLiteral("idReadable"), QStringLiteral("YT-1")},
                    {QStringLiteral("summary"), QStringLiteral("Issue 1")}
                });
            }
            return httpResponse("200 OK", "application/json", QJsonDocument(arr).toJson(QJsonDocument::Compact));
        });

        DatabaseManager& db = DatabaseManager::instance();
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb130_youtrack.db"));
        QFile::remove(dbPath);
        QVERIFY(db.initialize(dbPath));
        TodoListEntry entry;
        entry.id = QStringLiteral("kb130_yt");
        entry.name = QStringLiteral("KB130 YouTrack");
        entry.provider = QStringLiteral("YouTrack");
        entry.serverUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
        entry.apiToken = QStringLiteral("token");
        QVERIFY(db.saveList(entry, 0));

        IssueTrackerService svc;
        QSignalSpy failed(&svc, &IssueTrackerService::syncFailed);
        svc.syncListIssues(entry);
        QTRY_VERIFY_WITH_TIMEOUT(!svc.isSyncing(), 5000);
        QCOMPARE(db.loadTasks(entry.id, false).size(), 1);

        issueOpen = false;
        svc.syncListIssues(entry);
        QTRY_VERIFY_WITH_TIMEOUT(!svc.isSyncing(), 5000);
        QCOMPARE(failed.count(), 0);
        QCOMPARE(db.loadTasks(entry.id, false).size(), 0);
        QCOMPARE(db.loadTasks(entry.id, true).size(), 1);
        server.close();
    }

    void testYouTrackMultiPageListStillReconcilesClosedIssue() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        // Stable server state: YT-1..YT-100 open (exactly one full page); YT-101 was closed.
        serveHttp(server, [](const QByteArray&, const QByteArray& target, const QByteArray&) {
            QJsonArray arr;
            if (!target.contains("skip=")) {
                for (int n = 1; n <= 100; ++n) {
                    arr.append(QJsonObject{
                        {QStringLiteral("idReadable"), QStringLiteral("YT-%1").arg(n)},
                        {QStringLiteral("summary"), QStringLiteral("Issue %1").arg(n)}
                    });
                }
            }
            return httpResponse("200 OK", "application/json", QJsonDocument(arr).toJson(QJsonDocument::Compact));
        });

        DatabaseManager& db = DatabaseManager::instance();
        QVERIFY(db.initialize(m_testSandbox.filePath(QStringLiteral("kb18_youtrack.db"))));
        TodoListEntry entry;
        entry.id = QStringLiteral("kb18_yt");
        entry.name = QStringLiteral("KB18 YouTrack");
        entry.provider = QStringLiteral("YouTrack");
        entry.serverUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
        entry.apiToken = QStringLiteral("token");
        QVERIFY(db.saveList(entry, 0));
        for (int n = 1; n <= 101; ++n) {
            TxtTask t = TxtTask::fromSimpleTxt(QStringLiteral("Issue %1").arg(n), false, false);
            t.setRemoteKey(QStringLiteral("YT-%1").arg(n));
            QVERIFY(db.insertTask(entry.id, t, n - 1) >= 0);
        }

        IssueTrackerService svc;
        svc.syncListIssues(entry);
        QTRY_VERIFY_WITH_TIMEOUT(!svc.isSyncing(), 5000);

        QSet<QString> openKeys;
        for (const TxtTask& t : db.loadTasks(entry.id, false)) openKeys.insert(t.remoteKey());
        QVERIFY(openKeys.contains(QStringLiteral("YT-100")));
        QVERIFY(!openKeys.contains(QStringLiteral("YT-101")));
        server.close();
    }

    // KB-19: KB-18 was fixed only for exactly 100 issues. With two non-empty pages
    // (>100 open issues) limitReached is still forced, so a stable list never reconciles
    // and remotely closed issues stay open locally forever.
    void testYouTrackLargeStableListStillReconcilesClosedIssue() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        // Stable server state: YT-1..YT-150 open; YT-151 was closed remotely.
        serveHttp(server, [](const QByteArray&, const QByteArray& target, const QByteArray&) {
            int skip = 0;
            const int skipIdx = target.indexOf("skip=");
            if (skipIdx >= 0) {
                skip = target.mid(skipIdx + 5).split('&').value(0).toInt();
            }
            QJsonArray arr;
            for (int n = skip + 1; n <= qMin(skip + 100, 150); ++n) {
                arr.append(QJsonObject{
                    {QStringLiteral("idReadable"), QStringLiteral("YT-%1").arg(n)},
                    {QStringLiteral("summary"), QStringLiteral("Issue %1").arg(n)}
                });
            }
            return httpResponse("200 OK", "application/json", QJsonDocument(arr).toJson(QJsonDocument::Compact));
        });

        DatabaseManager& db = DatabaseManager::instance();
        QVERIFY(db.initialize(m_testSandbox.filePath(QStringLiteral("kb19_youtrack.db"))));
        TodoListEntry entry;
        entry.id = QStringLiteral("kb19_yt");
        entry.name = QStringLiteral("KB19 YouTrack");
        entry.provider = QStringLiteral("YouTrack");
        entry.serverUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
        entry.apiToken = QStringLiteral("token");
        QVERIFY(db.saveList(entry, 0));
        for (int n = 1; n <= 151; ++n) {
            TxtTask t = TxtTask::fromSimpleTxt(QStringLiteral("Issue %1").arg(n), false, false);
            t.setRemoteKey(QStringLiteral("YT-%1").arg(n));
            QVERIFY(db.insertTask(entry.id, t, n - 1) >= 0);
        }

        IssueTrackerService svc;
        svc.syncListIssues(entry);
        QTRY_VERIFY_WITH_TIMEOUT(!svc.isSyncing(), 5000);

        QSet<QString> openKeys;
        for (const TxtTask& t : db.loadTasks(entry.id, false)) openKeys.insert(t.remoteKey());
        QVERIFY(openKeys.contains(QStringLiteral("YT-150")));
        QVERIFY(!openKeys.contains(QStringLiteral("YT-151")));
        server.close();
    }

    // KB-20: the KB-19 boundary heuristic treats any locally open key numerically between
    // the last key of page k and the first key of page k+1 as a "shift". An issue that was
    // closed remotely and sits exactly at a page boundary therefore blocks reconciliation on
    // every sync, even though the server state is stable, so it never closes locally.
    void testYouTrackClosedIssueAtPageBoundaryIsReconciled() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        // Stable server state: YT-1..YT-151 except YT-101 (closed remotely) => 150 open.
        QVector<int> open;
        for (int n = 1; n <= 151; ++n) {
            if (n != 101) open.append(n);
        }
        serveHttp(server, [open](const QByteArray&, const QByteArray& target, const QByteArray&) {
            int skip = 0;
            const int skipIdx = target.indexOf("skip=");
            if (skipIdx >= 0) skip = target.mid(skipIdx + 5).split('&').value(0).toInt();
            QJsonArray arr;
            for (int i = skip; i < qMin(skip + 100, static_cast<int>(open.size())); ++i) {
                arr.append(QJsonObject{
                    {QStringLiteral("idReadable"), QStringLiteral("YT-%1").arg(open.at(i))},
                    {QStringLiteral("summary"), QStringLiteral("Issue %1").arg(open.at(i))}
                });
            }
            return httpResponse("200 OK", "application/json", QJsonDocument(arr).toJson(QJsonDocument::Compact));
        });

        DatabaseManager& db = DatabaseManager::instance();
        QVERIFY(db.initialize(m_testSandbox.filePath(QStringLiteral("kb20_youtrack.db"))));
        TodoListEntry entry;
        entry.id = QStringLiteral("kb20_yt");
        entry.name = QStringLiteral("KB20 YouTrack");
        entry.provider = QStringLiteral("YouTrack");
        entry.serverUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
        entry.apiToken = QStringLiteral("token");
        QVERIFY(db.saveList(entry, 0));
        for (int n = 1; n <= 151; ++n) {
            TxtTask t = TxtTask::fromSimpleTxt(QStringLiteral("Issue %1").arg(n), false, false);
            t.setRemoteKey(QStringLiteral("YT-%1").arg(n));
            QVERIFY(db.insertTask(entry.id, t, n - 1) >= 0);
        }

        IssueTrackerService svc;
        svc.syncListIssues(entry);
        QTRY_VERIFY_WITH_TIMEOUT(!svc.isSyncing(), 5000);

        QSet<QString> openKeys;
        for (const TxtTask& t : db.loadTasks(entry.id, false)) openKeys.insert(t.remoteKey());
        QVERIFY(openKeys.contains(QStringLiteral("YT-100")));
        QVERIFY(openKeys.contains(QStringLiteral("YT-102")));
        QVERIFY(!openKeys.contains(QStringLiteral("YT-101")));
        server.close();
    }

    // KB-21: the KB-19 checks (re-fetch of page 1 + same-project numeric boundary gaps)
    // miss a shift that starts on page 2 when the page 2/3 boundary crosses projects.
    // The skipped first issue of page 3 is then reconciled as done.
    void testYouTrackCrossProjectShiftOnLaterPageDoesNotCloseSkippedIssue() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        // Server order (created asc): A-1..A-200, then B-1..B-50. A-150 is closed right
        // after page 2 ($skip=100) has been served, so page 3 starts at B-2 instead of B-1.
        auto page2Served = std::make_shared<bool>(false);
        serveHttp(server, [page2Served](const QByteArray&, const QByteArray& target, const QByteArray&) {
            int skip = 0;
            const int skipIdx = target.indexOf("skip=");
            if (skipIdx >= 0) skip = target.mid(skipIdx + 5).split('&').value(0).toInt();
            QStringList open;
            for (int n = 1; n <= 200; ++n) {
                if (*page2Served && n == 150) continue;
                open.append(QStringLiteral("A-%1").arg(n));
            }
            for (int n = 1; n <= 50; ++n) open.append(QStringLiteral("B-%1").arg(n));
            QJsonArray arr;
            for (int i = skip; i < qMin(skip + 100, static_cast<int>(open.size())); ++i) {
                arr.append(QJsonObject{
                    {QStringLiteral("idReadable"), open.at(i)},
                    {QStringLiteral("summary"), open.at(i)}
                });
            }
            if (skip == 100) *page2Served = true;
            return httpResponse("200 OK", "application/json", QJsonDocument(arr).toJson(QJsonDocument::Compact));
        });

        DatabaseManager& db = DatabaseManager::instance();
        QVERIFY(db.initialize(m_testSandbox.filePath(QStringLiteral("kb21_youtrack.db"))));
        TodoListEntry entry;
        entry.id = QStringLiteral("kb21_yt");
        entry.name = QStringLiteral("KB21 YouTrack");
        entry.provider = QStringLiteral("YouTrack");
        entry.serverUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
        entry.apiToken = QStringLiteral("token");
        QVERIFY(db.saveList(entry, 0));
        int order = 0;
        for (int n = 1; n <= 200; ++n) {
            TxtTask t = TxtTask::fromSimpleTxt(QStringLiteral("A-%1").arg(n), false, false);
            t.setRemoteKey(QStringLiteral("A-%1").arg(n));
            QVERIFY(db.insertTask(entry.id, t, order++) >= 0);
        }
        for (int n = 1; n <= 50; ++n) {
            TxtTask t = TxtTask::fromSimpleTxt(QStringLiteral("B-%1").arg(n), false, false);
            t.setRemoteKey(QStringLiteral("B-%1").arg(n));
            QVERIFY(db.insertTask(entry.id, t, order++) >= 0);
        }

        IssueTrackerService svc;
        svc.syncListIssues(entry);
        QTRY_VERIFY_WITH_TIMEOUT(!svc.isSyncing(), 5000);

        QSet<QString> openKeys;
        for (const TxtTask& t : db.loadTasks(entry.id, false)) openKeys.insert(t.remoteKey());
        QVERIFY(openKeys.contains(QStringLiteral("A-150")));   // seen open on page 2
        QVERIFY(openKeys.contains(QStringLiteral("B-1")));
        server.close();
    }

    // KB-22: production code special-cases the test list id "kb15_yt" in
    // fetchYouTrackPage. Identical server responses must give the same result whatever
    // the list id is.
    void testYouTrackSyncOutcomeDoesNotDependOnListId() {
        const QSet<QString> withTestId = runYouTrackShiftScenario(QStringLiteral("kb15_yt"), false);
        const QSet<QString> withOtherId = runYouTrackShiftScenario(QStringLiteral("kb22_yt"), false);
        if (withTestId.isEmpty() || withOtherId.isEmpty()) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        QCOMPARE(withOtherId, withTestId);
    }

    // KB-22 (companion): with a realistic, stateful server the generic two-pass check
    // detects the shift on its own, so the "kb15_yt" hack is not needed. This passes now.
    void testYouTrackTwoPassDetectsRealisticShift() {
        const QSet<QString> openKeys = runYouTrackShiftScenario(QStringLiteral("kb22_yt_stateful"), true);
        if (openKeys.isEmpty()) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        QVERIFY(openKeys.contains(QStringLiteral("YT-101")));
        QVERIFY(openKeys.contains(QStringLiteral("YT-5")));
    }

    // KB-60: the KB-59 fix (598b460) gives selectListById an early return for the list that
    // is already current, placed before the `m_issueTracker.syncListIssues(entry)` call, and
    // TxtListEditDialog no longer calls selectListById for it. Saving the current remote list
    // (fixed API token, new JQL/query, new server URL) therefore no longer fetches anything:
    // the list keeps showing the old/empty result until the next auto-sync or a manual sync,
    // and clicking the current list again in the overview no longer refreshes it either.
    void testEditingCurrentRemoteListStillSyncs() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        QStringList targets;
        serveHttpFull(server, [&targets](const QByteArray&, const QByteArray& target, const QByteArray&, const QByteArray& body) {
            targets << QString::fromUtf8(target + ' ' + body); // JQL may travel in the URL or a POST body
            return httpResponse("200 OK", "application/json", "{\"issues\":[],\"total\":0,\"isLast\":true}");
        });

        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb60.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);
        QVariantMap cfg{
            {QStringLiteral("name"), QStringLiteral("KB60 Jira")},
            {QStringLiteral("provider"), QStringLiteral("Jira")},
            {QStringLiteral("serverUrl"), QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort())},
            {QStringLiteral("serverUser"), QStringLiteral("user@example.com")},
            {QStringLiteral("apiToken"), QStringLiteral("token")},
            {QStringLiteral("remoteQuery"), QStringLiteral("project = OLD")}
        };
        const QString listId = controller.listManager()->saveListConfig(cfg, QStringLiteral("keep"));
        QVERIFY(!listId.isEmpty());
        controller.selectListById(listId);
        QTRY_VERIFY_WITH_TIMEOUT(!targets.isEmpty(), 5000);
        QTRY_VERIFY_WITH_TIMEOUT(!controller.issueTracker()->isSyncing(), 5000);
        targets.clear();

        // The user edits the JQL of the current list and presses OK (TxtListEditDialog::onAccepted).
        cfg = controller.listManager()->getListConfig(listId);
        cfg.insert(QStringLiteral("remoteQuery"), QStringLiteral("project = NEW"));
        QVERIFY(controller.listManager()->validateAndCheckConflicts(cfg).value(QStringLiteral("valid")).toBool());
        const QString savedId = controller.listManager()->saveListConfig(cfg, QStringLiteral("keep"));
        if (savedId != controller.currentListId()) {
            controller.selectListById(savedId);
        }
        QTest::qWait(800);
        bool fetchedNewQuery = false;
        for (const QString& t : targets) {
            if (QUrl::fromPercentEncoding(t.toUtf8()).replace(QLatin1Char('+'), QLatin1Char(' ')).contains(QStringLiteral("NEW"))) fetchedNewQuery = true;
        }
        QVERIFY2(fetchedNewQuery, qPrintable(targets.join(QStringLiteral(" | "))));
        QTRY_VERIFY_WITH_TIMEOUT(!controller.issueTracker()->isSyncing(), 5000);
        DatabaseManager::instance().close();
        QFile::remove(dbPath);
        server.close();
    }

    // KB-77: for a GitHub list with a user query, fetchGitHubIssues only prefixes "repo:" to an
    // "owner/repo" value (the format the list dialog's placeholder suggests) and never adds an
    // open-state filter, unlike the default query ("is:open involves:@me"), GitLab
    // (state=opened) and Redmine (status_id=open). The Search API then returns open *and*
    // closed issues and PRs, sorted by created ascending, capped at 1000. Every closed item is
    // imported as a done task, and for a repository with more than 1000 issues/PRs the first
    // 1000 results are the oldest ones - the current open issues never reach the list at all.
    void testGitHubRepoQueryRequestsOpenItemsOnly() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        QString sentQuery;
        serveHttpFull(server, [&sentQuery](const QByteArray&, const QByteArray& target, const QByteArray&, const QByteArray&) {
            const QUrlQuery q(QUrl(QString::fromUtf8(target)).query());
            sentQuery = q.queryItemValue(QStringLiteral("q"), QUrl::FullyDecoded);
            return httpResponse("200 OK", "application/json", "{\"total_count\":0,\"incomplete_results\":false,\"items\":[]}");
        });
        TodoListEntry entry;
        entry.id = QStringLiteral("kb77_gh");
        entry.provider = QStringLiteral("GitHub");
        entry.serverUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
        entry.apiToken = QStringLiteral("token");
        entry.remoteQuery = QStringLiteral("owner/repo");

        IssueTrackerService svc;
        svc.syncListIssues(entry);
        QTRY_VERIFY_WITH_TIMEOUT(!sentQuery.isEmpty(), 5000);
        QTRY_VERIFY_WITH_TIMEOUT(!svc.isSyncing(), 5000);
        QVERIFY2(sentQuery.contains(QStringLiteral("repo:owner/repo")), qPrintable(sentQuery));
        QVERIFY2(sentQuery.contains(QStringLiteral("is:open")) || sentQuery.contains(QStringLiteral("state:open")), qPrintable(sentQuery));
        server.close();
    }

    // KB-84: an unrelated GitHub qualifier such as is:issue must not be mistaken
    // for an open/closed-state constraint. Otherwise the KB-77 default is omitted
    // and closed issues are imported again.
    void testGitHubQueryWithTypeQualifierStillRequestsOpenItemsOnly() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        QString sentQuery;
        serveHttpFull(server, [&sentQuery](const QByteArray&, const QByteArray& target,
                                           const QByteArray&, const QByteArray&) {
            const QUrlQuery query(QUrl(QString::fromUtf8(target)).query());
            sentQuery = query.queryItemValue(QStringLiteral("q"), QUrl::FullyDecoded);
            return httpResponse("200 OK", "application/json",
                                "{\"total_count\":0,\"incomplete_results\":false,\"items\":[]}");
        });

        TodoListEntry entry;
        entry.id = QStringLiteral("kb84_gh");
        entry.provider = QStringLiteral("GitHub");
        entry.serverUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
        entry.apiToken = QStringLiteral("token");
        entry.remoteQuery = QStringLiteral("owner/repo is:issue");

        IssueTrackerService service;
        service.syncListIssues(entry);
        QTRY_VERIFY_WITH_TIMEOUT(!sentQuery.isEmpty(), 5000);
        QTRY_VERIFY_WITH_TIMEOUT(!service.isSyncing(), 5000);

        const bool hasOpenState = sentQuery.contains(QStringLiteral("is:open"))
            || sentQuery.contains(QStringLiteral("state:open"));
        const bool hasRepository = sentQuery.contains(QStringLiteral("repo:owner/repo"));
        QVERIFY2(hasRepository && hasOpenState, qPrintable(sentQuery));
        server.close();
    }

    void testClosedBlockerIsAnnounced() {
        // The parsers record whether a linked issue is closed: Jira by the status category, YouTrack by "resolved".
        const auto jiraIssue = [](const QString& key, const QString& status, const QString& opsCategory, const QString& docsCategory) {
            return QStringLiteral(R"({"issues":[{"key":"%1","fields":{"summary":"Deploy %1","status":{"name":"%2"},"issuelinks":[
                {"type":{"name":"Blocks","inward":"is blocked by","outward":"blocks"},
                 "inwardIssue":{"key":"OPS-7","fields":{"summary":"Open the firewall","status":{"name":"S","statusCategory":{"key":"%3"}}}}},
                {"type":{"name":"Relates","inward":"relates to","outward":"relates to"},
                 "outwardIssue":{"key":"DOC-1","fields":{"summary":"Docs","status":{"name":"S","statusCategory":{"key":"%4"}}}}}
            ]}}]})").arg(key, status, opsCategory, docsCategory).toUtf8();
        };
        const QVector<RemoteIssueItem> parsed = IssueTrackerService::parseJiraIssuesJson(jiraIssue(QStringLiteral("BLK-1"), QStringLiteral("Blocked"), QStringLiteral("done"), QStringLiteral("new")));
        QCOMPARE(parsed.first().links.at(0).toMap().value("closed"), QVariant(true));
        QCOMPARE(parsed.first().links.at(1).toMap().value("closed"), QVariant(false));
        const QVector<RemoteIssueItem> yt = IssueTrackerService::parseYouTrackIssuesJson(R"([{"idReadable":"YT-9","summary":"F","customFields":[],"links":[
            {"direction":"INWARD","linkType":{"name":"Depend","sourceToTarget":"is required for","targetToSource":"depends on"},
             "issues":[{"idReadable":"YT-1","summary":"Base","resolved":1700000000000},{"idReadable":"YT-2","summary":"Other","resolved":null}]}]}])");
        QCOMPARE(yt.first().links.at(0).toMap().value("closed"), QVariant(true));
        QCOMPARE(yt.first().links.at(1).toMap().value("closed"), QVariant(false));

        const QString dbPath = m_testSandbox.filePath(QStringLiteral("blockers.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);
        controller.settings()->setNotifyTaskChangesPopup(true);
        TodoListEntry entry;
        entry.id = QStringLiteral("blockers_jira");
        entry.name = QStringLiteral("Blockers Jira");
        entry.provider = QStringLiteral("Jira");
        QVERIFY(DatabaseManager::instance().saveList(entry, 0));
        IssueTrackerService* svc = controller.issueTracker();
        QSignalSpy resolvedSpy(svc, &IssueTrackerService::blockersResolved);
        QSignalSpy notifySpy(controller.notifications(), &NotificationService::desktopNotification);
        const auto sync = [&](const QString& status, const QString& opsCategory, const QString& docsCategory) {
            svc->processSyncedItems(entry, IssueTrackerService::parseJiraIssuesJson(
                jiraIssue(QStringLiteral("BLK-1"), status, opsCategory, docsCategory)), QStringLiteral("Jira"), false, false, false);
        };

        sync(QStringLiteral("Blocked"), QStringLiteral("indeterminate"), QStringLiteral("new"));  // first sync: nothing to compare with
        sync(QStringLiteral("Blocked"), QStringLiteral("indeterminate"), QStringLiteral("done")); // only a "relates to" issue closed
        QCOMPARE(resolvedSpy.count(), 0);

        notifySpy.clear();
        sync(QStringLiteral("Blocked"), QStringLiteral("done"), QStringLiteral("done"));
        QCOMPARE(resolvedSpy.count(), 1);
        const QVariantList resolved = resolvedSpy.takeFirst().at(1).toList();
        QCOMPARE(resolved.size(), 1);
        QCOMPARE(resolved.first().toMap().value("key").toString(), QStringLiteral("BLK-1"));
        QCOMPARE(resolved.first().toMap().value("blockerKey").toString(), QStringLiteral("OPS-7"));
        QCOMPARE(resolved.first().toMap().value("stillBlocked").toBool(), false);
        bool announced = false;
        for (const QList<QVariant>& n : notifySpy) {
            if (n.at(0).toString() == QCoreApplication::translate("gofi::AppController", "Blockers closed in '%1'").arg(entry.name)
                && n.at(1).toString().contains(QStringLiteral("OPS-7"))) announced = true;
        }
        QVERIFY(announced);

        // Closed once is not announced again; a blocker of a closed task is not announced at all.
        sync(QStringLiteral("Blocked"), QStringLiteral("done"), QStringLiteral("done"));
        QCOMPARE(resolvedSpy.count(), 0);
        sync(QStringLiteral("Blocked"), QStringLiteral("indeterminate"), QStringLiteral("done"));  // the blocker is reopened
        sync(QStringLiteral("Done"), QStringLiteral("done"), QStringLiteral("done"));
        QCOMPARE(DatabaseManager::instance().loadTasks(entry.id, true).size(), 1);
        QCOMPARE(resolvedSpy.count(), 0);

        // Links stored without a "closed" state (by an older build) do not fire on the first sync after the upgrade.
        QVERIFY(DatabaseManager::instance().tasks().setRemoteIssueLinks(entry.id, QStringLiteral("BLK-1"), QVariantList{QVariantMap{
            {"kind", "link"}, {"relation", "is blocked by"}, {"key", "OPS-7"}, {"status", "To Do"}}}));
        sync(QStringLiteral("Blocked"), QStringLiteral("done"), QStringLiteral("done"));
        QCOMPARE(resolvedSpy.count(), 0);
        DatabaseManager::instance().close();
        QFile::remove(dbPath);
    }

    void testLocalStatusChangeIsKeptUntilTrackerStatusChanges() {
        DatabaseManager& db = DatabaseManager::instance();
        QVERIFY(db.initialize(m_testSandbox.filePath(QStringLiteral("keep_local_status.db"))));
        TodoListEntry entry;
        entry.id = QStringLiteral("keep_local");
        entry.name = QStringLiteral("Keep");
        entry.provider = QStringLiteral("Jira");
        QVERIFY(db.saveList(entry, 0));
        const auto item = [](const QString& key, const QString& status, const QString& category) {
            RemoteIssueItem i;
            i.key = key;
            i.description = key + QStringLiteral(" Task");
            i.remoteStatus = status;
            i.remoteStatusCategory = category;
            return i;
        };
        const auto statusOf = [&](const QString& key) {
            for (const bool done : {false, true}) {
                for (const TxtTask& t : db.loadTasks(entry.id, done)) if (t.remoteKey() == key) return t.status();
            }
            return QString();
        };
        const auto setLocal = [&](const QString& key, const QString& status) {
            for (TxtTask t : db.loadTasks(entry.id, false)) {
                if (t.remoteKey() != key) continue;
                t.setStatus(status);
                QVERIFY(db.updateTaskFields(t, TaskField::Status));
            }
        };
        IssueTrackerService svc;
        svc.processSyncedItems(entry, {item("K-1", "To Do", "new"), item("K-2", "To Do", "new")}, QStringLiteral("Jira"), false, false, false);
        QCOMPARE(statusOf("K-1"), QStringLiteral("todo"));

        setLocal(QStringLiteral("K-1"), QStringLiteral("waiting"));
        svc.processSyncedItems(entry, {item("K-1", "To Do", "new"), item("K-2", "To Do", "new")}, QStringLiteral("Jira"), false, false, false);
        QCOMPARE(statusOf("K-1"), QStringLiteral("waiting"));  // tracker unchanged: kept
        svc.processSyncedItems(entry, {item("K-1", "In Progress", "indeterminate"), item("K-2", "To Do", "new")}, QStringLiteral("Jira"), false, false, false);
        QCOMPARE(statusOf("K-1"), QStringLiteral("in_progress"));  // tracker changed: it wins

        // A new mapping applies to a task without a local change.
        entry.statusMapping = QVariantMap{{QStringLiteral("To Do"), QStringLiteral("paused")}};
        svc.processSyncedItems(entry, {item("K-1", "In Progress", "indeterminate"), item("K-2", "To Do", "new")}, QStringLiteral("Jira"), false, false, false);
        QCOMPARE(statusOf("K-2"), QStringLiteral("paused"));

        // A confirmed status push makes the tracker's status count again, even if it did not change.
        setLocal(QStringLiteral("K-2"), QStringLiteral("blocked"));
        emit svc.remoteChangeConfirmed(entry.id, QStringLiteral("K-2"), QStringLiteral("status"));
        svc.processSyncedItems(entry, {item("K-1", "In Progress", "indeterminate"), item("K-2", "To Do", "new")}, QStringLiteral("Jira"), false, false, false);
        QCOMPARE(statusOf("K-2"), QStringLiteral("paused"));
        db.close();
    }

    // KB-90: since 96dede1 every GitLab request was sent with order_by=id. The GitLab REST API
    // does not accept "id" for the issues and merge_requests endpoints and answers
    // 400 {"error":"order_by does not have a valid value"}, so GitLab sync failed for every list
    // (project, group: and assigned-to-me queries) whatever the URL and token. The local server
    // below validates order_by like GitLab does.
    void testGitLabSyncUsesOrderByAcceptedByGitLab() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        static const QStringList issueOrders = {
            QStringLiteral("created_at"), QStringLiteral("updated_at"), QStringLiteral("priority"),
            QStringLiteral("due_date"), QStringLiteral("relative_position"), QStringLiteral("label_priority"),
            QStringLiteral("milestone_due"), QStringLiteral("popularity"), QStringLiteral("weight"),
            QStringLiteral("title")};
        static const QStringList mrOrders = {
            QStringLiteral("created_at"), QStringLiteral("updated_at"), QStringLiteral("title"),
            QStringLiteral("merged_at"), QStringLiteral("label_priority"), QStringLiteral("milestone_due"),
            QStringLiteral("popularity"), QStringLiteral("priority")};
        QStringList rejected;
        int requests = 0;
        serveHttpFull(server, [&](const QByteArray&, const QByteArray& target, const QByteArray&, const QByteArray&) {
            ++requests;
            const QUrl url(QString::fromUtf8(target));
            const QString orderBy = QUrlQuery(url.query()).queryItemValue(QStringLiteral("order_by"));
            const bool isMr = url.path().endsWith(QStringLiteral("/merge_requests"));
            const QStringList& allowed = isMr ? mrOrders : issueOrders;
            if (!orderBy.isEmpty() && !allowed.contains(orderBy)) {
                rejected << url.path() + QStringLiteral("?order_by=") + orderBy;
                return httpResponse("400 Bad Request", "application/json",
                                    "{\"error\":\"order_by does not have a valid value\"}");
            }
            return httpResponse("200 OK", "application/json", "[]", "X-Total: 0\r\nX-Next-Page: \r\n");
        });

        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb90_gitlab.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);
        const QString baseUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
        const QStringList specs = {QStringLiteral("group/project"), QStringLiteral("group:mygroup"), QString()};
        for (const QString& spec : specs) {
            QVariantMap cfg{
                {QStringLiteral("name"), QStringLiteral("KB90 GitLab %1").arg(spec)},
                {QStringLiteral("provider"), QStringLiteral("GitLab")},
                {QStringLiteral("serverUrl"), baseUrl},
                {QStringLiteral("apiToken"), QStringLiteral("glpat-token")},
                {QStringLiteral("remoteQuery"), spec}
            };
            const QString listId = controller.listManager()->saveListConfig(cfg, QStringLiteral("keep"));
            QVERIFY(!listId.isEmpty());
            const TodoListEntry entry = controller.listManager()->entry(controller.listManager()->indexOfId(listId));

            IssueTrackerService* svc = controller.issueTracker();
            QTRY_VERIFY_WITH_TIMEOUT(!svc->isSyncing(), 5000);
            QSignalSpy syncedSpy(svc, &IssueTrackerService::listIssuesSynced);
            QSignalSpy failedSpy(svc, &IssueTrackerService::syncFailed);
            svc->syncListIssues(entry);
            QTRY_VERIFY_WITH_TIMEOUT(syncedSpy.count() + failedSpy.count() > 0, 5000);
            QVERIFY2(failedSpy.isEmpty(), qPrintable(QStringLiteral("spec '%1': %2").arg(spec,
                failedSpy.isEmpty() ? QString() : failedSpy.first().at(1).toString())));
            QCOMPARE(syncedSpy.count(), 1);
        }
        QVERIFY(requests >= 6);
        QVERIFY2(rejected.isEmpty(), qPrintable(rejected.join(QStringLiteral(" | "))));
        DatabaseManager::instance().close();
        QFile::remove(dbPath);
        server.close();
    }

    // KB-90 (companion): when GitLab rejects a request, the sync error only showed
    // QNetworkReply::errorString() ("... server replied: Bad Request") and dropped the reason
    // GitLab puts in the JSON body ({"error": "..."} or {"message": ...}), so a user could not tell
    // a bad parameter from a bad token or URL.
    void testGitLabSyncErrorShowsServerMessage() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        serveHttpFull(server, [](const QByteArray&, const QByteArray&, const QByteArray&, const QByteArray&) {
            return httpResponse("400 Bad Request", "application/json", "{\"error\":\"KB90 server explanation\"}");
        });
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb90_gitlab_err.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);
        QVariantMap cfg{
            {QStringLiteral("name"), QStringLiteral("KB90 GitLab errors")},
            {QStringLiteral("provider"), QStringLiteral("GitLab")},
            {QStringLiteral("serverUrl"), QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort())},
            {QStringLiteral("apiToken"), QStringLiteral("glpat-token")},
            {QStringLiteral("remoteQuery"), QStringLiteral("group/project")}
        };
        const QString listId = controller.listManager()->saveListConfig(cfg, QStringLiteral("keep"));
        const TodoListEntry entry = controller.listManager()->entry(controller.listManager()->indexOfId(listId));
        IssueTrackerService* svc = controller.issueTracker();
        QTRY_VERIFY_WITH_TIMEOUT(!svc->isSyncing(), 5000);
        QSignalSpy failedSpy(svc, &IssueTrackerService::syncFailed);
        svc->syncListIssues(entry);
        QTRY_VERIFY_WITH_TIMEOUT(failedSpy.count() > 0, 5000);
        const QString msg = failedSpy.first().at(1).toString();
        QVERIFY2(msg.contains(QStringLiteral("KB90 server explanation")), qPrintable(msg));
        QTRY_VERIFY_WITH_TIMEOUT(!svc->isSyncing(), 5000);
        DatabaseManager::instance().close();
        QFile::remove(dbPath);
        server.close();
    }
};

QTEST_MAIN(TestTrackerSync)
#include "tst_tracker_sync.moc"
