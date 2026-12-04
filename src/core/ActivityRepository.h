#pragma once

#include <QDateTime>
#include <QSqlDatabase>
#include <QString>
#include <QVector>

namespace gofi {

class DatabaseManager;

struct ActivityRecord {
    qint64 id = -1;
    QString listId;
    QString listName;
    qint64 taskId = -1;
    QString remoteKey;
    QString taskDescription;
    QDateTime startTimeUtc;
    quint32 runtimeSeconds = 0;
    QDateTime stopTimeUtc;
    bool worklogSynced = false;
    bool worklogPending = false;  // posted, not confirmed by the tracker yet (or the post failed)
    bool isPomodoroCompleted = false;
};

class ActivityRepository {
public:
    explicit ActivityRepository(DatabaseManager* db = nullptr);

    // Activity Log CRUD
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
    [[nodiscard]] int countPendingWorklogs() const;
    // Gives up on a pending worklog: it goes back to "not posted" and is not retried.
    bool discardPendingWorklog(qint64 logId);
    [[nodiscard]] QVector<ActivityRecord> loadActivityLogs(const QDateTime& startUtc = {},
                                                           const QDateTime& endUtc = {},
                                                           const QString& listId = {}) const;

private:
    [[nodiscard]] QSqlDatabase db() const;

    DatabaseManager* m_dbManager = nullptr;
};

} // namespace gofi
