#include "IssueTrackerService.h"
#include "CredentialStore.h"
#include "OutboxRepository.h"
#include "trackers/TrackerCommon.h"
#include "trackers/GitHubProvider.h"
#include "trackers/GitLabProvider.h"
#include "trackers/JiraProvider.h"
#include "trackers/NextcloudProvider.h"
#include "trackers/RedmineProvider.h"
#include "trackers/TodoistProvider.h"
#include "trackers/YouTrackProvider.h"
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkReply>
#include <QRegularExpression>
#include <QSet>
#include <QStandardPaths>
#include <QUrl>
#include <QUrlQuery>
#include <QXmlStreamReader>

namespace gofi {


IssueTrackerService::IssueTrackerService(QObject* parent)
    : QObject(parent)
{
    initProviders();
    connect(this, &IssueTrackerService::remoteChangeConfirmed, this, &IssueTrackerService::onRemoteChangeConfirmed);
}

static QString outboxSlot(const QString& listId, const QString& issueKey, const QString& kind) {
    return listId + QLatin1Char('|') + issueKey + QLatin1Char('|') + kind;
}

void IssueTrackerService::queueStatusChange(const TodoListEntry& listEntry, const QString& issueKey, bool done,
                                            const QString& localStatus) {
    // Same conditions as the direct update: opt-in per list, never GitHub PRs / GitLab MRs.
    if (!listEntry.syncStatusToRemote || issueKey.trimmed().isEmpty() || listEntry.apiToken.trimmed().isEmpty()) return;
    if (issueKey.startsWith(QStringLiteral("PR#")) || issueKey.startsWith(QStringLiteral("MR!"))) return;
    OutboxEntry e;
    e.listId = listEntry.id;
    e.issueKey = issueKey;
    e.kind = QString::fromLatin1(OutboxRepository::StatusKind);
    e.payload = localStatus;
    e.done = done;
    e.id = DatabaseManager::instance().outbox().addOutboxEntry(e);
    if (e.id >= 0) {
        emit outboxChanged();
        sendOutboxEntry(listEntry, e);
    }
}

bool IssueTrackerService::canSendStatus(const TodoListEntry& listEntry, const QString& localStatus) {
    const QString& provider = listEntry.provider;
    const bool reopening = localStatus.isEmpty() || localStatus == QLatin1String("todo");
    if (provider == QLatin1String("Jira")) return true;  // a missing transition keeps the status local
    if (provider == QLatin1String("YouTrack")) {
        return reopening || localStatus == QLatin1String("in_progress") || !remoteStatusMappedTo(listEntry.statusMapping, localStatus).isEmpty();
    }
    if (provider == QLatin1String("Redmine")) {
        return reopening || resolveRedmineOpenStatusId(listEntry.statusMapping, localStatus) > 0;
    }
    if (provider == QLatin1String("Nextcloud")) {
        return reopening || localStatus == QLatin1String("in_progress");
    }
    return false;  // GitHub, GitLab, Todoist: open or closed only
}

void IssueTrackerService::queueDescriptionChange(const TodoListEntry& listEntry, const QString& issueKey,
                                                 const QString& markdownDetails) {
    if (issueKey.trimmed().isEmpty() || normalizeBaseUrl(listEntry.serverUrl).isEmpty()) return;
    OutboxEntry e;
    e.listId = listEntry.id;
    e.issueKey = issueKey;
    e.kind = QString::fromLatin1(OutboxRepository::DescriptionKind);
    e.payload = markdownDetails;
    e.id = DatabaseManager::instance().outbox().addOutboxEntry(e);
    if (e.id >= 0) {
        emit outboxChanged();
        sendOutboxEntry(listEntry, e);
    }
}

void IssueTrackerService::queueComment(const TodoListEntry& listEntry, const QString& issueKey,
                                       const QString& markdownComment) {
    if (issueKey.trimmed().isEmpty() || markdownComment.trimmed().isEmpty() || normalizeBaseUrl(listEntry.serverUrl).isEmpty()) return;
    OutboxEntry e;
    e.listId = listEntry.id;
    e.issueKey = issueKey;
    e.kind = QString::fromLatin1(OutboxRepository::CommentKind);
    e.payload = markdownComment;
    e.id = DatabaseManager::instance().outbox().addOutboxEntry(e);
    if (e.id >= 0) {
        emit outboxChanged();
        sendOutboxEntry(listEntry, e);
    }
}

void IssueTrackerService::flushOutbox(const TodoListEntry& listEntry) {
    for (const OutboxEntry& e : DatabaseManager::instance().outbox().loadOutbox(listEntry.id)) {
        sendOutboxEntry(listEntry, e);
    }
}

void IssueTrackerService::sendOutboxEntry(const TodoListEntry& listEntry, const OutboxEntry& entry) {
    auto& outbox = DatabaseManager::instance().outbox();
    // The claim also keeps a second process (GUI and TUI on one database) from sending it at the same time.
    const int attempts = outbox.claimOutboxEntry(entry.id, 120);
    if (attempts < 0) return;
    if (attempts > MaxOutboxAttempts) {
        outbox.deleteOutboxEntry(entry.id);
        emit outboxChanged();
        const QString msg = (entry.kind == QLatin1String(OutboxRepository::StatusKind)
                                 ? tr("Gave up sending the status of %1 to %2 after %3 attempts.")
                                 : entry.kind == QLatin1String(OutboxRepository::DescriptionKind)
                                       ? tr("Gave up sending the description of %1 to %2 after %3 attempts.")
                                 : entry.kind == QLatin1String(OutboxRepository::CommentKind)
                                       ? tr("Gave up sending a comment on %1 to %2 after %3 attempts.")
                                       : tr("Gave up sending a change of %1 to %2 after %3 attempts."))
                                .arg(entry.issueKey, listEntry.provider).arg(MaxOutboxAttempts);
        setStatusMessage(msg);
        emit syncFailed(listEntry.id, msg);
        return;
    }
    m_outboxInFlight[outboxSlot(entry.listId, entry.issueKey, entry.kind)].append(entry.id);
    if (m_outboxSender) {
        m_outboxSender(listEntry, entry);
    } else if (entry.kind == QLatin1String(OutboxRepository::StatusKind)) {
        updateIssueStatusRemote(listEntry, entry.issueKey, entry.done, entry.payload);
    } else if (entry.kind == QLatin1String(OutboxRepository::DescriptionKind)) {
        updateIssueDescription(listEntry, entry.issueKey, entry.payload);
    } else if (entry.kind == QLatin1String(OutboxRepository::CommentKind)) {
        postIssueComment(listEntry, entry.issueKey, entry.payload);
    } else if (entry.kind == QLatin1String(OutboxRepository::TitleKind) || entry.kind == QLatin1String(OutboxRepository::PriorityKind)) {
        updateIssueFieldRemote(listEntry, entry.issueKey, entry.kind, entry.payload);
    }
}

void IssueTrackerService::onRemoteChangeConfirmed(const QString& listId, const QString& issueKey, const QString& kind) {
    dropOutboxInFlight(listId, issueKey, kind);
    if (kind == QLatin1String("status")) {
        // The tracker has the status now: the next sync takes the tracker's status again, whatever it is,
        // instead of keeping the local one as an unsent local change.
        DatabaseManager::instance().tasks().setRemoteStatusSeen(listId, issueKey, QString(), QString());
    }
}

void IssueTrackerService::dropOutboxInFlight(const QString& listId, const QString& issueKey, const QString& kind) {
    auto it = m_outboxInFlight.find(outboxSlot(listId, issueKey, kind));
    if (it == m_outboxInFlight.end() || it->isEmpty()) return;
    DatabaseManager::instance().outbox().deleteOutboxEntry(it->takeFirst());
    if (it->isEmpty()) m_outboxInFlight.erase(it);
    emit outboxChanged();
}

void IssueTrackerService::initProviders() {
    m_providers.emplace(QStringLiteral("Jira"), std::make_unique<JiraProvider>(this));
    m_providers.emplace(QStringLiteral("GitHub"), std::make_unique<GitHubProvider>(this));
    m_providers.emplace(QStringLiteral("GitLab"), std::make_unique<GitLabProvider>(this));
    m_providers.emplace(QStringLiteral("Redmine"), std::make_unique<RedmineProvider>(this));
    m_providers.emplace(QStringLiteral("YouTrack"), std::make_unique<YouTrackProvider>(this));
    m_providers.emplace(QStringLiteral("Todoist"), std::make_unique<TodoistProvider>(this));
    m_providers.emplace(QStringLiteral("Nextcloud"), std::make_unique<NextcloudProvider>(this));
}

IssueTrackerProvider* IssueTrackerService::providerFor(const QString& name) const {
    const auto it = m_providers.find(name);
    return (it != m_providers.end()) ? it->second.get() : nullptr;
}

QString IssueTrackerService::normalizeBaseUrl(const QString& rawUrl) {
    QString u = rawUrl.trimmed();
    if (u.isEmpty()) return u;
    if (!u.startsWith(QStringLiteral("http://"), Qt::CaseInsensitive)
        && !u.startsWith(QStringLiteral("https://"), Qt::CaseInsensitive)) {
        u = QStringLiteral("https://") + u;
    }
    // Strip common web UI suffixes if the user pasted a board/project/issue link
    const QStringList uiSuffixes = {
        QStringLiteral("/jira/software"),
        QStringLiteral("/jira/core"),
        QStringLiteral("/jira/servicedesk"),
        QStringLiteral("/secure/"),
        QStringLiteral("/browse/"),
        QStringLiteral("/projects/"),
        QStringLiteral("/issues")
    };
    for (const QString& marker : uiSuffixes) {
        const int pos = u.indexOf(marker, 8, Qt::CaseInsensitive);
        if (pos > 0) {
            u = u.left(pos);
            break;
        }
    }
    while (u.endsWith(QLatin1Char('/'))) {
        u.chop(1);
    }
    return u;
}

void IssueTrackerService::applyAuthHeader(QNetworkRequest& req, const TodoListEntry& entry, bool forceBearerAuth) {
    req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
    req.setRawHeader("Accept", "application/json");
    req.setRawHeader("User-Agent", "Go-For-It-Qt");
    req.setTransferTimeout(25000); // 25 seconds timeout to prevent hanging connections

    const QUrl reqUrl = req.url();
    if (reqUrl.scheme().compare(QStringLiteral("http"), Qt::CaseInsensitive) == 0 && !entry.apiToken.trimmed().isEmpty()) {
        const QString host = reqUrl.host();
        if (host != QStringLiteral("localhost") && host != QStringLiteral("127.0.0.1")) {
            const QString warnMsg = QStringLiteral("Security warning: Transmitting API token over unencrypted HTTP to %1!").arg(host);
            qWarning() << warnMsg;
            setStatusMessage(warnMsg);
        }
    }

    const QString user = entry.serverUser.trimmed();
    const QString token = entry.apiToken.trimmed();
    if (entry.provider == QStringLiteral("GitHub")) {
        req.setRawHeader("Accept", "application/vnd.github+json");
        if (!token.isEmpty()) {
            req.setRawHeader("Authorization", QByteArray("Bearer ") + token.toUtf8());
        }
    } else if (entry.provider == QStringLiteral("GitLab")) {
        if (!token.isEmpty()) {
            req.setRawHeader("PRIVATE-TOKEN", token.toUtf8());
            req.setRawHeader("Authorization", QByteArray("Bearer ") + token.toUtf8());
        }
    } else if (entry.provider == QStringLiteral("Redmine")) {
        if (!token.isEmpty()) {
            req.setRawHeader("X-Redmine-API-Key", token.toUtf8());
        }
        if (!user.isEmpty() && !token.isEmpty()) {
            const QByteArray credentials = (user + QLatin1Char(':') + token).toUtf8().toBase64();
            req.setRawHeader("Authorization", QByteArray("Basic ") + credentials);
        }
    } else if (entry.provider == QStringLiteral("Todoist")) {
        if (!token.isEmpty()) {
            req.setRawHeader("Authorization", QByteArray("Bearer ") + token.toUtf8());
        }
    } else if (entry.provider == QStringLiteral("Nextcloud")) {
        if (!user.isEmpty() && !token.isEmpty()) {
            const QByteArray credentials = (user + QLatin1Char(':') + token).toUtf8().toBase64();
            req.setRawHeader("Authorization", QByteArray("Basic ") + credentials);
        } else if (!token.isEmpty()) {
            req.setRawHeader("Authorization", QByteArray("Bearer ") + token.toUtf8());
        }
    } else if (!forceBearerAuth && !(m_jiraBearerTokens.contains(entry.id) && m_jiraBearerTokens.value(entry.id) == entry.apiToken) && entry.provider == QStringLiteral("Jira") && !user.isEmpty()) {
        const QByteArray credentials = (user + QLatin1Char(':') + token).toUtf8().toBase64();
        req.setRawHeader("Authorization", QByteArray("Basic ") + credentials);
    } else if (!token.isEmpty()) {
        req.setRawHeader("Authorization", QByteArray("Bearer ") + token.toUtf8());
    }
}

void IssueTrackerService::setSyncing(bool value) {
    if (!value) {
        m_activeSyncRequests = 0;
    }
    if (m_syncing == value) return;
    m_syncing = value;
    emit syncingChanged();
}

void IssueTrackerService::startSyncOperation() {
    m_activeSyncRequests++;
    if (!m_syncing) {
        m_syncing = true;
        emit syncingChanged();
    }
}

void IssueTrackerService::endSyncOperation() {
    m_activeSyncRequests = qMax(0, m_activeSyncRequests - 1);
    if (m_activeSyncRequests == 0 && m_syncing) {
        m_syncing = false;
        emit syncingChanged();
    }
}

void IssueTrackerService::setStatusMessage(const QString& msg) {
    if (m_lastStatusMessage == msg) return;
    m_lastStatusMessage = msg;
    emit statusMessageChanged();
}



void IssueTrackerService::fetchRemotePriorities(const QString& provider,
                                                const QString& serverUrl,
                                                const QString& username,
                                                const QString& apiToken,
                                                const QVariantMap& existingMapping)
{
    auto* p = providerFor(provider);
    if (p && (provider == QStringLiteral("GitHub") || provider == QStringLiteral("GitLab")
              || provider == QStringLiteral("Todoist") || provider == QStringLiteral("Nextcloud"))) {
        emit remotePrioritiesLoaded(p->defaultPriorities(existingMapping));
        return;
    }

    const QString baseUrl = normalizeBaseUrl(serverUrl);
    if (baseUrl.isEmpty()) {
        emit remotePrioritiesError(tr("Please enter the Server URL first."));
        return;
    }

    TodoListEntry tempEntry;
    tempEntry.provider = provider;
    tempEntry.serverUrl = baseUrl;
    tempEntry.serverUser = username;
    tempEntry.apiToken = apiToken;

    if (!p) {
        // No provider implementation: offer the list's existing mapping instead of leaving the dialog waiting.
        emit remotePrioritiesLoaded(defaultPrioritiesForProvider(provider, existingMapping));
        return;
    }
    p->fetchRemotePriorities(baseUrl, tempEntry, existingMapping);
}

void IssueTrackerService::fetchRemoteStatuses(const QString& provider,
                                              const QString& serverUrl,
                                              const QString& username,
                                              const QString& apiToken,
                                              const QVariantMap& existingMapping)
{
    auto* p = providerFor(provider);
    if (!p) return;

    if (provider == QStringLiteral("GitHub") || provider == QStringLiteral("GitLab")
        || provider == QStringLiteral("Todoist") || provider == QStringLiteral("Nextcloud")) {
        p->fetchRemoteStatuses(QString(), TodoListEntry{}, existingMapping);
        return;
    }

    const QString baseUrl = normalizeBaseUrl(serverUrl);
    if (baseUrl.isEmpty()) {
        emit remoteStatusesError(tr("Please enter the Server URL first."));
        return;
    }

    TodoListEntry tempEntry;
    tempEntry.provider = provider;
    tempEntry.serverUrl = baseUrl;
    tempEntry.serverUser = username;
    tempEntry.apiToken = apiToken;

    p->fetchRemoteStatuses(baseUrl, tempEntry, existingMapping);
}

void IssueTrackerService::syncListIssues(const TodoListEntry& listEntry) {
    if (listEntry.apiToken.trimmed().isEmpty() && CredentialStore::instance().isUnlockInProgress()) {
        // The token is probably in the keyring the user is unlocking right now: syncing without it
        // would only report an authentication error. The list is synced once the prompt is answered.
        setStatusMessage(tr("Waiting for the keyring to be unlocked..."));
        return;
    }
    if (auto* p = providerFor(listEntry.provider)) {
        p->syncList(listEntry);
    }
}



void IssueTrackerService::processSyncedItems(const TodoListEntry& entry,
                                             const QVector<RemoteIssueItem>& items,
                                             const QString& providerName,
                                             bool pageLimitReached,
                                             bool hasError,
                                             bool explicitZeroTotal)
{
    DatabaseManager& db = DatabaseManager::instance();
    QStringList newIssues;
    QStringList statusChanges;
    QVariantList resolvedBlockerList;
    QSet<QString> remoteKeys;

    if (!db.beginTransaction()) {
        endSyncOperation();
        const QString errMsg = tr("Failed to start database transaction for synchronized issues from %1.").arg(providerName);
        setStatusMessage(errMsg);
        emit syncFailed(entry.id, errMsg);
        return;
    }
    bool hasDbError = false;
    // A status change still waiting in the outbox wins over the tracker's (older) status.
    QHash<QString, QString> queuedStatus;
    QHash<QString, QString> queuedPriority;  // likewise a priority edit that has not reached the tracker
    for (const OutboxEntry& e : db.outbox().loadOutbox(entry.id)) {
        if (e.kind == QLatin1String(OutboxRepository::StatusKind)) queuedStatus.insert(e.issueKey, e.payload);
        if (e.kind == QLatin1String(OutboxRepository::PriorityKind)) queuedPriority.insert(e.issueKey, e.payload);
    }
    // A status changed locally is kept while the tracker still reports the status the last sync saw: the
    // tracker cannot express every local status (e.g. "waiting" on GitHub), and a change that could not be
    // sent must not be undone by the next sync. Once the tracker's status changes, the tracker wins.
    const QHash<QString, RemoteStatusState> statusStates = db.tasks().loadRemoteStatusStates(entry.id);
    for (const RemoteIssueItem& item : items) {
        if (!item.key.isEmpty()) {
            remoteKeys.insert(item.key);
        }
        const QString mappedStatus = mapRemoteStatusToLocal(item.remoteStatus, item.remoteStatusCategory, entry.statusMapping);
        const auto state = statusStates.constFind(item.key);
        const bool localEditKept = state != statusStates.constEnd() && !state->syncedStatus.isEmpty()
            && state->remoteStatus == item.remoteStatus && state->status != state->syncedStatus;
        const QString localStatus = queuedStatus.contains(item.key) ? queuedStatus.value(item.key)
            : (localEditKept ? state->status : mappedStatus);
        quint8 localPriority = item.priority;
        if (!entry.priorityMapping.isEmpty()) {
            const quint8 mapped = mapRemotePriorityToLocal(item.remotePriority, entry.priorityMapping);
            if (mapped != TxtTask::NoPriority || entry.priorityMapping.contains(item.remotePriority)) {
                localPriority = mapped;
            }
        }
        if (queuedPriority.contains(item.key)) {
            const QString letter = queuedPriority.value(item.key);
            localPriority = letter.size() == 1 && letter.at(0) >= QLatin1Char('A') && letter.at(0) <= QLatin1Char('Z')
                ? static_cast<quint8>(letter.at(0).unicode() - 'A') : TxtTask::NoPriority;
        }
        bool isNew = false;
        QString oldStatus;
        const bool ok = db.upsertRemoteIssueTask(
            entry.id, item.key, item.description, localStatus, localPriority,
            item.durationSeconds, item.details, item.comments, &isNew, &oldStatus,
            item.detailsFetched, item.commentsFetched
        );
        if (!ok || (item.linksFetched && !db.tasks().setRemoteIssueLinks(entry.id, item.key, item.links))
            || (item.typeFetched && !db.tasks().setRemoteIssueType(entry.id, item.key, item.issueType))
            || !db.tasks().setRemoteStatusSeen(entry.id, item.key, item.remoteStatus, mappedStatus)) {
            hasDbError = true;
            break;
        }
        if (item.linksFetched && !isNew && !TxtTask::isClosedStatus(localStatus) && state != statusStates.constEnd()) {
            const QVariantList newlyResolved = resolvedBlockers(state->links, item.links);
            if (!newlyResolved.isEmpty()) {
                bool stillBlocked = false;
                for (const QVariant& v : item.links) {
                    const QVariantMap l = v.toMap();
                    if (isBlockingRelation(l.value(QStringLiteral("relation")).toString()) && !l.value(QStringLiteral("closed")).toBool()) {
                        stillBlocked = true;
                    }
                }
                for (const QVariant& v : newlyResolved) {
                    const QVariantMap l = v.toMap();
                    resolvedBlockerList.append(QVariantMap{
                        {QStringLiteral("key"), item.key},
                        {QStringLiteral("summary"), item.description},
                        {QStringLiteral("blockerKey"), l.value(QStringLiteral("key"))},
                        {QStringLiteral("blockerSummary"), l.value(QStringLiteral("summary"))},
                        {QStringLiteral("stillBlocked"), stillBlocked},
                    });
                }
            }
        }
        if (isNew) {
            if (!TxtTask::isClosedStatus(localStatus)) {
                newIssues.append(item.description);
            }
        } else if (!oldStatus.isEmpty() && oldStatus != localStatus) {
            statusChanges.append(QStringLiteral("%1: %2 → %3").arg(item.key, oldStatus, localStatus));
        }
    }

    // Reconcile: Only reconcile closed issues if:
    // 1. Page limit was NOT reached (pageLimitReached is false).
    // 2. No partial or parser error occurred (!hasError).
    // 3. No database write error occurred (!hasDbError).
    // 4. Remote items list is non-empty (!items.isEmpty()), OR the tracker explicitly reported total == 0 (explicitZeroTotal)
    //    in a valid error-free response (e.g. GitHub/Jira/Redmine total_count == 0).
    const bool limitReached = pageLimitReached;
    const bool canReconcile = !limitReached && !hasError && !hasDbError && (!items.isEmpty() || explicitZeroTotal);
    if (canReconcile) {
        const auto localOpenTasks = db.loadTasks(entry.id, false);
        for (const TxtTask& t : localOpenTasks) {
            if (!t.remoteKey().isEmpty() && !remoteKeys.contains(t.remoteKey()) && !queuedStatus.contains(t.remoteKey())) {
                if (m_activeTaskChecker && m_activeTaskChecker(entry.id, t.remoteKey())) {
                    // Do not close a task that currently has an active running timer!
                    continue;
                }
                bool isNew = false;
                QString oldStatus;
                if (db.upsertRemoteIssueTask(
                    entry.id, t.remoteKey(), t.description(), QStringLiteral("done"),
                    t.priority(), t.duration(), t.details(), t.comments(), &isNew, &oldStatus)) {
                    statusChanges.append(QStringLiteral("%1: %2 → done (closed remotely)").arg(t.remoteKey(), t.status()));
                } else {
                    hasDbError = true;
                    break;
                }
            }
        }
    }

    if (hasDbError) {
        db.rollbackTransaction();
        endSyncOperation();
        const QString errMsg = tr("Database error occurred while saving synchronized issues from %1.").arg(providerName);
        setStatusMessage(errMsg);
        emit syncFailed(entry.id, errMsg);
        return;
    }

    if (!db.commitTransaction()) {
        db.rollbackTransaction();
        endSyncOperation();
        const QString errMsg = tr("Database transaction error while saving synchronized issues from %1.").arg(providerName);
        setStatusMessage(errMsg);
        emit syncFailed(entry.id, errMsg);
        return;
    }

    endSyncOperation();
    const QUrl reqUrl(entry.serverUrl);
    const bool isInsecureHttp = reqUrl.scheme().compare(QStringLiteral("http"), Qt::CaseInsensitive) == 0 &&
                                reqUrl.host() != QStringLiteral("localhost") &&
                                reqUrl.host() != QStringLiteral("127.0.0.1") &&
                                !entry.apiToken.trimmed().isEmpty();

    QString statusText;
    if (hasError) {
        statusText = tr("Synced %1 issues from %2, but the server reported an error: the list may be incomplete.")
                         .arg(items.size()).arg(providerName);
    } else if (limitReached) {
        statusText = tr("Synced %1 issues from %2 (maximum page limit reached; older items omitted).").arg(items.size()).arg(providerName);
    } else {
        statusText = tr("Synced %1 issues from %2.").arg(items.size()).arg(providerName);
    }
    if (isInsecureHttp) {
        statusText += tr(" ⚠️ Insecure HTTP!");
    }
    setStatusMessage(statusText);
    // The tracker is reachable: send what is still waiting for it.
    flushOutbox(entry);
    emit listIssuesSynced(entry.id, static_cast<int>(items.size()));
    if (!newIssues.isEmpty() || !statusChanges.isEmpty()) {
        emit trackerChangesDetected(entry.name, newIssues, statusChanges);
    }
    if (!resolvedBlockerList.isEmpty()) {
        emit blockersResolved(entry.name, resolvedBlockerList);
    }
    if (hasError) {
        // The items that arrived are saved, but the sync itself did not complete.
        emit syncFailed(entry.id, statusText);
    }
}

bool IssueTrackerService::isBlockingRelation(const QString& relation) {
    const QString r = relation.trimmed().toLower();
    return r.contains(QLatin1String("blocked by")) || r.startsWith(QLatin1String("depends on"));
}

QVariantList IssueTrackerService::resolvedBlockers(const QVariantList& oldLinks, const QVariantList& newLinks) {
    QSet<QString> wasOpen;
    for (const QVariant& v : oldLinks) {
        const QVariantMap l = v.toMap();
        if (l.value(QStringLiteral("kind")).toString() == QLatin1String("link")
            && isBlockingRelation(l.value(QStringLiteral("relation")).toString())
            && l.contains(QStringLiteral("closed")) && !l.value(QStringLiteral("closed")).toBool()) {
            wasOpen.insert(l.value(QStringLiteral("key")).toString());
        }
    }
    QVariantList result;
    for (const QVariant& v : newLinks) {
        const QVariantMap l = v.toMap();
        if (l.value(QStringLiteral("kind")).toString() == QLatin1String("link")
            && isBlockingRelation(l.value(QStringLiteral("relation")).toString())
            && l.value(QStringLiteral("closed")).toBool() && wasOpen.contains(l.value(QStringLiteral("key")).toString())) {
            result.append(l);
        }
    }
    return result;
}

void IssueTrackerService::postWorklog(const TodoListEntry& listEntry,
                                      qint64 taskId,
                                      qint64 activityLogId,
                                      const QString& issueKey,
                                      const QDateTime& startTimeUtc,
                                      quint32 runtimeSeconds,
                                      bool forceBearerAuth)
{
    Q_UNUSED(taskId)
    if (!listEntry.autoWorklog || issueKey.isEmpty() || runtimeSeconds == 0) {
        return;
    }
    emit worklogPostRequested(listEntry.id, activityLogId);
    if (QStandardPaths::isTestModeEnabled()) return;
    const QString baseUrl = normalizeBaseUrl(listEntry.serverUrl);
    if (baseUrl.isEmpty()) {
        return;
    }

    if (auto* p = providerFor(listEntry.provider)) {
        p->postWorklog(listEntry, taskId, activityLogId, issueKey, startTimeUtc, runtimeSeconds, forceBearerAuth, baseUrl);
    }
}



void IssueTrackerService::updateIssueDescription(const TodoListEntry& listEntry,
                                                 const QString& issueKey,
                                                 const QString& markdownDetails,
                                                 bool forceBearerAuth,
                                                 bool useV2Fallback)
{
    if (QStandardPaths::isTestModeEnabled()) return;
    if (issueKey.trimmed().isEmpty()) return;
    const QString baseUrl = normalizeBaseUrl(listEntry.serverUrl);
    if (baseUrl.isEmpty()) return;

    if (auto* p = providerFor(listEntry.provider)) {
        p->updateDescription(listEntry, issueKey, markdownDetails, forceBearerAuth, useV2Fallback, baseUrl);
    }
}

void IssueTrackerService::updateIssueStatusRemote(const TodoListEntry& listEntry,
                                                  const QString& issueKey,
                                                  bool done,
                                                  const QString& localStatus,
                                                  bool forceBearerAuth)
{
    if (!listEntry.syncStatusToRemote) return;
    if (QStandardPaths::isTestModeEnabled()) return;
    if (issueKey.trimmed().isEmpty() || listEntry.apiToken.trimmed().isEmpty()) return;
    const QString baseUrl = normalizeBaseUrl(listEntry.serverUrl);

    auto failWithError = [this, listEntry, issueKey](int statusCode, const QString& errStr) {
        const QString errMsg = tr("Failed to update status for %1 on %2 (%3): %4")
            .arg(issueKey, listEntry.provider)
            .arg(statusCode)
            .arg(errStr);
        setStatusMessage(errMsg);
        emit syncFailed(listEntry.id, errMsg);
    };

    auto handleReply = [this, listEntry, issueKey, done, failWithError](QNetworkReply* reply) {
        if (!reply) return;
        connect(reply, &QNetworkReply::finished, this, [this, reply, listEntry, issueKey, done, failWithError]() {
            reply->deleteLater();
            const int statusCode = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            if (reply->error() != QNetworkReply::NoError || (statusCode >= 400 && statusCode < 600)) {
                failWithError(statusCode, reply->errorString());
            } else {
                setStatusMessage(done ? tr("Updated %1 on %2: closed").arg(issueKey, listEntry.provider)
                                      : tr("Updated %1 on %2: open").arg(issueKey, listEntry.provider));
                emit remoteChangeConfirmed(listEntry.id, issueKey, QStringLiteral("status"));
            }
        });
    };

    if (auto* p = providerFor(listEntry.provider)) {
        p->updateStatusRemote(listEntry, issueKey, done, localStatus, forceBearerAuth, baseUrl, handleReply, failWithError);
    }
}

void IssueTrackerService::postIssueComment(const TodoListEntry& listEntry,
                                           const QString& issueKey,
                                           const QString& markdownComment,
                                           bool forceBearerAuth,
                                           bool useV2Fallback)
{
    if (QStandardPaths::isTestModeEnabled()) return;
    if (issueKey.trimmed().isEmpty() || markdownComment.trimmed().isEmpty()) return;
    const QString baseUrl = normalizeBaseUrl(listEntry.serverUrl);
    if (baseUrl.isEmpty()) return;

    if (auto* p = providerFor(listEntry.provider)) {
        p->postComment(listEntry, issueKey, markdownComment, forceBearerAuth, useV2Fallback, baseUrl);
    }
}

QUrl IssueTrackerService::buildIssueBrowserUrl(const TodoListEntry& listEntry,
                                               const QString& issueKey,
                                               const QString& taskDescription) {
    const QString provider = listEntry.provider.trimmed();

    if (provider == QStringLiteral("Jira")) {
        const QUrl url = buildJiraBrowserUrl(listEntry, issueKey);
        if (!url.isEmpty()) return url;
    } else if (provider == QStringLiteral("YouTrack")) {
        const QUrl url = buildYouTrackBrowserUrl(listEntry, issueKey);
        if (!url.isEmpty()) return url;
    } else if (provider == QStringLiteral("GitHub")) {
        const QUrl url = buildGitHubBrowserUrl(listEntry, issueKey);
        if (!url.isEmpty()) return url;
    } else if (provider == QStringLiteral("GitLab")) {
        const QUrl url = buildGitLabBrowserUrl(listEntry, issueKey);
        if (!url.isEmpty()) return url;
    } else if (provider == QStringLiteral("Redmine")) {
        const QUrl url = buildRedmineBrowserUrl(listEntry, issueKey);
        if (!url.isEmpty()) return url;
    } else if (provider == QStringLiteral("Todoist")) {
        return buildTodoistBrowserUrl(listEntry, issueKey);
    } else if (provider == QStringLiteral("Nextcloud")) {
        const QUrl url = buildNextcloudBrowserUrl(listEntry, issueKey);
        if (!url.isEmpty()) return url;
    }

    // Fallback: search taskDescription for an explicit HTTP/HTTPS link
    if (!taskDescription.isEmpty()) {
        static const QRegularExpression urlRe(QStringLiteral("https?://[^\\s<>\"'\\]\\)]+"));
        const auto match = urlRe.match(taskDescription);
        if (match.hasMatch()) {
            return QUrl(match.captured(0));
        }
    }

    return QUrl();
}

} // namespace gofi
