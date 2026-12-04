#pragma once

#include <QSqlDatabase>
#include <QString>
#include <QVector>

namespace gofi {

class DatabaseManager;

// A change waiting to be sent to a tracker (table remote_outbox).
struct OutboxEntry {
    qint64 id = -1;
    QString listId;
    QString issueKey;
    QString kind;      // "status", "description", "comment", "title" or "priority"
    QString payload;   // local status, description text or comment text
    bool done = false; // status: closed (true) or reopened
    int attempts = 0;
    qint64 createdUtc = 0;  // seconds since the epoch
};

class OutboxRepository {
public:
    static constexpr const char* StatusKind = "status";
    static constexpr const char* DescriptionKind = "description";
    static constexpr const char* CommentKind = "comment";
    static constexpr const char* TitleKind = "title";        // payload: the tracker title
    static constexpr const char* PriorityKind = "priority";  // payload: local priority "A".."E" or "none"

    explicit OutboxRepository(DatabaseManager* db = nullptr);

    // Adds a change. A status or description replaces the earlier one of the same issue (only the latest
    // counts); comments are all kept. Returns the new id, or -1.
    qint64 addOutboxEntry(const OutboxEntry& entry);
    [[nodiscard]] QVector<OutboxEntry> loadOutbox(const QString& listId) const;
    // Every list's entries, oldest first (the "waiting for the tracker" view).
    [[nodiscard]] QVector<OutboxEntry> loadAllOutbox() const;
    [[nodiscard]] int countOutbox() const;
    // Claims the entry for sending for `ttlSeconds` and counts one more attempt. Returns the new attempt
    // number, or -1 if the entry is gone or another process (GUI and TUI on one database) holds the claim.
    int claimOutboxEntry(qint64 id, int ttlSeconds);
    bool deleteOutboxEntry(qint64 id);

private:
    [[nodiscard]] QSqlDatabase db() const;
    DatabaseManager* m_dbManager;
};

} // namespace gofi
