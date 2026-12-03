#pragma once

#include <QSqlDatabase>

namespace gofi {

class DatabaseSchema {
public:
    static constexpr int CurrentSchemaVersion = 8;

    static bool createSchema(QSqlDatabase database);
    [[nodiscard]] static int userVersion(QSqlDatabase database);
    static bool setUserVersion(QSqlDatabase database, int version);

private:
    static bool initializeFreshDatabase(QSqlDatabase database);
    static bool migrateLegacyDatabase(QSqlDatabase database);
    static bool ensureUniqueRemoteKeyIndex(QSqlDatabase database);
    static bool createRemoteOutbox(QSqlDatabase database);
    static bool addWorklogClaimColumn(QSqlDatabase database);
    // tasks.links_json: related issues reported by the tracker (version 7).
    static bool addTaskLinksColumn(QSqlDatabase database);
    // Version 8: jira_key -> remote_key, jira_url -> server_url and the other Jira-named columns.
    static bool renameTrackerColumns(QSqlDatabase database);
};

} // namespace gofi
