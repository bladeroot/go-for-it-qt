#pragma once

#include "Schedule.h"
#include <QSqlDatabase>
#include <QString>
#include <QVariantMap>
#include <QVector>

namespace gofi {

class DatabaseManager;

struct TodoListEntry {
    QString id;
    QString name;
    QString provider = QStringLiteral("SQLite");
    QString directoryPath;
    QString todoFilePath;
    QString doneFilePath;
    QString activityLogPath;
    bool logTimerInTxt = true;
    bool addCreationDates = true;
    int reminderTime = -1;
    Schedule customSchedule;
    QString serverUrl;
    QString serverUser;
    QString remoteQuery;
    QString apiToken;
    bool autoWorklog = true;
    bool syncStatusToRemote = false;
    bool syncFieldsToRemote = true;  // send title / priority edits (schema version 12)
    QVariantMap statusMapping; // remoteStatusName -> "todo" | "in_progress" | "review" | "waiting" | "blocked" | "paused" | "done" | "canceled"
    QVariantMap priorityMapping; // remotePriorityName -> "A" | "B" | "C" | "D" | "E" | "none"
};

// A list kept only in the local database (provider "SQLite"); every other provider is a tracker.
// Schema version 11 turned the legacy "Todo.txt" and empty providers into "SQLite".
[[nodiscard]] inline bool isLocalProvider(const QString& provider) {
    return provider.isEmpty() || provider == QLatin1String("SQLite");
}

class ListRepository {
public:
    explicit ListRepository(DatabaseManager* db = nullptr);

    // Lists CRUD
    [[nodiscard]] QVector<TodoListEntry> loadLists() const;
    bool saveList(const TodoListEntry& entry, int sortOrder);
    bool updateListStatusMapping(const QString& listId, const QVariantMap& mapping);
    bool removeList(const QString& listId, bool* notFound = nullptr);
    bool updateListsOrder(const QVector<TodoListEntry>& entries);

private:
    [[nodiscard]] QSqlDatabase db() const;
    [[nodiscard]] QString databasePath() const;

    DatabaseManager* m_dbManager = nullptr;
};

} // namespace gofi
