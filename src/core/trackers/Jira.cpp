#include "trackers/JiraProvider.h"
#include "trackers/TrackerCommon.h"
#include "trackers/TrackerPaginator.h"
#include "DatabaseManager.h"
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkReply>
#include <QRegularExpression>
#include <QSet>
#include <QUrl>
#include <QUrlQuery>

namespace gofi {

namespace {

// Extracts Markdown from either a Jira v2 string or Jira v3 Atlassian Document Format (ADF) JSON object
QString extractJiraRichText(const QJsonValue& val) {
    if (val.isString()) {
        return val.toString().trimmed();
    }
    if (val.isArray()) {
        QStringList parts;
        for (const QJsonValue& child : val.toArray()) {
            const QString sub = extractJiraRichText(child);
            if (!sub.isEmpty()) parts.append(sub);
        }
        return parts.join(QString());
    }
    if (val.isObject()) {
        const QJsonObject obj = val.toObject();
        const QString nodeType = obj.value(QStringLiteral("type")).toString();
        if (nodeType == QStringLiteral("text")) {
            QString txt = obj.value(QStringLiteral("text")).toString();
            const QJsonArray marks = obj.value(QStringLiteral("marks")).toArray();
            for (const QJsonValue& mVal : marks) {
                const QJsonObject mObj = mVal.toObject();
                const QString mType = mObj.value(QStringLiteral("type")).toString();
                if (mType == QStringLiteral("code")) {
                    txt = QLatin1Char('`') + txt + QLatin1Char('`');
                } else if (mType == QStringLiteral("strong")) {
                    txt = QStringLiteral("**") + txt + QStringLiteral("**");
                } else if (mType == QStringLiteral("em")) {
                    txt = QLatin1Char('*') + txt + QLatin1Char('*');
                } else if (mType == QStringLiteral("strike")) {
                    txt = QStringLiteral("~~") + txt + QStringLiteral("~~");
                } else if (mType == QStringLiteral("link")) {
                    const QString href = mObj.value(QStringLiteral("attrs")).toObject().value(QStringLiteral("href")).toString();
                    if (!href.isEmpty()) {
                        txt = QStringLiteral("[%1](%2)").arg(txt, href);
                    }
                }
            }
            return txt;
        }
        if (nodeType == QStringLiteral("hardBreak")) {
            return QStringLiteral("\n");
        }
        if (nodeType == QStringLiteral("rule")) {
            return QStringLiteral("\n---\n");
        }
        if (nodeType == QStringLiteral("inlineCard")) {
            const QString url = obj.value(QStringLiteral("attrs")).toObject().value(QStringLiteral("url")).toString();
            return url.isEmpty() ? QString() : QStringLiteral("<%1>").arg(url);
        }
        QString inner;
        if (obj.contains(QStringLiteral("content"))) {
            const QJsonArray contentArr = obj.value(QStringLiteral("content")).toArray();
            QStringList blockParts;
            for (const QJsonValue& child : contentArr) {
                blockParts.append(extractJiraRichText(child));
            }
            if (nodeType == QStringLiteral("doc") || nodeType == QStringLiteral("bulletList") || nodeType == QStringLiteral("orderedList")) {
                inner = blockParts.join(QStringLiteral("\n"));
            } else if (nodeType == QStringLiteral("listItem")) {
                inner = QStringLiteral("- ") + blockParts.join(QString()).trimmed();
            } else if (nodeType == QStringLiteral("blockquote")) {
                QStringList qLines;
                for (const QString& l : blockParts.join(QString()).trimmed().split(QLatin1Char('\n'))) {
                    qLines.append(QStringLiteral("> ") + l);
                }
                inner = qLines.join(QStringLiteral("\n")) + QStringLiteral("\n");
            } else {
                inner = blockParts.join(QString());
            }
        }
        if (nodeType == QStringLiteral("heading")) {
            const int level = qBound(1, obj.value(QStringLiteral("attrs")).toObject().value(QStringLiteral("level")).toInt(2), 6);
            return QString(level, QLatin1Char('#')) + QLatin1Char(' ') + inner.trimmed() + QStringLiteral("\n\n");
        }
        if (nodeType == QStringLiteral("codeBlock")) {
            const QString lang = obj.value(QStringLiteral("attrs")).toObject().value(QStringLiteral("language")).toString();
            return QStringLiteral("```") + lang + QStringLiteral("\n") + inner.trimmed() + QStringLiteral("\n```\n\n");
        }
        if (nodeType == QStringLiteral("paragraph")) {
            return inner + QStringLiteral("\n");
        }
        return inner;
    }
    return {};
}

QJsonArray parseInlineMarkdownToAdfNodes(const QString& line) {
    QJsonArray nodes;
    if (line.isEmpty()) {
        return nodes;
    }
    // Tokenize inline `code`, **bold**, *italic*, and [label](url)
    static const QRegularExpression tokenRe(
        QStringLiteral("(`[^`]+`|\\*\\*[^\\*]+\\*\\*|(?<!\\*)\\*[^\\*]+\\*(?!\\*)|\\[[^\\]]+\\]\\([^\\)]+\\))")
    );
    int lastIdx = 0;
    auto it = tokenRe.globalMatch(line);
    while (it.hasNext()) {
        const QRegularExpressionMatch m = it.next();
        if (m.capturedStart() > lastIdx) {
            nodes.append(QJsonObject{
                {QStringLiteral("type"), QStringLiteral("text")},
                {QStringLiteral("text"), line.mid(lastIdx, m.capturedStart() - lastIdx)}
            });
        }
        const QString tok = m.captured(0);
        if (tok.startsWith(QLatin1Char('`')) && tok.endsWith(QLatin1Char('`'))) {
            nodes.append(QJsonObject{
                {QStringLiteral("type"), QStringLiteral("text")},
                {QStringLiteral("text"), tok.mid(1, tok.size() - 2)},
                {QStringLiteral("marks"), QJsonArray{QJsonObject{{QStringLiteral("type"), QStringLiteral("code")}}}}
            });
        } else if (tok.startsWith(QStringLiteral("**")) && tok.endsWith(QStringLiteral("**"))) {
            nodes.append(QJsonObject{
                {QStringLiteral("type"), QStringLiteral("text")},
                {QStringLiteral("text"), tok.mid(2, tok.size() - 4)},
                {QStringLiteral("marks"), QJsonArray{QJsonObject{{QStringLiteral("type"), QStringLiteral("strong")}}}}
            });
        } else if (tok.startsWith(QLatin1Char('*')) && tok.endsWith(QLatin1Char('*'))) {
            nodes.append(QJsonObject{
                {QStringLiteral("type"), QStringLiteral("text")},
                {QStringLiteral("text"), tok.mid(1, tok.size() - 2)},
                {QStringLiteral("marks"), QJsonArray{QJsonObject{{QStringLiteral("type"), QStringLiteral("em")}}}}
            });
        } else if (tok.startsWith(QLatin1Char('['))) {
            const int closeBracket = tok.indexOf(QStringLiteral("]("));
            if (closeBracket > 1 && tok.endsWith(QLatin1Char(')'))) {
                const QString label = tok.mid(1, closeBracket - 1);
                const QString href = tok.mid(closeBracket + 2, tok.size() - closeBracket - 3);
                nodes.append(QJsonObject{
                    {QStringLiteral("type"), QStringLiteral("text")},
                    {QStringLiteral("text"), label},
                    {QStringLiteral("marks"), QJsonArray{QJsonObject{
                        {QStringLiteral("type"), QStringLiteral("link")},
                        {QStringLiteral("attrs"), QJsonObject{{QStringLiteral("href"), href}}}
                    }}}
                });
            }
        }
        lastIdx = m.capturedEnd();
    }
    if (lastIdx < line.size()) {
        nodes.append(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("text")},
            {QStringLiteral("text"), line.mid(lastIdx)}
        });
    }
    return nodes;
}

} // namespace

QJsonObject IssueTrackerService::markdownToJiraAdf(const QString& markdown) {
    QJsonArray docContent;
    const QStringList lines = markdown.split(QLatin1Char('\n'));
    bool inCodeBlock = false;
    QString codeLang;
    QStringList codeLines;
    QJsonArray pendingListItems;

    auto flushList = [&]() {
        if (!pendingListItems.isEmpty()) {
            docContent.append(QJsonObject{
                {QStringLiteral("type"), QStringLiteral("bulletList")},
                {QStringLiteral("content"), pendingListItems}
            });
            pendingListItems = QJsonArray();
        }
    };

    auto emitCodeBlock = [&]() {
        const QString codeText = codeLines.join(QStringLiteral("\n"));
        QJsonObject cb{
            {QStringLiteral("type"), QStringLiteral("codeBlock")}
        };
        if (!codeText.isEmpty()) {
            cb[QStringLiteral("content")] = QJsonArray{QJsonObject{
                {QStringLiteral("type"), QStringLiteral("text")},
                {QStringLiteral("text"), codeText}
            }};
        }
        if (!codeLang.isEmpty()) {
            cb[QStringLiteral("attrs")] = QJsonObject{{QStringLiteral("language"), codeLang}};
        }
        docContent.append(cb);
    };

    for (const QString& rawLine : lines) {
        const QString trimmed = rawLine.trimmed();
        if (trimmed.startsWith(QStringLiteral("```"))) {
            flushList();
            if (!inCodeBlock) {
                inCodeBlock = true;
                codeLang = trimmed.mid(3).trimmed();
                codeLines.clear();
            } else {
                inCodeBlock = false;
                emitCodeBlock();
            }
            continue;
        }
        if (inCodeBlock) {
            codeLines.append(rawLine);
            continue;
        }
        if (trimmed.isEmpty()) {
            flushList();
            continue;
        }
        if (trimmed == QStringLiteral("---") || trimmed == QStringLiteral("***")) {
            flushList();
            docContent.append(QJsonObject{{QStringLiteral("type"), QStringLiteral("rule")}});
            continue;
        }
        if (trimmed.startsWith(QLatin1Char('#'))) {
            flushList();
            int level = 0;
            while (level < trimmed.size() && trimmed.at(level) == QLatin1Char('#')) ++level;
            const QString hText = trimmed.mid(level).trimmed();
            docContent.append(QJsonObject{
                {QStringLiteral("type"), QStringLiteral("heading")},
                {QStringLiteral("attrs"), QJsonObject{{QStringLiteral("level"), qBound(1, level, 6)}}},
                {QStringLiteral("content"), parseInlineMarkdownToAdfNodes(hText)}
            });
            continue;
        }
        if (trimmed.startsWith(QStringLiteral("- ")) || trimmed.startsWith(QStringLiteral("* ")) || trimmed.startsWith(QStringLiteral("• "))) {
            const QString itemText = trimmed.mid(2).trimmed();
            pendingListItems.append(QJsonObject{
                {QStringLiteral("type"), QStringLiteral("listItem")},
                {QStringLiteral("content"), QJsonArray{QJsonObject{
                    {QStringLiteral("type"), QStringLiteral("paragraph")},
                    {QStringLiteral("content"), parseInlineMarkdownToAdfNodes(itemText)}
                }}}
            });
            continue;
        }
        flushList();
        if (trimmed.startsWith(QStringLiteral("> "))) {
            docContent.append(QJsonObject{
                {QStringLiteral("type"), QStringLiteral("blockquote")},
                {QStringLiteral("content"), QJsonArray{QJsonObject{
                    {QStringLiteral("type"), QStringLiteral("paragraph")},
                    {QStringLiteral("content"), parseInlineMarkdownToAdfNodes(trimmed.mid(2))}
                }}}
            });
            continue;
        }
        docContent.append(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("paragraph")},
            {QStringLiteral("content"), parseInlineMarkdownToAdfNodes(rawLine)}
        });
    }
    flushList();
    if (inCodeBlock) {
        emitCodeBlock();
        inCodeBlock = false;
    }

    if (docContent.isEmpty()) {
        docContent.append(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("paragraph")},
            {QStringLiteral("content"), QJsonArray()}
        });
    }

    return QJsonObject{
        {QStringLiteral("type"), QStringLiteral("doc")},
        {QStringLiteral("version"), 1},
        {QStringLiteral("content"), docContent}
    };
}

QVector<RemoteIssueItem> IssueTrackerService::parseJiraIssuesJson(const QByteArray& jsonBytes) {
    QVector<RemoteIssueItem> result;
    const QJsonDocument doc = QJsonDocument::fromJson(jsonBytes);
    if (!doc.isObject()) return result;

    const QJsonArray issues = doc.object().value(QStringLiteral("issues")).toArray();
    result.reserve(issues.size());

    for (const QJsonValue& val : issues) {
        const QJsonObject issueObj = val.toObject();
        const QString key = issueObj.value(QStringLiteral("key")).toString().trimmed();
        if (key.isEmpty()) continue;

        const QJsonObject fields = issueObj.value(QStringLiteral("fields")).toObject();
        const QString summary = fields.value(QStringLiteral("summary")).toString().trimmed();
        const QString projectKey = sanitizeTagToken(
            fields.value(QStringLiteral("project")).toObject().value(QStringLiteral("key")).toString()
        );
        const QJsonObject statusObj = fields.value(QStringLiteral("status")).toObject();
        const QString rawStatusName = statusObj.value(QStringLiteral("name")).toString().trimmed();
        const QString statusCategoryKey = statusObj.value(QStringLiteral("statusCategory")).toObject().value(QStringLiteral("key")).toString().trimmed();
        const QString statusTag = sanitizeTagToken(rawStatusName);
        const QString priorityName =
            fields.value(QStringLiteral("priority")).toObject().value(QStringLiteral("name")).toString();
        const quint32 origEstimate =
            fields.value(QStringLiteral("timetracking")).toObject().value(QStringLiteral("originalEstimateSeconds")).toVariant().toUInt();

        QString desc = key + QLatin1Char(' ') + (summary.isEmpty() ? key : summary);
        if (!projectKey.isEmpty()) {
            desc += QStringLiteral(" +") + projectKey;
        }
        if (!statusTag.isEmpty()) {
            desc += QStringLiteral(" @") + statusTag;
        }

        const QString fullDetails = extractJiraRichText(fields.value(QStringLiteral("description"))).trimmed();
        QVariantList parsedComments;
        const QJsonArray commentsArr = fields.value(QStringLiteral("comment")).toObject().value(QStringLiteral("comments")).toArray();
        for (const QJsonValue& cVal : commentsArr) {
            const QJsonObject cObj = cVal.toObject();
            const QJsonObject authorObj = cObj.value(QStringLiteral("author")).toObject();
            QString author = authorObj.value(QStringLiteral("displayName")).toString().trimmed();
            if (author.isEmpty()) author = authorObj.value(QStringLiteral("name")).toString().trimmed();
            const QString created = cObj.value(QStringLiteral("created")).toString().left(16).replace(QLatin1Char('T'), QLatin1Char(' '));
            const QString commentBody = extractJiraRichText(cObj.value(QStringLiteral("body"))).trimmed();
            if (!commentBody.isEmpty()) {
                parsedComments.append(QVariantMap{
                    {QStringLiteral("author"), author.isEmpty() ? QStringLiteral("Jira User") : author},
                    {QStringLiteral("created"), created},
                    {QStringLiteral("body"), commentBody}
                });
            }
        }

        // Related issues: links ("blocks", "is blocked by", "relates to"...), the parent and the sub-tasks.
        QVariantList links;
        const auto linkOf = [](const QString& kind, const QString& relation, const QJsonObject& issue) {
            const QJsonObject f = issue.value(QStringLiteral("fields")).toObject();
            const QJsonObject status = f.value(QStringLiteral("status")).toObject();
            QVariantMap link{
                {QStringLiteral("kind"), kind},
                {QStringLiteral("relation"), relation},
                {QStringLiteral("key"), issue.value(QStringLiteral("key")).toString()},
                {QStringLiteral("summary"), f.value(QStringLiteral("summary")).toString()},
                {QStringLiteral("status"), status.value(QStringLiteral("name")).toString()},
            };
            // "closed" only when Jira says so through the status category (see IssueTrackerService::resolvedBlockers).
            const QString category = status.value(QStringLiteral("statusCategory")).toObject().value(QStringLiteral("key")).toString();
            if (!category.isEmpty()) link.insert(QStringLiteral("closed"), category == QLatin1String("done"));
            return link;
        };
        const QJsonObject parentObj = fields.value(QStringLiteral("parent")).toObject();
        if (!parentObj.value(QStringLiteral("key")).toString().isEmpty()) {
            links.append(linkOf(QStringLiteral("parent"), QString(), parentObj));
        }
        for (const QJsonValue& lv : fields.value(QStringLiteral("issuelinks")).toArray()) {
            const QJsonObject link = lv.toObject();
            const QJsonObject type = link.value(QStringLiteral("type")).toObject();
            if (link.contains(QStringLiteral("outwardIssue"))) {
                links.append(linkOf(QStringLiteral("link"), type.value(QStringLiteral("outward")).toString(),
                                    link.value(QStringLiteral("outwardIssue")).toObject()));
            } else if (link.contains(QStringLiteral("inwardIssue"))) {
                links.append(linkOf(QStringLiteral("link"), type.value(QStringLiteral("inward")).toString(),
                                    link.value(QStringLiteral("inwardIssue")).toObject()));
            }
        }
        for (const QJsonValue& sv : fields.value(QStringLiteral("subtasks")).toArray()) {
            links.append(linkOf(QStringLiteral("subtask"), QString(), sv.toObject()));
        }

        RemoteIssueItem item;
        item.key = key;
        item.description = desc;
        item.details = fullDetails;
        item.links = links;
        item.linksFetched = fields.contains(QStringLiteral("issuelinks"));
        item.issueType = fields.value(QStringLiteral("issuetype")).toObject().value(QStringLiteral("name")).toString().trimmed();
        item.typeFetched = fields.contains(QStringLiteral("issuetype"));
        item.detailsFetched = true;
        item.commentsFetched = true;
        item.comments = parsedComments;
        item.remoteStatus = rawStatusName;
        item.remoteStatusCategory = statusCategoryKey;
        item.remotePriority = priorityName;
        item.priority = mapPriorityName(priorityName);
        item.durationSeconds = origEstimate;
        result.append(std::move(item));
    }
    return result;
}

QVariantList IssueTrackerService::parseJiraStatusesJson(const QByteArray& jsonBytes, const QVariantMap& existingMapping) {
    QVariantList result;
    const QJsonDocument doc = QJsonDocument::fromJson(jsonBytes);
    if (!doc.isArray()) return result;

    QSet<QString> seen;
    for (const QJsonValue& val : doc.array()) {
        const QJsonObject obj = val.toObject();
        const QString name = obj.value(QStringLiteral("name")).toString().trimmed();
        if (name.isEmpty() || seen.contains(name.toLower())) continue;
        seen.insert(name.toLower());

        const QString catKey = obj.value(QStringLiteral("statusCategory")).toObject().value(QStringLiteral("key")).toString();
        result.append(QVariantMap{
            {QStringLiteral("remoteName"), name},
            {QStringLiteral("localStatus"), mapRemoteStatusToLocal(name, catKey, existingMapping)}
        });
    }
    return result;
}

QVariantList IssueTrackerService::parseJiraPrioritiesJson(const QByteArray& jsonBytes, const QVariantMap& existingMapping) {
    QVariantList result;
    const QJsonDocument doc = QJsonDocument::fromJson(jsonBytes);
    if (!doc.isArray()) return result;

    const auto prioToStr = [](quint8 p) -> QString {
        if (p == 0) return QStringLiteral("A");
        if (p == 1) return QStringLiteral("B");
        if (p == 2) return QStringLiteral("C");
        if (p == 3) return QStringLiteral("D");
        if (p == 4) return QStringLiteral("E");
        return QStringLiteral("none");
    };

    QSet<QString> seen;
    for (const QJsonValue& val : doc.array()) {
        const QJsonObject obj = val.toObject();
        const QString name = obj.value(QStringLiteral("name")).toString().trimmed();
        if (name.isEmpty() || seen.contains(name.toLower())) continue;
        seen.insert(name.toLower());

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

QString IssueTrackerService::pickJiraTransition(const QJsonArray& transitions, bool done, const QString& localStatus) {
    const auto targetName = [](const QJsonValue& val) {
        return val.toObject().value(QStringLiteral("to")).toObject().value(QStringLiteral("name")).toString().toLower();
    };
    const auto idOf = [](const QJsonValue& val) { return val.toObject().value(QStringLiteral("id")).toString(); };

    // Review, waiting, blocked and paused are found by the target status name only (Jira files review and
    // in-progress statuses under the same category). There is no category fallback: "In Progress" for
    // "waiting" would make the next sync turn the task into in_progress. Without such a transition the
    // status stays local.
    QStringList wantedNames;
    if (!done && localStatus == QStringLiteral("review")) {
        wantedNames = {QStringLiteral("review"), QStringLiteral("testing")};
    } else if (!done && localStatus == QStringLiteral("waiting")) {
        wantedNames = {QStringLiteral("waiting"), QStringLiteral("info"), QStringLiteral("feedback")};
    } else if (!done && localStatus == QStringLiteral("blocked")) {
        wantedNames = {QStringLiteral("block"), QStringLiteral("hold")};
    } else if (!done && localStatus == QStringLiteral("paused")) {
        wantedNames = {QStringLiteral("pause"), QStringLiteral("postpone"), QStringLiteral("defer")};
    }
    if (!wantedNames.isEmpty()) {
        for (const QString& wanted : std::as_const(wantedNames)) {
            for (const QJsonValue& val : transitions) {
                if (targetName(val).contains(wanted)) return idOf(val);
            }
        }
        return {};
    }

    // Closing goes to the "done" category; reopening to "To Do" ("new"), or "In Progress"
    // ("indeterminate") for in_progress. Category matches win over name matches, and there is
    // deliberately no fallback to another category.
    const QString wantedCategory = done ? QStringLiteral("done")
        : (localStatus == QStringLiteral("in_progress") ? QStringLiteral("indeterminate") : QStringLiteral("new"));
    for (const QJsonValue& val : transitions) {
        const QString catKey = val.toObject().value(QStringLiteral("to")).toObject().value(QStringLiteral("statusCategory"))
                                   .toObject().value(QStringLiteral("key")).toString().toLower();
        if (catKey == wantedCategory) return idOf(val);
    }
    const QStringList toNames = done
        ? QStringList{QStringLiteral("done"), QStringLiteral("closed"), QStringLiteral("resolved")}
        : (wantedCategory == QStringLiteral("indeterminate")
               ? QStringList{QStringLiteral("in progress")}
               : QStringList{QStringLiteral("to do"), QStringLiteral("open"), QStringLiteral("reopened"), QStringLiteral("backlog")});
    for (const QJsonValue& val : transitions) {
        if (toNames.contains(targetName(val))) return idOf(val);
    }
    return {};
}

struct IssueTrackerService::JiraSyncState {
    QVector<RemoteIssueItem> allItems;
    int startAt = 0;
    QString nextPageToken;
    TrackerPaginator paginator{50};
};

void IssueTrackerService::fetchJiraIssues(const TodoListEntry& entry, int endpointStage, bool forceBearerAuth) {
    const QString baseUrl = normalizeBaseUrl(entry.serverUrl);
    if (baseUrl.isEmpty()) {
        const QString msg = tr("Jira Server URL is empty.");
        setStatusMessage(msg);
        emit syncFailed(entry.id, msg);
        return;
    }

    startSyncOperation();
    setStatusMessage(tr("Syncing issues from Jira..."));

    const QString jql = entry.remoteQuery.trimmed().isEmpty()
        ? QStringLiteral("assignee = currentUser() AND resolution = Unresolved ORDER BY id ASC")
        : entry.remoteQuery.trimmed();

    const bool isCloud = baseUrl.contains(QStringLiteral(".atlassian.net"), Qt::CaseInsensitive);
    // Stage 0: /rest/api/3/search/jql on Cloud, /rest/api/2/search on Server/DC
    // Stage 1: fallback to /rest/api/2/search on Cloud, or /rest/api/3/search
    QString path;
    if (endpointStage == 0) {
        path = isCloud ? QStringLiteral("/rest/api/3/search/jql") : QStringLiteral("/rest/api/2/search");
    } else if (endpointStage == 1) {
        path = isCloud ? QStringLiteral("/rest/api/2/search") : QStringLiteral("/rest/api/3/search");
    } else {
        path = QStringLiteral("/rest/api/3/search");
    }

    auto state = std::make_shared<JiraSyncState>();
    fetchJiraPage(entry, state, baseUrl, path, jql, endpointStage, forceBearerAuth);
}

void IssueTrackerService::fetchJiraPage(const TodoListEntry& entry,
                                       const std::shared_ptr<JiraSyncState>& state,
                                       const QString& baseUrl,
                                       const QString& path,
                                       const QString& jql,
                                       int endpointStage,
                                       bool forceBearerAuth)
{
    QUrl url(baseUrl + path);
    QUrlQuery query;
    query.addQueryItem(QStringLiteral("jql"), jql);
    query.addQueryItem(QStringLiteral("maxResults"), QStringLiteral("100"));
    query.addQueryItem(QStringLiteral("fields"), QStringLiteral("summary,description,comment,priority,status,project,timetracking,issuelinks,parent,subtasks,issuetype"));
    if (!state->nextPageToken.isEmpty()) {
        query.addQueryItem(QStringLiteral("nextPageToken"), state->nextPageToken);
    } else if (state->startAt > 0) {
        query.addQueryItem(QStringLiteral("startAt"), QString::number(state->startAt));
    }
    url.setQuery(query);

    QNetworkRequest req(url);
    applyAuthHeader(req, entry, forceBearerAuth);

    QNetworkReply* reply = m_nam.get(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply, entry, state, baseUrl, path, jql, endpointStage, forceBearerAuth]() {
        reply->deleteLater();
        const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray bodyBytes = reply->readAll();
        const QByteArray seraphReason = reply->rawHeader("X-Seraph-Loginreason");
        const bool seraphAuthFailed = seraphReason.contains("AUTHENTICATED_FAILED") || seraphReason.contains("AUTHENTICATION_DENIED");

        if (reply->error() != QNetworkReply::NoError || seraphAuthFailed) {
            if (forceBearerAuth) {
                m_jiraBearerTokens.remove(entry.id);
            }
            if (state->paginator.pagesFetched() == 0) {
                if (!forceBearerAuth && !entry.serverUser.trimmed().isEmpty() && (httpStatus == 401 || httpStatus == 403 || seraphAuthFailed)) {
                    endSyncOperation();
                    fetchJiraIssues(entry, endpointStage, true);
                    return;
                }
                if (seraphAuthFailed) {
                    endSyncOperation();
                    const QString errMsg = tr("Jira authentication failed: please verify your Jira Email (e.g. corporate email) and API Token.");
                    setStatusMessage(errMsg);
                    emit syncFailed(entry.id, errMsg);
                    return;
                }
                if (endpointStage < 2 && (httpStatus == 400 || httpStatus == 404 || httpStatus == 405 || httpStatus == 410)) {
                    endSyncOperation();
                    fetchJiraIssues(entry, endpointStage + 1, forceBearerAuth);
                    return;
                }

                endSyncOperation();
                QString serverDetail;
                const QJsonDocument errDoc = QJsonDocument::fromJson(bodyBytes);
                if (errDoc.isObject()) {
                    const QJsonArray errArr = errDoc.object().value(QStringLiteral("errorMessages")).toArray();
                    if (!errArr.isEmpty()) {
                        serverDetail = errArr.first().toString();
                    } else if (errDoc.object().contains(QStringLiteral("message"))) {
                        serverDetail = errDoc.object().value(QStringLiteral("message")).toString();
                    }
                }
                const QString errMsg = serverDetail.isEmpty()
                    ? tr("Jira sync error (%1): %2").arg(httpStatus).arg(reply->errorString())
                    : tr("Jira sync error (%1): %2").arg(httpStatus).arg(serverDetail);
                setStatusMessage(errMsg);
                emit syncFailed(entry.id, errMsg);
                return;
            } else {
                state->paginator.recordError();
                const auto outcome = state->paginator.finalize(state->allItems);
                processSyncedItems(entry, outcome.items, QStringLiteral("Jira"), outcome.limitReached, outcome.hasError, outcome.explicitZeroTotal);
                return;
            }
        }

        if (forceBearerAuth) {
            m_jiraBearerTokens[entry.id] = entry.apiToken;
        }

        const QJsonDocument doc = QJsonDocument::fromJson(bodyBytes);
        bool hasMore = false;
        if (!doc.isObject()) {
            state->paginator.recordError();
        } else {
            const QJsonObject rootObj = doc.object();
            if (rootObj.contains(QStringLiteral("errorMessages"))) {
                state->paginator.recordError();
            }
            const int total = rootObj.value(QStringLiteral("total")).toInt(-1);
            const int maxResults = rootObj.value(QStringLiteral("maxResults")).toInt(100);
            const QJsonArray issuesArr = rootObj.value(QStringLiteral("issues")).toArray();
            const bool isLast = rootObj.value(QStringLiteral("isLast")).toBool(true);
            const QString nextToken = rootObj.value(QStringLiteral("nextPageToken")).toString().trimmed();

            state->paginator.recordPage(issuesArr.size(), total, false);

            if (state->paginator.pagesFetched() == 1 && !state->paginator.hasError() && issuesArr.isEmpty()) {
                if (total == 0 || (rootObj.contains(QStringLiteral("isLast")) && rootObj.value(QStringLiteral("isLast")).toBool(false))) {
                    state->paginator.setExplicitZeroTotal(true);
                }
            }

            if (!nextToken.isEmpty()) {
                hasMore = true;
                state->nextPageToken = nextToken;
            } else if (rootObj.contains(QStringLiteral("isLast"))) {
                hasMore = !isLast;
            } else if (total >= 0) {
                hasMore = (state->startAt + issuesArr.size() < total);
            } else {
                hasMore = (issuesArr.size() >= maxResults && !issuesArr.isEmpty());
            }
            state->startAt += issuesArr.size();
        }

        const QVector<RemoteIssueItem> items = parseJiraIssuesJson(bodyBytes);
        state->allItems.append(items);

        if (state->paginator.shouldFetchMore(hasMore)) {
            fetchJiraPage(entry, state, baseUrl, path, jql, endpointStage, forceBearerAuth);
            return;
        }

        const auto outcome = state->paginator.finalize(state->allItems);
        processSyncedItems(entry, outcome.items, QStringLiteral("Jira"), outcome.limitReached, outcome.hasError, outcome.explicitZeroTotal);
    });
}

void IssueTrackerService::fetchJiraPriorities(const QString& baseUrl, const TodoListEntry& tempEntry, const QVariantMap& existingMapping) {
    QUrl url(baseUrl + QStringLiteral("/rest/api/2/priority"));
    QNetworkRequest req(url);
    applyAuthHeader(req, tempEntry, false);

    QNetworkReply* reply = m_nam.get(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply, tempEntry, baseUrl, existingMapping]() {
        reply->deleteLater();
        const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray seraphReason = reply->rawHeader("X-Seraph-Loginreason");
        const bool seraphAuthFailed = seraphReason.contains("AUTHENTICATED_FAILED") || seraphReason.contains("AUTHENTICATION_DENIED");
        if (reply->error() != QNetworkReply::NoError || seraphAuthFailed) {
            if (!tempEntry.serverUser.trimmed().isEmpty() && (httpStatus == 401 || httpStatus == 403 || seraphAuthFailed)) {
                // Retry with Bearer token (Jira Server/DC PAT)
                QNetworkRequest bearerReq(QUrl(baseUrl + QStringLiteral("/rest/api/2/priority")));
                applyAuthHeader(bearerReq, tempEntry, true);
                QNetworkReply* retryReply = m_nam.get(bearerReq);
                connect(retryReply, &QNetworkReply::finished, this, [this, retryReply, existingMapping, seraphAuthFailed]() {
                    retryReply->deleteLater();
                    const QByteArray retrySeraph = retryReply->rawHeader("X-Seraph-Loginreason");
                    const bool retrySeraphFailed = retrySeraph.contains("AUTHENTICATED_FAILED") || retrySeraph.contains("AUTHENTICATION_DENIED");
                    if (retryReply->error() != QNetworkReply::NoError || retrySeraphFailed) {
                        if (seraphAuthFailed || retrySeraphFailed) {
                            emit remotePrioritiesError(tr("Jira authentication failed: please check your Jira Email (e.g. corporate email) and API Token."));
                        } else {
                            emit remotePrioritiesError(tr("Failed to load Jira priorities: %1").arg(retryReply->errorString()));
                        }
                        return;
                    }
                    const QVariantList list = parseJiraPrioritiesJson(retryReply->readAll(), existingMapping);
                    if (!list.isEmpty()) {
                        emit remotePrioritiesLoaded(list);
                        return;
                    }
                    const int retryHttpStatus = retryReply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
                    emit remotePrioritiesError(tr("Failed to load Jira priorities (%1): %2").arg(retryHttpStatus).arg(retryReply->errorString()));
                });
                return;
            }
            if (seraphAuthFailed) {
                emit remotePrioritiesError(tr("Jira authentication failed: please check your Jira Email and API Token."));
            } else {
                emit remotePrioritiesError(tr("Failed to load Jira priorities (%1): %2").arg(httpStatus).arg(reply->errorString()));
            }
            return;
        }
        const QVariantList list = parseJiraPrioritiesJson(reply->readAll(), existingMapping);
        if (!list.isEmpty()) {
            emit remotePrioritiesLoaded(list);
            return;
        }
        emit remotePrioritiesError(tr("Failed to load Jira priorities (%1): %2").arg(httpStatus).arg(reply->errorString()));
    });
}

void IssueTrackerService::fetchJiraStatuses(const QString& baseUrl, const TodoListEntry& tempEntry, const QVariantMap& existingMapping) {
    QUrl url(baseUrl + QStringLiteral("/rest/api/2/status"));
    QNetworkRequest req(url);
    applyAuthHeader(req, tempEntry, false);

    QNetworkReply* reply = m_nam.get(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply, tempEntry, baseUrl, existingMapping]() {
        reply->deleteLater();
        const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray seraphReason = reply->rawHeader("X-Seraph-Loginreason");
        const bool seraphAuthFailed = seraphReason.contains("AUTHENTICATED_FAILED") || seraphReason.contains("AUTHENTICATION_DENIED");
        if (reply->error() != QNetworkReply::NoError || seraphAuthFailed) {
            if (!tempEntry.serverUser.trimmed().isEmpty() && (httpStatus == 401 || httpStatus == 403 || seraphAuthFailed)) {
                // Retry with Bearer token (Jira Server/DC PAT)
                QNetworkRequest bearerReq(QUrl(baseUrl + QStringLiteral("/rest/api/2/status")));
                applyAuthHeader(bearerReq, tempEntry, true);
                QNetworkReply* retryReply = m_nam.get(bearerReq);
                connect(retryReply, &QNetworkReply::finished, this, [this, retryReply, existingMapping, seraphAuthFailed]() {
                    retryReply->deleteLater();
                    const QByteArray retrySeraph = retryReply->rawHeader("X-Seraph-Loginreason");
                    const bool retrySeraphFailed = retrySeraph.contains("AUTHENTICATED_FAILED") || retrySeraph.contains("AUTHENTICATION_DENIED");
                    if (retryReply->error() != QNetworkReply::NoError || retrySeraphFailed) {
                        if (seraphAuthFailed || retrySeraphFailed) {
                            emit remoteStatusesError(tr("Jira authentication failed: please check your Jira Email (e.g. corporate email) and API Token."));
                        } else {
                            emit remoteStatusesError(tr("Failed to load Jira statuses: %1").arg(retryReply->errorString()));
                        }
                        return;
                    }
                    emit remoteStatusesLoaded(parseJiraStatusesJson(retryReply->readAll(), existingMapping));
                });
                return;
            }
            if (seraphAuthFailed) {
                emit remoteStatusesError(tr("Jira authentication failed: please check your Jira Email and API Token."));
            } else {
                emit remoteStatusesError(tr("Failed to load Jira statuses (%1): %2").arg(httpStatus).arg(reply->errorString()));
            }
            return;
        }
        emit remoteStatusesLoaded(parseJiraStatusesJson(reply->readAll(), existingMapping));
    });
}

void IssueTrackerService::postJiraWorklog(const TodoListEntry& listEntry,
                                          qint64 taskId,
                                          qint64 activityLogId,
                                          const QString& issueKey,
                                          const QDateTime& startTimeUtc,
                                          quint32 runtimeSeconds,
                                          bool forceBearerAuth,
                                          const QString& baseUrl) {
    const bool effectiveBearer = forceBearerAuth || (m_jiraBearerTokens.contains(listEntry.id) && m_jiraBearerTokens.value(listEntry.id) == listEntry.apiToken);
    const quint32 loggedSeconds = qMax(60U, runtimeSeconds);
    const QString encodedKey = QString::fromUtf8(QUrl::toPercentEncoding(issueKey));
    QUrl url(baseUrl + QStringLiteral("/rest/api/2/issue/") + encodedKey + QStringLiteral("/worklog"));
    QNetworkRequest req(url);
    applyAuthHeader(req, listEntry, effectiveBearer);

    QJsonObject payload;
    payload[QStringLiteral("timeSpentSeconds")] = static_cast<qint64>(loggedSeconds);
    payload[QStringLiteral("started")] = startTimeUtc.toUTC().toString(QStringLiteral("yyyy-MM-dd'T'HH:mm:ss.000'+0000'"));
    payload[QStringLiteral("comment")] = QStringLiteral("Logged via Go for It Qt Pomodoro timer");

    QNetworkReply* reply = m_nam.post(req, QJsonDocument(payload).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [this, reply, listEntry, taskId, activityLogId, issueKey, startTimeUtc, runtimeSeconds, loggedSeconds, effectiveBearer]() {
        reply->deleteLater();
        const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray seraph = reply->rawHeader("X-Seraph-Loginreason");
        const bool authErr = (httpStatus == 401 || httpStatus == 403 || seraph.contains("AUTHENTICATED_FAILED"));

        if (reply->error() != QNetworkReply::NoError || authErr) {
            if (effectiveBearer) {
                m_jiraBearerTokens.remove(listEntry.id);
            }
            if (!effectiveBearer && !listEntry.serverUser.trimmed().isEmpty() && authErr) {
                postWorklog(listEntry, taskId, activityLogId, issueKey, startTimeUtc, runtimeSeconds, true);
                return;
            }
            const QString errMsg = tr("Failed to post worklog to Jira (%1): %2")
                .arg(httpStatus)
                .arg(reply->errorString());
            setStatusMessage(errMsg);
            emit syncFailed(listEntry.id, errMsg);
            return;
        }

        if (effectiveBearer) {
            m_jiraBearerTokens[listEntry.id] = listEntry.apiToken;
        }

        if (DatabaseManager::instance().isOpen() && !DatabaseManager::instance().markActivityWorklogSynced(activityLogId)) {
            const QString dbErr = tr("Database error: failed to mark activity worklog as synced for %1.").arg(issueKey);
            setStatusMessage(dbErr);
            emit syncFailed(listEntry.id, dbErr);
        } else {
            setStatusMessage(tr("Logged %1m to Jira issue %2").arg(loggedSeconds / 60U).arg(issueKey));
            emit worklogPosted(issueKey, loggedSeconds);
        }
    });
}

void IssueTrackerService::updateJiraDescription(const TodoListEntry& listEntry,
                                                const QString& issueKey,
                                                const QString& markdownDetails,
                                                bool forceBearerAuth,
                                                bool useV2Fallback,
                                                const QString& baseUrl) {
    const bool isCloud = baseUrl.contains(QStringLiteral(".atlassian.net"), Qt::CaseInsensitive);
    const bool useV3 = isCloud && !useV2Fallback;
    const QString apiVer = useV3 ? QStringLiteral("3") : QStringLiteral("2");
    QUrl url(baseUrl + QStringLiteral("/rest/api/") + apiVer + QStringLiteral("/issue/") + issueKey.trimmed());
    QNetworkRequest req(url);
    applyAuthHeader(req, listEntry, forceBearerAuth);

    QJsonObject fieldsObj;
    if (useV3) {
        fieldsObj[QStringLiteral("description")] = markdownToJiraAdf(markdownDetails);
    } else {
        fieldsObj[QStringLiteral("description")] = markdownDetails;
    }
    QJsonObject payload{{QStringLiteral("fields"), fieldsObj}};

    QNetworkReply* reply = m_nam.put(req, QJsonDocument(payload).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [this, reply, listEntry, issueKey, markdownDetails, forceBearerAuth, useV3, useV2Fallback]() {
        reply->deleteLater();
        const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray seraph = reply->rawHeader("X-Seraph-Loginreason");
        const bool authErr = (httpStatus == 401 || httpStatus == 403 || seraph.contains("AUTHENTICATED_FAILED"));
        if (reply->error() != QNetworkReply::NoError || authErr) {
            if (forceBearerAuth) {
                m_jiraBearerTokens.remove(listEntry.id);
            }
            if (!forceBearerAuth && !listEntry.serverUser.trimmed().isEmpty() && authErr) {
                updateIssueDescription(listEntry, issueKey, markdownDetails, true, useV2Fallback);
                return;
            }
            if (useV3 && !useV2Fallback && (httpStatus == 400 || httpStatus == 404)) {
                updateIssueDescription(listEntry, issueKey, markdownDetails, forceBearerAuth, true);
                return;
            }
            setStatusMessage(tr("Failed to update description on Jira (%1): %2").arg(issueKey, reply->errorString()));
            return;
        }
        if (forceBearerAuth) {
            m_jiraBearerTokens[listEntry.id] = listEntry.apiToken;
        }
        setStatusMessage(tr("Updated description on Jira issue %1.").arg(issueKey));
        emit remoteChangeConfirmed(listEntry.id, issueKey, QStringLiteral("description"));
    });
}

void IssueTrackerService::updateJiraStatusRemote(const TodoListEntry& listEntry,
                                                 const QString& issueKey,
                                                 bool done,
                                                 const QString& localStatus,
                                                 bool forceBearerAuth,
                                                 const QString& baseUrl) {
    const bool isCloud = baseUrl.contains(QStringLiteral(".atlassian.net"), Qt::CaseInsensitive);
    const QString apiVer = isCloud ? QStringLiteral("3") : QStringLiteral("2");
    const QUrl transUrl(baseUrl + QStringLiteral("/rest/api/") + apiVer + QStringLiteral("/issue/") + issueKey.trimmed() + QStringLiteral("/transitions"));
    QNetworkRequest req(transUrl);
    applyAuthHeader(req, listEntry, forceBearerAuth);

    QNetworkReply* reply = m_nam.get(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply, listEntry, issueKey, done, localStatus, transUrl, forceBearerAuth]() {
        reply->deleteLater();
        const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray seraph = reply->rawHeader("X-Seraph-Loginreason");
        const bool authErr = (httpStatus == 401 || httpStatus == 403 || seraph.contains("AUTHENTICATED_FAILED"));
        auto fail = [this, &listEntry](const QString& errMsg) {
            setStatusMessage(errMsg);
            emit syncFailed(listEntry.id, errMsg);
        };
        if (reply->error() != QNetworkReply::NoError || authErr) {
            if (forceBearerAuth) {
                m_jiraBearerTokens.remove(listEntry.id);
            }
            if (!forceBearerAuth && !listEntry.serverUser.trimmed().isEmpty() && authErr) {
                updateIssueStatusRemote(listEntry, issueKey, done, localStatus, true);
                return;
            }
            fail(tr("Failed to update status for %1 on %2 (%3): %4")
                     .arg(issueKey, listEntry.provider).arg(httpStatus).arg(reply->errorString()));
            return;
        }

        const QJsonArray transitions = QJsonDocument::fromJson(reply->readAll()).object()
                                           .value(QStringLiteral("transitions")).toArray();
        const QString selectedTransitionId = pickJiraTransition(transitions, done, localStatus);
        if (selectedTransitionId.isEmpty()) {
            const bool namedStatus = !done && localStatus != QLatin1String("todo") && localStatus != QLatin1String("in_progress")
                && !localStatus.isEmpty();
            if (namedStatus) {
                // Nothing to send: the workflow has no such status. The change stays local; syncs keep it
                // while the issue's Jira status does not change.
                setStatusMessage(tr("Jira offers no transition for %1 to this status; the status is kept locally.").arg(issueKey));
                dropOutboxInFlight(listEntry.id, issueKey, QStringLiteral("status"));
                return;
            }
            fail(tr("No matching Jira transition to update status of %1; status was not changed on %2.")
                     .arg(issueKey, listEntry.provider));
            return;
        }

        QNetworkRequest postReq(transUrl);
        applyAuthHeader(postReq, listEntry, forceBearerAuth);
        postReq.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
        const QJsonObject payload{{QStringLiteral("transition"), QJsonObject{{QStringLiteral("id"), selectedTransitionId}}}};
        QNetworkReply* postReply = m_nam.post(postReq, QJsonDocument(payload).toJson(QJsonDocument::Compact));
        connect(postReply, &QNetworkReply::finished, this, [this, postReply, listEntry, issueKey, done, forceBearerAuth]() {
            postReply->deleteLater();
            const int status = postReply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            if (postReply->error() != QNetworkReply::NoError || (status >= 400 && status < 600)) {
                const QString errMsg = tr("Failed to update status for %1 on %2 (%3): %4")
                    .arg(issueKey, listEntry.provider).arg(status).arg(postReply->errorString());
                setStatusMessage(errMsg);
                emit syncFailed(listEntry.id, errMsg);
                return;
            }
            if (forceBearerAuth) {
                m_jiraBearerTokens[listEntry.id] = listEntry.apiToken;
            }
            setStatusMessage(done ? tr("Updated %1 on %2: closed").arg(issueKey, listEntry.provider)
                                  : tr("Updated %1 on %2: open").arg(issueKey, listEntry.provider));
            emit remoteChangeConfirmed(listEntry.id, issueKey, QStringLiteral("status"));
        });
    });
}

void IssueTrackerService::postJiraComment(const TodoListEntry& listEntry,
                                          const QString& issueKey,
                                          const QString& markdownComment,
                                          bool forceBearerAuth,
                                          bool useV2Fallback,
                                          const QString& baseUrl) {
    const bool isCloud = baseUrl.contains(QStringLiteral(".atlassian.net"), Qt::CaseInsensitive);
    const bool useV3 = isCloud && !useV2Fallback;
    const QString apiVer = useV3 ? QStringLiteral("3") : QStringLiteral("2");
    QUrl url(baseUrl + QStringLiteral("/rest/api/") + apiVer + QStringLiteral("/issue/") + issueKey.trimmed() + QStringLiteral("/comment"));
    QNetworkRequest req(url);
    applyAuthHeader(req, listEntry, forceBearerAuth);

    QJsonObject payload;
    if (useV3) {
        payload[QStringLiteral("body")] = markdownToJiraAdf(markdownComment);
    } else {
        payload[QStringLiteral("body")] = markdownComment;
    }

    QNetworkReply* reply = m_nam.post(req, QJsonDocument(payload).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [this, reply, listEntry, issueKey, markdownComment, forceBearerAuth, useV3, useV2Fallback]() {
        reply->deleteLater();
        const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray seraph = reply->rawHeader("X-Seraph-Loginreason");
        const bool authErr = (httpStatus == 401 || httpStatus == 403 || seraph.contains("AUTHENTICATED_FAILED"));
        if (reply->error() != QNetworkReply::NoError || authErr) {
            if (forceBearerAuth) {
                m_jiraBearerTokens.remove(listEntry.id);
            }
            if (!forceBearerAuth && !listEntry.serverUser.trimmed().isEmpty() && authErr) {
                postIssueComment(listEntry, issueKey, markdownComment, true, useV2Fallback);
                return;
            }
            if (useV3 && !useV2Fallback && (httpStatus == 400 || httpStatus == 404)) {
                postIssueComment(listEntry, issueKey, markdownComment, forceBearerAuth, true);
                return;
            }
            setStatusMessage(tr("Failed to post comment to Jira (%1): %2").arg(issueKey, reply->errorString()));
            return;
        }
        if (forceBearerAuth) {
            m_jiraBearerTokens[listEntry.id] = listEntry.apiToken;
        }
        setStatusMessage(tr("Posted comment to Jira issue %1.").arg(issueKey));
        emit remoteChangeConfirmed(listEntry.id, issueKey, QStringLiteral("comment"));
    });
}

QUrl IssueTrackerService::buildJiraBrowserUrl(const TodoListEntry& listEntry, const QString& issueKey) {
    const QString baseUrl = normalizeBaseUrl(listEntry.serverUrl);
    const QString key = issueKey.trimmed();
    if (!baseUrl.isEmpty() && !key.isEmpty()) {
        return QUrl(baseUrl + QStringLiteral("/browse/") + key);
    }
    return QUrl();
}

void JiraProvider::syncList(const TodoListEntry& entry) {
    service()->fetchJiraIssues(entry, 0, false);
}

void JiraProvider::postWorklog(const TodoListEntry& entry,
                               qint64 taskId,
                               qint64 activityLogId,
                               const QString& issueKey,
                               const QDateTime& startTimeUtc,
                               quint32 runtimeSeconds,
                               bool forceBearerAuth,
                               const QString& baseUrl) {
    service()->postJiraWorklog(entry, taskId, activityLogId, issueKey, startTimeUtc, runtimeSeconds, forceBearerAuth, baseUrl);
}

void JiraProvider::updateDescription(const TodoListEntry& entry,
                                     const QString& issueKey,
                                     const QString& markdownDetails,
                                     bool forceBearerAuth,
                                     bool useV2Fallback,
                                     const QString& baseUrl) {
    service()->updateJiraDescription(entry, issueKey, markdownDetails, forceBearerAuth, useV2Fallback, baseUrl);
}

void JiraProvider::updateStatusRemote(const TodoListEntry& entry,
                                      const QString& issueKey,
                                      bool done,
                                      const QString& localStatus,
                                      bool forceBearerAuth,
                                      const QString& baseUrl,
                                      const StatusReplyHandler&,
                                      const StatusErrorHandler&) {
    service()->updateJiraStatusRemote(entry, issueKey, done, localStatus, forceBearerAuth, baseUrl);
}

void JiraProvider::postComment(const TodoListEntry& entry,
                               const QString& issueKey,
                               const QString& markdownComment,
                               bool forceBearerAuth,
                               bool useV2Fallback,
                               const QString& baseUrl) {
    service()->postJiraComment(entry, issueKey, markdownComment, forceBearerAuth, useV2Fallback, baseUrl);
}

void JiraProvider::fetchRemoteStatuses(const QString& baseUrl,
                                       const TodoListEntry& tempEntry,
                                       const QVariantMap& existingMapping) {
    service()->fetchJiraStatuses(baseUrl, tempEntry, existingMapping);
}

void JiraProvider::fetchRemotePriorities(const QString& baseUrl,
                                         const TodoListEntry& tempEntry,
                                         const QVariantMap& existingMapping) {
    service()->fetchJiraPriorities(baseUrl, tempEntry, existingMapping);
}

QVariantList JiraProvider::defaultPriorities(const QVariantMap& existingMapping) const {
    return service()->defaultPrioritiesForProvider(name(), existingMapping);
}

QUrl JiraProvider::buildBrowserUrl(const TodoListEntry& entry, const QString& issueKey) const {
    return IssueTrackerService::buildJiraBrowserUrl(entry, issueKey);
}

} // namespace gofi
