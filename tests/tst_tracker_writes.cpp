// Writing to trackers: status pushes, worklogs, the outbox and auth retries.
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

class TestTrackerWrites : public QObject {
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

    void testJiraBearerAuthRetryWithLocalServer() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        const quint16 port = server.serverPort();

        int requestCount = 0;
        bool hadBasicAuth = false;
        bool hadBearerAuth = false;

        serveHttpFull(server, [&requestCount, &hadBasicAuth, &hadBearerAuth](const QByteArray&, const QByteArray&, const QByteArray& head, const QByteArray&) {
            requestCount++;
            const QByteArray lowerHead = head.toLower();
            if (lowerHead.contains("authorization: basic")) {
                hadBasicAuth = true;
                return httpResponse("401 Unauthorized", "application/json", "{}", "X-Seraph-Loginreason: AUTHENTICATED_FAILED\r\n");
            } else if (lowerHead.contains("authorization: bearer")) {
                hadBearerAuth = true;
                return httpResponse("200 OK", "application/json", "{\"issues\":[]}");
            }
            return httpResponse("400 Bad Request", "text/plain", "Missing auth");
        });

        IssueTrackerService svc;
        TodoListEntry entry;
        entry.id = QStringLiteral("jira_retry_test");
        entry.name = QStringLiteral("Jira Retry List");
        entry.provider = QStringLiteral("Jira");
        entry.serverUrl = QStringLiteral("http://127.0.0.1:%1").arg(port);
        entry.serverUser = QStringLiteral("user@example.com");
        entry.apiToken = QStringLiteral("test_pat_token");

        QSignalSpy syncSpy(&svc, &IssueTrackerService::listIssuesSynced);
        svc.syncListIssues(entry);

        QVERIFY(svc.isSyncing());
        QTRY_VERIFY_WITH_TIMEOUT(!svc.isSyncing(), 30000);
        QCOMPARE(requestCount, 2);
        QVERIFY(hadBasicAuth);
        QVERIFY(hadBearerAuth);
        QCOMPARE(syncSpy.count(), 1);
        server.close();
    }

    void testRemoteStatusSyncDispatchesForJiraYouTrackAndNextcloud() {
        QTcpServer jiraServer;
        QTcpServer youTrackServer;
        QTcpServer nextcloudServer;
        if (!jiraServer.listen(QHostAddress::LocalHost, 0)
            || !youTrackServer.listen(QHostAddress::LocalHost, 0)
            || !nextcloudServer.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }

        QVector<int> requestCounts(3, 0);
        serveHttp(jiraServer, [&requestCounts](const QByteArray&, const QByteArray&, const QByteArray&) {
            ++requestCounts[0];
            return httpResponse("200 OK", "application/json", "{\"transitions\":[]}");
        });
        serveHttp(youTrackServer, [&requestCounts](const QByteArray&, const QByteArray&, const QByteArray&) {
            ++requestCounts[1];
            return httpResponse("200 OK", "application/json", "{}");
        });
        serveHttp(nextcloudServer, [&requestCounts](const QByteArray&, const QByteArray&, const QByteArray&) {
            ++requestCounts[2];
            return httpResponse("200 OK", "application/json", "{}");
        });

        const QStringList providers{
            QStringLiteral("Jira"),
            QStringLiteral("YouTrack"),
            QStringLiteral("Nextcloud")
        };
        const QStringList issueKeys{
            QStringLiteral("GOFI-123"),
            QStringLiteral("YT-123"),
            QStringLiteral("NC#task-123")
        };
        const QList<quint16> ports{
            jiraServer.serverPort(),
            youTrackServer.serverPort(),
            nextcloudServer.serverPort()
        };

        RemoteWritesEnabled enableWrites;
        IssueTrackerService service;
        QStringList providersWithoutRequests;
        for (int i = 0; i < providers.size(); ++i) {
            TodoListEntry entry;
            entry.id = QStringLiteral("remote-status-%1").arg(i);
            entry.provider = providers.at(i);
            entry.serverUrl = QStringLiteral("http://127.0.0.1:%1").arg(ports.at(i));
            entry.serverUser = QStringLiteral("test-user");
            entry.apiToken = QStringLiteral("test-token");
            entry.syncStatusToRemote = true;

            service.updateIssueStatusRemote(entry, issueKeys.at(i), true, QStringLiteral("done"));
            const bool requestSent = QTest::qWaitFor(
                [&requestCounts, i]() { return requestCounts.at(i) > 0; }, 1000);
            if (!requestSent) {
                providersWithoutRequests.append(providers.at(i));
            }
        }

        QVERIFY2(providersWithoutRequests.isEmpty(),
                 qPrintable(QStringLiteral("No remote status request sent for: %1")
                                .arg(providersWithoutRequests.join(QStringLiteral(", ")))));
    }

    // KB-164: status, description and comment changes for a tracker were sent once; a failed request (or a
    // closed app) lost them, and a lost status change was even undone locally by the next sync. They now go
    // through the remote_outbox table: kept until the tracker confirms them, sent again after each successful
    // sync, protected from being overwritten while queued, claimed so a second process (GUI and TUI on one
    // database) does not send them too, and dropped after MaxOutboxAttempts.
    void testRemoteChangesAreQueuedUntilConfirmed() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("outbox.db"));
        QFile::remove(dbPath);
        DatabaseManager& db = DatabaseManager::instance();
        QVERIFY(db.initialize(dbPath));
        TodoListEntry entry;
        entry.id = QStringLiteral("ob_jira");
        entry.name = QStringLiteral("Outbox Jira");
        entry.provider = QStringLiteral("Jira");
        entry.serverUrl = QStringLiteral("https://example.invalid");
        entry.apiToken = QStringLiteral("token");
        entry.syncStatusToRemote = true;
        QVERIFY(db.saveList(entry, 0));
        QVERIFY(db.upsertRemoteIssueTask(entry.id, QStringLiteral("OB-1"), QStringLiteral("OB-1 Task"), QStringLiteral("todo"),
                                         TxtTask::NoPriority, 0, QString(), {}, nullptr, nullptr));
        const auto resetClaims = [&]() {  // the claim lasts 120 s; tests do not wait for it
            const QString conn = QStringLiteral("outbox_test_conn");
            {
                QSqlDatabase raw = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
                raw.setDatabaseName(dbPath);
                QVERIFY(raw.open());
                QSqlQuery q(raw);
                QVERIFY(q.exec(QStringLiteral("UPDATE remote_outbox SET claimed_until = 0")));
            }
            QSqlDatabase::removeDatabase(conn);
        };
        RemoteIssueItem remoteOpen;
        remoteOpen.key = QStringLiteral("OB-1");
        remoteOpen.description = QStringLiteral("OB-1 Task @To_Do");
        remoteOpen.remoteStatus = QStringLiteral("To Do");
        remoteOpen.remoteStatusCategory = QStringLiteral("new");

        QStringList sent;
        IssueTrackerService svc;
        svc.setOutboxSender([&](const TodoListEntry&, const OutboxEntry& e) { sent << e.kind + QLatin1Char(':') + e.payload; });
        svc.queueStatusChange(entry, QStringLiteral("OB-1"), true, QStringLiteral("done"));
        QCOMPARE(sent, QStringList{QStringLiteral("status:done")});
        QCOMPARE(db.outbox().loadOutbox(entry.id).size(), 1);

        // Another process sees the claimed entry and leaves it alone.
        QStringList sentByOther;
        {
            IssueTrackerService other;
            other.setOutboxSender([&](const TodoListEntry&, const OutboxEntry& e) { sentByOther << e.kind; });
            other.flushOutbox(entry);
        }
        QCOMPARE(sentByOther, QStringList{});

        // Not confirmed yet: the tracker still says "To Do", but the queued local status is kept.
        resetClaims();
        svc.processSyncedItems(entry, {remoteOpen}, QStringLiteral("Jira"), false, false, false);
        QCOMPARE(db.loadTasks(entry.id, true).size(), 1);
        QCOMPARE(sent.size(), 2);  // sent again after the successful sync

        emit svc.remoteChangeConfirmed(entry.id, QStringLiteral("OB-1"), QStringLiteral("status"));
        QVERIFY(db.outbox().loadOutbox(entry.id).isEmpty());
        svc.processSyncedItems(entry, {remoteOpen}, QStringLiteral("Jira"), false, false, false);
        QCOMPARE(db.loadTasks(entry.id, false).size(), 1);  // confirmed: the tracker's status counts again

        // Descriptions: only the latest is kept. Comments: all of them.
        svc.queueDescriptionChange(entry, QStringLiteral("OB-1"), QStringLiteral("first"));
        svc.queueDescriptionChange(entry, QStringLiteral("OB-1"), QStringLiteral("second"));
        svc.queueComment(entry, QStringLiteral("OB-1"), QStringLiteral("c1"));
        svc.queueComment(entry, QStringLiteral("OB-1"), QStringLiteral("c2"));
        QStringList queued;
        for (const OutboxEntry& e : db.outbox().loadOutbox(entry.id)) queued << e.kind + QLatin1Char(':') + e.payload;
        QCOMPARE(queued, (QStringList{QStringLiteral("description:second"), QStringLiteral("comment:c1"), QStringLiteral("comment:c2")}));

        // A restart: a new service sends what is left.
        resetClaims();
        QStringList sentAfterRestart;
        IssueTrackerService restarted;
        restarted.setOutboxSender([&](const TodoListEntry&, const OutboxEntry& e) { sentAfterRestart << e.payload; });
        restarted.flushOutbox(entry);
        QCOMPARE(sentAfterRestart, (QStringList{QStringLiteral("second"), QStringLiteral("c1"), QStringLiteral("c2")}));
        emit restarted.remoteChangeConfirmed(entry.id, QStringLiteral("OB-1"), QStringLiteral("comment"));
        QCOMPARE(db.outbox().loadOutbox(entry.id).size(), 2);  // one comment confirmed, the oldest

        // A change the tracker keeps rejecting is dropped after MaxOutboxAttempts.
        QSignalSpy failed(&restarted, &IssueTrackerService::syncFailed);
        for (int i = 0; i < IssueTrackerService::MaxOutboxAttempts + 1; ++i) {
            resetClaims();
            restarted.flushOutbox(entry);
        }
        QVERIFY(db.outbox().loadOutbox(entry.id).isEmpty());
        QCOMPARE(failed.size(), 2);
        db.close();
    }

    // KB-26 guard: 6803fd5 relaxed testJiraBearerAuthRetryWithLocalServer to
    // requestCount >= 2, so it no longer catches a Jira auth-retry loop. When both Basic
    // and Bearer are rejected, exactly one Basic and one Bearer attempt are expected,
    // followed by a single syncFailed and no further requests.
    void testJiraAuthRetryIsBoundedWhenBothSchemesFail() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        int basicCount = 0;
        int bearerCount = 0;
        int otherCount = 0;
        serveHttpFull(server, [&basicCount, &bearerCount, &otherCount](const QByteArray&, const QByteArray&, const QByteArray& head, const QByteArray&) {
            const QByteArray lower = head.toLower();
            if (lower.contains("authorization: basic")) ++basicCount;
            else if (lower.contains("authorization: bearer")) ++bearerCount;
            else ++otherCount;
            return httpResponse("401 Unauthorized", "application/json", "{}",
                                "X-Seraph-Loginreason: AUTHENTICATED_FAILED\r\n");
        });

        IssueTrackerService svc;
        TodoListEntry entry;
        entry.id = QStringLiteral("kb26_jira");
        entry.name = QStringLiteral("KB26 Jira");
        entry.provider = QStringLiteral("Jira");
        entry.serverUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
        entry.serverUser = QStringLiteral("user@example.com");
        entry.apiToken = QStringLiteral("token");

        QSignalSpy failSpy(&svc, &IssueTrackerService::syncFailed);
        svc.syncListIssues(entry);
        QTRY_VERIFY_WITH_TIMEOUT(!svc.isSyncing(), 30000);
        QTest::qWait(300);   // let any stray retry reach the server

        QCOMPARE(basicCount, 1);
        QCOMPARE(bearerCount, 1);
        QCOMPARE(otherCount, 0);
        QCOMPARE(failSpy.count(), 1);
        server.close();
    }

    // KB-37: per CLAUDE.md every code path that writes to a remote tracker must be a no-op
    // under QStandardPaths::isTestModeEnabled(). updateIssueStatusRemote has the guard, but
    // postWorklog, updateIssueDescription and postIssueComment do not, so tests (and any
    // test-mode run) send real POST/PUT requests: AppController::onTimerStopped ->
    // postWorklog, updateTaskDetails -> updateIssueDescription, addTaskComment ->
    // postIssueComment. Lists in tests point at hosts such as jira.example.com, which resolve.
    void testTrackerWritesAreNoOpsInTestMode() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        int requests = 0;
        serveHttpFull(server, [&requests](const QByteArray&, const QByteArray&, const QByteArray&, const QByteArray&) {
            ++requests;
            return httpResponse("201 Created", "application/json", "{}");
        });
        QVERIFY(QStandardPaths::isTestModeEnabled());

        TodoListEntry entry;
        entry.id = QStringLiteral("kb37_jira");
        entry.name = QStringLiteral("KB37 Jira");
        entry.provider = QStringLiteral("Jira");
        entry.serverUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
        entry.serverUser = QStringLiteral("user@example.com");
        entry.apiToken = QStringLiteral("token");
        entry.autoWorklog = true;

        IssueTrackerService svc;
        const QDateTime start = QDateTime::currentDateTimeUtc().addSecs(-1500);
        svc.postWorklog(entry, 1, 1, QStringLiteral("KB-1"), start, 1500);
        svc.updateIssueDescription(entry, QStringLiteral("KB-1"), QStringLiteral("new details"));
        svc.postIssueComment(entry, QStringLiteral("KB-1"), QStringLiteral("a comment"));
        QTest::qWait(500);

        QCOMPARE(requests, 0);
        server.close();
    }

    // KB-42: IssueTrackerService::postWorklog only handles QNetworkReply::NoError. When the
    // tracker rejects or cannot be reached (expired token -> 401, server error -> 5xx,
    // offline), nothing is reported (no syncFailed, no status message) and nothing retries
    // later: activity_log.worklog_synced stays 0 and is never read again. Tracked time is
    // silently missing from Jira/YouTrack/GitHub/GitLab.
    void testFailedWorklogIsReported() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        int requests = 0;
        serveHttpFull(server, [&requests](const QByteArray&, const QByteArray&, const QByteArray&, const QByteArray&) {
            ++requests;
            return httpResponse("500 Internal Server Error", "application/json", "{\"errorMessages\":[\"boom\"]}");
        });

        TodoListEntry entry;
        entry.id = QStringLiteral("kb42_jira");
        entry.name = QStringLiteral("KB42 Jira");
        entry.provider = QStringLiteral("Jira");
        entry.serverUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
        entry.serverUser = QStringLiteral("user@example.com");
        entry.apiToken = QStringLiteral("token");
        entry.autoWorklog = true;

        IssueTrackerService svc;
        QSignalSpy failSpy(&svc, &IssueTrackerService::syncFailed);
        // postWorklog is a no-op in test mode (KB-37); lift it only for this local request.
        RemoteWritesEnabled enableWrites;
        svc.postWorklog(entry, 1, 1, QStringLiteral("KB-1"), QDateTime::currentDateTimeUtc().addSecs(-1500), 1500);

        QTRY_VERIFY_WITH_TIMEOUT(requests >= 1, 5000);
        QTest::qWait(300);
        QCOMPARE(failSpy.count(), 1);
        server.close();
    }

    // KB-44: Jira sync retries with Bearer auth when Basic is rejected
    // (fetchJiraPage -> fetchJiraIssues(..., forceBearerAuth=true)), but postWorklog always
    // sends Basic (applyAuthHeader(req, listEntry)) and has no fallback. For Jira Server/DC
    // personal access tokens with a user/email filled in, the list syncs fine while every
    // worklog fails with 401, so tracked time never reaches Jira.
    void testJiraWorklogFallsBackToBearerAuth() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        int basic = 0;
        int bearer = 0;
        serveHttpFull(server, [&basic, &bearer](const QByteArray&, const QByteArray&, const QByteArray& head, const QByteArray&) {
            const QByteArray lower = head.toLower();
            if (lower.contains("authorization: bearer")) {
                ++bearer;
                return httpResponse("201 Created", "application/json", "{\"id\":\"1\"}");
            }
            ++basic;
            return httpResponse("401 Unauthorized", "application/json", "{}",
                                "X-Seraph-Loginreason: AUTHENTICATED_FAILED\r\n");
        });

        TodoListEntry entry;
        entry.id = QStringLiteral("kb44_jira");
        entry.name = QStringLiteral("KB44 Jira");
        entry.provider = QStringLiteral("Jira");
        entry.serverUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
        entry.serverUser = QStringLiteral("user@example.com");
        entry.apiToken = QStringLiteral("pat-token");
        entry.autoWorklog = true;

        IssueTrackerService svc;
        QSignalSpy postedSpy(&svc, &IssueTrackerService::worklogPosted);
        RemoteWritesEnabled enableWrites;
        // Keep test mode off for the whole exchange: the Bearer retry is issued from the
        // reply handler, after the first request returns. (Re-enabling test mode right after
        // the first call made the retry hit the test-mode guard; see KB-47.)
        svc.postWorklog(entry, 1, 1, QStringLiteral("KB-1"), QDateTime::currentDateTimeUtc().addSecs(-1500), 1500);
        QTRY_VERIFY_WITH_TIMEOUT(postedSpy.count() >= 1 || bearer >= 1, 5000);
        QTest::qWait(300);

        QCOMPARE(basic, 1);
        QCOMPARE(bearer, 1);
        QCOMPARE(postedSpy.count(), 1);
        server.close();
    }

    // KB-47: 82b5093 changed postWorklog's test-mode guard to
    // `if (!forceBearerAuth && QStandardPaths::isTestModeEnabled()) return;`, so any call
    // with forceBearerAuth = true (the internal Bearer retry, or a direct caller) sends a
    // real worklog in test mode again, undoing KB-37. The guard was relaxed only because
    // the KB-44 test re-enabled test mode before the retry ran; that test is now fixed to
    // keep test mode off for the whole exchange, so the guard can be unconditional again.
    void testForcedBearerWorklogIsNoOpInTestMode() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        int requests = 0;
        serveHttpFull(server, [&requests](const QByteArray&, const QByteArray&, const QByteArray&, const QByteArray&) {
            ++requests;
            return httpResponse("201 Created", "application/json", "{}");
        });
        QVERIFY(QStandardPaths::isTestModeEnabled());

        TodoListEntry entry;
        entry.id = QStringLiteral("kb47_jira");
        entry.name = QStringLiteral("KB47 Jira");
        entry.provider = QStringLiteral("Jira");
        entry.serverUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
        entry.serverUser = QStringLiteral("user@example.com");
        entry.apiToken = QStringLiteral("token");
        entry.autoWorklog = true;

        IssueTrackerService svc;
        svc.postWorklog(entry, 1, 1, QStringLiteral("KB-1"), QDateTime::currentDateTimeUtc().addSecs(-1500), 1500, true);
        QTest::qWait(400);
        QCOMPARE(requests, 0);
        server.close();
    }

    // KB-48: 82b5093 remembers Jira lists that needed Bearer auth in m_jiraBearerLists and
    // never forgets them for the life of the process. fetchJiraIssues inserts the list as
    // soon as a Bearer retry *starts* (before knowing whether Bearer works), so a single
    // rejected sync (wrong or expired token) pins the list to Bearer. On Jira Cloud, where
    // API tokens only work with Basic email:token, correcting the token in the list dialog
    // does not help: every later sync, worklog, comment and description push is sent with
    // Bearer and fails until the app is restarted.
    void testJiraBearerModeIsNotStickyAfterCredentialFix() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        // Phase 1: wrong token, everything rejected. Phase 2: "Cloud" accepts Basic only.
        auto phase = std::make_shared<int>(1);
        serveHttpFull(server, [phase](const QByteArray&, const QByteArray&, const QByteArray& head, const QByteArray&) {
            const QByteArray lower = head.toLower();
            if (*phase == 2 && lower.contains("authorization: basic")) {
                return httpResponse("200 OK", "application/json", "{\"issues\":[],\"total\":0}");
            }
            return httpResponse("401 Unauthorized", "application/json", "{}",
                                "X-Seraph-Loginreason: AUTHENTICATED_FAILED\r\n");
        });

        TodoListEntry entry;
        entry.id = QStringLiteral("kb48_jira");
        entry.name = QStringLiteral("KB48 Jira");
        entry.provider = QStringLiteral("Jira");
        entry.serverUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
        entry.serverUser = QStringLiteral("user@example.com");
        entry.apiToken = QStringLiteral("wrong-token");

        IssueTrackerService svc;
        QSignalSpy syncedSpy(&svc, &IssueTrackerService::listIssuesSynced);
        svc.syncListIssues(entry);
        QTRY_VERIFY_WITH_TIMEOUT(!svc.isSyncing(), 5000);
        QCOMPARE(syncedSpy.count(), 0);

        // User fixes the token; the server now behaves like Jira Cloud.
        *phase = 2;
        entry.apiToken = QStringLiteral("correct-token");
        svc.syncListIssues(entry);
        QTRY_VERIFY_WITH_TIMEOUT(!svc.isSyncing(), 5000);
        QCOMPARE(syncedSpy.count(), 1);
        server.close();
    }

    // KB-52: fetchRemotePriorities for Jira sends only Basic auth (applyAuthHeader(..., false))
    // and on any error silently returns the generic defaults. fetchRemoteStatuses and the sync
    // retry with Bearer on 401/403 (Jira Server/DC personal access token with the email field
    // filled in), but the priority "Fetch" button does not, so those users get the five stock
    // names instead of their instance's priorities, with no error shown.
    // 18a206d moved YouTrack to the "no server needed" group of fetchRemotePriorities, so an empty
    // Server URL no longer produced "Please enter the Server URL first." (unlike fetchRemoteStatuses
    // for YouTrack), and a provider without an IssueTrackerProvider returned without any signal, which
    // left the priority dialog waiting instead of showing the list's existing mapping.
    void testFetchRemotePrioritiesKeepsUrlCheckAndFallback() {
        IssueTrackerService svc;
        QSignalSpy loadedSpy(&svc, &IssueTrackerService::remotePrioritiesLoaded);
        QSignalSpy errorSpy(&svc, &IssueTrackerService::remotePrioritiesError);

        svc.fetchRemotePriorities(QStringLiteral("YouTrack"), QString(), QString(), QStringLiteral("token"), {});
        QCOMPARE(loadedSpy.count(), 0);
        QCOMPARE(errorSpy.count(), 1);
        QCOMPARE(errorSpy.at(0).at(0).toString(),
                 QCoreApplication::translate("gofi::IssueTrackerService", "Please enter the Server URL first."));

        errorSpy.clear();
        const QVariantMap existing{{QStringLiteral("Custom"), QStringLiteral("A")}};
        svc.fetchRemotePriorities(QStringLiteral("Custom tracker"), QStringLiteral("https://example.invalid"),
                                  QString(), QStringLiteral("token"), existing);
        QCOMPARE(errorSpy.count(), 0);
        QCOMPARE(loadedSpy.count(), 1);
        bool hasCustom = false;
        for (const QVariant& v : loadedSpy.at(0).at(0).toList()) {
            if (v.toMap().value(QStringLiteral("remoteName")).toString() == QStringLiteral("Custom")) hasCustom = true;
        }
        QVERIFY2(hasCustom, "the existing mapping must be offered for a provider without presets");
    }

    void testJiraFetchRemotePrioritiesRetriesWithBearer() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        serveHttpFull(server, [](const QByteArray&, const QByteArray&, const QByteArray& head, const QByteArray&) {
            if (head.toLower().contains("authorization: bearer")) {
                return httpResponse("200 OK", "application/json",
                                    "[{\"name\":\"KB52 Custom Blocker\"},{\"name\":\"KB52 Custom Minor\"}]");
            }
            return httpResponse("401 Unauthorized", "application/json", "{}");
        });

        IssueTrackerService svc;
        QSignalSpy loadedSpy(&svc, &IssueTrackerService::remotePrioritiesLoaded);
        svc.fetchRemotePriorities(QStringLiteral("Jira"),
                                  QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort()),
                                  QStringLiteral("user@example.com"), QStringLiteral("pat-token"), {});
        QTRY_COMPARE_WITH_TIMEOUT(loadedSpy.count(), 1, 5000);
        QStringList names;
        for (const QVariant& r : loadedSpy.at(0).at(0).toList()) {
            names << r.toMap().value(QStringLiteral("remoteName")).toString();
        }
        QVERIFY2(names.contains(QStringLiteral("KB52 Custom Blocker")), qPrintable(names.join(QStringLiteral(", "))));
        server.close();
    }

    // KB-54: since 6f0d732 fetchRemotePriorities("Jira") emits remotePrioritiesLoaded with
    // whatever parseJiraPrioritiesJson returns, even an empty list. A 200 reply that is not a
    // JSON array (SSO/proxy login page, wrong base URL serving HTML) therefore reaches
    // TxtListEditDialog::onRemotePrioritiesLoaded, which clears priorityMappingModel and shows
    // "Loaded 0 priorities."; saving the dialog then wipes the list's whole priority mapping.
    // Before the change an empty parse fell back to the defaults; the Redmine branch still
    // treats an empty list as an error. Expected: an error signal (or a non-empty list).
    void testJiraPriorityFetchNonJsonDoesNotWipeMapping() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        serveHttpFull(server, [](const QByteArray&, const QByteArray&, const QByteArray&, const QByteArray&) {
            return httpResponse("200 OK", "text/html", "<html><body>Please log in</body></html>");
        });

        IssueTrackerService svc;
        QSignalSpy loadedSpy(&svc, &IssueTrackerService::remotePrioritiesLoaded);
        QSignalSpy errorSpy(&svc, &IssueTrackerService::remotePrioritiesError);
        const QVariantMap existing{{QStringLiteral("KB54 Custom"), QStringLiteral("A")}};
        svc.fetchRemotePriorities(QStringLiteral("Jira"),
                                  QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort()),
                                  QStringLiteral("user@example.com"), QStringLiteral("token"), existing);
        QTRY_VERIFY_WITH_TIMEOUT(loadedSpy.count() + errorSpy.count() > 0, 5000);
        const bool emptyLoad = loadedSpy.count() > 0 && loadedSpy.at(0).at(0).toList().isEmpty();
        QVERIFY(!emptyLoad);
        server.close();
    }

    // KB-89: the YouTrack branch of updateIssueStatusRemote added in d40b2bc builds the command
    // from the list's status mapping. For a reopen it takes the *first* key (QVariantMap order,
    // i.e. alphabetical) whose mapped value is not "done" - which may be a state mapped to
    // "canceled" or "paused", so reopening a task can cancel the issue in YouTrack. It also
    // writes "State <name>" without braces, but YouTrack commands need `State {In Progress}`
    // for values containing spaces, so such commands fail.
    void testYouTrackReopenUsesTodoStateAndBracesMultiWordNames() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        QStringList queries;
        serveHttpFull(server, [&queries](const QByteArray&, const QByteArray&, const QByteArray&, const QByteArray& body) {
            queries << QJsonDocument::fromJson(body).object().value(QStringLiteral("query")).toString();
            return httpResponse("200 OK", "application/json", "{}");
        });
        TodoListEntry entry;
        entry.id = QStringLiteral("kb89_yt");
        entry.provider = QStringLiteral("YouTrack");
        entry.serverUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
        entry.apiToken = QStringLiteral("perm:token");
        entry.syncStatusToRemote = true;
        entry.statusMapping = QVariantMap{
            {QStringLiteral("Canceled"), QStringLiteral("canceled")},
            {QStringLiteral("In Review"), QStringLiteral("done")},
            {QStringLiteral("Open"), QStringLiteral("todo")}
        };

        IssueTrackerService svc;
        RemoteWritesEnabled enableWrites;
        svc.updateIssueStatusRemote(entry, QStringLiteral("KB-89"), false, QStringLiteral("todo"));
        svc.updateIssueStatusRemote(entry, QStringLiteral("KB-89"), true, QStringLiteral("done"));
        QTRY_VERIFY_WITH_TIMEOUT(queries.size() >= 2, 5000);

        QVERIFY2(queries.contains(QStringLiteral("State Open")) || queries.contains(QStringLiteral("State {Open}")), qPrintable(queries.join(QStringLiteral(" | "))));
        QVERIFY2(queries.contains(QStringLiteral("State {In Review}")), qPrintable(queries.join(QStringLiteral(" | "))));
        server.close();
    }

    // KB-86 (Jira reopen): the first transition into a "new" *or* "indeterminate" category was
    // used, so reopening an issue could move it to "In Progress" instead of "To Do".
    void testJiraReopenPrefersToDoTransition() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        QByteArray postBody;
        serveHttpFull(server, [&postBody](const QByteArray& method, const QByteArray&, const QByteArray&, const QByteArray& body) {
            if (method == "POST") {
                postBody = body;
                return httpResponse("204 No Content", "application/json", "");
            }
            return httpResponse("200 OK", "application/json",
                "{\"transitions\":["
                "{\"id\":\"11\",\"name\":\"Start\",\"to\":{\"name\":\"In Progress\",\"statusCategory\":{\"key\":\"indeterminate\"}}},"
                "{\"id\":\"21\",\"name\":\"Back\",\"to\":{\"name\":\"To Do\",\"statusCategory\":{\"key\":\"new\"}}}]}");
        });
        RemoteWritesEnabled enabled;
        IssueTrackerService svc;
        svc.updateIssueStatusRemote(makeStatusPushEntry(QStringLiteral("Jira"), server), QStringLiteral("GOFI-1"), false, QStringLiteral("todo"));
        QTRY_VERIFY_WITH_TIMEOUT(!postBody.isEmpty(), 5000);
        const QString id = QJsonDocument::fromJson(postBody).object().value(QStringLiteral("transition")).toObject()
                               .value(QStringLiteral("id")).toString();
        QCOMPARE(id, QStringLiteral("21"));
        server.close();
    }

    // KB-86 (Jira auth): status push had no Bearer fallback, so Server/DC users with a PAT and an
    // e-mail set got 401 until a sync had stored Bearer mode.
    void testJiraStatusPushFallsBackToBearerAuth() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        QByteArray postBody;
        bool postWasBearer = false;
        serveHttpFull(server, [&](const QByteArray& method, const QByteArray&, const QByteArray& head, const QByteArray& body) {
            const QByteArray lower = head.toLower();
            if (lower.contains("authorization: basic")) {
                return httpResponse("401 Unauthorized", "application/json", "{}",
                                    "X-Seraph-Loginreason: AUTHENTICATED_FAILED\r\n");
            }
            if (method == "POST") {
                postBody = body;
                postWasBearer = lower.contains("authorization: bearer");
                return httpResponse("204 No Content", "application/json", "");
            }
            return httpResponse("200 OK", "application/json",
                "{\"transitions\":[{\"id\":\"31\",\"name\":\"Done\",\"to\":{\"name\":\"Done\",\"statusCategory\":{\"key\":\"done\"}}}]}");
        });
        RemoteWritesEnabled enabled;
        IssueTrackerService svc;
        svc.updateIssueStatusRemote(makeStatusPushEntry(QStringLiteral("Jira"), server), QStringLiteral("GOFI-2"), true, QStringLiteral("done"));
        QTRY_VERIFY_WITH_TIMEOUT(!postBody.isEmpty(), 5000);
        QVERIFY(postWasBearer);
        server.close();
    }

    // KB-86 (Jira silent miss): a missing matching transition left no trace for the user.
    void testJiraStatusPushReportsMissingTransition() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        int posts = 0;
        serveHttpFull(server, [&posts](const QByteArray& method, const QByteArray&, const QByteArray&, const QByteArray&) {
            if (method == "POST") {
                ++posts;
                return httpResponse("204 No Content", "application/json", "");
            }
            return httpResponse("200 OK", "application/json",
                "{\"transitions\":[{\"id\":\"31\",\"name\":\"Done\",\"to\":{\"name\":\"Done\",\"statusCategory\":{\"key\":\"done\"}}}]}");
        });
        RemoteWritesEnabled enabled;
        IssueTrackerService svc;
        QSignalSpy failSpy(&svc, &IssueTrackerService::syncFailed);
        svc.updateIssueStatusRemote(makeStatusPushEntry(QStringLiteral("Jira"), server), QStringLiteral("GOFI-3"), false, QStringLiteral("todo"));
        QTRY_COMPARE_WITH_TIMEOUT(failSpy.count(), 1, 5000);
        QCOMPARE(posts, 0);
        server.close();
    }

    // KB-86 (Nextcloud): completing only set STATUS:COMPLETED; other CalDAV clients also read
    // COMPLETED and PERCENT-COMPLETE, and reopening left both in place.
    void testNextcloudStatusPushKeepsCompletionPropertiesConsistent() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        QByteArray stored =
            "BEGIN:VCALENDAR\r\nVERSION:2.0\r\nBEGIN:VTODO\r\nUID:uid1\r\nSUMMARY:Task\r\n"
            "STATUS:NEEDS-ACTION\r\nEND:VTODO\r\nEND:VCALENDAR\r\n";
        int puts = 0;
        serveHttpFull(server, [&](const QByteArray& method, const QByteArray&, const QByteArray&, const QByteArray& body) {
            if (method == "PUT") {
                stored = body;
                ++puts;
                return httpResponse("204 No Content", "text/calendar", "");
            }
            return httpResponse("200 OK", "text/calendar", stored);
        });
        RemoteWritesEnabled enabled;
        IssueTrackerService svc;
        TodoListEntry entry = makeStatusPushEntry(QStringLiteral("Nextcloud"), server);
        entry.serverUrl += QStringLiteral("/cal/");

        svc.updateIssueStatusRemote(entry, QStringLiteral("NC#uid1"), true, QStringLiteral("done"));
        QTRY_COMPARE_WITH_TIMEOUT(puts, 1, 5000);
        const QString completed = QString::fromUtf8(stored);
        QVERIFY2(completed.contains(QStringLiteral("STATUS:COMPLETED")), qPrintable(completed));
        QVERIFY2(completed.contains(QStringLiteral("PERCENT-COMPLETE:100")), qPrintable(completed));
        QVERIFY2(QRegularExpression(QStringLiteral("\\r\\nCOMPLETED:\\d{8}T\\d{6}Z")).match(completed).hasMatch(), qPrintable(completed));
        QVERIFY2(!completed.contains(QStringLiteral("STATUS:NEEDS-ACTION")), qPrintable(completed));
        QVERIFY2(completed.contains(QStringLiteral("SUMMARY:Task")), qPrintable(completed));

        svc.updateIssueStatusRemote(entry, QStringLiteral("NC#uid1"), false, QStringLiteral("todo"));
        QTRY_COMPARE_WITH_TIMEOUT(puts, 2, 5000);
        const QString reopened = QString::fromUtf8(stored);
        QVERIFY2(reopened.contains(QStringLiteral("STATUS:NEEDS-ACTION")), qPrintable(reopened));
        QVERIFY2(!QRegularExpression(QStringLiteral("(^|\\n)(COMPLETED|PERCENT-COMPLETE)[:;]")).match(reopened).hasMatch(), qPrintable(reopened));
        QVERIFY2(reopened.contains(QStringLiteral("SUMMARY:Task")), qPrintable(reopened));
        server.close();
    }

    // Changes between open statuses are sent where the tracker can express them exactly: Jira by a transition
    // of that name (never a category fallback), YouTrack and Redmine through a status mapped to it, Nextcloud
    // for in_progress (IN-PROCESS). GitHub, GitLab and Todoist only know open and closed.
    void testOpenStatusChangesAreSentWhereTheTrackerCanExpressThem() {
        TodoListEntry jira; jira.provider = QStringLiteral("Jira");
        TodoListEntry github; github.provider = QStringLiteral("GitHub");
        TodoListEntry nextcloud; nextcloud.provider = QStringLiteral("Nextcloud");
        TodoListEntry youtrack; youtrack.provider = QStringLiteral("YouTrack");
        youtrack.statusMapping = QVariantMap{{QStringLiteral("Waiting for reply"), QStringLiteral("waiting")}};
        TodoListEntry redmine; redmine.provider = QStringLiteral("Redmine");
        redmine.statusMapping = QVariantMap{{QStringLiteral("Feedback"), QStringLiteral("waiting")}, {QStringLiteral("_id_Feedback"), 4},
                                            {QStringLiteral("On hold"), QStringLiteral("blocked")}};
        QVERIFY(IssueTrackerService::canSendStatus(jira, QStringLiteral("blocked")));
        QVERIFY(!IssueTrackerService::canSendStatus(github, QStringLiteral("waiting")));
        QVERIFY(!IssueTrackerService::canSendStatus(github, QStringLiteral("in_progress")));
        QVERIFY(IssueTrackerService::canSendStatus(nextcloud, QStringLiteral("in_progress")));
        QVERIFY(!IssueTrackerService::canSendStatus(nextcloud, QStringLiteral("waiting")));
        QVERIFY(IssueTrackerService::canSendStatus(youtrack, QStringLiteral("waiting")));
        QVERIFY(!IssueTrackerService::canSendStatus(youtrack, QStringLiteral("blocked")));
        QVERIFY(IssueTrackerService::canSendStatus(redmine, QStringLiteral("waiting")));
        QVERIFY(!IssueTrackerService::canSendStatus(redmine, QStringLiteral("blocked")));  // no learned id

        const QJsonArray transitions = QJsonDocument::fromJson(R"([
            {"id": "11", "to": {"name": "In Progress", "statusCategory": {"key": "indeterminate"}}},
            {"id": "41", "to": {"name": "To Do", "statusCategory": {"key": "new"}}},
            {"id": "71", "to": {"name": "Postponed", "statusCategory": {"key": "new"}}}
        ])").array();
        QCOMPARE(IssueTrackerService::pickJiraTransition(transitions, false, QStringLiteral("waiting")), QString());  // not "11"
        QCOMPARE(IssueTrackerService::pickJiraTransition(transitions, false, QStringLiteral("blocked")), QString());
        QCOMPARE(IssueTrackerService::pickJiraTransition(transitions, false, QStringLiteral("paused")), QStringLiteral("71"));
        QCOMPARE(IssueTrackerService::pickJiraTransition(transitions, false, QStringLiteral("in_progress")), QStringLiteral("11"));

        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) QSKIP("Cannot bind to loopback port in restricted sandbox");
        QStringList requests;
        serveHttpFull(server, [&](const QByteArray& method, const QByteArray& target, const QByteArray&, const QByteArray& body) {
            requests << QString::fromUtf8(method + ' ' + target + ' ' + body);
            if (method == "GET" && target.endsWith("/transitions")) {
                return httpResponse("200 OK", "application/json", R"({"transitions":[{"id":"11","to":{"name":"In Progress","statusCategory":{"key":"indeterminate"}}}]})");
            }
            if (method == "GET") {
                return httpResponse("200 OK", "text/calendar",
                                    "BEGIN:VCALENDAR\r\nBEGIN:VTODO\r\nUID:uid1\r\nSUMMARY:T\r\nSTATUS:NEEDS-ACTION\r\nEND:VTODO\r\nEND:VCALENDAR\r\n");
            }
            return httpResponse("200 OK", "application/json", "{}");
        });
        RemoteWritesEnabled enabled;
        IssueTrackerService svc;
        QSignalSpy failSpy(&svc, &IssueTrackerService::syncFailed);
        const auto sentFor = [&](TodoListEntry e, const QString& key, const QString& status) {
            const QString url = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
            e.id = QStringLiteral("open_status_") + e.provider;
            e.serverUrl = e.provider == QLatin1String("Nextcloud") ? url + QStringLiteral("/cal/") : url;
            e.apiToken = QStringLiteral("token");
            e.syncStatusToRemote = true;
            requests.clear();
            svc.updateIssueStatusRemote(e, key, false, status);
            if (!QTest::qWaitFor([&] { return !requests.isEmpty() && requests.last().startsWith(QStringLiteral("P")); }, 5000)) return QString();
            return requests.isEmpty() ? QString() : requests.last();
        };
        QVERIFY2(sentFor(youtrack, QStringLiteral("YT-1"), QStringLiteral("waiting")).contains(QStringLiteral("State {Waiting for reply}")), qPrintable(requests.join('\n')));
        QVERIFY2(sentFor(redmine, QStringLiteral("RM#p#9"), QStringLiteral("waiting")).contains(QStringLiteral("\"status_id\":4")), qPrintable(requests.join('\n')));
        QVERIFY2(sentFor(nextcloud, QStringLiteral("NC#uid1"), QStringLiteral("in_progress")).contains(QStringLiteral("STATUS:IN-PROCESS")), qPrintable(requests.join('\n')));

        // Jira without a "waiting" transition: nothing is posted and no error is reported.
        TodoListEntry j = jira;
        j.id = QStringLiteral("open_status_jira");
        j.serverUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
        j.apiToken = QStringLiteral("token");
        j.syncStatusToRemote = true;
        requests.clear();
        svc.updateIssueStatusRemote(j, QStringLiteral("J-1"), false, QStringLiteral("waiting"));
        QTRY_COMPARE_WITH_TIMEOUT(svc.lastStatusMessage(),
            QCoreApplication::translate("gofi::IssueTrackerService", "Jira offers no transition for %1 to this status; the status is kept locally.").arg(QStringLiteral("J-1")), 5000);
        QCOMPARE(requests.size(), 1);  // the GET of the transitions only
        QCOMPARE(failSpy.count(), 0);
        server.close();
    }

    void testNextcloudStatusPushEmitsSyncFailedOnErrorAndInvalidVTodo() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        bool return500 = true;
        serveHttpFull(server, [&](const QByteArray&, const QByteArray&, const QByteArray&, const QByteArray&) {
            if (return500) {
                return httpResponse("500 Internal Server Error", "text/plain", "Server failure");
            }
            return httpResponse("200 OK", "text/calendar", "BEGIN:VCALENDAR\r\nVERSION:2.0\r\nEND:VCALENDAR\r\n");
        });
        RemoteWritesEnabled enabled;
        IssueTrackerService svc;
        QSignalSpy failSpy(&svc, &IssueTrackerService::syncFailed);
        TodoListEntry entry = makeStatusPushEntry(QStringLiteral("Nextcloud"), server);
        entry.serverUrl += QStringLiteral("/cal/");

        // 1. GET returns 500 error: syncFailed must be emitted
        svc.updateIssueStatusRemote(entry, QStringLiteral("NC#uid1"), true, QStringLiteral("done"));
        QTRY_COMPARE_WITH_TIMEOUT(failSpy.count(), 1, 5000);

        // 2. GET returns 200 OK but without VTODO: syncFailed must be emitted
        return500 = false;
        svc.updateIssueStatusRemote(entry, QStringLiteral("NC#uid1"), true, QStringLiteral("done"));
        QTRY_COMPARE_WITH_TIMEOUT(failSpy.count(), 2, 5000);

        server.close();
    }
};

QTEST_MAIN(TestTrackerWrites)
#include "tst_tracker_writes.moc"
