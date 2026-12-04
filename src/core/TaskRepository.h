#pragma once

#include "../todotxt/TxtTask.h"
#include <QHash>
#include <QMap>
#include <QSqlDatabase>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVector>
#include <optional>

namespace gofi {

class DatabaseManager;

// A tracker task of any list, for resolving references between tasks (see AppController::getTaskLinksById).
struct RemoteTaskRef {
    qint64 id = -1;
    QString listId;
    QString listName;
    QString remoteKey;
    bool done = false;
    QString status;
    QString description;
    QString details;
    QVariantList links;  // related issues reported by the tracker (TxtTask::links)
};

// The status bookkeeping of one tracker task (see DatabaseSchema::addRemoteStatusColumns).
struct RemoteStatusState {
    QString status;        // current local status
    QString remoteStatus;  // tracker status seen by the last sync
    QString syncedStatus;  // local status the last sync set
    QVariantList links;    // related issues as the last sync stored them
};

class TaskRepository {
public:
    explicit TaskRepository(DatabaseManager* db = nullptr);

    // Tasks CRUD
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
    bool updateTaskFields(const TxtTask& task, unsigned fields);
    // Appends a comment to the comments stored in the database; returns the new list, or nothing on error.
    std::optional<QVariantList> appendTaskComment(qint64 taskId, const QVariantMap& comment);
    // Replaces the related issues of a tracker task (see TxtTask::links).
    bool setRemoteIssueLinks(const QString& listId, const QString& issueKey, const QVariantList& links);
    bool setRemoteIssueType(const QString& listId, const QString& issueKey, const QString& issueType);
    // Every task with a tracker key, in all lists.
    [[nodiscard]] QVector<RemoteTaskRef> loadRemoteTaskRefs() const;
    // Status bookkeeping of a list's tracker tasks, by key.
    [[nodiscard]] QHash<QString, RemoteStatusState> loadRemoteStatusStates(const QString& listId) const;
    bool setRemoteStatusSeen(const QString& listId, const QString& issueKey, const QString& remoteStatus, const QString& syncedStatus);
    bool markTaskViewed(qint64 taskId, bool viewed = true);
    bool updateTaskDoneAndOrder(const TxtTask& task, int sortOrder);
    bool moveTaskDoneAndReorder(const TxtTask& task, int newOrder, const QMap<QString, QVector<TxtTask>>& remainingPerList, bool remainingDone);
    bool updateTaskTimer(qint64 taskId, quint32 timerSeconds, quint32 worklogSyncedSeconds = 0);
    bool deleteTask(qint64 taskId);
    bool deleteTaskAndReorder(qint64 taskId, const QString& listId, bool done, const QVector<TxtTask>& remainingTasks);
    bool deleteDoneTasks(const QString& listId);
    bool deleteDoneTasks(const QStringList& listIds);
    bool replaceListTasksOrders(const QString& listId, bool done, const QVector<TxtTask>& tasks);
    // Renames a remote issue key in one list (tasks and activity_log), e.g. when a tracker changes
    // its id scheme. Does nothing if the new key is already used in that list. Returns false on
    // a database error.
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

private:
    [[nodiscard]] QSqlDatabase db() const;

    DatabaseManager* m_dbManager = nullptr;
};

} // namespace gofi
