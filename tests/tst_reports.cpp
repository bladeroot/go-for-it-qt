// Analytics, billing exports (CSV, PDF) and the activity heatmap.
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

class TestReports : public QObject {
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

    void testAnalyticsAndBilling() {
        // Tag extraction tests
        const QString sample = QStringLiteral("Implement billing report +Analytics +GoForIt @office @urgent priority:high");
        const QStringList projs = AnalyticsService::extractProjects(sample);
        QCOMPARE(projs.size(), 2);
        QVERIFY(projs.contains(QStringLiteral("Analytics")));
        QVERIFY(projs.contains(QStringLiteral("GoForIt")));

        const QStringList ctxs = AnalyticsService::extractContexts(sample);
        QCOMPARE(ctxs.size(), 2);
        QVERIFY(ctxs.contains(QStringLiteral("office")));
        QVERIFY(ctxs.contains(QStringLiteral("urgent")));

        // Duration formatting
        QCOMPARE(AnalyticsService::formatDuration(0), QStringLiteral("0m"));
        QCOMPARE(AnalyticsService::formatDuration(1500), QStringLiteral("25m"));
        QCOMPARE(AnalyticsService::formatDuration(3660), QStringLiteral("1h 01m"));
        QCOMPARE(AnalyticsService::formatDuration(7200), QStringLiteral("2h 00m"));

        // Temporary Database for Activity Logs
        const QString testDbPath = m_testSandbox.filePath(QStringLiteral("gofi_analytics_test.db"));
        QFile::remove(testDbPath);
        DatabaseManager& db = DatabaseManager::instance();
        db.initialize(testDbPath);

        const QDateTime now = QDateTime::currentDateTimeUtc();
        // Insert 2 sessions: 1 completed pomodoro (1500s) + 1 short session (600s)
        const qint64 id1 = db.insertActivityLog(
            QStringLiteral("list-1"), QStringLiteral("Work"), 101, QStringLiteral("PR#1"),
            QStringLiteral("Feature A +ProjectX @coding"), now.addSecs(-7200), 1500, now.addSecs(-5700), false, true
        );
        QVERIFY(id1 > 0);

        const qint64 id2 = db.insertActivityLog(
            QStringLiteral("list-1"), QStringLiteral("Work"), 102, QStringLiteral("GH#2"),
            QStringLiteral("Bugfix B +ProjectY @testing"), now.addSecs(-3600), 600, now.addSecs(-3000), false, false
        );
        QVERIFY(id2 > 0);

        // Load records
        const QVector<ActivityRecord> logs = db.loadActivityLogs();
        QVERIFY(logs.size() >= 2);

        AnalyticsService analytics;
        const QVariantMap stats = analytics.getProductivityStats(QStringLiteral("all"));
        QCOMPARE(stats.value(QStringLiteral("totalSessions")).toInt(), 2);
        QCOMPARE(stats.value(QStringLiteral("totalSeconds")).toULongLong(), 2100ULL);
        QCOMPARE(stats.value(QStringLiteral("completedPomodoros")).toInt(), 1);

        const QVariantList pBreakdown = stats.value(QStringLiteral("projectBreakdown")).toList();
        QCOMPARE(pBreakdown.size(), 2);

        // Heatmap
        const QVariantList heatmap = analytics.getActivityHeatmap(14);
        const QDate today = QDate::currentDate();
        const QDate nominalStart = today.addDays(-13);
        const QDate startDate = nominalStart.addDays(-(nominalStart.dayOfWeek() - 1));
        const int expectedDays = static_cast<int>(startDate.daysTo(today)) + 1;
        QCOMPARE(heatmap.size(), expectedDays);
        QCOMPARE(heatmap.first().toMap().value(QStringLiteral("dayOfWeek")).toInt(), 1);
        QCOMPARE(heatmap.last().toMap().value(QStringLiteral("date")).toString(), today.toString(Qt::ISODate));

        // CSV Export
        const QString csvPath = m_testSandbox.filePath(QStringLiteral("test_billing.csv"));
        QFile::remove(csvPath);
        QVERIFY(analytics.exportBillingCsv(csvPath, QStringLiteral("all")));
        QVERIFY(QFile::exists(csvPath));
        {
            QFile f(csvPath);
            QVERIFY(f.open(QIODevice::ReadOnly | QIODevice::Text));
            const QString content = QString::fromUtf8(f.readAll());
            QVERIFY(content.contains(QStringLiteral("Feature A")));
            QVERIFY(content.contains(QStringLiteral("ProjectX")));
            QVERIFY(content.contains(QStringLiteral("TOTAL SUMMARY")));
        }
        QFile::remove(csvPath);

        // PDF Export
        const QString pdfPath = m_testSandbox.filePath(QStringLiteral("test_billing.pdf"));
        QFile::remove(pdfPath);
        QVERIFY(analytics.exportBillingPdf(pdfPath, QStringLiteral("all")));
        QVERIFY(QFile::exists(pdfPath));
        QVERIFY(QFileInfo(pdfPath).size() > 500);
        QFile::remove(pdfPath);
        QFile::remove(testDbPath);
    }

    void testSafeUriSchemeAndCsvSanitization() {
        // 1. TxtTask URL scheme whitelist
        const TxtTask taskFile = TxtTask::fromSimpleTxt(QStringLiteral("file:///etc/passwd smb://share/dir ssh://server/path"), false, false);
        for (const TxtPart& p : taskFile.parts()) {
            QVERIFY(p.type != TxtPartType::Uri);
        }

        const TxtTask taskSafe = TxtTask::fromSimpleTxt(QStringLiteral("Visit http://example.com and https://secure.com or mailto:user@mail.com"), false, false);
        int uriCount = 0;
        for (const TxtPart& p : taskSafe.parts()) {
            if (p.type == TxtPartType::Uri) {
                uriCount++;
            }
        }
        QCOMPARE(uriCount, 3);

        // 2. CSV formula injection sanitization
        const QString testCsv = m_testSandbox.filePath(QStringLiteral("formula_test.csv"));
        QFile::remove(testCsv);

        const QString testDb = m_testSandbox.filePath(QStringLiteral("analytics_test.db"));
        QFile::remove(testDb);

        DatabaseManager& db = DatabaseManager::instance();
        QVERIFY(db.initialize(testDb));

        TodoListEntry entry;
        entry.id = QStringLiteral("csv_list");
        entry.name = QStringLiteral("=CmdList");
        QVERIFY(db.saveList(entry, 0));

        db.insertActivityLog(
            entry.id,
            entry.name,
            -1,
            QStringLiteral("KEY-1"),
            QStringLiteral("=SUM(1+1) dangerous task"),
            QDateTime::currentDateTimeUtc().addSecs(-3600),
            3600,
            QDateTime::currentDateTimeUtc(),
            false,
            true
        );

        AnalyticsService analytics;
        QVERIFY(analytics.exportBillingCsv(testCsv, QStringLiteral("all"), entry.id));

        QFile csvFile(testCsv);
        QVERIFY(csvFile.open(QIODevice::ReadOnly | QIODevice::Text));
        const QString csvContent = QString::fromUtf8(csvFile.readAll());
        csvFile.close();

        QVERIFY(csvContent.contains(QStringLiteral("\"'=SUM(1+1) dangerous task\"")));
        QVERIFY(csvContent.contains(QStringLiteral("\"'=CmdList\"")));

        // 3. ActivityLog::logTaskInFile CSV formula injection sanitization
        const QString actCsv = m_testSandbox.filePath(QStringLiteral("act_formula_test.csv"));
        QFile::remove(actCsv);
        QVERIFY(ActivityLog::logTaskInFile(actCsv, QStringLiteral("+DangerousList"), QStringLiteral("@SUM(1+1)"), QDateTime::currentDateTimeUtc(), 60, QDateTime::currentDateTimeUtc()));
        QFile actCsvFile(actCsv);
        QVERIFY(actCsvFile.open(QIODevice::ReadOnly | QIODevice::Text));
        const QString actCsvContent = QString::fromUtf8(actCsvFile.readAll());
        actCsvFile.close();
        QVERIFY(actCsvContent.contains(QStringLiteral("\"'+DangerousList\"")));
        QVERIFY(actCsvContent.contains(QStringLiteral("\"'@SUM(1+1)\"")));
        QFile::remove(actCsv);

        db.close();
        QFile::remove(testCsv);
        QFile::remove(testDb);
    }

    // KB-30: billing exports contain task names, tracked time and list/client names. The
    // TUI writes them to predictable world-writable paths (/tmp/billing-<period>.csv|pdf,
    // /tmp/billing-report.csv|pdf) and AnalyticsService creates the files with the default
    // umask, so on a typical 022 umask any local user can read the report.
    void testBillingExportFilesAreOwnerOnly() {
        AppController ctrl(QString(), m_testSandbox.filePath(QStringLiteral("kb30_billing.db")));
        const QString listId = ctrl.listManager()->addList(QStringLiteral("KB30 Client"));
        ctrl.selectListById(listId);

        const mode_t oldMask = ::umask(022);
        const QString csvPath = m_testSandbox.filePath(QStringLiteral("kb30-billing.csv"));
        const QString pdfPath = m_testSandbox.filePath(QStringLiteral("kb30-billing.pdf"));
        QFile::remove(csvPath);
        QFile::remove(pdfPath);
        const bool csvOk = ctrl.analytics()->exportBillingCsv(csvPath, QStringLiteral("all"), listId);
        const bool pdfOk = ctrl.analytics()->exportBillingPdf(pdfPath, QStringLiteral("all"), listId);
        ::umask(oldMask);

        QVERIFY(csvOk);
        QVERIFY(pdfOk);
        const QFileDevice::Permissions othersOrGroup =
            QFileDevice::ReadGroup | QFileDevice::ReadOther | QFileDevice::WriteGroup | QFileDevice::WriteOther;
        QVERIFY((QFile::permissions(csvPath) & othersOrGroup) == 0);
        QVERIFY((QFile::permissions(pdfPath) & othersOrGroup) == 0);
    }

    // KB-31: exportBillingPdf (since 27dc901) ignores a failed QFile::rename/QFile::copy
    // of the temporary PDF, deletes the temporary file and still returns true. The UI
    // and TUI then report "exported" although no report exists. Reproduced with a target
    // path that is an existing directory (also: read-only target, vanished directory).
    void testBillingPdfExportReportsFailureWhenTargetCannotBeWritten() {
        AppController ctrl(QString(), m_testSandbox.filePath(QStringLiteral("kb31_billing.db")));
        const QString listId = ctrl.listManager()->addList(QStringLiteral("KB31 Client"));
        ctrl.selectListById(listId);

        const QString dirTarget = m_testSandbox.filePath(QStringLiteral("kb31-target-is-a-dir.pdf"));
        QVERIFY(QDir().mkpath(dirTarget));

        const bool csvOk = ctrl.analytics()->exportBillingCsv(dirTarget, QStringLiteral("all"), listId);
        QVERIFY(!csvOk);   // CSV export already reports this failure correctly

        const bool pdfOk = ctrl.analytics()->exportBillingPdf(dirTarget, QStringLiteral("all"), listId);
        QVERIFY(QFileInfo(dirTarget).isDir());   // nothing was written over the directory
        QVERIFY(!pdfOk);
    }

    // KB-34: the per-list activity log CSV (TodoListEntry::activityLogPath, written on
    // every timer stop by ActivityLog::logTaskInFile) holds the same data as the billing
    // reports fixed in KB-30 (list name, task description, tracked time, timestamps) but
    // is still created with the process umask, i.e. 0644 / world-readable.
    void testActivityLogCsvIsOwnerOnly() {
        const QString logPath = m_testSandbox.filePath(QStringLiteral("kb34/activity.csv"));
        QFile::remove(logPath);
        const mode_t oldMask = ::umask(022);
        const QDateTime stop = QDateTime::currentDateTimeUtc();
        const bool ok = ActivityLog::logTaskInFile(logPath, QStringLiteral("KB34 Client"),
                                                   QStringLiteral("Confidential task"),
                                                   stop.addSecs(-60), 60, stop);
        ::umask(oldMask);
        QVERIFY(ok);
        const QFileDevice::Permissions othersOrGroup =
            QFileDevice::ReadGroup | QFileDevice::ReadOther | QFileDevice::WriteGroup | QFileDevice::WriteOther;
        QVERIFY((QFile::permissions(logPath) & othersOrGroup) == 0);
    }

    // KB-36: AnalyticsService::getProductivityStats aggregates the task breakdown by
    // remoteKey, or by description when there is no key, ignoring the list. In an all-lists
    // report (listId empty: "All Lists" view, TUI dashboard without a selected list),
    // identically named tasks of different lists/clients ("Code review" for client A and B)
    // or identical keys from two trackers ("PROJ-1") collapse into one row that carries the
    // list name of whichever record came last. The billing CSV/PDF then bills the summed
    // time to a single client.
    void testBillingBreakdownKeepsTasksOfDifferentListsApart() {
        DatabaseManager& db = DatabaseManager::instance();
        QVERIFY(db.initialize(m_testSandbox.filePath(QStringLiteral("kb36_breakdown.db"))));
        ActivityLog log;
        const QDateTime t0 = QDateTime::currentDateTimeUtc().addSecs(-7200);
        QVERIFY(log.logTask(QStringLiteral("kb36_a"), QStringLiteral("Client A"), -1, QString(),
                            QStringLiteral("Code review"), t0, 1800, t0.addSecs(1800)) >= 0);
        QVERIFY(log.logTask(QStringLiteral("kb36_b"), QStringLiteral("Client B"), -1, QString(),
                            QStringLiteral("Code review"), t0.addSecs(3600), 600, t0.addSecs(4200)) >= 0);

        AnalyticsService analytics;
        const QVariantList rows = analytics.getProductivityStats(QStringLiteral("all"), QString())
                                      .value(QStringLiteral("taskBreakdown")).toList();
        QSet<QString> lists;
        for (const QVariant& r : rows) lists.insert(r.toMap().value(QStringLiteral("listName")).toString());

        QCOMPARE(rows.size(), 2);
        QVERIFY(lists.contains(QStringLiteral("Client A")) && lists.contains(QStringLiteral("Client B")));
    }

    // KB-81: DashboardView draws the activity heatmap as columns of 7 consecutive entries from
    // getActivityHeatmap(91, ...) and labels rows 0, 2 and 4 as "Mon", "Wed" and "Fri". But
    // getActivityHeatmap starts at today - 90 days, whatever weekday that is, so the rows only
    // match the labels when that day happens to be a Monday (1 day in 7). On the other days every
    // square sits next to the wrong weekday label. (The labels are also not translatable.)
    void testHeatmapColumnsStartOnMonday() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb81.db"));
        QFile::remove(dbPath);
        QVERIFY(DatabaseManager::instance().initialize(dbPath));
        AnalyticsService analytics;
        const QVariantList heat = analytics.getActivityHeatmap(91, QStringLiteral("__ALL__"));
        QVERIFY(!heat.isEmpty());
        const int firstDow = heat.first().toMap().value(QStringLiteral("dayOfWeek")).toInt();
        QCOMPARE(firstDow, 1);
        bool aligned = true;
        for (int i = 0; i < heat.size(); ++i) {
            if (heat.at(i).toMap().value(QStringLiteral("dayOfWeek")).toInt() != (i % 7) + 1) {
                aligned = false;
                break;
            }
        }
        QVERIFY2(aligned, qPrintable(QStringLiteral("first day of week = %1").arg(firstDow)));
        DatabaseManager::instance().close();
        QFile::remove(dbPath);
    }

    // KB-99: getActivityHeatmap shifted start date to Monday but kept a rigid loop of numDays,
    // which truncated recent days when daysBack was not a multiple of 7 (e.g. 365 days ended
    // several days before today) or produced future days up to Sunday when it was a multiple of 7.
    void testActivityHeatmapRangeAndBoundaryAlignment() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb99.db"));
        QFile::remove(dbPath);
        QVERIFY(DatabaseManager::instance().initialize(dbPath));
        AnalyticsService analytics;
        const QDate today = QDate::currentDate();

        for (int daysBack : {7, 10, 14, 28, 91, 365}) {
            const QVariantList heat = analytics.getActivityHeatmap(daysBack, QStringLiteral("__ALL__"));
            QVERIFY(!heat.isEmpty());
            // First entry must be Monday
            const int firstDow = heat.first().toMap().value(QStringLiteral("dayOfWeek")).toInt();
            QCOMPARE(firstDow, 1);
            // Last entry must be today
            const QString lastDateStr = heat.last().toMap().value(QStringLiteral("date")).toString();
            QCOMPARE(lastDateStr, today.toString(Qt::ISODate));
            // All entries must be <= today (no future days)
            // And days must be strictly consecutive
            QDate prevDate = QDate::fromString(heat.first().toMap().value(QStringLiteral("date")).toString(), Qt::ISODate);
            for (int i = 1; i < heat.size(); ++i) {
                const QDate curDate = QDate::fromString(heat.at(i).toMap().value(QStringLiteral("date")).toString(), Qt::ISODate);
                QCOMPARE(curDate, prevDate.addDays(1));
                QVERIFY(curDate <= today);
                QCOMPARE(heat.at(i).toMap().value(QStringLiteral("dayOfWeek")).toInt(), (i % 7) + 1);
                prevDate = curDate;
            }
        }
        DatabaseManager::instance().close();
        QFile::remove(dbPath);
    }

    // KB-116: AnalyticsService::exportBillingPdf did not HTML-escape project names, causing
    // projects with angle brackets like "+Security<Core>" to be treated as HTML markup and
    // stripped from the document.
    void testPdfReportEscapesProjectNames() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb116_pdf.db"));
        QFile::remove(dbPath);
        AppController ctrl(QString(), dbPath);
        const QString list = ctrl.listManager()->addList(QStringLiteral("KB116"));
        ctrl.selectListById(list);

        const QDateTime now = QDateTime::currentDateTimeUtc();
        QVERIFY(DatabaseManager::instance().insertActivityLog(list, QStringLiteral("KB116"), -1, QString(),
                QStringLiteral("Refactor kernel +Security<Core>"), now.addSecs(-3600), 3600, now, false, false) > 0);

        const QString pdfPath = m_testSandbox.filePath(QStringLiteral("kb116_billing.pdf"));
        QFile::remove(pdfPath);
        QVERIFY(ctrl.analytics()->exportBillingPdf(pdfPath, QStringLiteral("all"), list));
        QVERIFY(QFile::exists(pdfPath));

        // In QPdfWriter output, text strings from QTextDocument appear in the rendered document.
        // If "+Security<Core>" was not HTML-escaped, "<Core>" is parsed as an HTML tag and omitted entirely.
        const QString pdftotext = QStandardPaths::findExecutable(QStringLiteral("pdftotext"));
        QVERIFY2(!pdftotext.isEmpty(), "pdftotext (poppler-utils) is required to inspect the generated PDF");
        QProcess pdfProc;
        pdfProc.start(pdftotext, {pdfPath, QStringLiteral("-")});
        QVERIFY(pdfProc.waitForFinished(10000));
        QCOMPARE(pdfProc.exitCode(), 0);
        const QString pdfText = QString::fromUtf8(pdfProc.readAllStandardOutput());
        QFile::remove(pdfPath);
        // KB-119: the task description row ("Refactor kernel +Security<Core>") is escaped independently,
        // so the project-distribution row must contribute the second occurrence.
        QVERIFY2(pdfText.count(QStringLiteral("+Security<Core>")) == 2,
                 qPrintable(QStringLiteral("Project name with angle brackets was stripped from the generated PDF: %1").arg(pdfText)));

        DatabaseManager::instance().close();
        QFile::remove(dbPath);
    }
};

QTEST_MAIN(TestReports)
#include "tst_reports.moc"
