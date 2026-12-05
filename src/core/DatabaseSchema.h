#pragma once

#include <QSqlDatabase>

namespace gofi {

class DatabaseSchema {
public:
    static constexpr int CurrentSchemaVersion = 11;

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
    // Version 9: tasks.remote_status (the tracker status seen by the last sync) and tasks.synced_status
    // (the local status that sync set), so a local status change is kept until the tracker's changes.
    static bool addRemoteStatusColumns(QSqlDatabase database);
    // Version 10: tasks.issue_type, the tracker's issue type (Jira / YouTrack type, Redmine tracker, issue / merge request).
    static bool addIssueTypeColumn(QSqlDatabase database);
    static bool normalizeLocalProviders(QSqlDatabase database);
};

} // namespace gofi
