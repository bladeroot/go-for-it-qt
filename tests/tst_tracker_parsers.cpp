// Tracker response parsers, mappings, URLs and request building.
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

class TestTrackerParsers : public QObject {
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

    void testIssueTrackerProvidersPolymorphicInterface() {
        IssueTrackerService svc;
        const QStringList expectedProviders = {
            QStringLiteral("Jira"),
            QStringLiteral("GitHub"),
            QStringLiteral("GitLab"),
            QStringLiteral("Redmine"),
            QStringLiteral("YouTrack"),
            QStringLiteral("Todoist"),
            QStringLiteral("Nextcloud")
        };

        for (const QString& name : expectedProviders) {
            IssueTrackerProvider* provider = svc.providerFor(name);
            QVERIFY2(provider != nullptr, qPrintable(QStringLiteral("Missing provider: ") + name));
            QCOMPARE(provider->name(), name);
            const QVariantList priorities = provider->defaultPriorities({});
            QVERIFY2(!priorities.isEmpty(), qPrintable(QStringLiteral("Empty default priorities for: ") + name));
        }

        QVERIFY(svc.providerFor(QStringLiteral("UnknownProvider")) == nullptr);
        QVERIFY(svc.providerFor(QString()) == nullptr);
    }

    void testJiraAndYouTrackIntegration() {
        const QByteArray jiraSample = R"({
            "issues": [
                {
                    "key": "PROJ-101",
                    "fields": {
                        "summary": "Implement SQLite storage",
                        "description": "Detailed task specification for SQLite.",
                        "comment": {
                            "comments": [
                                {
                                    "author": { "displayName": "Alice" },
                                    "created": "2026-11-05T14:20:00.000+0000",
                                    "body": "Looks good to me!"
                                }
                            ]
                        },
                        "project": { "key": "PROJ" },
                        "status": { "name": "In Progress" },
                        "priority": { "name": "High" },
                        "timetracking": { "originalEstimateSeconds": 1800 }
                    }
                }
            ]
        })";
        const QVector<RemoteIssueItem> jiraItems = IssueTrackerService::parseJiraIssuesJson(jiraSample);
        QCOMPARE(jiraItems.size(), 1);
        QCOMPARE(jiraItems[0].key, QStringLiteral("PROJ-101"));
        QCOMPARE(jiraItems[0].priority, static_cast<quint8>(1)); // High -> (B)
        QCOMPARE(jiraItems[0].durationSeconds, 1800U);
        QCOMPARE(jiraItems[0].description, QStringLiteral("PROJ-101 Implement SQLite storage +PROJ @In_Progress"));
        QCOMPARE(jiraItems[0].details, QStringLiteral("Detailed task specification for SQLite."));
        QCOMPARE(jiraItems[0].comments.size(), 1);

        const QByteArray ytSample = R"([
            {
                "idReadable": "YT-55",
                "summary": "Add YouTrack workItems sync",
                "project": { "shortName": "YT" },
                "customFields": [
                    { "name": "Priority", "value": { "name": "Critical" } },
                    { "name": "State", "value": { "name": "Open" } },
                    { "name": "Estimation", "value": { "minutes": 45 } }
                ]
            }
        ])";
        const QVector<RemoteIssueItem> ytItems = IssueTrackerService::parseYouTrackIssuesJson(ytSample);
        QCOMPARE(ytItems.size(), 1);
        QCOMPARE(ytItems[0].key, QStringLiteral("YT-55"));
        QCOMPARE(ytItems[0].priority, static_cast<quint8>(1)); // Critical -> (B)
        QCOMPARE(ytItems[0].durationSeconds, 2700U);
        QCOMPARE(ytItems[0].description, QStringLiteral("YT-55 Add YouTrack workItems sync +YT @Open"));
        QCOMPARE(IssueTrackerService::mapRemoteStatusToLocal(QStringLiteral("In Progress")), QStringLiteral("in_progress"));
        QCOMPARE(IssueTrackerService::mapRemoteStatusToLocal(QStringLiteral("On Hold")), QStringLiteral("blocked"));
        QCOMPARE(IssueTrackerService::mapRemoteStatusToLocal(QStringLiteral("Resolved")), QStringLiteral("done"));
        QCOMPARE(IssueTrackerService::mapRemoteStatusToLocal(QStringLiteral("Won't Fix")), QStringLiteral("canceled"));
        QCOMPARE(IssueTrackerService::mapRemoteStatusToLocal(QStringLiteral("merged")), QStringLiteral("done"));
        QCOMPARE(IssueTrackerService::mapRemoteStatusToLocal(QStringLiteral("draft")), QStringLiteral("paused"));

        QVariantMap customMap{{QStringLiteral("Custom Review"), QStringLiteral("paused")}};
        QCOMPARE(IssueTrackerService::mapRemoteStatusToLocal(QStringLiteral("Custom Review"), {}, customMap), QStringLiteral("paused"));
    }

    void testGitHubIssuesAndPullRequestsParser() {
        const QByteArray ghJson = QByteArray(
            "{"
            "  \"total_count\": 2,"
            "  \"items\": ["
            "    {"
            "      \"number\": 42,"
            "      \"title\": \"Fix timer crash on startup\","
            "      \"body\": \"Detailed markdown issue body\","
            "      \"state\": \"open\","
            "      \"draft\": false,"
            "      \"labels\": [{\"name\": \"bug\"}, {\"name\": \"urgent\"}],"
            "      \"repository_url\": \"https://api.github.com/repos/bladeroot/go-for-it-qt\""
            "    },"
            "    {"
            "      \"number\": 99,"
            "      \"title\": \"Add GitHub and GitLab integrations\","
            "      \"body\": \"PR description with markdown\","
            "      \"state\": \"open\","
            "      \"draft\": true,"
            "      \"pull_request\": {\"url\": \"https://api.github.com/repos/bladeroot/go-for-it-qt/pulls/99\"},"
            "      \"labels\": [{\"name\": \"feature\"}],"
            "      \"repository_url\": \"https://api.github.com/repos/bladeroot/go-for-it-qt\""
            "    }"
            "  ]"
            "}"
        );

        const QVector<RemoteIssueItem> items = IssueTrackerService::parseGitHubIssuesJson(ghJson);
        QCOMPARE(items.size(), 2);

        // Item 1: Issue
        QCOMPARE(items[0].key, QStringLiteral("GH#bladeroot/go-for-it-qt#42"));
        QVERIFY(items[0].description.contains(QStringLiteral("GH#42 Fix timer crash on startup")));
        QVERIFY(items[0].description.contains(QStringLiteral("+go-for-it-qt")));
        QVERIFY(items[0].description.contains(QStringLiteral("+bug")));
        QVERIFY(items[0].description.contains(QStringLiteral("@open")));
        QCOMPARE(items[0].details, QStringLiteral("Detailed markdown issue body"));
        QCOMPARE(items[0].remoteStatus, QStringLiteral("open"));

        // Item 2: Draft Pull Request
        QCOMPARE(items[1].key, QStringLiteral("PR#bladeroot/go-for-it-qt#99"));
        QVERIFY(items[1].description.startsWith(QStringLiteral("[DRAFT PR] PR#99 Add GitHub and GitLab integrations")));
        QCOMPARE(items[1].remoteStatus, QStringLiteral("draft"));
    }

    void testGitLabIssuesAndMergeRequestsParser() {
        const QByteArray glIssuesJson = QByteArray(
            "["
            "  {"
            "    \"id\": 101,"
            "    \"iid\": 15,"
            "    \"title\": \"Implement dark mode toggle\","
            "    \"description\": \"GitLab issue details\","
            "    \"state\": \"opened\","
            "    \"labels\": [\"enhancement\"],"
            "    \"web_url\": \"https://gitlab.com/group/myproject/-/issues/15\","
            "    \"time_stats\": {"
            "      \"time_estimate\": 3600"
            "    }"
            "  }"
            "]"
        );

        const QVector<RemoteIssueItem> issues = IssueTrackerService::parseGitLabIssuesJson(glIssuesJson);
        QCOMPARE(issues.size(), 1);
        QCOMPARE(issues[0].key, QStringLiteral("GL#group/myproject#15"));
        QVERIFY(issues[0].description.contains(QStringLiteral("GL#15 Implement dark mode toggle")));
        QVERIFY(issues[0].description.contains(QStringLiteral("+myproject")));
        QCOMPARE(issues[0].remoteStatus, QStringLiteral("opened"));
        QCOMPARE(issues[0].durationSeconds, 3600U);

        const QByteArray glMrsJson = QByteArray(
            "["
            "  {"
            "    \"id\": 202,"
            "    \"iid\": 7,"
            "    \"title\": \"Draft: Refactor network layer\","
            "    \"description\": \"MR details\","
            "    \"state\": \"opened\","
            "    \"draft\": true,"
            "    \"labels\": [\"refactoring\"],"
            "    \"web_url\": \"https://gitlab.com/group/myproject/-/merge_requests/7\","
            "    \"time_stats\": {"
            "      \"time_estimate\": 1800"
            "    }"
            "  }"
            "]"
        );

        const QVector<RemoteIssueItem> mrs = IssueTrackerService::parseGitLabMergeRequestsJson(glMrsJson);
        QCOMPARE(mrs.size(), 1);
        QCOMPARE(mrs[0].key, QStringLiteral("MR!group/myproject!7"));
        QVERIFY(mrs[0].description.startsWith(QStringLiteral("[DRAFT MR] MR!7 Draft: Refactor network layer")));
        QCOMPARE(mrs[0].remoteStatus, QStringLiteral("draft"));
        QCOMPARE(mrs[0].durationSeconds, 1800U);
    }

    void testRedmineIssuesParser() {
        const QByteArray rmJson = QByteArray(
            "{"
            "  \"issues\": ["
            "    {"
            "      \"id\": 1024,"
            "      \"project\": {\"id\": 3, \"name\": \"Mobile Client\", \"identifier\": \"mobile-client\"},"
            "      \"tracker\": {\"id\": 1, \"name\": \"Defect\"},"
            "      \"status\": {\"id\": 2, \"name\": \"In Progress\", \"is_closed\": false},"
            "      \"priority\": {\"id\": 4, \"name\": \"High\"},"
            "      \"subject\": \"Crash on push notification\","
            "      \"description\": \"Stacktrace details\","
            "      \"estimated_hours\": 2.5"
            "    }"
            "  ],"
            "  \"total_count\": 1"
            "}"
        );

        const QVector<RemoteIssueItem> items = IssueTrackerService::parseRedmineIssuesJson(rmJson);
        QCOMPARE(items.size(), 1);
        QCOMPARE(items[0].key, QStringLiteral("RM#mobile-client#1024"));
        QVERIFY(items[0].description.contains(QStringLiteral("RM#1024 Crash on push notification")));
        QVERIFY(items[0].description.contains(QStringLiteral("+mobile-client")));
        QVERIFY(items[0].description.contains(QStringLiteral("+Defect")));
        QVERIFY(items[0].description.contains(QStringLiteral("@In_Progress")));
        QCOMPARE(items[0].details, QStringLiteral("Stacktrace details"));
        QCOMPARE(items[0].remoteStatus, QStringLiteral("In Progress"));
        QCOMPARE(items[0].durationSeconds, 9000U);
    }

    void testNextcloudCalDavTasksParser() {
        const QByteArray icsData = QByteArray(
            "BEGIN:VCALENDAR\r\n"
            "VERSION:2.0\r\n"
            "PRODID:-//Nextcloud Tasks v0.15.0//EN\r\n"
            "BEGIN:VTODO\r\n"
            "UID:9c3f2b1a-8e4d-4c7a-b912-3f8d1e2a3b4c\r\n"
            "CREATED:20261101T100000Z\r\n"
            "SUMMARY:Review Nextcloud server backup logs\r\n"
            "DESCRIPTION:Check restic snapshots on backup NAS\r\n"
            "PRIORITY:1\r\n"
            "STATUS:NEEDS-ACTION\r\n"
            "CATEGORIES:sysadmin,backups\r\n"
            "DURATION:PT1H30M\r\n"
            "COMMENT:Verified disk space is at 45%\r\n"
            "END:VTODO\r\n"
            "END:VCALENDAR\r\n"
        );

        const QVector<RemoteIssueItem> items = IssueTrackerService::parseNextcloudTasksIcs(icsData);
        QCOMPARE(items.size(), 1);
        QCOMPARE(items[0].key, QStringLiteral("NC#9c3f2b1a-8e4d-4c7a-b912-3f8d1e2a3b4c"));
        QVERIFY(items[0].description.contains(QStringLiteral("NC#9c3f2b1a Review Nextcloud server backup logs")));
        QVERIFY(items[0].description.contains(QStringLiteral("+sysadmin")));
        QVERIFY(items[0].description.contains(QStringLiteral("+backups")));
        QVERIFY(items[0].description.contains(QStringLiteral("@needs-action")));
        QCOMPARE(items[0].priority, 0);
        QCOMPARE(items[0].details, QStringLiteral("Check restic snapshots on backup NAS"));
        QCOMPARE(items[0].remoteStatus, QStringLiteral("needs-action"));
        QCOMPARE(items[0].durationSeconds, 5400U);
        QCOMPARE(items[0].comments.size(), 1);
    }

    void testBuildIssueBrowserUrl() {
        TodoListEntry ghEntry;
        ghEntry.provider = QStringLiteral("GitHub");
        ghEntry.serverUrl = QStringLiteral("https://github.com");

        // GitHub PR with owner/repo in key
        const QUrl ghPrUrl = IssueTrackerService::buildIssueBrowserUrl(ghEntry, QStringLiteral("PR#myorg/myrepo#42"));
        QCOMPARE(ghPrUrl.toString(), QStringLiteral("https://github.com/myorg/myrepo/pull/42"));

        // GitHub Issue with owner/repo in key
        const QUrl ghIssueUrl = IssueTrackerService::buildIssueBrowserUrl(ghEntry, QStringLiteral("GH#myorg/myrepo#108"));
        QCOMPARE(ghIssueUrl.toString(), QStringLiteral("https://github.com/myorg/myrepo/issues/108"));

        // GitHub with repo in remoteQuery
        ghEntry.remoteQuery = QStringLiteral("repo:myorg/customrepo");
        const QUrl ghJqlPrUrl = IssueTrackerService::buildIssueBrowserUrl(ghEntry, QStringLiteral("PR#77"));
        QCOMPARE(ghJqlPrUrl.toString(), QStringLiteral("https://github.com/myorg/customrepo/pull/77"));

        // GitHub Enterprise self-hosted
        ghEntry.serverUrl = QStringLiteral("https://ghe.mycorp.internal/api/v3");
        ghEntry.remoteQuery = QStringLiteral("");
        const QUrl gheUrl = IssueTrackerService::buildIssueBrowserUrl(ghEntry, QStringLiteral("GH#corp/secret#999"));
        QCOMPARE(gheUrl.toString(), QStringLiteral("https://ghe.mycorp.internal/corp/secret/issues/999"));

        // GitLab MR
        TodoListEntry glEntry;
        glEntry.provider = QStringLiteral("GitLab");
        glEntry.serverUrl = QStringLiteral("https://gitlab.com");
        const QUrl glMrUrl = IssueTrackerService::buildIssueBrowserUrl(glEntry, QStringLiteral("MR!mygroup/subproj!15"));
        QCOMPARE(glMrUrl.toString(), QStringLiteral("https://gitlab.com/mygroup/subproj/-/merge_requests/15"));

        // GitLab Issue
        const QUrl glIssueUrl = IssueTrackerService::buildIssueBrowserUrl(glEntry, QStringLiteral("GL#mygroup/subproj#25"));
        QCOMPARE(glIssueUrl.toString(), QStringLiteral("https://gitlab.com/mygroup/subproj/-/issues/25"));

        // Jira
        TodoListEntry jiraEntry;
        jiraEntry.provider = QStringLiteral("Jira");
        jiraEntry.serverUrl = QStringLiteral("https://mycompany.atlassian.net/");
        const QUrl serverUrl = IssueTrackerService::buildIssueBrowserUrl(jiraEntry, QStringLiteral("PROJ-456"));
        QCOMPARE(serverUrl.toString(), QStringLiteral("https://mycompany.atlassian.net/browse/PROJ-456"));

        // YouTrack
        TodoListEntry ytEntry;
        ytEntry.provider = QStringLiteral("YouTrack");
        ytEntry.serverUrl = QStringLiteral("https://company.youtrack.cloud");
        const QUrl ytUrl = IssueTrackerService::buildIssueBrowserUrl(ytEntry, QStringLiteral("DEV-789"));
        QCOMPARE(ytUrl.toString(), QStringLiteral("https://company.youtrack.cloud/issue/DEV-789"));

        // Redmine
        TodoListEntry rmEntry;
        rmEntry.provider = QStringLiteral("Redmine");
        rmEntry.serverUrl = QStringLiteral("https://redmine.org");
        const QUrl rmUrl = IssueTrackerService::buildIssueBrowserUrl(rmEntry, QStringLiteral("RM#1234"));
        QCOMPARE(rmUrl.toString(), QStringLiteral("https://redmine.org/issues/1234"));

        // Todoist
        TodoListEntry tdEntry;
        tdEntry.provider = QStringLiteral("Todoist");
        const QUrl tdUrl = IssueTrackerService::buildIssueBrowserUrl(tdEntry, QStringLiteral("TD#99887766"));
        QCOMPARE(tdUrl.toString(), QStringLiteral("https://app.todoist.com/app/task/99887766"));
        // KB-151: API v1 ids are opaque strings; the old builder kept only the digits.
        const QUrl tdV1Url = IssueTrackerService::buildIssueBrowserUrl(tdEntry, QStringLiteral("TD#6XGgmFVcrG5RRjVr"));
        QCOMPARE(tdV1Url.toString(), QStringLiteral("https://app.todoist.com/app/task/6XGgmFVcrG5RRjVr"));

        // Nextcloud
        TodoListEntry ncEntry;
        ncEntry.provider = QStringLiteral("Nextcloud");
        ncEntry.serverUrl = QStringLiteral("https://cloud.example.org");
        const QUrl ncUrl = IssueTrackerService::buildIssueBrowserUrl(ncEntry, QStringLiteral("uid-abc"));
        QCOMPARE(ncUrl.toString(), QStringLiteral("https://cloud.example.org/apps/tasks/"));

        // Fallback: direct URL in task description
        TodoListEntry localEntry;
        localEntry.provider = QStringLiteral("SQLite");
        const QUrl localUrl = IssueTrackerService::buildIssueBrowserUrl(localEntry, QString(), QStringLiteral("Fix bug https://docs.qt.io/qt-6/qurl.html +research"));
        QCOMPARE(localUrl.toString(), QStringLiteral("https://docs.qt.io/qt-6/qurl.html"));
    }

    void testIntegrationPriorityMapping() {
        IssueTrackerService service;

        // 1. Default presets for different providers
        const QVariantList jiraDefaults = service.defaultPrioritiesForProvider(QStringLiteral("Jira"));
        QVERIFY(!jiraDefaults.isEmpty());
        bool foundHighest = false;
        for (const QVariant& item : jiraDefaults) {
            const QVariantMap m = item.toMap();
            if (m.value(QStringLiteral("remoteName")).toString() == QStringLiteral("Highest")) {
                QCOMPARE(m.value(QStringLiteral("localPriority")).toString(), QStringLiteral("A"));
                foundHighest = true;
            }
        }
        QVERIFY(foundHighest);

        const QVariantList ytDefaults = service.defaultPrioritiesForProvider(QStringLiteral("YouTrack"));
        QVERIFY(!ytDefaults.isEmpty());
        bool foundShowStopper = false;
        for (const QVariant& item : ytDefaults) {
            const QVariantMap m = item.toMap();
            if (m.value(QStringLiteral("remoteName")).toString() == QStringLiteral("Show-stopper")) {
                QCOMPARE(m.value(QStringLiteral("localPriority")).toString(), QStringLiteral("A"));
                foundShowStopper = true;
            }
        }
        QVERIFY(foundShowStopper);

        const QVariantList ghDefaults = service.defaultPrioritiesForProvider(QStringLiteral("GitHub"));
        QVERIFY(!ghDefaults.isEmpty());

        const QVariantList todoistDefaults = service.defaultPrioritiesForProvider(QStringLiteral("Todoist"));
        QVERIFY(!todoistDefaults.isEmpty());

        const QVariantList ncDefaults = service.defaultPrioritiesForProvider(QStringLiteral("Nextcloud"));
        QVERIFY(!ncDefaults.isEmpty());

        // 2. Custom priority mapping logic
        QVariantMap customJiraMapping;
        customJiraMapping[QStringLiteral("Blocker")] = QStringLiteral("A");
        customJiraMapping[QStringLiteral("Critical")] = QStringLiteral("A");
        customJiraMapping[QStringLiteral("Minor")] = QStringLiteral("D");
        customJiraMapping[QStringLiteral("Trivial")] = QStringLiteral("none");

        // Custom mapping takes precedence
        QCOMPARE(IssueTrackerService::mapRemotePriorityToLocal(QStringLiteral("Blocker"), customJiraMapping), static_cast<quint8>(0));
        QCOMPARE(IssueTrackerService::mapRemotePriorityToLocal(QStringLiteral("blocker"), customJiraMapping), static_cast<quint8>(0)); // Case-insensitive
        QCOMPARE(IssueTrackerService::mapRemotePriorityToLocal(QStringLiteral("Minor"), customJiraMapping), static_cast<quint8>(3));
        QCOMPARE(IssueTrackerService::mapRemotePriorityToLocal(QStringLiteral("Trivial"), customJiraMapping), TxtTask::NoPriority);

        // Fallback to default heuristic if not in custom mapping
        QCOMPARE(IssueTrackerService::mapRemotePriorityToLocal(QStringLiteral("High"), customJiraMapping), static_cast<quint8>(1));

        // 3. Database persistence of priorityMapping in TodoListEntry
        const QString testDb = m_testSandbox.filePath(QStringLiteral("gofi_prio_mapping_test.db"));
        QFile::remove(testDb);
        DatabaseManager& db = DatabaseManager::instance();
        db.initialize(testDb);

        TodoListEntry entry;
        entry.id = QStringLiteral("jira-custom-prio");
        entry.name = QStringLiteral("Jira Integration");
        entry.provider = QStringLiteral("Jira");
        entry.serverUrl = QStringLiteral("https://jira.example.com");
        entry.priorityMapping = customJiraMapping;

        QVERIFY(db.saveList(entry, 0));

        const QVector<TodoListEntry> loadedLists = db.loadLists();
        QCOMPARE(loadedLists.size(), 1);
        QCOMPARE(loadedLists.first().id, QStringLiteral("jira-custom-prio"));
        QCOMPARE(loadedLists.first().priorityMapping.size(), customJiraMapping.size());
        QCOMPARE(loadedLists.first().priorityMapping.value(QStringLiteral("Blocker")).toString(), QStringLiteral("A"));
        QCOMPARE(loadedLists.first().priorityMapping.value(QStringLiteral("Trivial")).toString(), QStringLiteral("none"));

        // 4. Remote issue sync priority assignment
        QByteArray sampleJiraJson = R"({
            "issues": [
                {
                    "key": "PROJ-1",
                    "fields": {
                        "summary": "Blocker bug in login",
                        "status": {"name": "In Progress"},
                        "priority": {"name": "Blocker"}
                    }
                },
                {
                    "key": "PROJ-2",
                    "fields": {
                        "summary": "Trivial typo",
                        "status": {"name": "Open"},
                        "priority": {"name": "Trivial"}
                    }
                }
            ]
        })";

        const QVector<RemoteIssueItem> parsed = IssueTrackerService::parseJiraIssuesJson(sampleJiraJson);
        QCOMPARE(parsed.size(), 2);
        QCOMPARE(parsed[0].remotePriority, QStringLiteral("Blocker"));
        QCOMPARE(parsed[1].remotePriority, QStringLiteral("Trivial"));

        // When upserted using the entry's custom priority mapping:
        const quint8 prio1 = IssueTrackerService::mapRemotePriorityToLocal(parsed[0].remotePriority, entry.priorityMapping);
        const quint8 prio2 = IssueTrackerService::mapRemotePriorityToLocal(parsed[1].remotePriority, entry.priorityMapping);
        QCOMPARE(prio1, static_cast<quint8>(0)); // (A)
        QCOMPARE(prio2, TxtTask::NoPriority);    // none

        QFile::remove(testDb);
    }

    // Local status "review": the work is done and waits for review or testing. It stays open (To-Do list,
    // not Done), is the default for review/testing tracker statuses, and reopening a task as "review"
    // picks a review transition in Jira rather than the first "in progress" one.
    void testReviewStatusStaysOpenAndMapsReviewStatuses() {
        QCOMPARE(IssueTrackerService::mapRemoteStatusToLocal(QStringLiteral("Under review"), QStringLiteral("indeterminate")), QStringLiteral("review"));
        QCOMPARE(IssueTrackerService::mapRemoteStatusToLocal(QStringLiteral("Code Review")), QStringLiteral("review"));
        QCOMPARE(IssueTrackerService::mapRemoteStatusToLocal(QStringLiteral("In Testing"), QStringLiteral("done")), QStringLiteral("review"));
        QCOMPARE(IssueTrackerService::mapRemoteStatusToLocal(QStringLiteral("Ready for Testing")), QStringLiteral("review"));
        QCOMPARE(IssueTrackerService::mapRemoteStatusToLocal(QStringLiteral("QA")), QStringLiteral("review"));
        QCOMPARE(IssueTrackerService::mapRemoteStatusToLocal(QStringLiteral("In Progress"), QStringLiteral("indeterminate")), QStringLiteral("in_progress"));
        QCOMPARE(IssueTrackerService::mapRemoteStatusToLocal(QStringLiteral("Waiting for review")), QStringLiteral("review"));
        QVERIFY(!TxtTask::isClosedStatus(QStringLiteral("review")));

        DatabaseManager& db = DatabaseManager::instance();
        QVERIFY(db.initialize(m_testSandbox.filePath(QStringLiteral("review_status.db"))));
        TodoListEntry entry;
        entry.id = QStringLiteral("review_jira");
        entry.name = QStringLiteral("Review Jira");
        entry.provider = QStringLiteral("Jira");
        entry.serverUrl = QStringLiteral("https://example.invalid");
        entry.statusMapping = QVariantMap{{QStringLiteral("Under review"), QStringLiteral("review")}};
        QVERIFY(db.saveList(entry, 0));
        RemoteIssueItem item;
        item.key = QStringLiteral("RV-1");
        item.description = QStringLiteral("RV-1 Ship it @Under_review");
        item.remoteStatus = QStringLiteral("Under review");
        item.remoteStatusCategory = QStringLiteral("done");
        IssueTrackerService svc;
        svc.processSyncedItems(entry, {item}, QStringLiteral("Jira"), false, false, false);
        const auto open = db.loadTasks(entry.id, false);
        QCOMPARE(open.size(), 1);
        QCOMPARE(open.first().status(), QStringLiteral("review"));
        QVERIFY(db.loadTasks(entry.id, true).isEmpty());

        const QJsonArray transitions = QJsonDocument::fromJson(R"([
            {"id": "11", "to": {"name": "In Progress", "statusCategory": {"key": "indeterminate"}}},
            {"id": "21", "to": {"name": "Under review", "statusCategory": {"key": "indeterminate"}}},
            {"id": "31", "to": {"name": "Done", "statusCategory": {"key": "done"}}},
            {"id": "41", "to": {"name": "To Do", "statusCategory": {"key": "new"}}}
        ])").array();
        QCOMPARE(IssueTrackerService::pickJiraTransition(transitions, false, QStringLiteral("review")), QStringLiteral("21"));
        QCOMPARE(IssueTrackerService::pickJiraTransition(transitions, false, QStringLiteral("in_progress")), QStringLiteral("11"));
        QCOMPARE(IssueTrackerService::pickJiraTransition(transitions, false, QStringLiteral("todo")), QStringLiteral("41"));
        QCOMPARE(IssueTrackerService::pickJiraTransition(transitions, true, QStringLiteral("done")), QStringLiteral("31"));
    }

    // Local statuses "waiting" (for a reply) and "blocked": open statuses with their own tabs (Waiting with
    // review, On Hold with paused). Tracker statuses map to them by name, a synced issue lands in the open
    // list with that status, and Jira picks a transition of that name.
    void testWaitingAndBlockedStatusesMapAndStayOpen() {
        QCOMPARE(IssueTrackerService::mapRemoteStatusToLocal(QStringLiteral("Waiting for Info"), QStringLiteral("indeterminate")), QStringLiteral("waiting"));
        QCOMPARE(IssueTrackerService::mapRemoteStatusToLocal(QStringLiteral("Feedback")), QStringLiteral("waiting"));
        QCOMPARE(IssueTrackerService::mapRemoteStatusToLocal(QStringLiteral("Pending")), QStringLiteral("waiting"));
        QCOMPARE(IssueTrackerService::mapRemoteStatusToLocal(QStringLiteral("Очікує відповіді")), QStringLiteral("waiting"));
        QCOMPARE(IssueTrackerService::mapRemoteStatusToLocal(QStringLiteral("Blocked"), QStringLiteral("indeterminate")), QStringLiteral("blocked"));
        QCOMPARE(IssueTrackerService::mapRemoteStatusToLocal(QStringLiteral("On Hold")), QStringLiteral("blocked"));
        QCOMPARE(IssueTrackerService::mapRemoteStatusToLocal(QStringLiteral("Заблоковано")), QStringLiteral("blocked"));
        QCOMPARE(IssueTrackerService::mapRemoteStatusToLocal(QStringLiteral("Unblocked")), QStringLiteral("todo"));
        QCOMPARE(IssueTrackerService::mapRemoteStatusToLocal(QStringLiteral("Postponed")), QStringLiteral("paused"));
        QCOMPARE(IssueTrackerService::mapRemoteStatusToLocal(QStringLiteral("Draft")), QStringLiteral("paused"));
        QCOMPARE(IssueTrackerService::mapRemoteStatusToLocal(QStringLiteral("Waiting for review")), QStringLiteral("review"));
        for (const QString& st : {QStringLiteral("waiting"), QStringLiteral("blocked")}) {
            QVERIFY2(!TxtTask::isClosedStatus(st), qPrintable(st));
        }
        QCOMPARE(TxtTask::statusGroup(QStringLiteral("todo")), QStringLiteral("active"));
        QCOMPARE(TxtTask::statusGroup(QStringLiteral("in_progress")), QStringLiteral("active"));
        QCOMPARE(TxtTask::statusGroup(QStringLiteral("review")), QStringLiteral("waiting"));
        QCOMPARE(TxtTask::statusGroup(QStringLiteral("waiting")), QStringLiteral("waiting"));
        QCOMPARE(TxtTask::statusGroup(QStringLiteral("blocked")), QStringLiteral("on_hold"));
        QCOMPARE(TxtTask::statusGroup(QStringLiteral("paused")), QStringLiteral("on_hold"));
        QCOMPARE(TxtTask::statusGroup(QStringLiteral("canceled")), QStringLiteral("closed"));

        DatabaseManager& db = DatabaseManager::instance();
        QVERIFY(db.initialize(m_testSandbox.filePath(QStringLiteral("waiting_status.db"))));
        TodoListEntry entry;
        entry.id = QStringLiteral("waiting_jira");
        entry.name = QStringLiteral("Waiting Jira");
        entry.provider = QStringLiteral("Jira");
        QVERIFY(db.saveList(entry, 0));
        RemoteIssueItem waiting;
        waiting.key = QStringLiteral("WAIT-1");
        waiting.description = QStringLiteral("WAIT-1 Needs an answer");
        waiting.remoteStatus = QStringLiteral("Waiting for Info");
        waiting.remoteStatusCategory = QStringLiteral("indeterminate");
        RemoteIssueItem blocked = waiting;
        blocked.key = QStringLiteral("WAIT-2");
        blocked.description = QStringLiteral("WAIT-2 Blocked by the vendor");
        blocked.remoteStatus = QStringLiteral("Blocked");
        IssueTrackerService svc;
        svc.processSyncedItems(entry, {waiting, blocked}, QStringLiteral("Jira"), false, false, false);
        QStringList statuses;
        for (const TxtTask& t : db.loadTasks(entry.id, false)) statuses << t.remoteKey() + QLatin1Char('=') + t.status();
        statuses.sort();
        QCOMPARE(statuses, (QStringList{QStringLiteral("WAIT-1=waiting"), QStringLiteral("WAIT-2=blocked")}));
        QVERIFY(db.loadTasks(entry.id, true).isEmpty());

        const QJsonArray transitions = QJsonDocument::fromJson(R"([
            {"id": "11", "to": {"name": "In Progress", "statusCategory": {"key": "indeterminate"}}},
            {"id": "51", "to": {"name": "Waiting for Info", "statusCategory": {"key": "indeterminate"}}},
            {"id": "61", "to": {"name": "Blocked", "statusCategory": {"key": "indeterminate"}}},
            {"id": "41", "to": {"name": "To Do", "statusCategory": {"key": "new"}}}
        ])").array();
        QCOMPARE(IssueTrackerService::pickJiraTransition(transitions, false, QStringLiteral("waiting")), QStringLiteral("51"));
        QCOMPARE(IssueTrackerService::pickJiraTransition(transitions, false, QStringLiteral("blocked")), QStringLiteral("61"));
        QCOMPARE(IssueTrackerService::pickJiraTransition(transitions, false, QStringLiteral("in_progress")), QStringLiteral("11"));
        db.close();
    }

    // Related issues: Jira issue links (with the wording of the link type for this side), the parent and
    // the sub-tasks; YouTrack links, with its "Subtask" type split into parent and sub-tasks. They are
    // stored with the task, replaced on the next sync, and kept when a response does not carry them.
    void testJiraAndYouTrackIssueLinksAreStored() {
        const QByteArray jiraJson = R"({"issues":[{"key":"LNK-1","fields":{
            "summary":"Main","status":{"name":"Blocked","statusCategory":{"key":"indeterminate"}},
            "parent":{"key":"LNK-100","fields":{"summary":"Epic work","status":{"name":"In Progress"}}},
            "subtasks":[{"key":"LNK-2","fields":{"summary":"Part one","status":{"name":"Done"}}}],
            "issuelinks":[
              {"type":{"name":"Blocks","inward":"is blocked by","outward":"blocks"},
               "inwardIssue":{"key":"OPS-7","fields":{"summary":"Open the firewall","status":{"name":"To Do"}}}},
              {"type":{"name":"Relates","inward":"relates to","outward":"relates to"},
               "outwardIssue":{"key":"LNK-3","fields":{"summary":"Docs","status":{"name":"Open"}}}}
            ]}}]})";
        const QVector<RemoteIssueItem> jira = IssueTrackerService::parseJiraIssuesJson(jiraJson);
        QCOMPARE(jira.size(), 1);
        QVERIFY(jira.first().linksFetched);
        QStringList got;
        for (const QVariant& v : jira.first().links) {
            const QVariantMap m = v.toMap();
            got << QStringLiteral("%1|%2|%3|%4|%5").arg(m.value("kind").toString(), m.value("relation").toString(),
                                                        m.value("key").toString(), m.value("summary").toString(), m.value("status").toString());
        }
        QCOMPARE(got, (QStringList{
            QStringLiteral("parent||LNK-100|Epic work|In Progress"),
            QStringLiteral("link|is blocked by|OPS-7|Open the firewall|To Do"),
            QStringLiteral("link|relates to|LNK-3|Docs|Open"),
            QStringLiteral("subtask||LNK-2|Part one|Done")}));

        const QByteArray ytJson = R"([{"idReadable":"YT-9","summary":"Feature","customFields":[],"links":[
            {"direction":"INWARD","linkType":{"name":"Depend","sourceToTarget":"is required for","targetToSource":"depends on"},
             "issues":[{"idReadable":"YT-1","summary":"Base","resolved":null}]},
            {"direction":"INWARD","linkType":{"name":"Subtask","sourceToTarget":"parent for","targetToSource":"subtask of"},
             "issues":[{"idReadable":"YT-5","summary":"Epic","resolved":null}]},
            {"direction":"OUTWARD","linkType":{"name":"Subtask","sourceToTarget":"parent for","targetToSource":"subtask of"},
             "issues":[{"idReadable":"YT-10","summary":"Child","resolved":1700000000000}]},
            {"direction":"BOTH","linkType":{"name":"Duplicate","sourceToTarget":"duplicates","targetToSource":"is duplicated by"},
             "issues":[]}
        ]}])";
        const QVector<RemoteIssueItem> yt = IssueTrackerService::parseYouTrackIssuesJson(ytJson);
        QCOMPARE(yt.size(), 1);
        QVERIFY(yt.first().linksFetched);
        got.clear();
        for (const QVariant& v : yt.first().links) {
            const QVariantMap m = v.toMap();
            got << QStringLiteral("%1|%2|%3|%4").arg(m.value("kind").toString(), m.value("relation").toString(),
                                                    m.value("key").toString(), m.value("status").toString());
        }
        QCOMPARE(got, (QStringList{QStringLiteral("link|depends on|YT-1|"), QStringLiteral("parent||YT-5|"),
                                   QStringLiteral("subtask||YT-10|Resolved")}));

        DatabaseManager& db = DatabaseManager::instance();
        QVERIFY(db.initialize(m_testSandbox.filePath(QStringLiteral("issue_links.db"))));
        TodoListEntry entry;
        entry.id = QStringLiteral("links_jira");
        entry.name = QStringLiteral("Links Jira");
        entry.provider = QStringLiteral("Jira");
        QVERIFY(db.saveList(entry, 0));
        IssueTrackerService svc;
        svc.processSyncedItems(entry, jira, QStringLiteral("Jira"), false, false, false);
        const auto stored = [&]() { return db.loadTasks(entry.id, false).value(0).links(); };
        QCOMPARE(stored().size(), 4);
        QCOMPARE(stored().at(1).toMap().value("key").toString(), QStringLiteral("OPS-7"));

        // A response without the field keeps the links; an empty list clears them.
        RemoteIssueItem without = jira.first();
        without.links.clear();
        without.linksFetched = false;
        svc.processSyncedItems(entry, {without}, QStringLiteral("Jira"), false, false, false);
        QCOMPARE(stored().size(), 4);
        const QByteArray noLinks = R"({"issues":[{"key":"LNK-1","fields":{"summary":"Main","status":{"name":"Blocked"},"issuelinks":[]}}]})";
        svc.processSyncedItems(entry, IssueTrackerService::parseJiraIssuesJson(noLinks), QStringLiteral("Jira"), false, false, false);
        QCOMPARE(stored().size(), 0);
        db.close();

        // The sync requests ask for the link fields.
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) QSKIP("Cannot bind to loopback port in restricted sandbox");
        QStringList targets;
        serveHttpFull(server, [&targets](const QByteArray&, const QByteArray& target, const QByteArray&, const QByteArray&) {
            targets << QUrl::fromPercentEncoding(target);
            return target.contains("/api/issues")
                ? httpResponse("200 OK", "application/json", "[]")
                : httpResponse("200 OK", "application/json", "{\"issues\":[],\"isLast\":true}");
        });
        QVERIFY(db.initialize(m_testSandbox.filePath(QStringLiteral("issue_links_http.db"))));
        for (const QString& provider : {QStringLiteral("Jira"), QStringLiteral("YouTrack")}) {
            TodoListEntry remote;
            remote.id = QStringLiteral("links_http_") + provider;
            remote.name = remote.id;
            remote.provider = provider;
            remote.serverUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
            remote.apiToken = QStringLiteral("token");
            QVERIFY(db.saveList(remote, 0));
            svc.syncListIssues(remote);
            QTRY_VERIFY_WITH_TIMEOUT(!svc.isSyncing(), 10000);
        }
        const QString all = targets.join(QLatin1Char('\n'));
        QVERIFY2(all.contains(QStringLiteral("issuelinks,parent,subtasks")), qPrintable(all));
        QVERIFY2(all.contains(QStringLiteral("issuetype")), qPrintable(all));
        QVERIFY2(all.contains(QStringLiteral("links(direction,linkType(name,sourceToTarget,targetToSource),issues(idReadable,summary,resolved))")), qPrintable(all));
        db.close();
        server.close();
    }

    // KB-161: a CalDAV REPORT answer is XML, and the iCalendar text inside <calendar-data> is XML-escaped.
    // Nextcloud (Sabre/DAV) writes every CR as "&#13;" and "&", "<", ">" as entities. Parsing the raw
    // bytes put "&#13;" into every UID (so each sync closed the stored task and created a new one) and
    // showed "&amp;" in summaries.
    void testNextcloudReportCalendarDataIsXmlDecoded() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        serveHttp(server, [](const QByteArray& method, const QByteArray&, const QByteArray&) {
            if (method != "REPORT") {
                return httpResponse("405 Method Not Allowed", "text/plain", "only REPORT");
            }
            const QByteArray xml =
                "<?xml version=\"1.0\"?>\n"
                "<d:multistatus xmlns:d=\"DAV:\" xmlns:cal=\"urn:ietf:params:xml:ns:caldav\">"
                "<d:response><d:href>/remote.php/dav/calendars/user/tasks/uid-1.ics</d:href>"
                "<d:propstat><d:prop><d:getetag>&quot;e1&quot;</d:getetag><cal:calendar-data>BEGIN:VCALENDAR&#13;\n"
                "VERSION:2.0&#13;\nBEGIN:VTODO&#13;\nUID:uid-1&#13;\nSUMMARY:R&amp;D &lt;review&gt;&#13;\n"
                "STATUS:NEEDS-ACTION&#13;\nEND:VTODO&#13;\nEND:VCALENDAR&#13;\n</cal:calendar-data></d:prop>"
                "<d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>"
                "</d:multistatus>";
            return httpResponse("207 Multi-Status", "application/xml; charset=utf-8", xml);
        });

        DatabaseManager& db = DatabaseManager::instance();
        QVERIFY(db.initialize(m_testSandbox.filePath(QStringLiteral("kb161_nextcloud.db"))));
        TodoListEntry entry;
        entry.id = QStringLiteral("kb161_nc");
        entry.name = QStringLiteral("KB161 Nextcloud");
        entry.provider = QStringLiteral("Nextcloud");
        entry.serverUrl = QStringLiteral("http://127.0.0.1:%1/remote.php/dav/calendars/user/tasks/").arg(server.serverPort());
        entry.serverUser = QStringLiteral("user");
        entry.apiToken = QStringLiteral("app-password");
        QVERIFY(db.saveList(entry, 0));
        TxtTask stored = TxtTask::fromSimpleTxt(QStringLiteral("NC#uid-1 old title"), false, false);
        stored.setRemoteKey(QStringLiteral("NC#uid-1"));
        QVERIFY(db.insertTask(entry.id, stored, 0) >= 0);

        IssueTrackerService svc;
        svc.syncListIssues(entry);
        QTRY_VERIFY_WITH_TIMEOUT(!svc.isSyncing(), 5000);

        const auto open = db.loadTasks(entry.id, false);
        QStringList openKeys;
        for (const TxtTask& t : open) openKeys << t.remoteKey();
        QCOMPARE(openKeys, QStringList{QStringLiteral("NC#uid-1")});
        QVERIFY2(open.first().description().contains(QStringLiteral("R&D <review>")), qPrintable(open.first().description()));
        QVERIFY(db.loadTasks(entry.id, true).isEmpty());

        // A task stored by an older build under the escaped key keeps its row (timer, comments).
        TodoListEntry older = entry;
        older.id = QStringLiteral("kb161_nc_older");
        QVERIFY(db.saveList(older, 1));
        TxtTask escaped = TxtTask::fromSimpleTxt(QStringLiteral("NC#uid-1 R&amp;D"), false, false);
        escaped.setRemoteKey(QStringLiteral("NC#uid-1&#13;"));
        const qint64 escapedId = db.insertTask(older.id, escaped, 0);
        QVERIFY(escapedId >= 0);
        QVERIFY(db.updateTaskTimer(escapedId, 1234));
        svc.syncListIssues(older);
        QTRY_VERIFY_WITH_TIMEOUT(!svc.isSyncing(), 5000);
        const auto migrated = db.loadTasks(older.id, false);
        QCOMPARE(migrated.size(), 1);
        QCOMPARE(migrated.first().remoteKey(), QStringLiteral("NC#uid-1"));
        QCOMPARE(migrated.first().id(), escapedId);
        QCOMPARE(migrated.first().timerValue(), 1234u);
        QVERIFY(db.loadTasks(older.id, true).isEmpty());
        server.close();
    }

    // KB-41: IssueTrackerService::mapPriorityName checks "low" before "lowest", so the
    // standard Jira/YouTrack priority "Lowest" maps to (D), the same as "Low", and the
    // (E) branch for "lowest" is unreachable. Remote "Lowest" issues are sorted and
    // filtered as if they were "Low".
    void testLowestRemotePriorityMapsToE() {
        QCOMPARE(IssueTrackerService::mapPriorityName(QStringLiteral("Highest")), quint8(0));
        QCOMPARE(IssueTrackerService::mapPriorityName(QStringLiteral("High")), quint8(1));
        QCOMPARE(IssueTrackerService::mapPriorityName(QStringLiteral("Medium")), quint8(2));
        QCOMPARE(IssueTrackerService::mapPriorityName(QStringLiteral("Low")), quint8(3));
        QCOMPARE(IssueTrackerService::mapPriorityName(QStringLiteral("Trivial")), quint8(4));
        QCOMPARE(IssueTrackerService::mapPriorityName(QStringLiteral("Lowest")), quint8(4));
    }

    // KB-45: GitHub and GitLab labels are run through IssueTrackerService::mapPriorityName,
    // which matches by substring (contains()). Very common non-priority labels therefore
    // assign a priority: GitLab scoped labels "workflow::…" and "follow-up" / "slow-query"
    // contain "low" -> (D); "high-availability" / "highlight" contain "high" -> (B);
    // "normalization" contains "normal" -> (C). The first such label wins, so e.g. every
    // MR with a workflow label gets priority (D) and sorts/filters wrongly.
    void testNonPriorityLabelsDoNotMapToPriority() {
        // Real priority names must keep working.
        QCOMPARE(IssueTrackerService::mapPriorityName(QStringLiteral("priority::high")), quint8(1));
        QCOMPARE(IssueTrackerService::mapPriorityName(QStringLiteral("Low")), quint8(3));

        const QStringList unrelated = {
            QStringLiteral("workflow::in review"),
            QStringLiteral("follow-up"),
            QStringLiteral("slow-query"),
            QStringLiteral("high-availability"),
            QStringLiteral("normalization")
        };
        QStringList wronglyMapped;
        for (const QString& label : unrelated) {
            if (IssueTrackerService::mapPriorityName(label) != TxtTask::NoPriority) wronglyMapped << label;
        }
        QCOMPARE(wronglyMapped, QStringList());
    }

    // KB-46: IssueTrackerService::mapRemoteStatusToLocal (used when the list has no explicit
    // status mapping) also matches by substring, so negated or unrelated status names land
    // in the opposite bucket: "Incomplete" contains "complete" -> done (the task is moved to
    // the done list on every sync), "Inactive" contains "active" -> in_progress, "Unblocked"
    // contains "block" -> paused, "Not Done" contains "done" -> done.
    void testNegatedRemoteStatusesAreNotMisclassified() {
        const QVariantMap noMapping;
        QCOMPARE(IssueTrackerService::mapRemoteStatusToLocal(QStringLiteral("Done"), QString(), noMapping), QStringLiteral("done"));
        QCOMPARE(IssueTrackerService::mapRemoteStatusToLocal(QStringLiteral("In Progress"), QString(), noMapping), QStringLiteral("in_progress"));

        QStringList wrong;
        if (IssueTrackerService::mapRemoteStatusToLocal(QStringLiteral("Incomplete"), QString(), noMapping) == QStringLiteral("done")) wrong << QStringLiteral("Incomplete->done");
        if (IssueTrackerService::mapRemoteStatusToLocal(QStringLiteral("Not Done"), QString(), noMapping) == QStringLiteral("done")) wrong << QStringLiteral("Not Done->done");
        if (IssueTrackerService::mapRemoteStatusToLocal(QStringLiteral("Inactive"), QString(), noMapping) == QStringLiteral("in_progress")) wrong << QStringLiteral("Inactive->in_progress");
        if (IssueTrackerService::mapRemoteStatusToLocal(QStringLiteral("Unblocked"), QString(), noMapping) == QStringLiteral("paused")) wrong << QStringLiteral("Unblocked->paused");
        QCOMPARE(wrong, QStringList());
    }

    // KB-49: the KB-45 fix (82b5093) made mapPriorityName match whole names only and strip
    // only "priority::", "priority:", "priority/" (and prio/severity) prefixes or a
    // " priority" suffix separated by a space. Very common GitHub/GitLab label styles that
    // mapped correctly before now give no priority at all: "priority-high",
    // "priority_high", "high-priority", "P1 - High", "prio-low".
    void testCommonPriorityLabelStylesStillMap() {
        QCOMPARE(IssueTrackerService::mapPriorityName(QStringLiteral("priority::high")), quint8(1));
        QStringList unmapped;
        const QList<QPair<QString, quint8>> cases = {
            {QStringLiteral("priority-high"), 1},
            {QStringLiteral("priority_high"), 1},
            {QStringLiteral("high-priority"), 1},
            {QStringLiteral("P1 - High"), 1},
            {QStringLiteral("prio-low"), 3}
        };
        for (const auto& c : cases) {
            if (IssueTrackerService::mapPriorityName(c.first) != c.second) unmapped << c.first;
        }
        QCOMPARE(unmapped, QStringList());
    }

    // KB-50: the KB-49 fix (17b6a8b) moved plain "P0".."P4" matching into a regex that is
    // applied to the *original* label, before the "priority::"/"priority/"/"prio:" prefixes
    // are stripped, and dropped p0..p4 from the post-prefix checks (only "p-0".."p-4" and
    // bare digits remain). Scoped labels such as "priority::P1" (the usual GitLab style),
    // "priority/p2" or "prio:P0", which mapped before, now give no priority at all.
    void testScopedPriorityCodeLabelsMap() {
        QCOMPARE(IssueTrackerService::mapPriorityName(QStringLiteral("P1")), quint8(1));
        QCOMPARE(IssueTrackerService::mapPriorityName(QStringLiteral("priority::1")), quint8(1));
        QStringList unmapped;
        const QList<QPair<QString, quint8>> cases = {
            {QStringLiteral("priority::P1"), 1},
            {QStringLiteral("priority/p2"), 2},
            {QStringLiteral("prio:P0"), 0},
            {QStringLiteral("severity::P3"), 3}
        };
        for (const auto& c : cases) {
            if (IssueTrackerService::mapPriorityName(c.first) != c.second) unmapped << c.first;
        }
        QCOMPARE(unmapped, QStringList());
    }

    // KB-51: defaultPrioritiesForProvider offers display names as mapping keys that the
    // sync code never produces. Todoist items carry remotePriority "Priority 4".."Priority 1"
    // but the defaults are "Priority 4 (P1 Urgent)" etc.; Nextcloud items carry "1".."9" but
    // the defaults are "1 (Highest)", "2-4 (High)" etc. TxtListEditDialog loads these defaults
    // whenever the stored mapping is empty, so merely opening and saving the list makes the
    // mapping non-empty; processSyncedItems then ignores item.priority, finds no matching key
    // and falls back to mapPriorityName, which maps none of these values: every Todoist and
    // Nextcloud task loses its priority on the next sync, and editing the mapping rows has no
    // effect.
    void testDefaultPriorityMappingMatchesSyncedValues() {
        IssueTrackerService svc;
        const auto toMap = [](const QVariantList& rows) {
            QVariantMap m;
            for (const QVariant& r : rows) {
                const QVariantMap row = r.toMap();
                m.insert(row.value(QStringLiteral("remoteName")).toString(), row.value(QStringLiteral("localPriority")));
            }
            return m;
        };
        const QVariantMap todoist = toMap(svc.defaultPrioritiesForProvider(QStringLiteral("Todoist"), {}));
        const QVariantMap nextcloud = toMap(svc.defaultPrioritiesForProvider(QStringLiteral("Nextcloud"), {}));
        QVERIFY(!todoist.isEmpty());
        QVERIFY(!nextcloud.isEmpty());

        QStringList wrong;
        // Values exactly as parseTodoistTasksJson / parseNextcloud* put them into remotePriority.
        if (IssueTrackerService::mapRemotePriorityToLocal(QStringLiteral("Priority 4"), todoist) != 0) wrong << QStringLiteral("Todoist Priority 4");
        if (IssueTrackerService::mapRemotePriorityToLocal(QStringLiteral("Priority 3"), todoist) != 1) wrong << QStringLiteral("Todoist Priority 3");
        if (IssueTrackerService::mapRemotePriorityToLocal(QStringLiteral("1"), nextcloud) != 0) wrong << QStringLiteral("Nextcloud 1");
        if (IssueTrackerService::mapRemotePriorityToLocal(QStringLiteral("3"), nextcloud) != 1) wrong << QStringLiteral("Nextcloud 3");
        if (IssueTrackerService::mapRemotePriorityToLocal(QStringLiteral("5"), nextcloud) != 2) wrong << QStringLiteral("Nextcloud 5");
        QCOMPARE(wrong, QStringList());
    }

    void testCurrentListRemoteFlagIncludesAllRemoteProviders() {
        ApplicationProxyGuard proxyGuard;
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("remote-provider-flag.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);
        QVERIFY(controller.isDatabaseReady());

        const QStringList providers{
            QStringLiteral("Jira"),
            QStringLiteral("YouTrack"),
            QStringLiteral("GitHub"),
            QStringLiteral("GitLab"),
            QStringLiteral("Redmine"),
            QStringLiteral("Todoist"),
            QStringLiteral("Nextcloud")
        };
        QStringList providersNotRecognizedAsRemote;
        for (const QString& provider : providers) {
            const QVariantMap config{
                {QStringLiteral("name"), QStringLiteral("Remote %1").arg(provider)},
                {QStringLiteral("provider"), provider},
                {QStringLiteral("serverUrl"), QStringLiteral("http://127.0.0.1:1")},
                {QStringLiteral("serverUser"), QStringLiteral("test-user")},
                {QStringLiteral("apiToken"), QStringLiteral("test-token")}
            };
            const QString listId = controller.listManager()->saveListConfig(config, QStringLiteral("keep"));
            if (listId.isEmpty()) {
                providersNotRecognizedAsRemote.append(provider + QStringLiteral(" (could not save)"));
                continue;
            }
            controller.selectListById(listId);
            if (!controller.isCurrentListRemote()) {
                providersNotRecognizedAsRemote.append(provider);
            }
        }

        QVERIFY2(providersNotRecognizedAsRemote.isEmpty(),
                 qPrintable(QStringLiteral("Not recognized as remote: %1")
                                .arg(providersNotRecognizedAsRemote.join(QStringLiteral(", ")))));
    }

    // KB-61: markdownToJiraAdf drops everything after an unclosed ``` fence. Lines after the
    // opening fence are collected in codeLines, but the codeBlock node is only emitted when a
    // closing fence is seen; at the end of the input the pending lines are discarded. A task
    // description (or comment) with a forgotten closing fence is pushed to Jira Cloud with the
    // rest of its text silently missing, overwriting the full remote description.
    void testMarkdownToAdfKeepsUnclosedCodeFence() {
        const QJsonObject doc = IssueTrackerService::markdownToJiraAdf(
            QStringLiteral("Intro line\n```bash\nKB61 command one\nKB61 tail text"));
        const QString json = QString::fromUtf8(QJsonDocument(doc).toJson(QJsonDocument::Compact));
        QVERIFY(json.contains(QStringLiteral("Intro line")));
        QVERIFY2(json.contains(QStringLiteral("KB61 command one")) && json.contains(QStringLiteral("KB61 tail text")),
                 qPrintable(json));
    }

    // KB-62: markdownToJiraAdf emits text nodes with an empty "text" for an empty fenced code
    // block ("```" followed directly by "```"). The ADF schema requires text nodes to be
    // non-empty, so Jira Cloud rejects the whole description/comment update with 400
    // INVALID_INPUT and the push fails.
    void testMarkdownToAdfHasNoEmptyTextNodes() {
        const QJsonObject doc = IssueTrackerService::markdownToJiraAdf(
            QStringLiteral("Steps:\n```\n```\nDone"));
        QStringList emptyNodes;
        std::function<void(const QJsonValue&, const QString&)> walk = [&](const QJsonValue& v, const QString& parent) {
            if (v.isObject()) {
                const QJsonObject o = v.toObject();
                const QString type = o.value(QStringLiteral("type")).toString();
                if (type == QStringLiteral("text") && o.value(QStringLiteral("text")).toString().isEmpty()) {
                    emptyNodes << parent;
                }
                walk(o.value(QStringLiteral("content")), type);
            } else if (v.isArray()) {
                for (const QJsonValue& c : v.toArray()) walk(c, parent);
            }
        };
        walk(doc, QStringLiteral("doc"));
        QVERIFY2(emptyNodes.isEmpty(), qPrintable(QStringLiteral("empty text in: ") + emptyNodes.join(QStringLiteral(", "))));
    }

    // KB-63: updateIssueDescription for Nextcloud replaces the DESCRIPTION property with the
    // regex `DESCRIPTION:.*(?=\r?\n[A-Z-]+:)` and DotMatchesEverythingOption. `.*` is greedy,
    // so the match runs to the *last* "\r\nNAME:" line of the file (END:VCALENDAR) and every
    // property after DESCRIPTION - SUMMARY, STATUS, DUE, PRIORITY, END:VTODO - is deleted. The
    // corrupted calendar object is then PUT back to the server, destroying the task's title
    // and state (or the server rejects it and the edit is silently lost).
    void testNextcloudDescriptionUpdateKeepsOtherProperties() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        const QByteArray ics =
            "BEGIN:VCALENDAR\r\nVERSION:2.0\r\nPRODID:-//KB63//EN\r\nBEGIN:VTODO\r\nUID:kb63uid\r\n"
            "DESCRIPTION:old description\r\nSUMMARY:KB63 title\r\nSTATUS:NEEDS-ACTION\r\n"
            "PRIORITY:1\r\nEND:VTODO\r\nEND:VCALENDAR\r\n";
        QByteArray putBody;
        bool putSeen = false;
        serveHttpFull(server, [&](const QByteArray& method, const QByteArray&, const QByteArray&, const QByteArray& body) {
            if (method == "PUT") {
                putBody = body;
                putSeen = true;
                return httpResponse("204 No Content", "text/plain", "");
            }
            return httpResponse("200 OK", "text/calendar", ics);
        });

        TodoListEntry entry;
        entry.id = QStringLiteral("kb63_nc");
        entry.provider = QStringLiteral("Nextcloud");
        entry.serverUrl = QStringLiteral("http://127.0.0.1:%1/remote.php/dav/calendars/user/tasks/").arg(server.serverPort());
        entry.serverUser = QStringLiteral("user");
        entry.apiToken = QStringLiteral("app-password");

        IssueTrackerService svc;
        RemoteWritesEnabled enableWrites;
        svc.updateIssueDescription(entry, QStringLiteral("NC#kb63uid"), QStringLiteral("new KB63 description"));
        QTRY_VERIFY_WITH_TIMEOUT(putSeen, 5000);

        const QString put = QString::fromUtf8(putBody);
        QVERIFY2(put.contains(QStringLiteral("DESCRIPTION:new KB63 description")), qPrintable(put));
        QVERIFY2(put.contains(QStringLiteral("SUMMARY:KB63 title")) && put.contains(QStringLiteral("STATUS:NEEDS-ACTION"))
                 && put.contains(QStringLiteral("END:VTODO")), qPrintable(put));
        server.close();
    }

    // KB-64: the KB-63 fix (0c3585a) replaces the *first* DESCRIPTION line anywhere in the
    // calendar object. A VTODO that has no description of its own but has a display alarm
    // (VALARM with ACTION:DISPLAY requires a DESCRIPTION - Thunderbird, DAVx5 and the Nextcloud
    // Tasks app all write one) gets its alarm text overwritten with the new task description,
    // and the task itself still has no description.
    void testNextcloudDescriptionUpdateDoesNotTouchAlarm() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        const QByteArray ics =
            "BEGIN:VCALENDAR\r\nVERSION:2.0\r\nPRODID:-//KB64//EN\r\nBEGIN:VTODO\r\nUID:kb64uid\r\n"
            "SUMMARY:KB64 title\r\nSTATUS:NEEDS-ACTION\r\n"
            "BEGIN:VALARM\r\nACTION:DISPLAY\r\nTRIGGER:-PT15M\r\nDESCRIPTION:KB64 alarm text\r\nEND:VALARM\r\n"
            "END:VTODO\r\nEND:VCALENDAR\r\n";
        QByteArray putBody;
        bool putSeen = false;
        serveHttpFull(server, [&](const QByteArray& method, const QByteArray&, const QByteArray&, const QByteArray& body) {
            if (method == "PUT") {
                putBody = body;
                putSeen = true;
                return httpResponse("204 No Content", "text/plain", "");
            }
            return httpResponse("200 OK", "text/calendar", ics);
        });

        TodoListEntry entry;
        entry.id = QStringLiteral("kb64_nc");
        entry.provider = QStringLiteral("Nextcloud");
        entry.serverUrl = QStringLiteral("http://127.0.0.1:%1/remote.php/dav/calendars/user/tasks/").arg(server.serverPort());
        entry.serverUser = QStringLiteral("user");
        entry.apiToken = QStringLiteral("app-password");

        IssueTrackerService svc;
        RemoteWritesEnabled enableWrites;
        svc.updateIssueDescription(entry, QStringLiteral("NC#kb64uid"), QStringLiteral("new KB64 description"));
        QTRY_VERIFY_WITH_TIMEOUT(putSeen, 5000);

        const QString put = QString::fromUtf8(putBody);
        const int alarmStart = put.indexOf(QStringLiteral("BEGIN:VALARM"));
        const int alarmEnd = put.indexOf(QStringLiteral("END:VALARM"));
        QVERIFY2(alarmStart >= 0 && alarmEnd > alarmStart, qPrintable(put));
        const QString alarm = put.mid(alarmStart, alarmEnd - alarmStart);
        const QString todoProps = put.left(alarmStart);
        QVERIFY2(alarm.contains(QStringLiteral("DESCRIPTION:KB64 alarm text"))
                 && todoProps.contains(QStringLiteral("DESCRIPTION:new KB64 description")), qPrintable(put));
        server.close();
    }

    // KB-65: the KB-64 fix (393a146) finds the end of the VTODO property block with
    // ics.indexOf("BEGIN:", vtodoStart + 11), which is not anchored to the start of a line.
    // If any property value before DESCRIPTION contains the text "BEGIN:" (a SUMMARY such as
    // "Fix BEGIN: handling in parser"), propBlockEnd lands in the middle of that SUMMARY line:
    // the existing DESCRIPTION is considered outside the block, and the new DESCRIPTION line is
    // inserted inside the SUMMARY value. The PUT then corrupts the title and leaves two
    // descriptions. postIssueComment uses the same unanchored search for COMMENT.
    void testNextcloudDescriptionUpdateWithBeginTextInSummary() {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        const QByteArray ics =
            "BEGIN:VCALENDAR\r\nVERSION:2.0\r\nPRODID:-//KB65//EN\r\nBEGIN:VTODO\r\nUID:kb65uid\r\n"
            "SUMMARY:KB65 fix BEGIN: handling\r\nDESCRIPTION:old KB65 description\r\nSTATUS:NEEDS-ACTION\r\n"
            "END:VTODO\r\nEND:VCALENDAR\r\n";
        QByteArray putBody;
        bool putSeen = false;
        serveHttpFull(server, [&](const QByteArray& method, const QByteArray&, const QByteArray&, const QByteArray& body) {
            if (method == "PUT") {
                putBody = body;
                putSeen = true;
                return httpResponse("204 No Content", "text/plain", "");
            }
            return httpResponse("200 OK", "text/calendar", ics);
        });

        TodoListEntry entry;
        entry.id = QStringLiteral("kb65_nc");
        entry.provider = QStringLiteral("Nextcloud");
        entry.serverUrl = QStringLiteral("http://127.0.0.1:%1/remote.php/dav/calendars/user/tasks/").arg(server.serverPort());
        entry.serverUser = QStringLiteral("user");
        entry.apiToken = QStringLiteral("app-password");

        IssueTrackerService svc;
        RemoteWritesEnabled enableWrites;
        svc.updateIssueDescription(entry, QStringLiteral("NC#kb65uid"), QStringLiteral("new KB65 description"));
        QTRY_VERIFY_WITH_TIMEOUT(putSeen, 5000);

        const QString put = QString::fromUtf8(putBody);
        QVERIFY2(put.contains(QStringLiteral("\r\nSUMMARY:KB65 fix BEGIN: handling\r\n"))
                 && put.count(QStringLiteral("DESCRIPTION:")) == 1
                 && put.contains(QStringLiteral("DESCRIPTION:new KB65 description")), qPrintable(put));
        server.close();
    }

    // KB-75: parseGitHubIssuesJson marks a pull request as "merged" when
    // `!pull_request.merged_at.isNull()`. A missing key yields QJsonValue::Undefined, which is
    // not Null, so every open PR whose `pull_request` object has no `merged_at` field (GitHub
    // Enterprise Server versions before the field was added to issue/search results, proxies or
    // mirrors that trim the object) is reported as merged: the task gets "@merged" and, with the
    // usual "merged -> done" status mapping, open PRs are closed locally on every sync.
    void testGitHubOpenPrWithoutMergedAtIsNotMerged() {
        const QByteArray json =
            "{\"total_count\":1,\"incomplete_results\":false,\"items\":["
            "{\"number\":42,\"title\":\"KB75 open PR\",\"state\":\"open\",\"draft\":false,"
            "\"repository_url\":\"https://api.github.com/repos/owner/repo\","
            "\"html_url\":\"https://github.com/owner/repo/pull/42\","
            "\"pull_request\":{\"url\":\"https://api.github.com/repos/owner/repo/pulls/42\"},"
            "\"labels\":[]}]}";
        const QVector<RemoteIssueItem> items = IssueTrackerService::parseGitHubIssuesJson(json);
        QCOMPARE(items.size(), 1);
        QCOMPARE(items.first().remoteStatus, QStringLiteral("open"));
    }

    // KB-82: parseRedmineIssuesJson replaces the status name of every closed Redmine issue
    // (`status.is_closed == true`) with the literal "Closed" and sets no status category. The
    // per-list status mapping, which the list dialog fills with the real Redmine status names
    // from /issue_statuses.json ("Rejected", "Resolved", "Won't fix"...), is therefore never
    // consulted for closed issues: a user mapping such as "Rejected -> canceled" has no effect and
    // every closed issue becomes "done". This shows as soon as the list query also returns
    // closed issues (e.g. status_id=*).
    void testRedmineClosedStatusKeepsNameForMapping() {
        const QByteArray json =
            "{\"issues\":[{\"id\":7,\"subject\":\"KB82 rejected\",\"project\":{\"id\":1,\"name\":\"P\",\"identifier\":\"p\"},"
            "\"status\":{\"id\":6,\"name\":\"Rejected\",\"is_closed\":true},\"priority\":{\"id\":2,\"name\":\"Normal\"}}],"
            "\"total_count\":1,\"offset\":0,\"limit\":100}";
        const QVector<RemoteIssueItem> items = IssueTrackerService::parseRedmineIssuesJson(json);
        QCOMPARE(items.size(), 1);
        const QVariantMap mapping{{QStringLiteral("Rejected"), QStringLiteral("canceled")}};
        const QString local = IssueTrackerService::mapRemoteStatusToLocal(
            items.first().remoteStatus, items.first().remoteStatusCategory, mapping);
        QCOMPARE(local, QStringLiteral("canceled"));
    }

    // KB-98: Nextcloud status push failed silently if GET returned an HTTP error or if the
    // response body did not contain a valid VTODO block (handleReply was called on an already-finished
    // reply, which never fired, and missing VTODO returned early without error).
    // A local status change survives syncs while the tracker still reports the status the last sync saw:
    // the tracker may not be able to express it (GitHub has no "waiting"), or sending it is still pending.
    // Once the tracker's status changes, the tracker wins; a changed status mapping applies to tasks that
    // were not edited locally.
    // Redmine reports the parent and (with include=relations) relations by issue id; GitLab merge requests
    // and GitHub pull requests name the issues they close with closing keywords.
    void testRedmineGitLabAndGitHubRelationsAreParsed() {
        const auto linkList = [](const QVariantList& links) {
            QStringList got;
            for (const QVariant& v : links) {
                const QVariantMap m = v.toMap();
                got << QStringLiteral("%1|%2|%3").arg(m.value("kind").toString(), m.value("relation").toString(), m.value("key").toString());
            }
            return got;
        };
        const QByteArray rmJson = "{\"issues\":[\n"
            "            {\"id\":10,\"subject\":\"Main\",\"status\":{\"id\":1,\"name\":\"New\"},\"project\":{\"name\":\"Web\",\"identifier\":\"web\"},\n"
            "             \"parent\":{\"id\":7},\n"
            "             \"relations\":[{\"id\":1,\"issue_id\":10,\"issue_to_id\":11,\"relation_type\":\"blocks\"},\n"
            "                          {\"id\":2,\"issue_id\":12,\"issue_to_id\":10,\"relation_type\":\"blocks\"},\n"
            "                          {\"id\":3,\"issue_id\":10,\"issue_to_id\":40,\"relation_type\":\"relates\"}]},\n"
            "            {\"id\":11,\"subject\":\"Other\",\"status\":{\"id\":1,\"name\":\"New\"},\"project\":{\"name\":\"Ops\",\"identifier\":\"ops\"}},\n"
            "            {\"id\":12,\"subject\":\"Third\",\"status\":{\"id\":1,\"name\":\"New\"},\"project\":{\"name\":\"Web\",\"identifier\":\"web\"}}\n"
            "        ],\"total_count\":3}";
        const QVector<RemoteIssueItem> rm = IssueTrackerService::parseRedmineIssuesJson(rmJson);
        QCOMPARE(rm.size(), 3);
        QVERIFY(rm.at(0).linksFetched);
        QVERIFY(!rm.at(1).linksFetched);  // no "relations" field: stored links are kept
        QCOMPARE(linkList(rm.at(0).links), (QStringList{
            QStringLiteral("parent||RM#web#7"),
            QStringLiteral("link|blocks|RM#ops#11"),         // key of the issue in this response
            QStringLiteral("link|is blocked by|RM#web#12"),  // seen from the other side
            QStringLiteral("link|relates to|RM#web#40")}));  // not in the response: this issue's project

        const QByteArray mrJson = "[{\"iid\":5,\"title\":\"Fix login, closes #12\",\"state\":\"opened\",\n"
            "            \"description\":\"Also fixes grp/other#3 and #4.\\nResolves: https://gitlab.example.invalid/grp/third/-/issues/9\\nSee #77 (not closed).\",\n"
            "            \"web_url\":\"https://gitlab.example.invalid/grp/proj/-/merge_requests/5\",\"labels\":[]}]";
        const QVector<RemoteIssueItem> mr = IssueTrackerService::parseGitLabMergeRequestsJson(mrJson);
        QCOMPARE(mr.size(), 1);
        QVERIFY(mr.first().linksFetched);
        QCOMPARE(linkList(mr.first().links), (QStringList{
            QStringLiteral("link|closes|GL#grp/proj#12"), QStringLiteral("link|closes|GL#grp/other#3"),
            QStringLiteral("link|closes|GL#grp/proj#4"), QStringLiteral("link|closes|GL#grp/third#9")}));
        QVERIFY(IssueTrackerService::parseGitLabIssuesJson("[{\"iid\":12,\"title\":\"Closes #1\",\"state\":\"opened\",\n"
            "            \"web_url\":\"https://gitlab.example.invalid/grp/proj/-/issues/12\",\"labels\":[]}]").first().links.isEmpty());

        const QByteArray prJson = "{\"total_count\":1,\"items\":[{\"number\":8,\"title\":\"Fixes #5\",\"state\":\"open\",\n"
            "            \"body\":\"closes owner2/lib#7, https://github.com/o/r/issues/2\",\"pull_request\":{},\n"
            "            \"repository_url\":\"https://api.github.com/repos/o/r\",\"labels\":[]}]}";
        const QVector<RemoteIssueItem> pr = IssueTrackerService::parseGitHubIssuesJson(prJson);
        QCOMPARE(pr.size(), 1);
        QVERIFY(pr.first().linksFetched);
        QCOMPARE(linkList(pr.first().links), (QStringList{
            QStringLiteral("link|closes|GH#o/r#5"), QStringLiteral("link|closes|GH#owner2/lib#7"), QStringLiteral("link|closes|GH#o/r#2")}));

        // The Redmine sync asks for relations, unless the user's query has its own include=.
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) QSKIP("Cannot bind to loopback port in restricted sandbox");
        QStringList targets;
        serveHttp(server, [&targets](const QByteArray&, const QByteArray& target, const QByteArray&) {
            targets << QString::fromUtf8(target);
            return httpResponse("200 OK", "application/json", "{\"issues\":[],\"total_count\":0,\"offset\":0,\"limit\":100}");
        });
        DatabaseManager& db = DatabaseManager::instance();
        QVERIFY(db.initialize(m_testSandbox.filePath(QStringLiteral("redmine_relations.db"))));
        TodoListEntry entry;
        entry.id = QStringLiteral("rm_rel");
        entry.name = QStringLiteral("RM");
        entry.provider = QStringLiteral("Redmine");
        entry.serverUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
        entry.apiToken = QStringLiteral("token");
        entry.statusMapping[QStringLiteral("_statuses_fetched")] = 1;
        QVERIFY(db.saveList(entry, 0));
        IssueTrackerService svc;
        svc.syncListIssues(entry);
        QTRY_VERIFY_WITH_TIMEOUT(!svc.isSyncing(), 5000);
        bool asked = false;
        for (const QString& t : targets) if (t.startsWith(QStringLiteral("/issues.json")) && t.contains(QStringLiteral("include=relations"))) asked = true;
        QVERIFY2(asked, qPrintable(targets.join(QStringLiteral(" | "))));
        db.close();
        server.close();
    }

    // Every tracker's issue type is stored: Jira / YouTrack type, Redmine tracker, GitHub issue / pull request,
    // GitLab issue type / merge request. A response without the field keeps the stored type.
    void testIssueTypesAreParsedAndStored() {
        const auto typeOf = [](const QVector<RemoteIssueItem>& items) {
            return items.isEmpty() ? QStringLiteral("<none>") : (items.first().typeFetched ? items.first().issueType : QStringLiteral("<not fetched>"));
        };
        QCOMPARE(typeOf(IssueTrackerService::parseJiraIssuesJson(
            "{\"issues\":[{\"key\":\"T-1\",\"fields\":{\"summary\":\"S\",\"status\":{\"name\":\"Open\"},\"issuetype\":{\"name\":\"Bug\"}}}]}")), QStringLiteral("Bug"));
        QCOMPARE(typeOf(IssueTrackerService::parseJiraIssuesJson(
            "{\"issues\":[{\"key\":\"T-1\",\"fields\":{\"summary\":\"S\",\"status\":{\"name\":\"Open\"}}}]}")), QStringLiteral("<not fetched>"));
        QCOMPARE(typeOf(IssueTrackerService::parseYouTrackIssuesJson(
            "[{\"idReadable\":\"YT-1\",\"summary\":\"S\",\"customFields\":[{\"name\":\"Type\",\"value\":{\"name\":\"Feature\"}},"
            "{\"name\":\"State\",\"value\":{\"name\":\"Open\"}}]}]")), QStringLiteral("Feature"));
        QCOMPARE(typeOf(IssueTrackerService::parseRedmineIssuesJson(
            "{\"issues\":[{\"id\":3,\"subject\":\"S\",\"tracker\":{\"id\":1,\"name\":\"Support\"},\"status\":{\"id\":1,\"name\":\"New\"},"
            "\"project\":{\"name\":\"Web\",\"identifier\":\"web\"}}],\"total_count\":1}")), QStringLiteral("Support"));
        QCOMPARE(typeOf(IssueTrackerService::parseGitHubIssuesJson(
            "{\"total_count\":1,\"items\":[{\"number\":4,\"title\":\"S\",\"state\":\"open\",\"repository_url\":\"https://api.github.com/repos/o/r\",\"labels\":[]}]}")),
            QStringLiteral("Issue"));
        QCOMPARE(typeOf(IssueTrackerService::parseGitHubIssuesJson(
            "{\"total_count\":1,\"items\":[{\"number\":5,\"title\":\"S\",\"state\":\"open\",\"pull_request\":{},\"repository_url\":\"https://api.github.com/repos/o/r\",\"labels\":[]}]}")),
            QStringLiteral("Pull request"));
        QCOMPARE(typeOf(IssueTrackerService::parseGitLabIssuesJson(
            "[{\"iid\":6,\"title\":\"S\",\"state\":\"opened\",\"issue_type\":\"test_case\",\"web_url\":\"https://gitlab.example.invalid/g/p/-/issues/6\",\"labels\":[]}]")),
            QStringLiteral("Test case"));
        QCOMPARE(typeOf(IssueTrackerService::parseGitLabIssuesJson(
            "[{\"iid\":7,\"title\":\"S\",\"state\":\"opened\",\"web_url\":\"https://gitlab.example.invalid/g/p/-/issues/7\",\"labels\":[]}]")),
            QStringLiteral("Issue"));
        QCOMPARE(typeOf(IssueTrackerService::parseGitLabMergeRequestsJson(
            "[{\"iid\":8,\"title\":\"S\",\"state\":\"opened\",\"web_url\":\"https://gitlab.example.invalid/g/p/-/merge_requests/8\",\"labels\":[]}]")),
            QStringLiteral("Merge request"));

        DatabaseManager& db = DatabaseManager::instance();
        QVERIFY(db.initialize(m_testSandbox.filePath(QStringLiteral("issue_types.db"))));
        TodoListEntry entry;
        entry.id = QStringLiteral("types_jira");
        entry.name = QStringLiteral("Types");
        entry.provider = QStringLiteral("Jira");
        QVERIFY(db.saveList(entry, 0));
        IssueTrackerService svc;
        svc.processSyncedItems(entry, IssueTrackerService::parseJiraIssuesJson(
            "{\"issues\":[{\"key\":\"T-1\",\"fields\":{\"summary\":\"S\",\"status\":{\"name\":\"Open\"},\"issuetype\":{\"name\":\"Story\"}}}]}"),
            QStringLiteral("Jira"), false, false, false);
        QCOMPARE(db.loadTasks(entry.id, false).value(0).issueType(), QStringLiteral("Story"));
        svc.processSyncedItems(entry, IssueTrackerService::parseJiraIssuesJson(
            "{\"issues\":[{\"key\":\"T-1\",\"fields\":{\"summary\":\"S\",\"status\":{\"name\":\"Open\"}}}]}"),
            QStringLiteral("Jira"), false, false, false);
        QCOMPARE(db.loadTasks(entry.id, false).value(0).issueType(), QStringLiteral("Story"));
        db.close();
    }

    // Title and priority edits: the tracker title is taken from the task text, the priority through the list's
    // mapping (or the default scale), and each tracker gets its own request.
    void testTitleAndPriorityEditsBuildTrackerRequests() {
        using S = IssueTrackerService;
        QCOMPARE(S::remoteTitleFromDescription(QStringLiteral("HQD-1 Fix billing +hqd @in_progress"), QStringLiteral("HQD-1")), QStringLiteral("Fix billing"));
        QCOMPARE(S::remoteTitleFromDescription(QStringLiteral("(A) 2026-01-02 HQD-1 Fix billing due:2026-02-01"), QStringLiteral("HQD-1")), QStringLiteral("Fix billing"));
        QCOMPARE(S::remoteTitleFromDescription(QStringLiteral("[DRAFT MR] MR!5 Fix C+ parser +proj @draft"), QStringLiteral("MR!grp/proj!5")), QStringLiteral("Fix C+ parser"));
        QCOMPARE(S::remoteTitleFromDescription(QStringLiteral("GL#12 Login broken +proj +bug @opened"), QStringLiteral("GL#grp/proj#12")), QStringLiteral("Login broken"));
        QCOMPARE(S::remoteTitleFromDescription(QStringLiteral("TD#6Xab Buy milk @open"), QStringLiteral("TD#6Xab")), QStringLiteral("Buy milk"));
        QCOMPARE(S::remoteTitleFromDescription(QStringLiteral("Plain local task"), QString()), QStringLiteral("Plain local task"));

        TodoListEntry jira;
        jira.id = QStringLiteral("j");
        jira.provider = QStringLiteral("Jira");
        jira.serverUrl = QStringLiteral("https://jira.example.invalid");
        QCOMPARE(S::remotePriorityFor(jira, QStringLiteral("A")), QStringLiteral("Highest"));
        QCOMPARE(S::remotePriorityFor(jira, QStringLiteral("none")), QString());
        jira.priorityMapping = QVariantMap{{QStringLiteral("Blocker"), QStringLiteral("A")}, {QStringLiteral("Major"), QStringLiteral("B")}};
        QCOMPARE(S::remotePriorityFor(jira, QStringLiteral("B")), QStringLiteral("Major"));
        QCOMPARE(S::remotePriorityFor(jira, QStringLiteral("D")), QString());
        TodoListEntry todoist;
        todoist.provider = QStringLiteral("Todoist");
        QCOMPARE(S::remotePriorityFor(todoist, QStringLiteral("A")), QStringLiteral("4"));
        QCOMPARE(S::remotePriorityFor(todoist, QStringLiteral("none")), QStringLiteral("1"));
        QCOMPARE(S::remotePriorityFor(todoist, QStringLiteral("D")), QString());  // parsed back as none: not sent
        todoist.priorityMapping = QVariantMap{{QStringLiteral("Priority 4"), QStringLiteral("B")}};
        QCOMPARE(S::remotePriorityFor(todoist, QStringLiteral("B")), QStringLiteral("4"));
        TodoListEntry nextcloud;
        nextcloud.provider = QStringLiteral("Nextcloud");
        QCOMPARE(S::remotePriorityFor(nextcloud, QStringLiteral("B")), QStringLiteral("5"));
        TodoListEntry github;
        github.provider = QStringLiteral("GitHub");
        QVERIFY(!S::canSendPriority(github, QStringLiteral("A")));
        QVERIFY(S::canSendTitle(github));

        const auto req = [](const TodoListEntry& e, const QString& key, const char* kind, const QString& value) {
            const S::FieldUpdateRequest r = S::buildFieldUpdateRequest(e, key, QString::fromLatin1(kind), value);
            return r.valid ? QStringLiteral("%1 %2 %3").arg(QString::fromLatin1(r.method), r.url.toString(), QString::fromUtf8(r.body)) : QStringLiteral("<none>");
        };
        QCOMPARE(req(jira, QStringLiteral("HQD-1"), "title", QStringLiteral("New")),
                 QStringLiteral("PUT https://jira.example.invalid/rest/api/2/issue/HQD-1 {\"fields\":{\"summary\":\"New\"}}"));
        QCOMPARE(req(jira, QStringLiteral("HQD-1"), "priority", QStringLiteral("A")),
                 QStringLiteral("PUT https://jira.example.invalid/rest/api/2/issue/HQD-1 {\"fields\":{\"priority\":{\"name\":\"Blocker\"}}}"));
        TodoListEntry yt;
        yt.provider = QStringLiteral("YouTrack");
        yt.serverUrl = QStringLiteral("https://yt.example.invalid");
        QCOMPARE(req(yt, QStringLiteral("YT-3"), "title", QStringLiteral("New")),
                 QStringLiteral("POST https://yt.example.invalid/api/issues/YT-3?fields=id {\"summary\":\"New\"}"));
        QCOMPARE(req(yt, QStringLiteral("YT-3"), "priority", QStringLiteral("B")),
                 QStringLiteral("POST https://yt.example.invalid/api/commands {\"issues\":[{\"idReadable\":\"YT-3\"}],\"query\":\"Priority {Major}\"}"));
        github.serverUrl = QStringLiteral("https://github.com");
        QCOMPARE(req(github, QStringLiteral("PR#o/r#8"), "title", QStringLiteral("New")),
                 QStringLiteral("PATCH https://api.github.com/repos/o/r/issues/8 {\"title\":\"New\"}"));
        QCOMPARE(req(github, QStringLiteral("GH#o/r#8"), "priority", QStringLiteral("A")), QStringLiteral("<none>"));
        TodoListEntry gitlab;
        gitlab.provider = QStringLiteral("GitLab");
        gitlab.serverUrl = QStringLiteral("https://gitlab.example.invalid");
        QCOMPARE(req(gitlab, QStringLiteral("MR!grp/proj!5"), "title", QStringLiteral("New")),
                 QStringLiteral("PUT https://gitlab.example.invalid/api/v4/projects/grp%2Fproj/merge_requests/5 {\"title\":\"New\"}"));
        QCOMPARE(req(gitlab, QStringLiteral("GL#grp/proj#12"), "title", QStringLiteral("New")),
                 QStringLiteral("PUT https://gitlab.example.invalid/api/v4/projects/grp%2Fproj/issues/12 {\"title\":\"New\"}"));
        TodoListEntry redmine;
        redmine.provider = QStringLiteral("Redmine");
        redmine.serverUrl = QStringLiteral("https://rm.example.invalid");
        QCOMPARE(req(redmine, QStringLiteral("RM#web#7"), "title", QStringLiteral("New")),
                 QStringLiteral("PUT https://rm.example.invalid/issues/7.json {\"issue\":{\"subject\":\"New\"}}"));
        QCOMPARE(req(todoist, QStringLiteral("TD#6Xab"), "priority", QStringLiteral("B")),
                 QStringLiteral("POST https://api.todoist.com/api/v1/tasks/6Xab {\"priority\":4}"));

        const QString ics = QStringLiteral("BEGIN:VCALENDAR\r\nBEGIN:VTODO\r\nUID:x\r\nSUMMARY:Old\r\nBEGIN:VALARM\r\nSUMMARY:Alarm\r\nEND:VALARM\r\nEND:VTODO\r\nEND:VCALENDAR\r\n");
        QCOMPARE(S::replaceVTodoProperty(ics, QStringLiteral("SUMMARY"), QStringLiteral("SUMMARY:New")),
                 QStringLiteral("BEGIN:VCALENDAR\r\nBEGIN:VTODO\r\nUID:x\r\nSUMMARY:New\r\nBEGIN:VALARM\r\nSUMMARY:Alarm\r\nEND:VALARM\r\nEND:VTODO\r\nEND:VCALENDAR\r\n"));
        QCOMPARE(S::replaceVTodoProperty(QStringLiteral("BEGIN:VTODO\r\nUID:x\r\nEND:VTODO\r\n"), QStringLiteral("PRIORITY"), QStringLiteral("PRIORITY:5")),
                 QStringLiteral("BEGIN:VTODO\r\nUID:x\r\nPRIORITY:5\r\nEND:VTODO\r\n"));
        QCOMPARE(S::replaceVTodoProperty(QStringLiteral("no calendar"), QStringLiteral("SUMMARY"), QStringLiteral("SUMMARY:x")), QString());
    }

    // Redmine takes a priority id: the sync learns the server's ids, and a priority edit is sent only
    // for a priority whose id is known.
    void testRedminePriorityEditsUseLearnedIds() {
        using S = IssueTrackerService;
        TodoListEntry rm;
        rm.provider = QStringLiteral("Redmine");
        rm.serverUrl = QStringLiteral("https://rm.example.invalid");
        const auto req = [](const TodoListEntry& e, const QString& value) {
            const S::FieldUpdateRequest r = S::buildFieldUpdateRequest(e, QStringLiteral("RM#web#42"), QStringLiteral("priority"), value);
            return r.method.isEmpty() ? QStringLiteral("<none>")
                                      : QString::fromLatin1(r.method) + QLatin1Char(' ') + r.url.toString() + QLatin1Char(' ') + QString::fromUtf8(r.body);
        };
        QCOMPARE(req(rm, QStringLiteral("B")), QStringLiteral("<none>"));  // no ids learned yet
        QVERIFY(!S::canSendPriority(rm, QStringLiteral("B")));

        const QString prefix = QString::fromLatin1(S::RedminePriorityIdPrefix);
        rm.statusMapping = {{prefix + QStringLiteral("Low"), 1}, {prefix + QStringLiteral("Normal"), 2}, {prefix + QStringLiteral("High"), 3},
                            {prefix + QStringLiteral("Urgent"), 4}, {prefix + QStringLiteral("Immediate"), 5},
                            {QStringLiteral("_id_New"), 1}, {QStringLiteral("New"), QStringLiteral("todo")}};
        // Without a priority mapping, names are read as the sync reads them (High and Urgent are both B:
        // the lower id wins; Immediate is not a name the sync knows, so nothing is A).
        QCOMPARE(S::remotePriorityFor(rm, QStringLiteral("B")), QStringLiteral("High"));
        QCOMPARE(S::remotePriorityFor(rm, QStringLiteral("C")), QStringLiteral("Normal"));
        QCOMPARE(S::remotePriorityFor(rm, QStringLiteral("D")), QStringLiteral("Low"));
        QCOMPARE(S::remotePriorityFor(rm, QStringLiteral("A")), QString());
        QCOMPARE(S::remotePriorityFor(rm, QStringLiteral("none")), QString());  // Redmine issues always have one
        QCOMPARE(req(rm, QStringLiteral("B")), QStringLiteral("PUT https://rm.example.invalid/issues/42.json {\"issue\":{\"priority_id\":3}}"));
        QCOMPARE(req(rm, QStringLiteral("D")), QStringLiteral("PUT https://rm.example.invalid/issues/42.json {\"issue\":{\"priority_id\":1}}"));
        QCOMPARE(req(rm, QStringLiteral("none")), QStringLiteral("<none>"));
        QVERIFY(S::canSendPriority(rm, QStringLiteral("C")));

        // The list's priority mapping decides when there is one.
        rm.priorityMapping = {{QStringLiteral("Immediate"), QStringLiteral("A")}, {QStringLiteral("Urgent"), QStringLiteral("B")},
                              {QStringLiteral("Critical"), QStringLiteral("C")}};
        QCOMPARE(req(rm, QStringLiteral("A")), QStringLiteral("PUT https://rm.example.invalid/issues/42.json {\"issue\":{\"priority_id\":5}}"));
        QCOMPARE(req(rm, QStringLiteral("B")), QStringLiteral("PUT https://rm.example.invalid/issues/42.json {\"issue\":{\"priority_id\":4}}"));
        QCOMPARE(req(rm, QStringLiteral("C")), QStringLiteral("<none>"));  // "Critical" has no id on this server
        QVERIFY(!S::canSendPriority(rm, QStringLiteral("C")));
        // Title edits are unchanged.
        const S::FieldUpdateRequest title = S::buildFieldUpdateRequest(rm, QStringLiteral("RM#web#42"), QStringLiteral("title"), QStringLiteral("New"));
        QCOMPARE(QString::fromUtf8(title.body), QStringLiteral("{\"issue\":{\"subject\":\"New\"}}"));
    }

    // KB-121: splitting buildIssueBrowserUrl per provider made the GitHub and GitLab helpers return an
    // empty URL when no issue URL can be built, so unkeyed tasks in those lists (e.g. a task added
    // locally to a github.com list) no longer fall back to the link written in the task description.
    void testBrowserUrlFallsBackToDescriptionLinkForUnkeyedGitHubAndGitLabTasks() {
        const QString description = QStringLiteral("Read https://example.org/spec/page for details");
        for (const QString& provider : {QStringLiteral("GitHub"), QStringLiteral("GitLab")}) {
            TodoListEntry entry;
            entry.provider = provider;
            const QUrl url = IssueTrackerService::buildIssueBrowserUrl(entry, QString(), description);
            QVERIFY2(url == QUrl(QStringLiteral("https://example.org/spec/page")),
                     qPrintable(provider + QStringLiteral(": ") + url.toString()));
        }
    }
};

QTEST_MAIN(TestTrackerParsers)
#include "tst_tracker_parsers.moc"
