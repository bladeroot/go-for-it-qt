#include "TrackerCommon.h"
#include "DatabaseManager.h"
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkReply>
#include <QStandardPaths>

// Title and priority edits for the trackers (outbox kinds "title" and "priority"). The requests are built
// by buildFieldUpdateRequest(), a pure function the tests check; Nextcloud rewrites the VTODO instead.

namespace gofi {

QString IssueTrackerService::remoteTitleFromDescription(const QString& description, const QString& remoteKey) {
    QStringList tokens = description.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    static const QRegularExpression priorityRe(QStringLiteral("^\\([A-Z]\\)$"));
    static const QRegularExpression dateRe(QStringLiteral("^\\d{4}-\\d{2}-\\d{2}$"));
    while (!tokens.isEmpty() && (priorityRe.match(tokens.first()).hasMatch() || dateRe.match(tokens.first()).hasMatch())) {
        tokens.removeFirst();
    }
    // "[MR] MR!5 ...", "[DRAFT PR] PR#8 ..."
    if (tokens.size() >= 2 && tokens.at(0) == QLatin1String("[DRAFT") && tokens.at(1).endsWith(QLatin1Char(']'))) {
        tokens.remove(0, 2);
    } else if (!tokens.isEmpty() && tokens.first().startsWith(QLatin1Char('[')) && tokens.first().endsWith(QLatin1Char(']'))) {
        tokens.removeFirst();
    }
    // The key the sync put in front: the key itself (Jira, YouTrack) or its short form with the same
    // prefix ("GL#12" for "GL#group/proj#12", "MR!5", "RM#7", "TD#…", "NC#…").
    if (!tokens.isEmpty() && !remoteKey.isEmpty()) {
        const QString first = tokens.first();
        const int sep = remoteKey.indexOf(QRegularExpression(QStringLiteral("[#!]")));
        const QString prefix = sep > 0 ? remoteKey.left(sep + 1) : QString();
        if (first == remoteKey || (!prefix.isEmpty() && first.startsWith(prefix))) tokens.removeFirst();
    }
    // Tags the sync appended (+project, @status) and todo.txt key:value tags (due:2026-01-01).
    static const QRegularExpression tagRe(QStringLiteral("^(?:[+@]\\S+|[A-Za-z_]+:\\S+)$"));
    while (!tokens.isEmpty() && tagRe.match(tokens.last()).hasMatch()) tokens.removeLast();
    return tokens.join(QLatin1Char(' ')).trimmed();
}

QString IssueTrackerService::remotePriorityFor(const TodoListEntry& listEntry, const QString& localPriority) {
    const QString local = localPriority.trimmed().isEmpty() ? QStringLiteral("none") : localPriority.trimmed();
    const QString& provider = listEntry.provider;
    if (provider != QLatin1String("Jira") && provider != QLatin1String("YouTrack") && provider != QLatin1String("Redmine")
        && provider != QLatin1String("Todoist") && provider != QLatin1String("Nextcloud")) {
        return QString();  // GitHub / GitLab priorities are labels: not sent
    }
    if (provider == QLatin1String("Redmine") && local == QLatin1String("none")) {
        return QString();  // a Redmine issue always has a priority
    }
    // The remote priority the list maps to this local one (the sync maps it back the same way).
    QString remote;
    for (auto it = listEntry.priorityMapping.constBegin(); it != listEntry.priorityMapping.constEnd(); ++it) {
        if (!it.key().startsWith(QLatin1Char('_')) && it.value().toString().compare(local, Qt::CaseInsensitive) == 0) {
            remote = it.key();
            break;
        }
    }
    if (listEntry.priorityMapping.isEmpty()) {
        // Without a mapping the sync uses the parsers' fixed scale (Todoist 4..1 = A, B, C, none; iCalendar
        // 1..4 / 5 / 6..9 = A / B / C), Jira and YouTrack the default names.
        if (provider == QLatin1String("Todoist")) {
            static const QHash<QString, QString> todoist{{QStringLiteral("A"), QStringLiteral("Priority 4")}, {QStringLiteral("B"), QStringLiteral("Priority 3")},
                                                         {QStringLiteral("C"), QStringLiteral("Priority 2")}, {QStringLiteral("none"), QStringLiteral("Priority 1")}};
            remote = todoist.value(local);
        } else if (provider == QLatin1String("Nextcloud")) {
            static const QHash<QString, QString> ical{{QStringLiteral("A"), QStringLiteral("1")}, {QStringLiteral("B"), QStringLiteral("5")},
                                                      {QStringLiteral("C"), QStringLiteral("9")}, {QStringLiteral("none"), QStringLiteral("0")}};
            remote = ical.value(local);
        } else if (provider == QLatin1String("Redmine")) {
            // The server's own priorities (ids learned by the sync), read the way the sync reads them;
            // of several matches the one with the lowest id.
            int bestId = 0;
            for (auto it = listEntry.statusMapping.constBegin(); it != listEntry.statusMapping.constEnd(); ++it) {
                if (!it.key().startsWith(QLatin1String(RedminePriorityIdPrefix))) continue;
                const QString name = it.key().mid(int(qstrlen(RedminePriorityIdPrefix)));
                const quint8 p = mapPriorityName(name);
                const QString letter = p <= 4 ? QString(QChar(QLatin1Char('A').unicode() + p)) : QStringLiteral("none");
                const int id = it.value().toInt();
                if (letter == local && id > 0 && (bestId == 0 || id < bestId)) {
                    bestId = id;
                    remote = name;
                }
            }
        } else if (local != QLatin1String("none")) {
            for (const QVariant& v : priorityDefaults(provider, {})) {
                const QVariantMap m = v.toMap();
                if (m.value(QStringLiteral("localPriority")).toString() == local) {
                    remote = m.value(QStringLiteral("remoteName")).toString();
                    break;
                }
            }
        }
    }
    if (provider == QLatin1String("Todoist")) {
        static const QRegularExpression todoistRe(QStringLiteral("^Priority ([1-4])$"));
        const auto m = todoistRe.match(remote);
        return m.hasMatch() ? m.captured(1) : QString();
    }
    if (provider == QLatin1String("Nextcloud")) {
        bool ok = false;
        const int n = remote.toInt(&ok);
        return ok && n >= 0 && n <= 9 ? remote : QString();
    }
    if (provider == QLatin1String("Redmine")) {  // sendable only with the priority's id
        return redminePriorityId(listEntry, remote) > 0 ? remote : QString();
    }
    return remote;
}

int IssueTrackerService::redminePriorityId(const TodoListEntry& listEntry, const QString& priorityName) {
    if (priorityName.isEmpty()) return 0;
    return listEntry.statusMapping.value(QLatin1String(RedminePriorityIdPrefix) + priorityName).toInt();
}

bool IssueTrackerService::canSendTitle(const TodoListEntry& listEntry) {
    static const QStringList providers{QStringLiteral("Jira"), QStringLiteral("YouTrack"), QStringLiteral("GitHub"), QStringLiteral("GitLab"),
                                       QStringLiteral("Redmine"), QStringLiteral("Todoist"), QStringLiteral("Nextcloud")};
    return providers.contains(listEntry.provider);
}

bool IssueTrackerService::canSendPriority(const TodoListEntry& listEntry, const QString& localPriority) {
    return !remotePriorityFor(listEntry, localPriority).isEmpty();
}

void IssueTrackerService::queueFieldChange(const TodoListEntry& listEntry, const QString& issueKey, const QString& kind,
                                           const QString& value) {
    if (issueKey.trimmed().isEmpty() || !listEntry.syncFieldsToRemote) return;  // per list, see the list settings
    if (kind == QLatin1String(OutboxRepository::TitleKind) && (value.trimmed().isEmpty() || !canSendTitle(listEntry))) return;
    if (kind == QLatin1String(OutboxRepository::PriorityKind) && !canSendPriority(listEntry, value)) return;
    OutboxEntry e;
    e.listId = listEntry.id;
    e.issueKey = issueKey;
    e.kind = kind;
    e.payload = value;
    e.id = DatabaseManager::instance().outbox().addOutboxEntry(e);
    if (e.id >= 0) {
        emit outboxChanged();
        sendOutboxEntry(listEntry, e);
    }
}

IssueTrackerService::FieldUpdateRequest IssueTrackerService::buildFieldUpdateRequest(const TodoListEntry& listEntry,
                                                                                     const QString& issueKey,
                                                                                     const QString& kind,
                                                                                     const QString& value) {
    FieldUpdateRequest r;
    const bool title = kind == QLatin1String(OutboxRepository::TitleKind);
    const QString& provider = listEntry.provider;
    const QString baseUrl = normalizeBaseUrl(listEntry.serverUrl);
    const auto json = [](const QJsonObject& o) { return QJsonDocument(o).toJson(QJsonDocument::Compact); };
    const QString lastPart = issueKey.section(QRegularExpression(QStringLiteral("[#!]")), -1);

    if (provider == QLatin1String("Jira")) {
        if (baseUrl.isEmpty()) return r;
        r.method = "PUT";
        r.url = QUrl(baseUrl + QStringLiteral("/rest/api/2/issue/") + issueKey);
        r.body = json({{QStringLiteral("fields"), title
            ? QJsonObject{{QStringLiteral("summary"), value}}
            : QJsonObject{{QStringLiteral("priority"), QJsonObject{{QStringLiteral("name"), remotePriorityFor(listEntry, value)}}}}}});
    } else if (provider == QLatin1String("YouTrack")) {
        if (baseUrl.isEmpty()) return r;
        r.method = "POST";
        if (title) {
            r.url = QUrl(baseUrl + QStringLiteral("/api/issues/") + issueKey + QStringLiteral("?fields=id"));
            r.body = json({{QStringLiteral("summary"), value}});
        } else {
            r.url = QUrl(baseUrl + QStringLiteral("/api/commands"));
            r.body = json({{QStringLiteral("query"), QStringLiteral("Priority {%1}").arg(remotePriorityFor(listEntry, value))},
                           {QStringLiteral("issues"), QJsonArray{QJsonObject{{QStringLiteral("idReadable"), issueKey}}}}});
        }
    } else if (provider == QLatin1String("GitHub") && title) {
        // "GH#owner/repo#12" / "PR#owner/repo#12": pull requests take a title through the issues endpoint too.
        const QStringList parts = issueKey.split(QLatin1Char('#'));
        if (parts.size() < 3 || parts.at(1).isEmpty()) return r;
        r.method = "PATCH";
        r.url = QUrl(gitHubApiBaseUrl(listEntry.serverUrl) + QStringLiteral("/repos/") + parts.at(1) + QStringLiteral("/issues/") + parts.at(2));
        r.body = json({{QStringLiteral("title"), value}});
    } else if (provider == QLatin1String("GitLab") && title) {
        const bool mr = issueKey.startsWith(QLatin1String("MR!"));
        const QStringList parts = issueKey.split(mr ? QLatin1Char('!') : QLatin1Char('#'));
        if (parts.size() < 3 || parts.at(1).isEmpty() || baseUrl.isEmpty()) return r;
        r.method = "PUT";
        r.url = QUrl(baseUrl + QStringLiteral("/api/v4/projects/%1/%2/%3")
                     .arg(QString::fromUtf8(QUrl::toPercentEncoding(parts.at(1))), mr ? QStringLiteral("merge_requests") : QStringLiteral("issues"), parts.at(2)));
        r.body = json({{QStringLiteral("title"), value}});
    } else if (provider == QLatin1String("Redmine")) {
        const int priorityId = title ? 0 : redminePriorityId(listEntry, remotePriorityFor(listEntry, value));
        if (baseUrl.isEmpty() || lastPart.isEmpty() || (!title && priorityId <= 0)) return r;
        r.method = "PUT";
        r.url = QUrl(baseUrl + QStringLiteral("/issues/") + lastPart + QStringLiteral(".json"));
        r.body = json({{QStringLiteral("issue"), title ? QJsonObject{{QStringLiteral("subject"), value}}
                                                       : QJsonObject{{QStringLiteral("priority_id"), priorityId}}}});
    } else if (provider == QLatin1String("Todoist")) {
        const QString id = issueKey.startsWith(QLatin1String("TD#")) ? issueKey.mid(3) : issueKey;
        if (id.isEmpty()) return r;
        r.method = "POST";
        r.url = QUrl(todoistApiBase(listEntry) + QStringLiteral("/tasks/") + id);
        r.body = title ? json({{QStringLiteral("content"), value}})
                       : json({{QStringLiteral("priority"), remotePriorityFor(listEntry, value).toInt()}});
    } else {
        return r;
    }
    r.contentType = QStringLiteral("application/json");
    r.valid = r.url.isValid() && !r.body.isEmpty();
    return r;
}

QString IssueTrackerService::replaceVTodoProperty(QString ics, const QString& name, const QString& line) {
    static const QRegularExpression vtodoStartRe(QStringLiteral("(?:^|\r?\n)(BEGIN:VTODO)(?:\r?\n|$)"));
    const auto start = vtodoStartRe.match(ics);
    if (!start.hasMatch()) return QString();
    const int propsStart = start.capturedEnd(1);
    static const QRegularExpression vtodoEndRe(QStringLiteral("\r?\n(END:VTODO)(?:\r?\n|$)"));
    const auto end = vtodoEndRe.match(ics, propsStart);
    if (!end.hasMatch()) return QString();
    int propBlockEnd = end.capturedStart(1);
    static const QRegularExpression subBeginRe(QStringLiteral("\r?\n(BEGIN:[^\r\n]*)"));
    const auto sub = subBeginRe.match(ics, propsStart);
    if (sub.hasMatch() && sub.capturedStart(1) < propBlockEnd) propBlockEnd = sub.capturedStart(1);

    const QRegularExpression propRe(QStringLiteral("(^|\r?\n)%1(?:;[^:]*)?:[^\r\n]*(?:\r?\n[ \t][^\r\n]*)*").arg(QRegularExpression::escape(name)));
    const auto match = propRe.match(ics, start.capturedStart(1));
    if (match.hasMatch() && match.capturedStart() < propBlockEnd) {
        ics.replace(match.capturedStart(), match.capturedLength(), match.captured(1) + line);
    } else {
        const QString nl = ics.contains(QStringLiteral("\r\n")) ? QStringLiteral("\r\n") : QStringLiteral("\n");
        ics.insert(propBlockEnd, line + nl);
    }
    return ics;
}

void IssueTrackerService::updateIssueFieldRemote(const TodoListEntry& listEntry, const QString& issueKey, const QString& kind,
                                                 const QString& value) {
    if (QStandardPaths::isTestModeEnabled()) return;
    const bool title = kind == QLatin1String(OutboxRepository::TitleKind);
    const auto fail = [this, listEntry, issueKey](const QString& err) {
        setStatusMessage(tr("Failed to update %1 on %2: %3").arg(issueKey, listEntry.provider, err));
    };
    const auto confirmed = [this, listEntry, issueKey, kind]() {
        setStatusMessage(tr("Updated %1 on %2.").arg(issueKey, listEntry.provider));
        emit remoteChangeConfirmed(listEntry.id, issueKey, kind);
    };

    if (listEntry.provider == QLatin1String("Nextcloud")) {
        QString uid = issueKey.startsWith(QStringLiteral("NC#")) ? issueKey.mid(3) : issueKey;
        if (uid.contains(QLatin1Char('#'))) uid = uid.split(QLatin1Char('#')).last();
        if (uid.isEmpty()) return;
        QString calUrl = listEntry.serverUrl.trimmed();
        if (!calUrl.endsWith(QLatin1Char('/')) && !calUrl.endsWith(QStringLiteral(".ics"))) calUrl += QLatin1Char('/');
        QNetworkRequest req(QUrl(calUrl.endsWith(QStringLiteral(".ics")) ? calUrl : (calUrl + uid + QStringLiteral(".ics"))));
        applyAuthHeader(req, listEntry);
        const QString line = title ? QStringLiteral("SUMMARY:") + escapeIcsText(value)
                                   : QStringLiteral("PRIORITY:") + remotePriorityFor(listEntry, value);
        QNetworkReply* getReply = m_nam.get(req);
        connect(getReply, &QNetworkReply::finished, this, [this, getReply, req, line, title, fail, confirmed]() {
            getReply->deleteLater();
            if (getReply->error() != QNetworkReply::NoError) { fail(getReply->errorString()); return; }
            const QString ics = replaceVTodoProperty(QString::fromUtf8(getReply->readAll()),
                                                     title ? QStringLiteral("SUMMARY") : QStringLiteral("PRIORITY"), line);
            if (ics.isEmpty()) { fail(tr("no VTODO in the calendar object")); return; }
            QNetworkRequest putReq = req;
            putReq.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("text/calendar; charset=utf-8"));
            QNetworkReply* putReply = m_nam.put(putReq, ics.toUtf8());
            connect(putReply, &QNetworkReply::finished, this, [putReply, fail, confirmed]() {
                putReply->deleteLater();
                if (putReply->error() == QNetworkReply::NoError) confirmed();
                else fail(putReply->errorString());
            });
        });
        return;
    }

    const FieldUpdateRequest r = buildFieldUpdateRequest(listEntry, issueKey, kind, value);
    if (!r.valid) return;
    QNetworkRequest req(r.url);
    applyAuthHeader(req, listEntry);
    req.setHeader(QNetworkRequest::ContentTypeHeader, r.contentType);
    QNetworkReply* reply = m_nam.sendCustomRequest(req, r.method, r.body);
    connect(reply, &QNetworkReply::finished, this, [reply, fail, confirmed]() {
        reply->deleteLater();
        if (reply->error() == QNetworkReply::NoError) confirmed();
        else fail(reply->errorString());
    });
}

} // namespace gofi
