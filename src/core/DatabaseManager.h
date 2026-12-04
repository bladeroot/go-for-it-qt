#pragma once

#include "ActivityRepository.h"
#include "DatabaseBackup.h"
#include "DatabaseSchema.h"
#include "ListRepository.h"
#include "OutboxRepository.h"
#include "Schedule.h"
#include "TaskRepository.h"
#include "../todotxt/TxtTask.h"
#include <QDateTime>
#include <QSqlDatabase>
#include <QString>
#include <QVariantMap>
#include <QVector>
#include <optional>

namespace gofi {

class DatabaseManager {
public:
    static DatabaseManager& instance();

    bool initialize(const QString& customDbPath = {});
    // The file initialize() opens for this argument: the custom path, else Storage/databasePath from
    // settings.ini, else AppPaths::dataDir()/goforit.db (creates the directory, like initialize()).
    static QString resolveDatabasePath(const QString& customDbPath = {});
    void close();
    [[nodiscard]] bool isOpen() const;
    bool beginTransaction();
    bool commitTransaction();
    bool rollbackTransaction();
    [[nodiscard]] QString databasePath() const { return m_dbPath; }

    // Database Backup & Relocation (delegated to DatabaseBackup)
    [[nodiscard]] DatabaseBackup& backup() { return m_backup; }
    [[nodiscard]] const DatabaseBackup& backup() const { return m_backup; }
    bool relocateDatabase(const QString& newDbPath, bool copyExisting = true);
    bool exportDatabaseBackup(const QString& destinationFilePath) const;
    bool importDatabaseBackup(const QString& sourceFilePath);

    // Key-Value App Settings inside SQLite
    [[nodiscard]] QVariant getSetting(const QString& key, const QVariant& defaultValue = {}) const;
    bool setSetting(const QString& key, const QVariant& value);

    // Lists Repository
    [[nodiscard]] ListRepository& lists() { return m_listRepo; }
    [[nodiscard]] const ListRepository& lists() const { return m_listRepo; }

    // Lists CRUD (delegated to ListRepository)
    [[nodiscard]] QVector<TodoListEntry> loadLists() const;
    bool saveList(const TodoListEntry& entry, int sortOrder);
    bool updateListStatusMapping(const QString& listId, const QVariantMap& mapping);
    bool removeList(const QString& listId, bool* notFound = nullptr);
    bool updateListsOrder(const QVector<TodoListEntry>& entries);

    // Tasks Repository
    [[nodiscard]] TaskRepository& tasks() { return m_taskRepo; }
    [[nodiscard]] const TaskRepository& tasks() const { return m_taskRepo; }

    // Tasks CRUD (delegated to TaskRepository)
    [[nodiscard]] std::optional<TxtTask> loadTask(qint64 taskId, bool* queryError = nullptr) const;
    [[nodiscard]] QVector<TxtTask> loadTasks(const QStringList& listIds, bool done) const;
    [[nodiscard]] QVector<TxtTask> loadTasks(const QString& listId, bool done) const;
    [[nodiscard]] int countAllTasksInLists(const QStringList& listIds) const;
    [[nodiscard]] int countAllTasksInList(const QString& listId) const;
    [[nodiscard]] bool isOnboardingCompleted(const QString& listId) const;
    bool setOnboardingCompleted(const QString& listId, bool completed = true);
    qint64 insertTask(const QString& listId, const TxtTask& task, int sortOrder);
    qint64 insertTaskOnTopAndReorder(const QString& listId, const TxtTask& task, const QVector<TxtTask>& existingTasks);
    bool updateTask(const TxtTask& task);
    // PRAGMA data_version: changes when another connection (the GUI or the TUI in another process) commits.
    [[nodiscard]] qint64 dataVersion() const;
    // A digest of the lists table, to tell whether another process changed the lists themselves.
    [[nodiscard]] QString listsSignature() const;
    bool updateTaskFields(const TxtTask& task, unsigned fields);
    // Appends a comment to the comments stored in the database; returns the new list, or nothing on error.
    std::optional<QVariantList> appendTaskComment(qint64 taskId, const QVariantMap& comment);
    bool markTaskViewed(qint64 taskId, bool viewed = true);
    bool updateTaskDoneAndOrder(const TxtTask& task, int sortOrder);
    bool moveTaskDoneAndReorder(const TxtTask& task, int newOrder, const QMap<QString, QVector<TxtTask>>& remainingPerList, bool remainingDone);
    bool updateTaskTimer(qint64 taskId, quint32 timerSeconds, quint32 worklogSyncedSeconds = 0);
    bool deleteTask(qint64 taskId);
    bool deleteTaskAndReorder(qint64 taskId, const QString& listId, bool done, const QVector<TxtTask>& remainingTasks);
    bool deleteDoneTasks(const QString& listId);
    bool deleteDoneTasks(const QStringList& listIds);
    bool replaceListTasksOrders(const QString& listId, bool done, const QVector<TxtTask>& tasks);
    bool renameRemoteIssueKey(const QString& listId, const QString& oldKey, const QString& newKey);
    bool upsertRemoteIssueTask(const QString& listId,
                               const QString& issueKey,
                               const QString& description,
                               const QString& localStatus,
                               quint8 priority,
                               quint32 durationSeconds,
                               const QString& details = {},
                               const QVariantList& comments = {},
                               bool* outIsNew = nullptr,
                               QString* outOldStatus = nullptr,
                               // true: `details` / `comments` are the tracker's complete current value, so an
                               // empty one clears the stored value; false: empty means "not fetched", keep it.
                               bool replaceDetails = false,
                               bool replaceComments = false);

    // Changes waiting to be sent to a tracker
    [[nodiscard]] OutboxRepository& outbox() { return m_outboxRepo; }

    // Activity Repository
    [[nodiscard]] ActivityRepository& activity() { return m_activityRepo; }
    [[nodiscard]] const ActivityRepository& activity() const { return m_activityRepo; }

    // Activity Log CRUD (delegated to ActivityRepository)
    qint64 insertActivityLog(const QString& listId,
                             const QString& listName,
                             qint64 taskId,
                             const QString& remoteKey,
                             const QString& taskDescription,
                             const QDateTime& startTimeUtc,
                             quint32 runtimeSeconds,
                             const QDateTime& stopTimeUtc,
                             bool worklogSynced = false,
                             bool isPomodoroCompleted = false);
    bool markActivityWorklogSynced(qint64 logId);
    // worklog_synced: 0 = not posted, 1 = confirmed, 2 = pending (posted, no confirmation yet).
    bool markActivityWorklogPending(qint64 logId);
    // Claims a pending worklog for posting for `ttlSeconds`; false if another process holds the claim.
    bool claimActivityWorklog(qint64 logId, int ttlSeconds);
    [[nodiscard]] QVector<ActivityRecord> loadPendingWorklogs(const QString& listId, const QDateTime& sinceUtc) const;
    [[nodiscard]] QVector<ActivityRecord> loadActivityLogs(const QDateTime& startUtc = {},
                                                           const QDateTime& endUtc = {},
                                                           const QString& listId = {}) const;

    friend class CredentialStore;
    friend class TaskRepository;
    friend class ListRepository;
    friend class ActivityRepository;
    friend class OutboxRepository;
    friend class DatabaseBackup;

private:
    DatabaseManager();
    ~DatabaseManager();

    bool createSchema();
    bool createSchemaForDb(QSqlDatabase database);
    [[nodiscard]] QSqlDatabase db() const;

    QString m_connectionName = QStringLiteral("gofi_sqlite_conn");
    QString m_dbPath;
    bool m_initFailed = false;
    ListRepository m_listRepo;
    TaskRepository m_taskRepo;
    ActivityRepository m_activityRepo;
    OutboxRepository m_outboxRepo;
    DatabaseBackup m_backup;
};

} // namespace gofi
