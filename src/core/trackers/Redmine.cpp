#include "trackers/RedmineProvider.h"
#include "trackers/TrackerCommon.h"
#include "trackers/TrackerPaginator.h"
#include "DatabaseManager.h"
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkReply>
#include <QUrl>

namespace gofi {

QVariantList IssueTrackerService::parseRedminePrioritiesJson(const QByteArray& jsonBytes, const QVariantMap& existingMapping) {
    QVariantList result;
    const QJsonDocument doc = QJsonDocument::fromJson(jsonBytes);
    if (!doc.isObject()) return result;

    const auto prioToStr = [](quint8 p) -> QString {
        if (p == 0) return QStringLiteral("A");
        if (p == 1) return QStringLiteral("B");
        if (p == 2) return QStringLiteral("C");
        if (p == 3) return QStringLiteral("D");
        if (p == 4) return QStringLiteral("E");
        return QStringLiteral("none");
    };

    const QJsonArray prios = doc.object().value(QStringLiteral("issue_priorities")).toArray();
    for (const QJsonValue& val : prios) {
        const QJsonObject obj = val.toObject();
        const QString name = obj.value(QStringLiteral("name")).toString().trimmed();
        if (name.isEmpty()) continue;
        QString localP = prioToStr(mapPriorityName(name));
        if (existingMapping.contains(name)) {
            localP = existingMapping.value(name).toString();
        }
        result.append(QVariantMap{
            {QStringLiteral("remoteName"), name},
            {QStringLiteral("localPriority"), localP}
        });
    }
    return result;
}

// A Redmine relation as seen from one of its issues: the relation object reads "issue_id <type> issue_to_id".
static QString redmineRelationName(const QString& type, bool outward) {
    static const QHash<QString, QPair<QString, QString>> names{
        {QStringLiteral("relates"), {QStringLiteral("relates to"), QStringLiteral("relates to")}},
        {QStringLiteral("duplicates"), {QStringLiteral("duplicates"), QStringLiteral("is duplicated by")}},
        {QStringLiteral("duplicated"), {QStringLiteral("is duplicated by"), QStringLiteral("duplicates")}},
        {QStringLiteral("blocks"), {QStringLiteral("blocks"), QStringLiteral("is blocked by")}},
        {QStringLiteral("blocked"), {QStringLiteral("is blocked by"), QStringLiteral("blocks")}},
        {QStringLiteral("precedes"), {QStringLiteral("precedes"), QStringLiteral("follows")}},
        {QStringLiteral("follows"), {QStringLiteral("follows"), QStringLiteral("precedes")}},
        {QStringLiteral("copied_to"), {QStringLiteral("copied to"), QStringLiteral("copied from")}},
        {QStringLiteral("copied_from"), {QStringLiteral("copied from"), QStringLiteral("copied to")}},
    };
    const auto it = names.constFind(type);
    if (it == names.constEnd()) return type;
    return outward ? it->first : it->second;
}

QVector<RemoteIssueItem> IssueTrackerService::parseRedmineIssuesJson(const QByteArray& jsonBytes) {
    QVector<RemoteIssueItem> result;
    const QJsonDocument doc = QJsonDocument::fromJson(jsonBytes);
    if (!doc.isObject()) return result;

    const QJsonArray issues = doc.object().value(QStringLiteral("issues")).toArray();
    result.reserve(issues.size());
    // Keys of the issues in this response, for relations to them (a relation carries only the issue id).
    QHash<int, QString> keyById;
    for (const QJsonValue& val : issues) {
        const QJsonObject o = val.toObject();
        const QJsonObject p = o.value(QStringLiteral("project")).toObject();
        QString ident = p.value(QStringLiteral("identifier")).toString().trimmed();
        if (ident.isEmpty()) ident = sanitizeTagToken(p.value(QStringLiteral("name")).toString().trimmed());
        const int oid = o.value(QStringLiteral("id")).toInt();
        if (oid > 0) keyById.insert(oid, ident.isEmpty() ? QStringLiteral("RM#%1").arg(oid) : QStringLiteral("RM#%1#%2").arg(ident).arg(oid));
    }

    for (const QJsonValue& val : issues) {
        if (!val.isObject()) continue;
        const QJsonObject obj = val.toObject();
        const int id = obj.value(QStringLiteral("id")).toInt();
        if (id <= 0) continue;

        const QString subject = obj.value(QStringLiteral("subject")).toString().trimmed();
        const QString description = obj.value(QStringLiteral("description")).toString().trimmed();

        QString statusName;
        const QJsonObject statusObj = obj.value(QStringLiteral("status")).toObject();
        statusName = statusObj.value(QStringLiteral("name")).toString().trimmed();
        const bool isClosed = statusObj.value(QStringLiteral("is_closed")).toBool(false);

        QString projectName;
        QString projectIdent;
        const QJsonObject projObj = obj.value(QStringLiteral("project")).toObject();
        projectName = projObj.value(QStringLiteral("name")).toString().trimmed();
        projectIdent = projObj.value(QStringLiteral("identifier")).toString().trimmed();
        if (projectIdent.isEmpty()) {
            projectIdent = sanitizeTagToken(projectName);
        }

        QString trackerName;
        const QJsonObject trackerObj = obj.value(QStringLiteral("tracker")).toObject();
        trackerName = trackerObj.value(QStringLiteral("name")).toString().trimmed();

        QString priorityName;
        const QJsonObject prioObj = obj.value(QStringLiteral("priority")).toObject();
        priorityName = prioObj.value(QStringLiteral("name")).toString().trimmed();
        const quint8 prio = mapPriorityName(priorityName);

        const double estHours = obj.value(QStringLiteral("estimated_hours")).toDouble(0.0);
        const quint32 durationSeconds = static_cast<quint32>(qMax(0.0, estHours * 3600.0));

        const QString displayKey = QStringLiteral("RM#%1").arg(id);
        const QString key = !projectIdent.isEmpty()
            ? QStringLiteral("RM#%1#%2").arg(projectIdent).arg(id)
            : displayKey;

        QString desc = displayKey + QLatin1Char(' ') + (subject.isEmpty() ? displayKey : subject);
        if (!projectIdent.isEmpty()) {
            desc += QStringLiteral(" +") + sanitizeTagToken(projectIdent);
        }
        if (!trackerName.isEmpty()) {
            desc += QStringLiteral(" +") + sanitizeTagToken(trackerName);
        }
        if (!statusName.isEmpty()) {
            desc += QStringLiteral(" @") + sanitizeTagToken(statusName);
        }

        RemoteIssueItem item;
        item.key = key;
        item.description = desc;
        item.details = description;
        item.detailsFetched = true;
        item.issueType = trackerName;
        item.typeFetched = obj.contains(QStringLiteral("tracker"));
        item.remoteStatus = statusName.isEmpty() ? (isClosed ? QStringLiteral("Closed") : QStringLiteral("open")) : statusName;
        if (isClosed) {
            item.remoteStatusCategory = QStringLiteral("done");
        }
        item.remotePriority = priorityName;
        item.priority = prio;
        item.durationSeconds = durationSeconds;
        // Related issues: the parent, and relations when the query asks for them (include=relations). Other
        // projects' issues not in this response get this issue's project in their key (getTaskLinksById
        // still finds them in the list by number).
        const auto otherKey = [&](int otherId) {
            return keyById.value(otherId, projectIdent.isEmpty() ? QStringLiteral("RM#%1").arg(otherId)
                                                                 : QStringLiteral("RM#%1#%2").arg(projectIdent).arg(otherId));
        };
        QVariantList links;
        const int parentId = obj.value(QStringLiteral("parent")).toObject().value(QStringLiteral("id")).toInt();
        if (parentId > 0) {
            links.append(QVariantMap{{QStringLiteral("kind"), QStringLiteral("parent")}, {QStringLiteral("relation"), QString()},
                                     {QStringLiteral("key"), otherKey(parentId)}, {QStringLiteral("summary"), QString()}, {QStringLiteral("status"), QString()}});
        }
        for (const QJsonValue& rv : obj.value(QStringLiteral("relations")).toArray()) {
            const QJsonObject rel = rv.toObject();
            const int from = rel.value(QStringLiteral("issue_id")).toInt();
            const int to = rel.value(QStringLiteral("issue_to_id")).toInt();
            const bool outward = from == id;
            const int other = outward ? to : from;
            if (other <= 0 || other == id) continue;
            links.append(QVariantMap{{QStringLiteral("kind"), QStringLiteral("link")},
                                     {QStringLiteral("relation"), redmineRelationName(rel.value(QStringLiteral("relation_type")).toString(), outward)},
                                     {QStringLiteral("key"), otherKey(other)}, {QStringLiteral("summary"), QString()}, {QStringLiteral("status"), QString()}});
        }
        item.links = links;
        item.linksFetched = obj.contains(QStringLiteral("relations"));
        result.append(std::move(item));
    }
    return result;
}

QVariantList IssueTrackerService::parseRedmineStatusesJson(const QByteArray& jsonBytes, const QVariantMap& existingMapping) {
    QVariantList list;
    const QJsonDocument doc = QJsonDocument::fromJson(jsonBytes);
    if (!doc.isObject()) return list;

    const QJsonArray arr = doc.object().value(QStringLiteral("issue_statuses")).toArray();
    for (const QJsonValue& val : arr) {
        if (!val.isObject()) continue;
        const QJsonObject obj = val.toObject();
        const QString name = obj.value(QStringLiteral("name")).toString().trimmed();
        if (name.isEmpty()) continue;
        const bool isClosed = obj.value(QStringLiteral("is_closed")).toBool(false);
        const int id = obj.value(QStringLiteral("id")).toInt(0);

        QVariantMap entry;
        entry[QStringLiteral("remoteName")] = name;
        entry[QStringLiteral("remoteId")] = id;
        entry[QStringLiteral("localStatus")] = mapRemoteStatusToLocal(
            name,
            isClosed ? QStringLiteral("Done") : QString(),
            existingMapping
        );
        list.append(entry);
    }
    return list;
}

struct IssueTrackerService::RedmineSyncState {
    QVector<RemoteIssueItem> allItems;
    int offset = 0;
    TrackerPaginator paginator{50};
};

void IssueTrackerService::fetchRedmineIssues(const TodoListEntry& entry) {
    const QString baseUrl = normalizeBaseUrl(entry.serverUrl);
    if (baseUrl.isEmpty()) {
        const QString msg = tr("Redmine Server URL is empty.");
        setStatusMessage(msg);
        emit syncFailed(entry.id, msg);
        return;
    }

    startSyncOperation();
    setStatusMessage(tr("Syncing issues from Redmine..."));

    QString queryStr = entry.remoteQuery.trimmed();
    if (queryStr.isEmpty()) {
        queryStr = QStringLiteral("assigned_to_id=me&status_id=open&limit=100&sort=id:asc");
    } else {
        if (!queryStr.contains(QStringLiteral("limit="))) {
            queryStr += QStringLiteral("&limit=100");
        }
    }
    if (!queryStr.contains(QStringLiteral("include="))) {
        queryStr += QStringLiteral("&include=relations");  // related issues (Redmine sends parent ids anyway)
    }
    if (queryStr.startsWith(QLatin1Char('?'))) {
        queryStr.remove(0, 1);
    }

    auto state = std::make_shared<RedmineSyncState>();
    fetchRedminePage(entry, state, baseUrl, queryStr);
}

void IssueTrackerService::fetchRedminePage(const TodoListEntry& entry,
                                          const std::shared_ptr<RedmineSyncState>& state,
                                          const QString& baseUrl,
                                          const QString& queryStr)
{
    QString pagedQuery = queryStr;
    if (state->offset > 0) {
        pagedQuery += QStringLiteral("&offset=%1").arg(state->offset);
    }
    QUrl url(baseUrl + QStringLiteral("/issues.json?") + pagedQuery);
    QNetworkRequest req(url);
    applyAuthHeader(req, entry);

    QNetworkReply* reply = m_nam.get(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply, entry, state, baseUrl, queryStr]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            if (state->paginator.pagesFetched() == 0) {
                endSyncOperation();
                const QString errMsg = tr("Redmine sync error: %1").arg(reply->errorString());
                setStatusMessage(errMsg);
                emit syncFailed(entry.id, errMsg);
                return;
            } else {
                state->paginator.recordError();
                const auto outcome = state->paginator.finalize(state->allItems);
                processSyncedItems(entry, outcome.items, QStringLiteral("Redmine"), outcome.limitReached, outcome.hasError, outcome.explicitZeroTotal);
                return;
            }
        }

        const QByteArray bodyBytes = reply->readAll();
        const QJsonDocument doc = QJsonDocument::fromJson(bodyBytes);
        bool hasMore = false;

        if (!doc.isObject()) {
            state->paginator.recordError();
        } else {
            const QJsonObject rootObj = doc.object();
            const int totalCount = rootObj.value(QStringLiteral("total_count")).toInt(-1);
            const int limit = rootObj.value(QStringLiteral("limit")).toInt(100);
            const QJsonArray issuesArr = rootObj.value(QStringLiteral("issues")).toArray();

            state->paginator.recordPage(issuesArr.size(), totalCount, false);

            if (issuesArr.size() >= limit && (totalCount < 0 || state->allItems.size() + issuesArr.size() < totalCount)) {
                hasMore = true;
            }
            state->offset += issuesArr.size();

            if (state->paginator.pagesFetched() == 1) {
                // Auto-learn status IDs from Redmine server statuses if closed ID is missing
                const bool statusesFetched = entry.statusMapping.contains(QStringLiteral("_statuses_fetched"));
                bool hasClosedId = statusesFetched;
                if (!hasClosedId) {
                    for (auto it = entry.statusMapping.begin(); it != entry.statusMapping.end(); ++it) {
                        if (it.key().startsWith(QStringLiteral("_id_"))) {
                            const QString stName = it.key().mid(4).toLower();
                            if (stName == QStringLiteral("closed") || stName == QStringLiteral("resolved") || stName == QStringLiteral("done")) {
                                hasClosedId = true;
                                break;
                            }
                        }
                    }
                }
                if (!hasClosedId) {
                    QUrl statusUrl(baseUrl + QStringLiteral("/issue_statuses.json"));
                    QNetworkRequest statusReq(statusUrl);
                    applyAuthHeader(statusReq, entry, false);
                    QNetworkReply* stReply = m_nam.get(statusReq);
                    connect(stReply, &QNetworkReply::finished, this, [this, stReply, entry]() {
                        stReply->deleteLater();
                        if (stReply->error() != QNetworkReply::NoError) return;
                        const QJsonDocument sDoc = QJsonDocument::fromJson(stReply->readAll());
                        if (!sDoc.isObject()) return;
                        const QJsonArray sArr = sDoc.object().value(QStringLiteral("issue_statuses")).toArray();
                        QVariantMap newMapping = entry.statusMapping;
                        bool changed = false;
                        for (const auto& val : sArr) {
                            const QJsonObject sObj = val.toObject();
                            const QString name = sObj.value(QStringLiteral("name")).toString().trimmed();
                            const int id = sObj.value(QStringLiteral("id")).toInt(0);
                            const bool isClosed = sObj.value(QStringLiteral("is_closed")).toBool(false);
                            if (!name.isEmpty() && id > 0) {
                                const QString idKey = QStringLiteral("_id_") + name;
                                if (!newMapping.contains(idKey)) {
                                    newMapping[idKey] = id;
                                    changed = true;
                                }
                                if (isClosed) {
                                    const QString closedKey = QStringLiteral("_is_closed_") + QString::number(id);
                                    if (!newMapping.contains(closedKey)) {
                                        newMapping[closedKey] = 1;
                                        changed = true;
                                    }
                                }
                            }
                        }
                        if (!newMapping.contains(QStringLiteral("_statuses_fetched"))) {
                            newMapping[QStringLiteral("_statuses_fetched")] = 1;
                            changed = true;
                        }
                        if (changed) {
                            emit listStatusMappingUpdated(entry.id, newMapping);
                        }
                    });
                }

                // Priority ids, so priority edits can be sent (priority_id): every priority of the server once,
                // then those of the returned issues.
                if (!entry.statusMapping.contains(QStringLiteral("_priorities_fetched"))) {
                    QNetworkRequest prioReq(QUrl(baseUrl + QStringLiteral("/enumerations/issue_priorities.json")));
                    applyAuthHeader(prioReq, entry, false);
                    QNetworkReply* prReply = m_nam.get(prioReq);
                    connect(prReply, &QNetworkReply::finished, this, [this, prReply, entry]() {
                        prReply->deleteLater();
                        if (prReply->error() != QNetworkReply::NoError) return;
                        const QJsonDocument pDoc = QJsonDocument::fromJson(prReply->readAll());
                        if (!pDoc.isObject()) return;
                        QVariantMap newMapping = entry.statusMapping;
                        for (const auto& val : pDoc.object().value(QStringLiteral("issue_priorities")).toArray()) {
                            const QJsonObject pObj = val.toObject();
                            const QString name = pObj.value(QStringLiteral("name")).toString().trimmed();
                            const int id = pObj.value(QStringLiteral("id")).toInt(0);
                            if (!name.isEmpty() && id > 0) newMapping[QLatin1String(RedminePriorityIdPrefix) + name] = id;
                        }
                        newMapping[QStringLiteral("_priorities_fetched")] = 1;
                        emit listStatusMappingUpdated(entry.id, newMapping);
                    });
                }

                // Auto-learn status IDs from returned issues for existing lists
                bool mappingChanged = false;
                QVariantMap updatedMapping = entry.statusMapping;
                for (const auto& val : issuesArr) {
                    const QJsonObject prioObj = val.toObject().value(QStringLiteral("priority")).toObject();
                    const QString pName = prioObj.value(QStringLiteral("name")).toString().trimmed();
                    const int pId = prioObj.value(QStringLiteral("id")).toInt(0);
                    const QString pKey = QLatin1String(RedminePriorityIdPrefix) + pName;
                    if (!pName.isEmpty() && pId > 0 && !updatedMapping.contains(pKey)) {
                        updatedMapping[pKey] = pId;
                        mappingChanged = true;
                    }
                    const QJsonObject statusObj = val.toObject().value(QStringLiteral("status")).toObject();
                    const QString sName = statusObj.value(QStringLiteral("name")).toString().trimmed();
                    const int sId = statusObj.value(QStringLiteral("id")).toInt(0);
                    if (!sName.isEmpty() && sId > 0) {
                        const QString idKey = QStringLiteral("_id_") + sName;
                        if (!updatedMapping.contains(idKey)) {
                            updatedMapping[idKey] = sId;
                            mappingChanged = true;
                        }
                    }
                }
                if (mappingChanged) {
                    emit listStatusMappingUpdated(entry.id, updatedMapping);
                }
            }
        }

        const QVector<RemoteIssueItem> items = parseRedmineIssuesJson(bodyBytes);
        state->allItems.append(items);

        if (state->paginator.shouldFetchMore(hasMore)) {
            fetchRedminePage(entry, state, baseUrl, queryStr);
            return;
        }

        const auto outcome = state->paginator.finalize(state->allItems);
        processSyncedItems(entry, outcome.items, QStringLiteral("Redmine"), outcome.limitReached, outcome.hasError, outcome.explicitZeroTotal);
    });
}

void IssueTrackerService::fetchRedminePriorities(const QString& baseUrl, const TodoListEntry& tempEntry, const QVariantMap& existingMapping) {
    QUrl url(baseUrl + QStringLiteral("/enumerations/issue_priorities.json"));
    QNetworkRequest req(url);
    applyAuthHeader(req, tempEntry);

    QNetworkReply* reply = m_nam.get(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply, existingMapping]() {
        reply->deleteLater();
        const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (reply->error() == QNetworkReply::NoError) {
            const QVariantList list = parseRedminePrioritiesJson(reply->readAll(), existingMapping);
            if (!list.isEmpty()) {
                emit remotePrioritiesLoaded(list);
                return;
            }
        }
        emit remotePrioritiesError(tr("Failed to load Redmine priorities (%1): %2").arg(httpStatus).arg(reply->errorString()));
    });
}

void IssueTrackerService::fetchRedmineStatuses(const QString& baseUrl, const TodoListEntry& tempEntry, const QVariantMap& existingMapping) {
    QUrl url(baseUrl + QStringLiteral("/issue_statuses.json"));
    QNetworkRequest req(url);
    applyAuthHeader(req, tempEntry, false);
    QNetworkReply* reply = m_nam.get(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply, existingMapping]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            emit remoteStatusesError(tr("Failed to load Redmine statuses: %1").arg(reply->errorString()));
            return;
        }
        emit remoteStatusesLoaded(parseRedmineStatusesJson(reply->readAll(), existingMapping));
    });
}

void IssueTrackerService::postRedmineWorklog(const TodoListEntry& listEntry,
                                             qint64 activityLogId,
                                             const QString& issueKey,
                                             quint32 runtimeSeconds,
                                             const QDateTime& startTimeUtc,
                                             const QString& baseUrl) {
    QString numStr;
    if (issueKey.contains(QLatin1Char('#'))) {
        numStr = issueKey.split(QLatin1Char('#')).last();
    }
    if (numStr.isEmpty()) {
        for (const QChar& c : issueKey) if (c.isDigit()) numStr.append(c);
    }
    if (numStr.isEmpty()) return;

    const double hours = qMax(0.01, static_cast<double>(runtimeSeconds) / 3600.0);
    QUrl url(baseUrl + QStringLiteral("/time_entries.json"));
    QNetworkRequest req(url);
    applyAuthHeader(req, listEntry);

    QJsonObject timeEntryObj{
        {QStringLiteral("issue_id"), numStr.toInt()},
        {QStringLiteral("hours"), hours},
        {QStringLiteral("spent_on"), startTimeUtc.toUTC().toString(QStringLiteral("yyyy-MM-dd"))},
        {QStringLiteral("comments"), QStringLiteral("Logged via Go for It Qt Pomodoro timer")}
    };
    QJsonObject payload{{QStringLiteral("time_entry"), timeEntryObj}};

    QNetworkReply* reply = m_nam.post(req, QJsonDocument(payload).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [this, reply, listEntry, activityLogId, issueKey, runtimeSeconds]() {
        reply->deleteLater();
        if (reply->error() == QNetworkReply::NoError) {
            if (!DatabaseManager::instance().markActivityWorklogSynced(activityLogId)) {
                const QString dbErr = tr("Database error: failed to mark activity worklog as synced for %1.").arg(issueKey);
                setStatusMessage(dbErr);
                emit syncFailed(listEntry.id, dbErr);
            } else {
                setStatusMessage(tr("Logged %1m to Redmine %2").arg(runtimeSeconds / 60U).arg(issueKey));
                emit worklogPosted(issueKey, runtimeSeconds);
            }
        } else {
            const int statusCode = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const QString errMsg = tr("Failed to post worklog to Redmine (%1): %2")
                .arg(statusCode)
                .arg(reply->errorString());
            setStatusMessage(errMsg);
            emit syncFailed(listEntry.id, errMsg);
        }
    });
}

void IssueTrackerService::updateRedmineDescription(const TodoListEntry& listEntry,
                                                   const QString& issueKey,
                                                   const QString& markdownDetails,
                                                   const QString& baseUrl) {
    QString numStr;
    if (issueKey.contains(QLatin1Char('#'))) {
        numStr = issueKey.split(QLatin1Char('#')).last();
    }
    if (numStr.isEmpty()) {
        for (const QChar& c : issueKey) if (c.isDigit()) numStr.append(c);
    }
    if (numStr.isEmpty()) return;

    QUrl url(baseUrl + QStringLiteral("/issues/") + numStr + QStringLiteral(".json"));
    QNetworkRequest req(url);
    applyAuthHeader(req, listEntry);

    QJsonObject payload{
        {QStringLiteral("issue"), QJsonObject{{QStringLiteral("description"), markdownDetails}}}
    };
    QNetworkReply* reply = m_nam.sendCustomRequest(req, "PUT", QJsonDocument(payload).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [this, reply, issueKey, listId = listEntry.id]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            setStatusMessage(tr("Failed to update description on Redmine (%1): %2").arg(issueKey, reply->errorString()));
            return;
        }
        setStatusMessage(tr("Updated description on Redmine issue %1.").arg(issueKey));
        emit remoteChangeConfirmed(listId, issueKey, QStringLiteral("description"));
    });
}

void IssueTrackerService::updateRedmineStatusRemote(const TodoListEntry& listEntry,
                                                    const QString& issueKey,
                                                    bool done,
                                                    const QString& localStatus,
                                                    const QString& baseUrl,
                                                    const std::function<void(QNetworkReply*)>& handleReply) {
    QString numStr;
    if (issueKey.contains(QLatin1Char('#'))) numStr = issueKey.split(QLatin1Char('#')).last();
    if (numStr.isEmpty()) {
        for (const QChar& c : issueKey) if (c.isDigit()) numStr.append(c);
    }
    if (numStr.isEmpty()) return;

    QUrl url(baseUrl + QStringLiteral("/issues/") + numStr + QStringLiteral(".json"));
    QNetworkRequest req(url);
    applyAuthHeader(req, listEntry);

    const bool openStatus = !done && !localStatus.isEmpty() && localStatus != QLatin1String("todo");
    const int statusId = openStatus ? resolveRedmineOpenStatusId(listEntry.statusMapping, localStatus)
                                    : resolveRedmineStatusId(listEntry.statusMapping, done);
    if (statusId <= 0) return;  // canSendStatus() rules this out

    QJsonObject payload{
        {QStringLiteral("issue"), QJsonObject{{QStringLiteral("status_id"), statusId}}}
    };
    QNetworkReply* reply = m_nam.sendCustomRequest(req, "PUT", QJsonDocument(payload).toJson(QJsonDocument::Compact));
    handleReply(reply);
}

void IssueTrackerService::postRedmineComment(const TodoListEntry& listEntry,
                                             const QString& issueKey,
                                             const QString& markdownComment,
                                             const QString& baseUrl) {
    QString numStr;
    if (issueKey.contains(QLatin1Char('#'))) {
        numStr = issueKey.split(QLatin1Char('#')).last();
    }
    if (numStr.isEmpty()) {
        for (const QChar& c : issueKey) if (c.isDigit()) numStr.append(c);
    }
    if (numStr.isEmpty()) return;

    QUrl url(baseUrl + QStringLiteral("/issues/") + numStr + QStringLiteral(".json"));
    QNetworkRequest req(url);
    applyAuthHeader(req, listEntry);

    QJsonObject payload{
        {QStringLiteral("issue"), QJsonObject{{QStringLiteral("notes"), markdownComment}}}
    };
    QNetworkReply* reply = m_nam.sendCustomRequest(req, "PUT", QJsonDocument(payload).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [this, reply, issueKey, listId = listEntry.id]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            setStatusMessage(tr("Failed to post comment to Redmine (%1): %2").arg(issueKey, reply->errorString()));
            return;
        }
        setStatusMessage(tr("Posted comment to Redmine issue %1.").arg(issueKey));
        emit remoteChangeConfirmed(listId, issueKey, QStringLiteral("comment"));
    });
}

QUrl IssueTrackerService::buildRedmineBrowserUrl(const TodoListEntry& listEntry, const QString& issueKey) {
    const QString baseUrl = normalizeBaseUrl(listEntry.serverUrl);
    QString numStr;
    for (const QChar& c : issueKey) {
        if (c.isDigit()) numStr.append(c);
    }
    if (!baseUrl.isEmpty() && !numStr.isEmpty()) {
        return QUrl(baseUrl + QStringLiteral("/issues/") + numStr);
    }
    if (!baseUrl.isEmpty()) {
        return QUrl(baseUrl);
    }
    return QUrl();
}

void RedmineProvider::syncList(const TodoListEntry& entry) {
    service()->fetchRedmineIssues(entry);
}

void RedmineProvider::postWorklog(const TodoListEntry& entry,
                                  qint64,
                                  qint64 activityLogId,
                                  const QString& issueKey,
                                  const QDateTime& startTimeUtc,
                                  quint32 runtimeSeconds,
                                  bool,
                                  const QString& baseUrl) {
    service()->postRedmineWorklog(entry, activityLogId, issueKey, runtimeSeconds, startTimeUtc, baseUrl);
}

void RedmineProvider::updateDescription(const TodoListEntry& entry,
                                        const QString& issueKey,
                                        const QString& markdownDetails,
                                        bool,
                                        bool,
                                        const QString& baseUrl) {
    service()->updateRedmineDescription(entry, issueKey, markdownDetails, baseUrl);
}

void RedmineProvider::updateStatusRemote(const TodoListEntry& entry,
                                         const QString& issueKey,
                                         bool done,
                                         const QString& localStatus,
                                         bool,
                                         const QString& baseUrl,
                                         const StatusReplyHandler& handleReply,
                                         const StatusErrorHandler&) {
    service()->updateRedmineStatusRemote(entry, issueKey, done, localStatus, baseUrl, handleReply);
}

void RedmineProvider::postComment(const TodoListEntry& entry,
                                  const QString& issueKey,
                                  const QString& markdownComment,
                                  bool,
                                  bool,
                                  const QString& baseUrl) {
    service()->postRedmineComment(entry, issueKey, markdownComment, baseUrl);
}

void RedmineProvider::fetchRemoteStatuses(const QString& baseUrl,
                                          const TodoListEntry& tempEntry,
                                          const QVariantMap& existingMapping) {
    service()->fetchRedmineStatuses(baseUrl, tempEntry, existingMapping);
}

void RedmineProvider::fetchRemotePriorities(const QString& baseUrl,
                                            const TodoListEntry& tempEntry,
                                            const QVariantMap& existingMapping) {
    service()->fetchRedminePriorities(baseUrl, tempEntry, existingMapping);
}

QVariantList RedmineProvider::defaultPriorities(const QVariantMap& existingMapping) const {
    return service()->defaultPrioritiesForProvider(name(), existingMapping);
}

QUrl RedmineProvider::buildBrowserUrl(const TodoListEntry& entry, const QString& issueKey) const {
    return IssueTrackerService::buildRedmineBrowserUrl(entry, issueKey);
}

} // namespace gofi
