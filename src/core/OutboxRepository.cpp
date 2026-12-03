#include "OutboxRepository.h"
#include "DatabaseManager.h"
#include "DatabaseSerialization.h"

#include <QDateTime>
#include <QSqlQuery>
#include <QVariant>

namespace gofi {

OutboxRepository::OutboxRepository(DatabaseManager* db)
    : m_dbManager(db)
{
}

QSqlDatabase OutboxRepository::db() const {
    return m_dbManager ? m_dbManager->db() : DatabaseManager::instance().db();
}

qint64 OutboxRepository::addOutboxEntry(const OutboxEntry& entry) {
    if (entry.listId.isEmpty() || entry.issueKey.isEmpty() || entry.kind.isEmpty()) return -1;
    QSqlDatabase database = db();
    if (!database.transaction()) return -1;
    QSqlQuery q(database);
    if (entry.kind != QLatin1String(CommentKind)) {
        q.prepare(QStringLiteral("DELETE FROM remote_outbox WHERE list_id = :list_id AND remote_key = :key AND kind = :kind"));
        q.bindValue(QStringLiteral(":list_id"), entry.listId);
        q.bindValue(QStringLiteral(":key"), entry.issueKey);
        q.bindValue(QStringLiteral(":kind"), entry.kind);
        if (!q.exec()) {
            database.rollback();
            return -1;
        }
    }
    q.prepare(QStringLiteral(
        "INSERT INTO remote_outbox (list_id, remote_key, kind, payload, done, attempts, created_utc) "
        "VALUES (:list_id, :key, :kind, :payload, :done, 0, :created)"));
    q.bindValue(QStringLiteral(":list_id"), entry.listId);
    q.bindValue(QStringLiteral(":key"), entry.issueKey);
    q.bindValue(QStringLiteral(":kind"), entry.kind);
    q.bindValue(QStringLiteral(":payload"), nonNullString(entry.payload));
    q.bindValue(QStringLiteral(":done"), entry.done ? 1 : 0);
    q.bindValue(QStringLiteral(":created"), QDateTime::currentSecsSinceEpoch());
    if (!q.exec()) {
        database.rollback();
        return -1;
    }
    const qint64 id = q.lastInsertId().toLongLong();
    return database.commit() ? id : -1;
}

QVector<OutboxEntry> OutboxRepository::loadOutbox(const QString& listId) const {
    QVector<OutboxEntry> entries;
    QSqlQuery q(db());
    q.prepare(QStringLiteral("SELECT id, list_id, remote_key, kind, payload, done, attempts FROM remote_outbox "
                             "WHERE list_id = :list_id ORDER BY id"));
    q.bindValue(QStringLiteral(":list_id"), listId);
    if (!q.exec()) return entries;
    while (q.next()) {
        OutboxEntry e;
        e.id = q.value(0).toLongLong();
        e.listId = q.value(1).toString();
        e.issueKey = q.value(2).toString();
        e.kind = q.value(3).toString();
        e.payload = q.value(4).toString();
        e.done = q.value(5).toInt() != 0;
        e.attempts = q.value(6).toInt();
        entries.append(e);
    }
    return entries;
}

int OutboxRepository::claimOutboxEntry(qint64 id, int ttlSeconds) {
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    QSqlQuery q(db());
    q.prepare(QStringLiteral("UPDATE remote_outbox SET attempts = attempts + 1, claimed_until = :until "
                             "WHERE id = :id AND claimed_until <= :now"));
    q.bindValue(QStringLiteral(":until"), now + ttlSeconds);
    q.bindValue(QStringLiteral(":now"), now);
    q.bindValue(QStringLiteral(":id"), id);
    if (!q.exec() || q.numRowsAffected() <= 0) return -1;
    q.prepare(QStringLiteral("SELECT attempts FROM remote_outbox WHERE id = :id"));
    q.bindValue(QStringLiteral(":id"), id);
    return (q.exec() && q.next()) ? q.value(0).toInt() : -1;
}

bool OutboxRepository::deleteOutboxEntry(qint64 id) {
    QSqlQuery q(db());
    q.prepare(QStringLiteral("DELETE FROM remote_outbox WHERE id = :id"));
    q.bindValue(QStringLiteral(":id"), id);
    return q.exec() && q.numRowsAffected() > 0;
}

} // namespace gofi
