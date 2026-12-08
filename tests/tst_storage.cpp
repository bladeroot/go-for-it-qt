// Database schema, migrations, backup, import and relocation.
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

class TestStorage : public QObject {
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

    // exportDatabaseBackup replaced an existing backup by removing it and then renaming the temporary
    // copy, so a crash or I/O error in between left no backup at all. It now uses one rename(2). The
    // crash window itself cannot be hit deterministically here; this checks the replacement result
    // and that a failed replacement keeps the old backup and leaves no temporary file behind.
    void testBackupExportReplacesExistingBackup() {
        const QString dir = m_testSandbox.filePath(QStringLiteral("backup_replace"));
        QVERIFY(QDir().mkpath(dir));
        const QString testDb = dir + QStringLiteral("/live.db");
        const QString backup = dir + QStringLiteral("/backup.db");
        QFile::remove(testDb);
        QFile::remove(backup);

        DatabaseManager& db = DatabaseManager::instance();
        QVERIFY(db.initialize(testDb));
        TodoListEntry entry;
        entry.id = QStringLiteral("backup_list");
        entry.name = QStringLiteral("Backup List");
        QVERIFY(db.saveList(entry, 0));

        {
            QFile old(backup);
            QVERIFY(old.open(QIODevice::WriteOnly));
            old.write("OLD BACKUP");
        }
        QVERIFY(db.exportDatabaseBackup(backup));
        {
            QFile f(backup);
            QVERIFY(f.open(QIODevice::ReadOnly));
            QVERIFY(f.read(16).startsWith("SQLite format 3"));
        }
        const QFile::Permissions perms = QFile::permissions(backup);
        QVERIFY(perms & QFile::ReadOwner);
        QVERIFY(!(perms & QFile::ReadGroup));
        QVERIFY(!(perms & QFile::ReadOther));

        // The destination is a non-empty directory: the replacement fails and must not delete it.
        const QString blocked = dir + QStringLiteral("/blocked.db");
        QVERIFY(QDir().mkpath(blocked + QStringLiteral("/keep")));
        QVERIFY(!db.exportDatabaseBackup(blocked));
        QVERIFY(QFileInfo(blocked + QStringLiteral("/keep")).isDir());

        const QStringList leftovers = QDir(dir).entryList(QStringList{QStringLiteral(".*.tmp.*")},
                                                          QDir::Files | QDir::Hidden);
        QVERIFY2(leftovers.isEmpty(), qPrintable(leftovers.join(QStringLiteral(", "))));
        db.close();
    }

    void testDatabaseBackupImportSafety() {
        const QString testDb = m_testSandbox.filePath(QStringLiteral("safety_test.db"));
        QFile::remove(testDb);

        DatabaseManager& db = DatabaseManager::instance();
        QVERIFY(db.initialize(testDb));
        QVERIFY(db.isOpen());

        const QFile::Permissions perms = QFile::permissions(testDb);
        QVERIFY(perms & QFile::ReadOwner);
        QVERIFY(perms & QFile::WriteOwner);
        QVERIFY(!(perms & QFile::ReadOther));
        QVERIFY(!(perms & QFile::WriteOther));

        TodoListEntry entry;
        entry.id = QStringLiteral("list1");
        entry.name = QStringLiteral("Primary List");
        QVERIFY(db.saveList(entry, 0));

        TxtTask t1 = TxtTask::fromSimpleTxt(QStringLiteral("Task 1 to stay safe"), false, false);
        QVERIFY(db.insertTask(entry.id, t1, 0) > 0);

        TxtTask t2 = TxtTask::fromSimpleTxt(QStringLiteral("Task 2 to stay safe"), false, false);
        QVERIFY(db.insertTask(entry.id, t2, 1) > 0);

        QCOMPARE(db.countAllTasksInList(entry.id), 2);

        // 1. Export-to-self test: must fail and NOT delete live DB!
        QVERIFY(!db.exportDatabaseBackup(testDb));
        QVERIFY(QFile::exists(testDb));
        QCOMPARE(db.countAllTasksInList(entry.id), 2);

        const QString relativeSelf = QDir::current().relativeFilePath(testDb);
        QVERIFY(!db.exportDatabaseBackup(relativeSelf));
        QVERIFY(QFile::exists(testDb));
        QCOMPARE(db.countAllTasksInList(entry.id), 2);

        // 2. Import-from-self test: must fail and NOT destroy live DB!
        QVERIFY(!db.importDatabaseBackup(testDb));
        QVERIFY(QFile::exists(testDb));
        QCOMPARE(db.countAllTasksInList(entry.id), 2);

        // 3. Import non-existent file test: must fail, live DB remains
        QVERIFY(!db.importDatabaseBackup(m_testSandbox.filePath(QStringLiteral("non_existent.db"))));
        QCOMPARE(db.countAllTasksInList(entry.id), 2);

        // 4. Import arbitrary non-SQLite file test: must fail, live DB remains intact
        const QString corruptFile = m_testSandbox.filePath(QStringLiteral("corrupt.txt"));
        {
            QFile f(corruptFile);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Text));
            f.write("This is not an SQLite database!");
            f.close();
        }
        QVERIFY(!db.importDatabaseBackup(corruptFile));
        QCOMPARE(db.countAllTasksInList(entry.id), 2);

        // 5. Successful export and restore
        const QString validBackup = m_testSandbox.filePath(QStringLiteral("valid_backup.db"));
        QVERIFY(db.exportDatabaseBackup(validBackup));
        QVERIFY(QFile::exists(validBackup));

        TxtTask t3 = TxtTask::fromSimpleTxt(QStringLiteral("Task 3 added after backup"), false, false);
        QVERIFY(db.insertTask(entry.id, t3, 2) > 0);
        QCOMPARE(db.countAllTasksInList(entry.id), 3);

        QVERIFY(db.importDatabaseBackup(validBackup));
        QVERIFY(db.isOpen());
        QCOMPARE(db.countAllTasksInList(entry.id), 2);

        const QVector<TxtTask> tasks = db.loadTasks(entry.id, false);
        QCOMPARE(tasks.size(), 2);
        QCOMPARE(tasks.at(0).description(), QStringLiteral("Task 1 to stay safe"));

        db.close();
        QFile::remove(testDb);
        QFile::remove(validBackup);
        QFile::remove(corruptFile);
    }

    // ad2cf05 migrated only user_version == 0: a database stamped with any lower non-zero version
    // (an intermediate build, or a DB at today's version once CurrentSchemaVersion is raised) was
    // reported as up to date without running the missing steps, so its columns were never added.
    void testDatabaseSchemaMigratesIntermediateUserVersion() {
        const QString testDb = m_testSandbox.filePath(QStringLiteral("schema_intermediate_version.db"));
        QFile::remove(testDb);
        const QString conn = QStringLiteral("schema_intermediate_conn");
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
            db.setDatabaseName(testDb);
            QVERIFY(db.open());
            QSqlQuery q(db);
            QVERIFY(q.exec(QStringLiteral(
                "CREATE TABLE lists (id TEXT PRIMARY KEY, name TEXT NOT NULL, provider TEXT NOT NULL DEFAULT 'SQLite',"
                " sort_order INTEGER NOT NULL DEFAULT 0, activity_log_path TEXT NOT NULL DEFAULT '',"
                " add_creation_dates INTEGER NOT NULL DEFAULT 1, reminder_time INTEGER NOT NULL DEFAULT -1,"
                " custom_schedule TEXT NOT NULL DEFAULT '', jira_url TEXT NOT NULL DEFAULT '',"
                " jira_user TEXT NOT NULL DEFAULT '', jira_jql TEXT NOT NULL DEFAULT '');")));
            QVERIFY(q.exec(QStringLiteral(
                "CREATE TABLE tasks (id INTEGER PRIMARY KEY AUTOINCREMENT, list_id TEXT NOT NULL,"
                " description TEXT NOT NULL, done INTEGER NOT NULL DEFAULT 0, priority INTEGER NOT NULL DEFAULT 127,"
                " creation_date TEXT NOT NULL DEFAULT '', completion_date TEXT NOT NULL DEFAULT '',"
                " duration_seconds INTEGER NOT NULL DEFAULT 0, timer_seconds INTEGER NOT NULL DEFAULT 0,"
                " sort_order INTEGER NOT NULL DEFAULT 0, jira_key TEXT NOT NULL DEFAULT '',"
                " jira_synced_seconds INTEGER NOT NULL DEFAULT 0);")));
            QVERIFY(q.exec(QStringLiteral("INSERT INTO lists (id, name) VALUES ('l1', 'Old list');")));
            QVERIFY(q.exec(QStringLiteral("INSERT INTO tasks (list_id, description, done) VALUES ('l1', 'Finished', 1);")));
            QVERIFY(DatabaseSchema::setUserVersion(db, 4));  // versions 1..4 had no steps of their own

            QVERIFY(DatabaseSchema::createSchema(db));
            QCOMPARE(DatabaseSchema::userVersion(db), DatabaseSchema::CurrentSchemaVersion);
            QVERIFY2(q.exec(QStringLiteral("SELECT api_token, onboarding_completed, sync_status_to_remote FROM lists;")),
                     qPrintable(q.lastError().text()));
            QVERIFY2(q.exec(QStringLiteral("SELECT remote_key, server_url, server_user, remote_query FROM tasks, lists;")),
                     qPrintable(q.lastError().text()));
            QVERIFY2(q.exec(QStringLiteral("SELECT status, details, comments_json, is_viewed, links_json, worklog_synced_seconds FROM tasks WHERE done = 1;")),
                     qPrintable(q.lastError().text()));
            QVERIFY(q.next());
            QCOMPARE(q.value(0).toString(), QStringLiteral("done"));
            QVERIFY2(q.exec(QStringLiteral("SELECT is_pomodoro_completed FROM activity_log;")), qPrintable(q.lastError().text()));
            QVERIFY2(q.exec(QStringLiteral("SELECT key FROM app_settings;")), qPrintable(q.lastError().text()));

            // A database written by a newer build keeps its version and is not touched.
            QVERIFY(DatabaseSchema::setUserVersion(db, DatabaseSchema::CurrentSchemaVersion + 1));
            QVERIFY(DatabaseSchema::createSchema(db));
            QCOMPARE(DatabaseSchema::userVersion(db), DatabaseSchema::CurrentSchemaVersion + 1);
            db.close();
        }
        QSqlDatabase::removeDatabase(conn);
        QFile::remove(testDb);
    }

    // Version 8 renames the columns named after Jira (from when it was the only tracker). A version-7
    // database keeps its data under the new names, its old unique index is replaced, and the
    // pre-migration index repair still works on the old column names.
    // An older build cannot open a migrated database, so the file at its old version is kept beside it.
    void testMigrationKeepsACopyAtTheOldSchemaVersion() {
        const QString dir = m_testSandbox.filePath(QStringLiteral("schema_backup"));
        QDir(dir).removeRecursively();
        QVERIFY(QDir().mkpath(dir));
        const QString dbPath = dir + QStringLiteral("/keep.db");
        const QString backup10 = DatabaseSchema::schemaBackupPath(dbPath, 10);
        QCOMPARE(QFileInfo(backup10).fileName(), QStringLiteral("keep-schema10.db"));
        const auto dbFiles = [&dir] {  // without SQLite's -wal / -shm companions
            QStringList names = QDir(dir).entryList(QDir::Files, QDir::Name);
            names.removeIf([](const QString& n) { return n.endsWith(QLatin1String("-wal")) || n.endsWith(QLatin1String("-shm")); });
            return names;
        };
        const auto openDb = [](const QString& conn, const QString& path) {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
            db.setDatabaseName(path);
            return db;
        };
        const auto listNames = [&openDb](const QString& path) {
            QStringList names;
            {
                QSqlDatabase db = openDb(QStringLiteral("backup_check"), path);
                if (db.open()) {
                    QSqlQuery q(db);
                    q.exec(QStringLiteral("SELECT name FROM lists ORDER BY name"));
                    while (q.next()) names << q.value(0).toString();
                    names.prepend(QString::number(DatabaseSchema::userVersion(db)));
                    db.close();
                }
            }
            QSqlDatabase::removeDatabase(QStringLiteral("backup_check"));
            return names;
        };

        {
            QSqlDatabase db = openDb(QStringLiteral("backup_conn"), dbPath);
            QVERIFY(db.open());
            QVERIFY(DatabaseSchema::createSchema(db));  // a new file: nothing to keep
            QVERIFY(!QFileInfo::exists(DatabaseSchema::schemaBackupPath(dbPath, 0)));
            QSqlQuery q(db);
            QVERIFY(q.exec(QStringLiteral("INSERT INTO lists (id, name, provider) VALUES ('w', 'Work', 'SQLite')")));
            QVERIFY(DatabaseSchema::createSchema(db));  // already current: nothing to keep either
            QCOMPARE(dbFiles(), QStringList{QStringLiteral("keep.db")});

            // Older backups of this database beyond the newest three go; other files stay.
            for (const char* name : {"keep-schema5.db", "keep-schema6.db", "keep-schema7.db", "other-schema1.db"}) {
                QFile f(dir + QLatin1Char('/') + QString::fromLatin1(name));
                QVERIFY(f.open(QIODevice::WriteOnly));
            }
            QVERIFY(DatabaseSchema::setUserVersion(db, 10));
            QVERIFY(DatabaseSchema::createSchema(db));
            QCOMPARE(DatabaseSchema::userVersion(db), DatabaseSchema::CurrentSchemaVersion);
            db.close();
        }
        QSqlDatabase::removeDatabase(QStringLiteral("backup_conn"));
        QCOMPARE(listNames(backup10), (QStringList{QStringLiteral("10"), QStringLiteral("Work")}));
        QCOMPARE(listNames(dbPath), (QStringList{QString::number(DatabaseSchema::CurrentSchemaVersion), QStringLiteral("Work")}));
        QCOMPARE(dbFiles(), (QStringList{QStringLiteral("keep-schema10.db"), QStringLiteral("keep-schema6.db"),
                                     QStringLiteral("keep-schema7.db"), QStringLiteral("keep.db"),
                                     QStringLiteral("other-schema1.db")}));
        QCOMPARE(QFile::permissions(backup10) & (QFileDevice::ReadGroup | QFileDevice::ReadOther), QFileDevice::Permissions());

        // A second upgrade from the same version keeps the first copy (the untouched original).
        {
            QSqlDatabase db = openDb(QStringLiteral("backup_conn"), dbPath);
            QVERIFY(db.open());
            QSqlQuery q(db);
            QVERIFY(q.exec(QStringLiteral("INSERT INTO lists (id, name, provider) VALUES ('h', 'Home', 'SQLite')")));
            QVERIFY(DatabaseSchema::setUserVersion(db, 10));
            QVERIFY(DatabaseSchema::createSchema(db));
            db.close();
        }
        QSqlDatabase::removeDatabase(QStringLiteral("backup_conn"));
        QCOMPARE(listNames(backup10), (QStringList{QStringLiteral("10"), QStringLiteral("Work")}));

        // No copy can be written: the database is not migrated. A directory where the copy is
        // written blocks it even for root (CI runs as root, which ignores a read-only directory).
        {
            QSqlDatabase db = openDb(QStringLiteral("backup_conn"), dbPath);
            QVERIFY(db.open());
            QVERIFY(DatabaseSchema::setUserVersion(db, 9));
            const QString blocked = DatabaseSchema::schemaBackupPath(dbPath, 9)
                + QStringLiteral(".tmp-%1").arg(QCoreApplication::applicationPid());
            QVERIFY(QDir().mkpath(blocked + QStringLiteral("/occupied")));
            QVERIFY(!DatabaseSchema::createSchema(db));
            QVERIFY(!QFileInfo::exists(DatabaseSchema::schemaBackupPath(dbPath, 9)));
            QCOMPARE(DatabaseSchema::userVersion(db), 9);
            db.close();
        }
        QSqlDatabase::removeDatabase(QStringLiteral("backup_conn"));
        QDir(dir).removeRecursively();
    }

    // Lists from before version 12 keep sending title / priority edits, as they did.
    void testSchemaVersion12KeepsSendingTitleAndPriorityForExistingLists() {
        const QString testDb = m_testSandbox.filePath(QStringLiteral("schema_v11.db"));
        QFile::remove(testDb);
        const QString conn = QStringLiteral("schema_v11_conn");
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
            db.setDatabaseName(testDb);
            QVERIFY(db.open());
            QVERIFY(DatabaseSchema::createSchema(db));
            QSqlQuery q(db);
            QVERIFY2(q.exec(QStringLiteral("ALTER TABLE lists DROP COLUMN sync_fields_to_remote")), qPrintable(q.lastError().text()));
            QVERIFY(q.exec(QStringLiteral("INSERT INTO lists (id, name, provider) VALUES ('work', 'Work', 'Jira')")));
            QVERIFY(DatabaseSchema::setUserVersion(db, 11));

            QVERIFY(DatabaseSchema::createSchema(db));
            QCOMPARE(DatabaseSchema::userVersion(db), DatabaseSchema::CurrentSchemaVersion);
            QVERIFY2(q.exec(QStringLiteral("SELECT sync_fields_to_remote FROM lists WHERE id = 'work'")) && q.next(),
                     qPrintable(q.lastError().text()));
            QCOMPARE(q.value(0).toInt(), 1);
            q.finish();
            QVERIFY(DatabaseSchema::createSchema(db));  // idempotent
            db.close();
        }
        QSqlDatabase::removeDatabase(conn);
        QFile::remove(testDb);
        QFile::remove(DatabaseSchema::schemaBackupPath(testDb, 11));
    }

    void testSchemaVersion11TurnsTodoTxtListsIntoSqliteLists() {
        const QString testDb = m_testSandbox.filePath(QStringLiteral("schema_v10.db"));
        QFile::remove(testDb);
        const QString conn = QStringLiteral("schema_v10_conn");
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
            db.setDatabaseName(testDb);
            QVERIFY(db.open());
            QVERIFY(DatabaseSchema::createSchema(db));  // current schema, stamped back to version 10
            QSqlQuery q(db);
            for (const char* sql : {
                     "INSERT INTO lists (id, name, provider) VALUES ('old', 'Old file list', 'Todo.txt')",
                     "INSERT INTO lists (id, name, provider) VALUES ('blank', 'No provider', '')",
                     "INSERT INTO lists (id, name, provider) VALUES ('local', 'Local', 'SQLite')",
                     "INSERT INTO lists (id, name, provider) VALUES ('work', 'Work', 'Jira')",
                     "INSERT INTO tasks (list_id, description) VALUES ('old', 'Kept task')"}) {
                QVERIFY2(q.exec(QString::fromLatin1(sql)), qPrintable(QString::fromLatin1(sql) + QLatin1Char(' ') + q.lastError().text()));
            }
            QVERIFY(DatabaseSchema::setUserVersion(db, 10));

            QVERIFY(DatabaseSchema::createSchema(db));
            QCOMPARE(DatabaseSchema::userVersion(db), DatabaseSchema::CurrentSchemaVersion);
            QVERIFY2(q.exec(QStringLiteral("SELECT id, provider FROM lists ORDER BY id")), qPrintable(q.lastError().text()));
            QStringList providers;
            while (q.next()) providers << q.value(0).toString() + QLatin1Char('=') + q.value(1).toString();
            QCOMPARE(providers, (QStringList{QStringLiteral("blank=SQLite"), QStringLiteral("local=SQLite"),
                                             QStringLiteral("old=SQLite"), QStringLiteral("work=Jira")}));
            QVERIFY2(q.exec(QStringLiteral("SELECT description FROM tasks WHERE list_id = 'old'")) && q.next(),
                     qPrintable(q.lastError().text()));
            QCOMPARE(q.value(0).toString(), QStringLiteral("Kept task"));
            db.close();
        }
        QSqlDatabase::removeDatabase(conn);
        QFile::remove(testDb);
    }

    void testSchemaVersion8RenamesJiraColumnsKeepingData() {
        const QString testDb = m_testSandbox.filePath(QStringLiteral("schema_v7.db"));
        QFile::remove(testDb);
        const QString conn = QStringLiteral("schema_v7_conn");
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
            db.setDatabaseName(testDb);
            QVERIFY(db.open());
            QVERIFY(DatabaseSchema::createSchema(db));  // current schema, then turned back into version 7
            QSqlQuery q(db);
            for (const char* sql : {
                     "DROP INDEX idx_tasks_list_remote_key",
                     "ALTER TABLE tasks RENAME COLUMN remote_key TO jira_key",
                     "ALTER TABLE tasks RENAME COLUMN worklog_synced_seconds TO jira_synced_seconds",
                     "ALTER TABLE activity_log RENAME COLUMN remote_key TO jira_key",
                     "ALTER TABLE remote_outbox RENAME COLUMN remote_key TO jira_key",
                     "ALTER TABLE lists RENAME COLUMN server_url TO jira_url",
                     "ALTER TABLE lists RENAME COLUMN server_user TO jira_user",
                     "ALTER TABLE lists RENAME COLUMN remote_query TO jira_jql",
                     "CREATE UNIQUE INDEX idx_tasks_list_jira_key ON tasks(list_id, jira_key) WHERE jira_key != ''",
                     "INSERT INTO lists (id, name, provider, jira_url, jira_user, jira_jql) VALUES ('l1', 'Work', 'Jira', 'https://jira.example.invalid', 'me', 'project = X')",
                     "INSERT INTO tasks (list_id, description, jira_key, jira_synced_seconds, timer_seconds) VALUES ('l1', 'Task', 'X-1', 600, 900)",
                     "INSERT INTO activity_log (list_id, list_name, jira_key, task_description, start_time_utc, runtime_seconds, stop_time_utc) VALUES ('l1', 'Work', 'X-1', 'Task', '2026-12-01T10:00:00Z', 900, '2026-12-01T10:15:00Z')",
                     "INSERT INTO remote_outbox (list_id, jira_key, kind, payload) VALUES ('l1', 'X-1', 'comment', 'hi')"}) {
                QVERIFY2(q.exec(QString::fromLatin1(sql)), qPrintable(QString::fromLatin1(sql) + QLatin1Char(' ') + q.lastError().text()));
            }
            QVERIFY(DatabaseSchema::setUserVersion(db, 7));

            QVERIFY(DatabaseSchema::createSchema(db));
            QCOMPARE(DatabaseSchema::userVersion(db), DatabaseSchema::CurrentSchemaVersion);
            QVERIFY2(q.exec(QStringLiteral("SELECT t.remote_key, t.worklog_synced_seconds, t.timer_seconds, l.server_url, l.server_user, l.remote_query "
                                           "FROM tasks t JOIN lists l ON l.id = t.list_id")), qPrintable(q.lastError().text()));
            QVERIFY(q.next());
            QCOMPARE(q.value(0).toString(), QStringLiteral("X-1"));
            QCOMPARE(q.value(1).toInt(), 600);
            QCOMPARE(q.value(2).toInt(), 900);
            QCOMPARE(q.value(3).toString(), QStringLiteral("https://jira.example.invalid"));
            QCOMPARE(q.value(4).toString(), QStringLiteral("me"));
            QCOMPARE(q.value(5).toString(), QStringLiteral("project = X"));
            QVERIFY2(q.exec(QStringLiteral("SELECT remote_key FROM activity_log")) && q.next(), qPrintable(q.lastError().text()));
            QCOMPARE(q.value(0).toString(), QStringLiteral("X-1"));
            QVERIFY2(q.exec(QStringLiteral("SELECT remote_key FROM remote_outbox")) && q.next(), qPrintable(q.lastError().text()));
            QCOMPARE(q.value(0).toString(), QStringLiteral("X-1"));
            QVERIFY(q.exec(QStringLiteral("SELECT name FROM sqlite_master WHERE type='index' AND name LIKE 'idx_tasks_list_%_key'")));
            QStringList indexes;
            while (q.next()) indexes << q.value(0).toString();
            QCOMPARE(indexes, QStringList{QStringLiteral("idx_tasks_list_remote_key")});
            QVERIFY(!q.exec(QStringLiteral("INSERT INTO tasks (list_id, description, remote_key) VALUES ('l1', 'Duplicate', 'X-1')")));
            db.close();
        }
        QSqlDatabase::removeDatabase(conn);
        QFile::remove(testDb);
    }

    // createSchema() ran ensureUniqueJiraIndex() before reading user_version, so opening a database
    // written by a newer build merged and DELETED duplicate remote_key rows and created an index in it,
    // although the newer-version branch promises to leave such a database alone.
    void testDatabaseSchemaLeavesNewerVersionDatabaseUntouched() {
        const QString testDb = m_testSandbox.filePath(QStringLiteral("schema_newer_version.db"));
        QFile::remove(testDb);
        const QString conn = QStringLiteral("schema_newer_conn");
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
            db.setDatabaseName(testDb);
            QVERIFY(db.open());
            QSqlQuery q(db);
            QVERIFY(q.exec(QStringLiteral("CREATE TABLE lists (id TEXT PRIMARY KEY, name TEXT NOT NULL);")));
            QVERIFY(q.exec(QStringLiteral(
                "CREATE TABLE tasks (id INTEGER PRIMARY KEY AUTOINCREMENT, list_id TEXT NOT NULL, description TEXT NOT NULL,"
                " jira_key TEXT NOT NULL DEFAULT '', timer_seconds INTEGER NOT NULL DEFAULT 0,"
                " duration_seconds INTEGER NOT NULL DEFAULT 0, jira_synced_seconds INTEGER NOT NULL DEFAULT 0);")));
            // A future schema may allow several rows per key (e.g. one per sub-item).
            QVERIFY(q.exec(QStringLiteral("INSERT INTO tasks (list_id, description, jira_key, timer_seconds) VALUES ('l1', 'Part A', 'KEY-1', 10);")));
            QVERIFY(q.exec(QStringLiteral("INSERT INTO tasks (list_id, description, jira_key, timer_seconds) VALUES ('l1', 'Part B', 'KEY-1', 15);")));
            QVERIFY(DatabaseSchema::setUserVersion(db, DatabaseSchema::CurrentSchemaVersion + 1));

            QVERIFY(DatabaseSchema::createSchema(db));
            QCOMPARE(DatabaseSchema::userVersion(db), DatabaseSchema::CurrentSchemaVersion + 1);
            QVERIFY(q.exec(QStringLiteral("SELECT count(*), sum(timer_seconds) FROM tasks WHERE jira_key = 'KEY-1';")));
            QVERIFY(q.next());
            QCOMPARE(q.value(0).toInt(), 2);
            QCOMPARE(q.value(1).toInt(), 25);
            QVERIFY(q.exec(QStringLiteral("SELECT count(*) FROM sqlite_master WHERE type='index' AND name='idx_tasks_list_jira_key';")));
            QVERIFY(q.next());
            QCOMPARE(q.value(0).toInt(), 0);
            db.close();
        }
        QSqlDatabase::removeDatabase(conn);
        QFile::remove(testDb);
    }

    void testDatabaseSchemaPragmaUserVersionAndMigration() {
        const QString testDb = m_testSandbox.filePath(QStringLiteral("schema_version_test.db"));
        QFile::remove(testDb);

        // 1. Fresh database initialization
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("schema_fresh_conn"));
            db.setDatabaseName(testDb);
            QVERIFY(db.open());

            // Initially user_version is 0
            QCOMPARE(DatabaseSchema::userVersion(db), 0);

            // createSchema should create all tables and set user_version to CurrentSchemaVersion
            QVERIFY(DatabaseSchema::createSchema(db));
            QCOMPARE(DatabaseSchema::userVersion(db), DatabaseSchema::CurrentSchemaVersion);

            // Verify tables and columns exist
            QSqlQuery q(db);
            QVERIFY(q.exec(QStringLiteral("SELECT id, name, onboarding_completed, sync_status_to_remote FROM lists;")));
            QVERIFY(q.exec(QStringLiteral("SELECT id, status, details, comments_json, is_viewed FROM tasks;")));
            QVERIFY(q.exec(QStringLiteral("SELECT id, is_pomodoro_completed FROM activity_log;")));
            QVERIFY(q.exec(QStringLiteral("SELECT key, value FROM app_settings;")));

            // Calling createSchema again on up-to-date database is a fast no-op returning true
            QVERIFY(DatabaseSchema::createSchema(db));
            QCOMPARE(DatabaseSchema::userVersion(db), DatabaseSchema::CurrentSchemaVersion);

            db.close();
        }
        QSqlDatabase::removeDatabase(QStringLiteral("schema_fresh_conn"));
        QFile::remove(testDb);

        // 2. Legacy database migration (existing tables, user_version == 0)
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("schema_legacy_conn"));
            db.setDatabaseName(testDb);
            QVERIFY(db.open());

            // Create minimalist legacy tables missing newer columns
            QSqlQuery q(db);
            QVERIFY(q.exec(QStringLiteral(
                "CREATE TABLE lists ("
                "  id TEXT PRIMARY KEY,"
                "  name TEXT NOT NULL,"
                "  provider TEXT NOT NULL DEFAULT 'SQLite',"
                "  sort_order INTEGER NOT NULL DEFAULT 0,"
                "  activity_log_path TEXT NOT NULL DEFAULT '',"
                "  add_creation_dates INTEGER NOT NULL DEFAULT 1,"
                "  reminder_time INTEGER NOT NULL DEFAULT -1,"
                "  custom_schedule TEXT NOT NULL DEFAULT '',"
                "  jira_url TEXT NOT NULL DEFAULT '',"
                "  jira_user TEXT NOT NULL DEFAULT '',"
                "  jira_jql TEXT NOT NULL DEFAULT ''"
                ");"
            )));

            QVERIFY(q.exec(QStringLiteral(
                "CREATE TABLE tasks ("
                "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
                "  list_id TEXT NOT NULL,"
                "  description TEXT NOT NULL,"
                "  done INTEGER NOT NULL DEFAULT 0,"
                "  priority INTEGER NOT NULL DEFAULT 127,"
                "  creation_date TEXT NOT NULL DEFAULT '',"
                "  completion_date TEXT NOT NULL DEFAULT '',"
                "  duration_seconds INTEGER NOT NULL DEFAULT 0,"
                "  timer_seconds INTEGER NOT NULL DEFAULT 0,"
                "  sort_order INTEGER NOT NULL DEFAULT 0,"
                "  jira_key TEXT NOT NULL DEFAULT '',"
                "  jira_synced_seconds INTEGER NOT NULL DEFAULT 0,"
                "  FOREIGN KEY (list_id) REFERENCES lists(id) ON DELETE CASCADE"
                ");"
            )));

            // Insert duplicate jira_key tasks to test deduplication during legacy migration
            QVERIFY(q.exec(QStringLiteral("INSERT INTO lists (id, name) VALUES ('l1', 'Test List');")));
            QVERIFY(q.exec(QStringLiteral("INSERT INTO tasks (list_id, description, jira_key, timer_seconds, duration_seconds) VALUES ('l1', 'Task 1a', 'KEY-1', 10, 20);")));
            QVERIFY(q.exec(QStringLiteral("INSERT INTO tasks (list_id, description, jira_key, timer_seconds, duration_seconds) VALUES ('l1', 'Task 1b', 'KEY-1', 15, 25);")));

            QCOMPARE(DatabaseSchema::userVersion(db), 0);

            // Run migration via createSchema
            QVERIFY(DatabaseSchema::createSchema(db));
            QCOMPARE(DatabaseSchema::userVersion(db), DatabaseSchema::CurrentSchemaVersion);

            // Verify columns added
            QVERIFY(q.exec(QStringLiteral("SELECT onboarding_completed, sync_status_to_remote FROM lists;")));
            QVERIFY(q.exec(QStringLiteral("SELECT status, details, comments_json, is_viewed FROM tasks;")));

            // Verify deduplication
            QVERIFY(q.exec(QStringLiteral("SELECT count(*), timer_seconds, duration_seconds FROM tasks WHERE remote_key = 'KEY-1';")));
            QVERIFY(q.next());
            QCOMPARE(q.value(0).toInt(), 1); // Only 1 task remains
            QCOMPARE(q.value(1).toInt(), 25); // 10 + 15 = 25
            QCOMPARE(q.value(2).toInt(), 25); // max(20, 25) = 25

            // Verify unique index was created and prevents duplicate remote_key in same list
            QVERIFY(!q.exec(QStringLiteral("INSERT INTO tasks (list_id, description, remote_key) VALUES ('l1', 'Task 1c', 'KEY-1');")));

            db.close();
        }
        QSqlDatabase::removeDatabase(QStringLiteral("schema_legacy_conn"));
        QFile::remove(testDb);
    }

    // KB-25: relocateDatabase writes Storage/databasePath to settings.ini and lets
    // initialize() close the current connection before the new database is known to open.
    // A failed relocation leaves the app without a database and persists the broken path
    // for the next start.
    void testFailedDatabaseRelocationKeepsCurrentDatabase() {
        DatabaseManager& db = DatabaseManager::instance();
        const QString goodPath = m_testSandbox.filePath(QStringLiteral("kb25_current.db"));
        QVERIFY(db.initialize(goodPath));

        QSettings boot(QSettings::IniFormat, QSettings::UserScope, QStringLiteral("go-for-it-qt"), QStringLiteral("settings"));
        const QVariant previousSetting = boot.value(QStringLiteral("Storage/databasePath"));

        // A path below a regular file can never be created or opened.
        const QString blocker = m_testSandbox.filePath(QStringLiteral("kb25_blocker"));
        {
            QFile f(blocker);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("x");
        }
        const QString badTarget = blocker + QStringLiteral("/sub/goforit.db");

        QVERIFY(!db.relocateDatabase(badTarget, false));

        boot.sync();
        const QVariant afterSetting = boot.value(QStringLiteral("Storage/databasePath"));
        const bool stillOpen = db.isOpen() && db.databasePath() == goodPath;

        // Restore global state for the following tests before asserting.
        if (previousSetting.isValid()) boot.setValue(QStringLiteral("Storage/databasePath"), previousSetting);
        else boot.remove(QStringLiteral("Storage/databasePath"));
        boot.sync();

        QVERIFY(stillOpen);
        QCOMPARE(afterSetting, previousSetting);
    }

    // KB-53: AppController::importBackup (Settings > Storage > Import) and changeDatabasePath
    // swap the whole SQLite file while a work session may be running. The session is not
    // flushed first: the swap happens, then reloadFromDatabase/selectListById ends up in
    // setActiveTodoRow, which stops the timer *after* the new file is already open.
    // onTimerStopped then resolves the old TaskTimer::activeTaskId() against the new database
    // (findActiveTodoRowById / loadTask), where the same autoincrement id names an unrelated
    // task, and books the session (activity record, CSV log and, for tracker lists with
    // autoWorklog, a remote worklog to that task's jira key) to it.
    // KB-153: backups never contain API tokens (they live in the keyring, scoped to the database),
    // so importing a backup made elsewhere left every tracker list without its token and the UI
    // just said "Backup imported successfully.". The lists missing a token are now reported.
    void testImportedTrackerListsWithoutTokenAreReported() {
        const QString backupDb = m_testSandbox.filePath(QStringLiteral("kb153_backup.db"));
        const QString liveDb = m_testSandbox.filePath(QStringLiteral("kb153_live.db"));
        QFile::remove(backupDb);
        QFile::remove(liveDb);
        {
            AppController other(QString(), backupDb);  // "the other machine"
            QVariantMap cfg = other.listManager()->getListConfig(QString());
            cfg[QStringLiteral("name")] = QStringLiteral("KB153 Jira");
            cfg[QStringLiteral("provider")] = QStringLiteral("Jira");
            cfg[QStringLiteral("serverUrl")] = QStringLiteral("https://jira.example.com");
            cfg[QStringLiteral("apiToken")] = QStringLiteral("kb153-token");
            QVERIFY(!other.listManager()->saveListConfig(cfg).isEmpty());
            QVERIFY(other.remoteListsWithoutToken().isEmpty());
        }
        DatabaseManager::instance().close();

        AppController controller(QString(), liveDb);
        QVERIFY(controller.remoteListsWithoutToken().isEmpty());
        QVERIFY(controller.importBackup(backupDb));
        QCOMPARE(controller.remoteListsWithoutToken(), QStringList{QStringLiteral("KB153 Jira")});
    }

    void testImportBackupDoesNotRebindRunningTimerToOtherTask() {
        const QString backupDb = m_testSandbox.filePath(QStringLiteral("kb53_backup.db"));
        const QString liveDb = m_testSandbox.filePath(QStringLiteral("kb53_live.db"));
        QFile::remove(backupDb);
        QFile::remove(liveDb);
        {
            AppController backup(QString(), backupDb);
            backup.addNewTask(QStringLiteral("KB53 unrelated backup task"));
        }
        DatabaseManager::instance().close();

        AppController controller(QString(), liveDb);
        controller.addNewTask(QStringLiteral("KB53 original timed task"));
        bool selected = false;
        for (int r = 0; r < 200 && !selected; ++r) {
            controller.setActiveTodoRow(r);
            selected = controller.timer()->activeTaskDescription().contains(QStringLiteral("KB53 original"));
        }
        QVERIFY(selected);
        const qint64 timedId = controller.timer()->activeTaskId();
        controller.timer()->start();
        QVERIFY(controller.timer()->isRunning());
        QTest::qWait(1600); // the session must be >= 1 s to be logged at all

        QVERIFY(controller.importBackup(backupDb));
        QVERIFY(!controller.timer()->isRunning());
        // Precondition of the scenario: the imported file holds a different task under the timed id.
        const auto clash = DatabaseManager::instance().loadTask(timedId);
        QVERIFY(clash.has_value());
        QVERIFY(!clash->description().contains(QStringLiteral("KB53 original")));

        QStringList misbooked;
        for (const ActivityRecord& r : DatabaseManager::instance().loadActivityLogs()) {
            if (!r.taskDescription.contains(QStringLiteral("KB53 original"))) misbooked << r.taskDescription;
        }
        QVERIFY2(misbooked.isEmpty(), qPrintable(misbooked.join(QStringLiteral(" | "))));
        DatabaseManager::instance().close();
        QFile::remove(backupDb);
        QFile::remove(liveDb);
    }

    // Schema version 10 adds tasks.issue_type; the filter proxies show one type (issueTypeFilter) or match
    // "type:<text>" in the search, and the controller lists the types of the shown tasks.
    void testIssueTypeColumnAndFilters() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("issue_type_filter.db"));
        QFile::remove(dbPath);
        {
            QSqlDatabase raw = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("issue_type_v9"));
            raw.setDatabaseName(dbPath);
            QVERIFY(raw.open());
            QVERIFY(DatabaseSchema::createSchema(raw));
            QSqlQuery q(raw);
            QVERIFY(q.exec(QStringLiteral("ALTER TABLE tasks DROP COLUMN issue_type")));
            QVERIFY(DatabaseSchema::setUserVersion(raw, 9));
            q.finish();
            raw.close();
        }
        QSqlDatabase::removeDatabase(QStringLiteral("issue_type_v9"));
        AppController ctrl(QString(), dbPath);
        DatabaseManager& db = DatabaseManager::instance();
        {
            QSqlDatabase check = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("issue_type_check"));
            check.setDatabaseName(dbPath);
            QVERIFY(check.open());
            QCOMPARE(DatabaseSchema::userVersion(check), DatabaseSchema::CurrentSchemaVersion);
            QSqlQuery q(check);
            QVERIFY(q.exec(QStringLiteral("SELECT issue_type FROM tasks LIMIT 1")));
            q.finish();
            check.close();
        }
        QSqlDatabase::removeDatabase(QStringLiteral("issue_type_check"));
        const QString listId = ctrl.listManager()->addList(QStringLiteral("Types"));
        const auto add = [&](const QString& key, const QString& type) {
            TxtTask t = TxtTask::fromSimpleTxt(key + QStringLiteral(" task"), false, false);
            t.setRemoteKey(key);
            [&] { QVERIFY(db.insertTask(listId, t, 0) > 0); }();
            [&] { QVERIFY(db.tasks().setRemoteIssueType(listId, key, type)); }();
        };
        add(QStringLiteral("T-1"), QStringLiteral("Bug"));
        add(QStringLiteral("T-2"), QStringLiteral("Story"));
        add(QStringLiteral("T-3"), QStringLiteral("bug"));
        add(QStringLiteral("T-4"), QString());
        add(QStringLiteral("T-5"), QStringLiteral("STORY"));  // a later spelling that is not all lower case
        ctrl.selectListById(listId);
        auto* proxy = ctrl.todoProxyModel();
        while (true) {  // drop the list's sample tasks
            int r = 0;
            for (; r < proxy->rowCount(); ++r) {
                if (proxy->data(proxy->index(r, 0), TaskStoreModel::RemoteKeyRole).toString().isEmpty()) break;
            }
            if (r == proxy->rowCount()) break;
            QVERIFY(ctrl.removeTask(AppController::TodoView, r));
        }
        QCOMPARE(proxy->rowCount(), 5);
        QCOMPARE(ctrl.availableIssueTypes(), (QStringList{QStringLiteral("Bug"), QStringLiteral("Story")}));
        const auto keys = [&]() {
            QStringList k;
            for (int r = 0; r < proxy->rowCount(); ++r) k << proxy->data(proxy->index(r, 0), TaskStoreModel::RemoteKeyRole).toString();
            k.sort();
            return k;
        };
        proxy->setIssueTypeFilter(QStringLiteral("Bug"));
        QCOMPARE(keys(), (QStringList{QStringLiteral("T-1"), QStringLiteral("T-3")}));
        proxy->setIssueTypeFilter(QString());
        proxy->setFilterQuery(QStringLiteral("type:sto"));
        QCOMPARE(keys(), (QStringList{QStringLiteral("T-2"), QStringLiteral("T-5")}));
        proxy->setFilterQuery(QString());
        QCOMPARE(proxy->rowCount(), 5);
        QCOMPARE(proxy->data(proxy->index(0, 0), TaskStoreModel::IssueTypeRole).isValid(), true);
    }
};

QTEST_MAIN(TestStorage)
#include "tst_storage.moc"
