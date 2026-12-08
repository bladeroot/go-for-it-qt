#include "DatabaseSchema.h"
#include <QSqlError>
#include <QDebug>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <algorithm>
#include <iterator>
#include <QSqlQuery>
#include <QString>

namespace gofi {

int DatabaseSchema::userVersion(QSqlDatabase database) {
    QSqlQuery q(database);
    if (q.exec(QStringLiteral("PRAGMA user_version;")) && q.next()) {
        return q.value(0).toInt();
    }
    return 0;
}

bool DatabaseSchema::setUserVersion(QSqlDatabase database, int version) {
    QSqlQuery q(database);
    return q.exec(QStringLiteral("PRAGMA user_version = %1;").arg(version));
}

QString DatabaseSchema::schemaBackupPath(const QString& databasePath, int version) {
    const QFileInfo info(databasePath);
    const QString suffix = info.suffix().isEmpty() ? QString() : QLatin1Char('.') + info.suffix();
    return info.dir().filePath(QStringLiteral("%1-schema%2%3").arg(info.completeBaseName()).arg(version).arg(suffix));
}

bool DatabaseSchema::backupBeforeMigration(QSqlDatabase database, int version) {
    const QString dbPath = database.databaseName();
    if (dbPath.isEmpty() || dbPath == QStringLiteral(":memory:") || !QFileInfo(dbPath).isFile()) {
        return true;
    }
    const QString target = schemaBackupPath(dbPath, version);
    if (!QFileInfo::exists(target)) {
        // VACUUM INTO gives a consistent copy, WAL contents included. Written under a temporary name
        // and renamed, so a GUI and a TUI starting together cannot leave a half-written backup.
        const QString temp = target + QStringLiteral(".tmp-%1").arg(QCoreApplication::applicationPid());
        QFile::remove(temp);
        QSqlQuery q(database);
        q.prepare(QStringLiteral("VACUUM INTO ?;"));
        q.addBindValue(temp);
        if (!q.exec()) {
            qWarning() << "DatabaseSchema: backup before migration failed:" << q.lastError().text();
            QFile::remove(temp);
            return false;
        }
        QFile::setPermissions(temp, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        if (!QFile::rename(temp, target)) {
            QFile::remove(temp);
            if (!QFileInfo::exists(target)) {  // not just the other process being faster
                qWarning() << "DatabaseSchema: could not store the backup" << target;
                return false;
            }
        }
    }

    // Keep the newest backups of this database only.
    const QFileInfo info(dbPath);
    const QRegularExpression pattern(QStringLiteral("^%1-schema(\\d+)%2$")
        .arg(QRegularExpression::escape(info.completeBaseName()),
             QRegularExpression::escape(info.suffix().isEmpty() ? QString() : QLatin1Char('.') + info.suffix())));
    QList<std::pair<int, QString>> backups;
    for (const QString& name : info.dir().entryList(QDir::Files)) {
        const auto m = pattern.match(name);
        if (m.hasMatch()) backups.append({m.captured(1).toInt(), info.dir().filePath(name)});
    }
    std::sort(backups.begin(), backups.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (qsizetype i = KeptSchemaBackups; i < backups.size(); ++i) {
        QFile::remove(backups.at(i).second);
    }
    return true;
}

bool DatabaseSchema::ensureUniqueRemoteKeyIndex(QSqlDatabase database) {
    QSqlQuery q(database);
    if (!q.exec(QStringLiteral("SELECT 1 FROM sqlite_master WHERE type='index' AND name IN ('idx_tasks_list_jira_key', 'idx_tasks_list_remote_key');"))) {
        return false;
    }
    if (q.next()) {
        return true;
    }

    if (!q.exec(QStringLiteral("SELECT 1 FROM sqlite_master WHERE type='table' AND name='tasks';"))) {
        return false;
    }
    if (!q.next()) {
        return true;
    }

    // Runs before the migrations, so the columns may still have their names from before version 8.
    QString key = QStringLiteral("remote_key");
    QString synced = QStringLiteral("worklog_synced_seconds");
    QString index = QStringLiteral("idx_tasks_list_remote_key");
    if (!q.exec(QStringLiteral("PRAGMA table_info(tasks);"))) {
        return false;
    }
    bool hasNewKey = false;
    bool hasOldSynced = false;
    while (q.next()) {
        const QString column = q.value(1).toString();
        if (column == QLatin1String("remote_key")) hasNewKey = true;
        if (column == QLatin1String("jira_synced_seconds")) hasOldSynced = true;
    }
    if (!hasNewKey) {
        key = QStringLiteral("jira_key");
        index = QStringLiteral("idx_tasks_list_jira_key");
    }
    if (hasOldSynced) {
        synced = QStringLiteral("jira_synced_seconds");
    }

    if (!database.transaction()) {
        return false;
    }
    if (!q.exec(QStringLiteral(
        "UPDATE tasks "
        "SET timer_seconds = (SELECT SUM(t2.timer_seconds) FROM tasks t2 WHERE t2.list_id = tasks.list_id AND t2.%1 = tasks.%1 AND t2.%1 != ''), "
        "    duration_seconds = (SELECT MAX(t2.duration_seconds) FROM tasks t2 WHERE t2.list_id = tasks.list_id AND t2.%1 = tasks.%1 AND t2.%1 != ''), "
        "    %2 = (SELECT SUM(t2.%2) FROM tasks t2 WHERE t2.list_id = tasks.list_id AND t2.%1 = tasks.%1 AND t2.%1 != '') "
        "WHERE id IN (SELECT MIN(id) FROM tasks WHERE %1 != '' GROUP BY list_id, %1 HAVING COUNT(*) > 1);").arg(key, synced))) {
        database.rollback();
        return false;
    }
    if (!q.exec(QStringLiteral("DELETE FROM tasks WHERE %1 != '' AND id NOT IN (SELECT MIN(id) FROM tasks WHERE %1 != '' GROUP BY list_id, %1);").arg(key))) {
        database.rollback();
        return false;
    }
    if (!q.exec(QStringLiteral("CREATE UNIQUE INDEX IF NOT EXISTS %2 ON tasks(list_id, %1) WHERE %1 != '';").arg(key, index))) {
        database.rollback();
        return false;
    }
    if (!database.commit()) {
        database.rollback();
        return false;
    }
    return true;
}

bool DatabaseSchema::createSchema(QSqlDatabase database) {
    QSqlQuery q(database);

    q.exec(QStringLiteral("PRAGMA foreign_keys = ON;"));
    q.exec(QStringLiteral("PRAGMA journal_mode = WAL;"));
    q.exec(QStringLiteral("PRAGMA synchronous = NORMAL;"));

    int version = userVersion(database);
    if (version > CurrentSchemaVersion) {
        // Written by a newer build: leave it alone (no index repair, no row merging), the columns
        // this build needs already exist.
        qWarning() << "DatabaseSchema: database user_version" << version << "is newer than"
                   << CurrentSchemaVersion << "- skipping migrations";
        return true;
    }

    if (version < CurrentSchemaVersion) {
        bool hasData = version > 0;
        if (!hasData) {  // version 0: a new file, or a database from before versions were stamped
            if (!q.exec(QStringLiteral("SELECT count(*) FROM sqlite_master WHERE type='table' AND name='lists';"))) {
                return false;
            }
            hasData = q.next() && q.value(0).toInt() > 0;
            q.finish();
        }
        // No migration without a copy the previous build can still open.
        if (hasData && !backupBeforeMigration(database, version)) {
            return false;
        }
    }

    if (!ensureUniqueRemoteKeyIndex(database)) {
        return false;
    }
    if (version == CurrentSchemaVersion) {
        return true;
    }

    if (version == 0) {
        if (!q.exec(QStringLiteral("SELECT count(*) FROM sqlite_master WHERE type='table' AND name='lists';"))) {
            return false;
        }
        const bool hasListsTable = q.next() && q.value(0).toInt() > 0;
        q.finish();  // an open read of sqlite_master would lock the schema for the migration steps
        if (!hasListsTable) {
            if (!initializeFreshDatabase(database)) {
                return false;
            }
            return setUserVersion(database, CurrentSchemaVersion);
        }
    }

    // Stepwise upgrade: every step whose target version is above the stored one runs in order, and
    // the version is stamped after each successful step, so an interrupted upgrade resumes from the
    // last completed step. Steps must be idempotent (ALTERs guarded by PRAGMA table_info, IF NOT
    // EXISTS, ...). To change the schema: update initializeFreshDatabase(), append a step here and
    // raise CurrentSchemaVersion to its target version.
    struct MigrationStep {
        int targetVersion;
        bool (*apply)(QSqlDatabase);
    };
    static constexpr MigrationStep steps[] = {
        // Versions 1..5 never had separate steps: the idempotent legacy migration brings any older
        // database (user_version 0..4) to the version-5 schema.
        {5, &DatabaseSchema::migrateLegacyDatabase},
        {6, &DatabaseSchema::createRemoteOutbox},
        {7, &DatabaseSchema::addTaskLinksColumn},
        {8, &DatabaseSchema::renameTrackerColumns},
        {9, &DatabaseSchema::addRemoteStatusColumns},
        {10, &DatabaseSchema::addIssueTypeColumn},
        {11, &DatabaseSchema::normalizeLocalProviders},
        {12, &DatabaseSchema::addSyncFieldsColumn},
    };
    static_assert(steps[std::size(steps) - 1].targetVersion == CurrentSchemaVersion,
                  "the last migration step must reach CurrentSchemaVersion");

    for (const MigrationStep& step : steps) {
        if (version >= step.targetVersion) {
            continue;
        }
        if (!step.apply(database)) {
            qWarning() << "DatabaseSchema: migration to user_version" << step.targetVersion << "failed";
            return false;
        }
        if (!setUserVersion(database, step.targetVersion)) {
            return false;
        }
        version = step.targetVersion;
    }
    return true;
}

bool DatabaseSchema::initializeFreshDatabase(QSqlDatabase database) {
    QSqlQuery q(database);

    if (!q.exec(QStringLiteral(
            "CREATE TABLE IF NOT EXISTS lists ("
            "  id TEXT PRIMARY KEY,"
            "  name TEXT NOT NULL,"
            "  provider TEXT NOT NULL DEFAULT 'SQLite',"
            "  sort_order INTEGER NOT NULL DEFAULT 0,"
            "  activity_log_path TEXT NOT NULL DEFAULT '',"
            "  add_creation_dates INTEGER NOT NULL DEFAULT 1,"
            "  reminder_time INTEGER NOT NULL DEFAULT -1,"
            "  custom_schedule TEXT NOT NULL DEFAULT '',"
            "  server_url TEXT NOT NULL DEFAULT '',"
            "  server_user TEXT NOT NULL DEFAULT '',"
            "  remote_query TEXT NOT NULL DEFAULT '',"
            "  api_token TEXT NOT NULL DEFAULT '',"
            "  auto_worklog INTEGER NOT NULL DEFAULT 1,"
            "  sync_status_to_remote INTEGER NOT NULL DEFAULT 0,"
            "  sync_fields_to_remote INTEGER NOT NULL DEFAULT 1,"
            "  status_mapping TEXT NOT NULL DEFAULT '',"
            "  priority_mapping TEXT NOT NULL DEFAULT '',"
            "  onboarding_completed INTEGER NOT NULL DEFAULT 0"
            ");"))) {
        return false;
    }

    if (!q.exec(QStringLiteral(
            "CREATE TABLE IF NOT EXISTS tasks ("
            "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "  list_id TEXT NOT NULL,"
            "  description TEXT NOT NULL,"
            "  done INTEGER NOT NULL DEFAULT 0,"
            "  status TEXT NOT NULL DEFAULT 'todo',"
            "  priority INTEGER NOT NULL DEFAULT 127,"
            "  creation_date TEXT NOT NULL DEFAULT '',"
            "  completion_date TEXT NOT NULL DEFAULT '',"
            "  duration_seconds INTEGER NOT NULL DEFAULT 0,"
            "  timer_seconds INTEGER NOT NULL DEFAULT 0,"
            "  sort_order INTEGER NOT NULL DEFAULT 0,"
            "  remote_key TEXT NOT NULL DEFAULT '',"
            "  worklog_synced_seconds INTEGER NOT NULL DEFAULT 0,"
            "  details TEXT NOT NULL DEFAULT '',"
            "  comments_json TEXT NOT NULL DEFAULT '',"
            "  is_viewed INTEGER NOT NULL DEFAULT 1,"
            "  links_json TEXT NOT NULL DEFAULT '',"
            "  remote_status TEXT NOT NULL DEFAULT '',"
            "  synced_status TEXT NOT NULL DEFAULT '',"
            "  issue_type TEXT NOT NULL DEFAULT '',"
            "  FOREIGN KEY (list_id) REFERENCES lists(id) ON DELETE CASCADE"
            ");"))) {
        return false;
    }

    if (!q.exec(QStringLiteral("CREATE INDEX IF NOT EXISTS idx_tasks_list_done_order ON tasks(list_id, done, sort_order);"))) {
        return false;
    }

    if (!q.exec(QStringLiteral("CREATE UNIQUE INDEX IF NOT EXISTS idx_tasks_list_remote_key ON tasks(list_id, remote_key) WHERE remote_key != '';"))) {
        return false;
    }

    if (!q.exec(QStringLiteral(
            "CREATE TABLE IF NOT EXISTS activity_log ("
            "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "  list_id TEXT NOT NULL,"
            "  list_name TEXT NOT NULL,"
            "  task_id INTEGER NOT NULL DEFAULT -1,"
            "  remote_key TEXT NOT NULL DEFAULT '',"
            "  task_description TEXT NOT NULL,"
            "  start_time_utc INTEGER NOT NULL,"
            "  runtime_seconds INTEGER NOT NULL,"
            "  stop_time_utc INTEGER NOT NULL,"
            "  worklog_synced INTEGER NOT NULL DEFAULT 0,"
            "  is_pomodoro_completed INTEGER NOT NULL DEFAULT 0"
            ");"))) {
        return false;
    }

    if (!q.exec(QStringLiteral("CREATE INDEX IF NOT EXISTS idx_activity_log_list ON activity_log(list_id, start_time_utc);"))) {
        return false;
    }

    if (!q.exec(QStringLiteral("CREATE INDEX IF NOT EXISTS idx_activity_log_time ON activity_log(start_time_utc);"))) {
        return false;
    }

    if (!q.exec(QStringLiteral(
            "CREATE TABLE IF NOT EXISTS app_settings ("
            "  key TEXT PRIMARY KEY,"
            "  value TEXT NOT NULL DEFAULT ''"
            ");"))) {
        return false;
    }

    if (!createRemoteOutbox(database)) {
        return false;
    }
    return true;
}

bool DatabaseSchema::migrateLegacyDatabase(QSqlDatabase database) {
    QSqlQuery q(database);

    auto ensureColumn = [&q](const QString& table, const QString& colDef) -> bool {
        const QString colName = colDef.section(QLatin1Char(' '), 0, 0);
        if (!q.exec(QStringLiteral("PRAGMA table_info(%1);").arg(table))) {
            return false;
        }
        bool found = false;
        while (q.next()) {
            if (q.value(1).toString().compare(colName, Qt::CaseInsensitive) == 0) {
                found = true;
                break;
            }
        }
        if (!found) {
            return q.exec(QStringLiteral("ALTER TABLE %1 ADD COLUMN %2;").arg(table, colDef));
        }
        return true;
    };

    if (!q.exec(QStringLiteral(
            "CREATE TABLE IF NOT EXISTS lists ("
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
            "  jira_jql TEXT NOT NULL DEFAULT '',"
            "  api_token TEXT NOT NULL DEFAULT '',"
            "  auto_worklog INTEGER NOT NULL DEFAULT 1,"
            "  sync_status_to_remote INTEGER NOT NULL DEFAULT 0,"
            "  status_mapping TEXT NOT NULL DEFAULT '',"
            "  priority_mapping TEXT NOT NULL DEFAULT ''"
            ");"))) {
        return false;
    }
    if (!ensureColumn(QStringLiteral("lists"), QStringLiteral("api_token TEXT NOT NULL DEFAULT ''"))) return false;
    if (!ensureColumn(QStringLiteral("lists"), QStringLiteral("auto_worklog INTEGER NOT NULL DEFAULT 1"))) return false;
    if (!ensureColumn(QStringLiteral("lists"), QStringLiteral("sync_status_to_remote INTEGER NOT NULL DEFAULT 0"))) return false;
    if (!ensureColumn(QStringLiteral("lists"), QStringLiteral("status_mapping TEXT NOT NULL DEFAULT ''"))) return false;
    if (!ensureColumn(QStringLiteral("lists"), QStringLiteral("priority_mapping TEXT NOT NULL DEFAULT ''"))) return false;
    if (!ensureColumn(QStringLiteral("lists"), QStringLiteral("onboarding_completed INTEGER NOT NULL DEFAULT 0"))) return false;

    if (!q.exec(QStringLiteral(
            "CREATE TABLE IF NOT EXISTS tasks ("
            "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "  list_id TEXT NOT NULL,"
            "  description TEXT NOT NULL,"
            "  done INTEGER NOT NULL DEFAULT 0,"
            "  status TEXT NOT NULL DEFAULT 'todo',"
            "  priority INTEGER NOT NULL DEFAULT 127,"
            "  creation_date TEXT NOT NULL DEFAULT '',"
            "  completion_date TEXT NOT NULL DEFAULT '',"
            "  duration_seconds INTEGER NOT NULL DEFAULT 0,"
            "  timer_seconds INTEGER NOT NULL DEFAULT 0,"
            "  sort_order INTEGER NOT NULL DEFAULT 0,"
            "  jira_key TEXT NOT NULL DEFAULT '',"
            "  jira_synced_seconds INTEGER NOT NULL DEFAULT 0,"
            "  details TEXT NOT NULL DEFAULT '',"
            "  comments_json TEXT NOT NULL DEFAULT '',"
            "  FOREIGN KEY (list_id) REFERENCES lists(id) ON DELETE CASCADE"
            ");"))) {
        return false;
    }
    if (!ensureColumn(QStringLiteral("tasks"), QStringLiteral("status TEXT NOT NULL DEFAULT 'todo'"))) return false;
    if (!ensureColumn(QStringLiteral("tasks"), QStringLiteral("details TEXT NOT NULL DEFAULT ''"))) return false;
    if (!ensureColumn(QStringLiteral("tasks"), QStringLiteral("comments_json TEXT NOT NULL DEFAULT ''"))) return false;
    if (!ensureColumn(QStringLiteral("tasks"), QStringLiteral("is_viewed INTEGER NOT NULL DEFAULT 1"))) return false;
    if (!q.exec(QStringLiteral("UPDATE tasks SET status = 'done' WHERE done = 1 AND status = 'todo';"))) return false;
    if (!q.exec(QStringLiteral("CREATE INDEX IF NOT EXISTS idx_tasks_list_done_order ON tasks(list_id, done, sort_order);"))) return false;

    if (!ensureUniqueRemoteKeyIndex(database)) {
        return false;
    }

    if (!q.exec(QStringLiteral(
            "CREATE TABLE IF NOT EXISTS activity_log ("
            "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "  list_id TEXT NOT NULL,"
            "  list_name TEXT NOT NULL,"
            "  task_id INTEGER NOT NULL DEFAULT -1,"
            "  jira_key TEXT NOT NULL DEFAULT '',"
            "  task_description TEXT NOT NULL,"
            "  start_time_utc INTEGER NOT NULL,"
            "  runtime_seconds INTEGER NOT NULL,"
            "  stop_time_utc INTEGER NOT NULL,"
            "  worklog_synced INTEGER NOT NULL DEFAULT 0,"
            "  is_pomodoro_completed INTEGER NOT NULL DEFAULT 0"
            ");"))) {
        return false;
    }

    if (!ensureColumn(QStringLiteral("activity_log"), QStringLiteral("is_pomodoro_completed INTEGER NOT NULL DEFAULT 0"))) return false;
    if (!q.exec(QStringLiteral("CREATE INDEX IF NOT EXISTS idx_activity_log_list ON activity_log(list_id, start_time_utc);"))) return false;
    if (!q.exec(QStringLiteral("CREATE INDEX IF NOT EXISTS idx_activity_log_time ON activity_log(start_time_utc);"))) return false;

    if (!q.exec(QStringLiteral(
            "CREATE TABLE IF NOT EXISTS app_settings ("
            "  key TEXT PRIMARY KEY,"
            "  value TEXT NOT NULL DEFAULT ''"
            ");"))) {
        return false;
    }
    return true;
}

// Changes waiting to be sent to a tracker (status, description, comment): written before the request,
// deleted once the tracker confirms it, so a failed request or a closed app does not lose them.
bool DatabaseSchema::createRemoteOutbox(QSqlDatabase database) {
    QSqlQuery q(database);
    return q.exec(QStringLiteral(
               "CREATE TABLE IF NOT EXISTS remote_outbox ("
               "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
               "  list_id TEXT NOT NULL,"
               "  remote_key TEXT NOT NULL,"
               "  kind TEXT NOT NULL,"
               "  payload TEXT NOT NULL DEFAULT '',"
               "  done INTEGER NOT NULL DEFAULT 0,"
               "  attempts INTEGER NOT NULL DEFAULT 0,"
               "  created_utc INTEGER NOT NULL DEFAULT 0,"
               "  claimed_until INTEGER NOT NULL DEFAULT 0,"
               "  FOREIGN KEY (list_id) REFERENCES lists(id) ON DELETE CASCADE"
               ");"))
        && q.exec(QStringLiteral("CREATE INDEX IF NOT EXISTS idx_remote_outbox_list ON remote_outbox(list_id, id);"))
        && addWorklogClaimColumn(database);
}

// GUI and TUI may run at once on the same database: a pending worklog (or outbox entry) is sent only by
// the process that claimed it, so it is never posted twice.
bool DatabaseSchema::addWorklogClaimColumn(QSqlDatabase database) {
    QSqlQuery q(database);
    if (!q.exec(QStringLiteral("PRAGMA table_info(activity_log);"))) return false;
    while (q.next()) {
        if (q.value(1).toString() == QLatin1String("worklog_claimed_until")) return true;
    }
    return q.exec(QStringLiteral("ALTER TABLE activity_log ADD COLUMN worklog_claimed_until INTEGER NOT NULL DEFAULT 0;"));
}

bool DatabaseSchema::addTaskLinksColumn(QSqlDatabase database) {
    QSqlQuery q(database);
    if (!q.exec(QStringLiteral("PRAGMA table_info(tasks);"))) return false;
    while (q.next()) {
        if (q.value(1).toString() == QLatin1String("links_json")) return true;
    }
    return q.exec(QStringLiteral("ALTER TABLE tasks ADD COLUMN links_json TEXT NOT NULL DEFAULT '';"));
}

// Version 8: columns named after Jira, from when it was the only tracker, get neutral names.
bool DatabaseSchema::renameTrackerColumns(QSqlDatabase database) {
    QSqlQuery q(database);
    const auto columnsOf = [&q](const QString& table) {
        QStringList columns;
        if (q.exec(QStringLiteral("PRAGMA table_info(%1);").arg(table))) {
            while (q.next()) columns << q.value(1).toString();
        }
        return columns;
    };
    const struct { const char* table; const char* from; const char* to; } renames[] = {
        {"tasks", "jira_key", "remote_key"},
        {"tasks", "jira_synced_seconds", "worklog_synced_seconds"},
        {"activity_log", "jira_key", "remote_key"},
        {"remote_outbox", "jira_key", "remote_key"},
        {"lists", "jira_url", "server_url"},
        {"lists", "jira_user", "server_user"},
        {"lists", "jira_jql", "remote_query"},
    };
    if (!database.transaction()) return false;
    bool ok = q.exec(QStringLiteral("DROP INDEX IF EXISTS idx_tasks_list_jira_key;"));
    for (const auto& r : renames) {
        if (!ok) break;
        const QStringList columns = columnsOf(QLatin1String(r.table));
        if (columns.contains(QLatin1String(r.from)) && !columns.contains(QLatin1String(r.to))) {
            ok = q.exec(QStringLiteral("ALTER TABLE %1 RENAME COLUMN %2 TO %3;")
                            .arg(QLatin1String(r.table), QLatin1String(r.from), QLatin1String(r.to)));
        }
    }
    ok = ok && q.exec(QStringLiteral("CREATE UNIQUE INDEX IF NOT EXISTS idx_tasks_list_remote_key ON tasks(list_id, remote_key) WHERE remote_key != '';"));
    if (!ok) {
        qWarning() << "DatabaseSchema: renaming the tracker columns failed:" << q.lastQuery() << q.lastError().text();
    }
    if (!ok || !database.commit()) {
        database.rollback();
        return false;
    }
    return true;
}

bool DatabaseSchema::addRemoteStatusColumns(QSqlDatabase database) {
    QSqlQuery q(database);
    if (!q.exec(QStringLiteral("PRAGMA table_info(tasks);"))) return false;
    QStringList columns;
    while (q.next()) columns << q.value(1).toString();
    q.finish();
    if (!columns.contains(QLatin1String("remote_status"))
        && !q.exec(QStringLiteral("ALTER TABLE tasks ADD COLUMN remote_status TEXT NOT NULL DEFAULT '';"))) {
        return false;
    }
    return columns.contains(QLatin1String("synced_status"))
        || q.exec(QStringLiteral("ALTER TABLE tasks ADD COLUMN synced_status TEXT NOT NULL DEFAULT '';"));
}


bool DatabaseSchema::addIssueTypeColumn(QSqlDatabase database) {
    QSqlQuery q(database);
    if (!q.exec(QStringLiteral("PRAGMA table_info(tasks);"))) return false;
    QStringList columns;
    while (q.next()) columns << q.value(1).toString();
    q.finish();
    return columns.contains(QLatin1String("issue_type"))
        || q.exec(QStringLiteral("ALTER TABLE tasks ADD COLUMN issue_type TEXT NOT NULL DEFAULT '';"));
}

// Lists of the old Todo.txt backend have long been stored in the database like any SQLite list;
// only their provider name was left over. From now on "SQLite" is the one local provider.
bool DatabaseSchema::normalizeLocalProviders(QSqlDatabase database) {
    QSqlQuery q(database);
    return q.exec(QStringLiteral(
        "UPDATE lists SET provider = 'SQLite' WHERE provider IS NULL OR provider IN ('', 'Todo.txt');"));
}
bool DatabaseSchema::addSyncFieldsColumn(QSqlDatabase database) {
    QSqlQuery q(database);
    if (!q.exec(QStringLiteral("PRAGMA table_info(lists);"))) return false;
    QStringList columns;
    while (q.next()) columns << q.value(1).toString();
    q.finish();
    return columns.contains(QLatin1String("sync_fields_to_remote"))
        || q.exec(QStringLiteral("ALTER TABLE lists ADD COLUMN sync_fields_to_remote INTEGER NOT NULL DEFAULT 1;"));
}
} // namespace gofi
