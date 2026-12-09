#pragma once

#include "DatabaseManager.h"
#include "trackers/IssueTrackerProvider.h"
#include <QDateTime>
#include <QNetworkAccessManager>
#include <QNetworkRequest>
#include <QJsonObject>
#include <QJsonArray>
#include <QObject>
#include <QVariantList>
#include <QVariantMap>
#include <QVector>
#include <functional>
#include <memory>
#include <unordered_map>

class TestCore;
class TestRemote;
class TestTimer;
class TestTrackerParsers;
class TestTrackerSync;
class TestTrackerWrites;

namespace gofi {

struct RemoteIssueItem {
    QString key;
    QString description;
    QString details;
    QVariantList comments;
    QString remoteStatus;
    QString remoteStatusCategory;
    QString remotePriority;
    quint8 priority = TxtTask::NoPriority;
    quint32 durationSeconds = 0;
    // Set by parsers whose sync response always carries the field: an empty value then means it was
    // removed on the tracker (and is cleared locally), not that it was not fetched.
    bool detailsFetched = false;
    bool commentsFetched = false;
    // Related issues (TxtTask::links); stored only when linksFetched, so trackers that do not report
    // links keep whatever is stored.
    QVariantList links;
    bool linksFetched = false;
    // The tracker's issue type; stored only when typeFetched.
    QString issueType;
    bool typeFetched = false;
};

class IssueTrackerService : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool syncing READ isSyncing NOTIFY syncingChanged)
    Q_PROPERTY(QString lastStatusMessage READ lastStatusMessage NOTIFY statusMessageChanged)

public:
    explicit IssueTrackerService(QObject* parent = nullptr);

    [[nodiscard]] IssueTrackerProvider* providerFor(const QString& name) const;
    [[nodiscard]] const std::unordered_map<QString, std::unique_ptr<IssueTrackerProvider>>& providers() const noexcept {
        return m_providers;
    }

    [[nodiscard]] bool isSyncing() const noexcept { return m_syncing; }
    [[nodiscard]] QString lastStatusMessage() const { return m_lastStatusMessage; }
    void setStatusMessage(const QString& msg);

    void syncListIssues(const TodoListEntry& listEntry);
    void postWorklog(const TodoListEntry& listEntry,
                     qint64 taskId,
                     qint64 activityLogId,
                     const QString& issueKey,
                     const QDateTime& startTimeUtc,
                     quint32 runtimeSeconds,
                     bool forceBearerAuth = false);
    void updateIssueDescription(const TodoListEntry& listEntry,
                                const QString& issueKey,
                                const QString& markdownDetails,
                                bool forceBearerAuth = false,
                                bool useV2Fallback = false);
    void updateIssueStatusRemote(const TodoListEntry& listEntry,
                                 const QString& issueKey,
                                 bool done,
                                 const QString& localStatus,
                                 bool forceBearerAuth = false);
    void postIssueComment(const TodoListEntry& listEntry,
                          const QString& issueKey,
                          const QString& markdownComment,
                          bool forceBearerAuth = false,
                          bool useV2Fallback = false);
    // Changes for the tracker go through the remote_outbox table: written first, sent, and deleted once the
    // tracker confirms them. Failed or interrupted ones are sent again after the next successful sync of the
    // list (also after a restart); after MaxOutboxAttempts they are dropped with a status message. While a
    // status change is queued, syncing keeps the local status instead of the tracker's old one.
    static constexpr int MaxOutboxAttempts = 5;
    void queueStatusChange(const TodoListEntry& listEntry, const QString& issueKey, bool done, const QString& localStatus);
    // Whether the list's tracker can be set to an open local status other than by reopening (Jira by a
    // transition of that name, YouTrack / Redmine through a mapped status, Nextcloud for in_progress).
    // Otherwise the status stays local (and is kept by later syncs while the tracker's status is unchanged).
    [[nodiscard]] static bool canSendStatus(const TodoListEntry& listEntry, const QString& localStatus);
    void queueDescriptionChange(const TodoListEntry& listEntry, const QString& issueKey, const QString& markdownDetails);
    // A title ("title", the tracker title) or priority ("priority", local "A".."E" / "none") edit, queued only
    // where the tracker can take it (canSendTitle / canSendPriority).
    void queueFieldChange(const TodoListEntry& listEntry, const QString& issueKey, const QString& kind, const QString& value);
    // Jira, YouTrack, GitHub, GitLab, Redmine, Todoist and Nextcloud take a new title.
    [[nodiscard]] static bool canSendTitle(const TodoListEntry& listEntry);
    // A priority goes where the list's mapping (or the default scale) names a remote priority for it: Jira,
    // YouTrack, Todoist (A, B, C, none), Nextcloud (A, B, C, none). GitHub / GitLab labels and Redmine are not sent.
    [[nodiscard]] static bool canSendPriority(const TodoListEntry& listEntry, const QString& localPriority);
    [[nodiscard]] static QString remotePriorityFor(const TodoListEntry& listEntry, const QString& localPriority);
    // Redmine priority ids, learned by the sync from issues and /enumerations/issue_priorities.json, are kept
    // in the list's status mapping next to the status ids ("_priority_id_<name>" -> id), not in the
    // priority mapping, which holds only the user's mapping.
    static constexpr const char* RedminePriorityIdPrefix = "_priority_id_";
    [[nodiscard]] static int redminePriorityId(const TodoListEntry& listEntry, const QString& priorityName);
    // The tracker title in a synced task's text: without the key in front, the "[MR]" marker, a priority or
    // date prefix, and the trailing +project / @status / key:value tags the sync and todo.txt add.
    [[nodiscard]] static QString remoteTitleFromDescription(const QString& description, const QString& remoteKey);
    struct FieldUpdateRequest {
        QByteArray method;
        QUrl url;
        QByteArray body;
        QString contentType;
        bool valid = false;
    };
    // The HTTP request that sets a title / priority (not Nextcloud, which rewrites the VTODO).
    [[nodiscard]] static FieldUpdateRequest buildFieldUpdateRequest(const TodoListEntry& listEntry, const QString& issueKey,
                                                                    const QString& kind, const QString& value);
    // Replaces (or adds) one property line of the VTODO in an iCalendar object; empty if there is no VTODO.
    [[nodiscard]] static QString replaceVTodoProperty(QString ics, const QString& name, const QString& line);
    void queueComment(const TodoListEntry& listEntry, const QString& issueKey, const QString& markdownComment);
    void flushOutbox(const TodoListEntry& listEntry);
    // Tests replace the network send; a sender confirms with remoteChangeConfirmed().
    using OutboxSender = std::function<void(const TodoListEntry&, const OutboxEntry&)>;
    void setOutboxSender(OutboxSender sender) { m_outboxSender = std::move(sender); }

    static QJsonObject markdownToJiraAdf(const QString& markdown);
    static QUrl buildIssueBrowserUrl(const TodoListEntry& listEntry,
                                     const QString& issueKey,
                                     const QString& taskDescription = QString());

    void setActiveTaskChecker(std::function<bool(const QString& listId, const QString& remoteKey)> checker) {
        m_activeTaskChecker = std::move(checker);
    }

    // Fetch available remote statuses for mapping UI
    Q_INVOKABLE void fetchRemoteStatuses(const QString& provider,
                                         const QString& serverUrl,
                                         const QString& username,
                                         const QString& apiToken,
                                         const QVariantMap& existingMapping = {});

    // Fetch / default remote priorities for mapping UI
    // The local status a remote status name gets without a custom mapping (no tracker category known).
    Q_INVOKABLE QString defaultLocalStatus(const QString& remoteStatus) const {
        return mapRemoteStatusToLocal(remoteStatus, QString(), QVariantMap());
    }
    Q_INVOKABLE QVariantList defaultPrioritiesForProvider(const QString& provider,
                                                          const QVariantMap& existingMapping = {}) const {
        return priorityDefaults(provider, existingMapping);
    }
    static QVariantList priorityDefaults(const QString& provider, const QVariantMap& existingMapping);
    Q_INVOKABLE void fetchRemotePriorities(const QString& provider,
                                           const QString& serverUrl,
                                           const QString& username,
                                           const QString& apiToken,
                                           const QVariantMap& existingMapping = {});

    // Pure JSON parsers & status mapper (also used by unit tests)
    // Whether a link relation means "this task waits for the other one" (Jira "is blocked by",
    // YouTrack / Jira "depends on").
    static bool isBlockingRelation(const QString& relation);
    // Blocker links that were open in oldLinks and are closed in newLinks. A link counts only when both
    // sides know its "closed" state, so links stored by an older build do not all fire at once.
    static QVariantList resolvedBlockers(const QVariantList& oldLinks, const QVariantList& newLinks);
    static QVector<RemoteIssueItem> parseJiraIssuesJson(const QByteArray& jsonBytes);
    static QVector<RemoteIssueItem> parseYouTrackIssuesJson(const QByteArray& jsonBytes);
    static QVector<RemoteIssueItem> parseGitHubIssuesJson(const QByteArray& jsonBytes);
    static QVector<RemoteIssueItem> parseGitLabIssuesJson(const QByteArray& jsonBytes);
    static QVector<RemoteIssueItem> parseGitLabMergeRequestsJson(const QByteArray& jsonBytes);
    static QVector<RemoteIssueItem> parseRedmineIssuesJson(const QByteArray& jsonBytes);
    static QVector<RemoteIssueItem> parseTodoistTasksJson(const QByteArray& jsonBytes);
    static QVector<RemoteIssueItem> parseNextcloudTasksIcs(const QByteArray& icsOrXmlBytes);
    static QVariantList parseJiraStatusesJson(const QByteArray& jsonBytes, const QVariantMap& existingMapping = {});
    static QVariantList parseYouTrackStatusesJson(const QByteArray& jsonBytes, const QVariantMap& existingMapping = {});
    static QVariantList parseGitHubStatuses(const QVariantMap& existingMapping = {});
    static QVariantList parseGitLabStatuses(const QVariantMap& existingMapping = {});
    static QVariantList parseRedmineStatusesJson(const QByteArray& jsonBytes, const QVariantMap& existingMapping = {});
    static QVariantList parseTodoistStatuses(const QVariantMap& existingMapping = {});
    static QVariantList parseNextcloudStatuses(const QVariantMap& existingMapping = {});
    static QString mapRemoteStatusToLocal(const QString& remoteStatus,
                                          const QString& categoryHint = {},
                                          const QVariantMap& customMapping = {});
    static quint8 mapPriorityName(const QString& priorityName);
    static quint8 mapRemotePriorityToLocal(const QString& remotePriority,
                                           const QVariantMap& customMapping = {});
    static QVariantList parseJiraPrioritiesJson(const QByteArray& jsonBytes, const QVariantMap& existingMapping = {});
    // The transition id from a Jira /transitions answer for closing (done) or reopening the issue with
    // the given local status; empty when none fits.
    static QString pickJiraTransition(const QJsonArray& transitions, bool done, const QString& localStatus);
    static QVariantList parseRedminePrioritiesJson(const QByteArray& jsonBytes, const QVariantMap& existingMapping = {});

signals:
    // The tracker accepted a change ("status", "description" or "comment") for this issue.
    void remoteChangeConfirmed(const QString& listId, const QString& issueKey, const QString& kind);
    void syncingChanged();
    void statusMessageChanged();
    void listIssuesSynced(const QString& listId, int count);
    void trackerChangesDetected(const QString& listName, const QStringList& newIssues, const QStringList& statusChanges);
    void syncFailed(const QString& listId, const QString& error);
    void worklogPosted(const QString& issueKey, quint32 loggedSeconds);
    // A worklog is about to be posted for this activity_log record (also emitted in test mode).
    void worklogPostRequested(const QString& listId, qint64 activityLogId);
    void remoteStatusesLoaded(const QVariantList& statuses);
    void remoteStatusesError(const QString& error);
    void remotePrioritiesLoaded(const QVariantList& priorities);
    void remotePrioritiesError(const QString& error);
    void listStatusMappingUpdated(const QString& listId, const QVariantMap& mapping);
    // A change was added to or removed from remote_outbox.
    void outboxChanged();
    // Issues that blocked open tasks of the list were closed in the tracker. Each entry: key, summary (the
    // blocked task), blockerKey, blockerSummary, stillBlocked (other blockers are still open).
    void blockersResolved(const QString& listName, const QVariantList& resolved);

private:
    static QString normalizeBaseUrl(const QString& rawUrl);
    static QString gitHubApiBaseUrl(const QString& rawBaseUrl);
    void applyAuthHeader(QNetworkRequest& req, const TodoListEntry& entry, bool forceBearerAuth = false);
    void setSyncing(bool value);
    void updateIssueFieldRemote(const TodoListEntry& listEntry, const QString& issueKey, const QString& kind, const QString& value);

    void fetchJiraIssues(const TodoListEntry& entry, int endpointStage = 0, bool forceBearerAuth = false);
    void fetchYouTrackIssues(const TodoListEntry& entry);
    void fetchGitHubIssues(const TodoListEntry& entry);
    void fetchGitLabIssues(const TodoListEntry& entry);
    void fetchRedmineIssues(const TodoListEntry& entry);
    struct TodoistSyncState;
    struct TodoistIdBatch;
    void fetchTodoistTasks(const TodoListEntry& entry);
    void migrateTodoistIds(const TodoListEntry& entry, const std::shared_ptr<TodoistSyncState>& state,
                           const std::function<void(bool, const QString&)>& done);
    void migrateTodoistIdBatch(const TodoListEntry& entry, const std::shared_ptr<TodoistSyncState>& state,
                               const std::shared_ptr<QList<TodoistIdBatch>>& batches,
                               const std::function<void(bool, const QString&)>& done);
    void fetchTodoistPage(const TodoListEntry& entry, const std::shared_ptr<TodoistSyncState>& state, const QString& cursor);
    void fetchNextcloudTasks(const TodoListEntry& entry);
    void processSyncedItems(const TodoListEntry& entry, const QVector<RemoteIssueItem>& items, const QString& providerName, bool pageLimitReached = false, bool hasError = false, bool explicitZeroTotal = false);

    struct JiraSyncState;
    struct YouTrackSyncState;
    struct GitHubSyncState;
    struct GitLabCombinedSyncState;
    struct RedmineSyncState;

    void fetchJiraPage(const TodoListEntry& entry, const std::shared_ptr<JiraSyncState>& state, const QString& baseUrl, const QString& path, const QString& jql, int endpointStage, bool forceBearerAuth);
    void fetchYouTrackPage(const TodoListEntry& entry, const std::shared_ptr<YouTrackSyncState>& state, const QString& baseUrl, const QString& ytQuery);
    void fetchGitHubPage(const TodoListEntry& entry, const std::shared_ptr<GitHubSyncState>& state, const QString& apiUrl, const QString& queryStr);
    void fetchGitLabStreamPage(const TodoListEntry& entry, const std::shared_ptr<GitLabCombinedSyncState>& combinedState, const QString& baseUrl, const QString& path, bool isMr, int page);
    void fetchRedminePage(const TodoListEntry& entry, const std::shared_ptr<RedmineSyncState>& state, const QString& baseUrl, const QString& queryStr);

    // GitHub actions
    void postGitHubWorklog(const TodoListEntry& listEntry, qint64 activityLogId, const QString& issueKey, quint32 runtimeSeconds, const QString& baseUrl);
    void updateGitHubDescription(const TodoListEntry& listEntry, const QString& issueKey, const QString& markdownDetails, const QString& baseUrl);
    void updateGitHubStatusRemote(const TodoListEntry& listEntry, const QString& issueKey, bool done, const QString& baseUrl, const std::function<void(QNetworkReply*)>& handleReply);
    void postGitHubComment(const TodoListEntry& listEntry, const QString& issueKey, const QString& markdownComment, const QString& baseUrl);
    static QUrl buildGitHubBrowserUrl(const TodoListEntry& listEntry, const QString& issueKey);

    // GitLab actions
    void postGitLabWorklog(const TodoListEntry& listEntry, qint64 activityLogId, const QString& issueKey, quint32 runtimeSeconds, const QString& baseUrl);
    void updateGitLabDescription(const TodoListEntry& listEntry, const QString& issueKey, const QString& markdownDetails, const QString& baseUrl);
    void updateGitLabStatusRemote(const TodoListEntry& listEntry, const QString& issueKey, bool done, const QString& baseUrl, const std::function<void(QNetworkReply*)>& handleReply);
    void postGitLabComment(const TodoListEntry& listEntry, const QString& issueKey, const QString& markdownComment, const QString& baseUrl);
    static QUrl buildGitLabBrowserUrl(const TodoListEntry& listEntry, const QString& issueKey);

    // Todoist actions
    void postTodoistWorklog(const TodoListEntry& listEntry, qint64 activityLogId, const QString& issueKey, quint32 runtimeSeconds);
    void updateTodoistDescription(const TodoListEntry& listEntry, const QString& issueKey, const QString& markdownDetails);
    void updateTodoistStatusRemote(const TodoListEntry& listEntry, const QString& issueKey, bool done, const std::function<void(QNetworkReply*)>& handleReply);
    void postTodoistComment(const TodoListEntry& listEntry, const QString& issueKey, const QString& markdownComment);
    static QUrl buildTodoistBrowserUrl(const TodoListEntry& listEntry, const QString& issueKey);

    // Nextcloud actions
    void postNextcloudWorklog(const TodoListEntry& listEntry, qint64 activityLogId, const QString& issueKey, quint32 runtimeSeconds);
    void updateNextcloudDescription(const TodoListEntry& listEntry, const QString& issueKey, const QString& markdownDetails);
    void updateNextcloudStatusRemote(const TodoListEntry& listEntry, const QString& issueKey, bool done, const QString& localStatus, const std::function<void(QNetworkReply*)>& handleReply, const std::function<void(int, const QString&)>& failWithError);
    void postNextcloudComment(const TodoListEntry& listEntry, const QString& issueKey, const QString& markdownComment);
    static QUrl buildNextcloudBrowserUrl(const TodoListEntry& listEntry, const QString& issueKey);

    // Redmine actions
    void fetchRedminePriorities(const QString& baseUrl, const TodoListEntry& tempEntry, const QVariantMap& existingMapping);
    void fetchRedmineStatuses(const QString& baseUrl, const TodoListEntry& tempEntry, const QVariantMap& existingMapping);
    void postRedmineWorklog(const TodoListEntry& listEntry, qint64 activityLogId, const QString& issueKey, quint32 runtimeSeconds, const QDateTime& startTimeUtc, const QString& baseUrl);
    void updateRedmineDescription(const TodoListEntry& listEntry, const QString& issueKey, const QString& markdownDetails, const QString& baseUrl);
    void updateRedmineStatusRemote(const TodoListEntry& listEntry, const QString& issueKey, bool done, const QString& localStatus, const QString& baseUrl, const std::function<void(QNetworkReply*)>& handleReply);
    void postRedmineComment(const TodoListEntry& listEntry, const QString& issueKey, const QString& markdownComment, const QString& baseUrl);
    static QUrl buildRedmineBrowserUrl(const TodoListEntry& listEntry, const QString& issueKey);

    // YouTrack actions
    void fetchYouTrackStatuses(const QString& baseUrl, const TodoListEntry& tempEntry, const QVariantMap& existingMapping);
    void postYouTrackWorklog(const TodoListEntry& listEntry, qint64 activityLogId, const QString& issueKey, quint32 runtimeSeconds, const QDateTime& startTimeUtc, const QString& baseUrl);
    void updateYouTrackDescription(const TodoListEntry& listEntry, const QString& issueKey, const QString& markdownDetails, const QString& baseUrl);
    void updateYouTrackStatusRemote(const TodoListEntry& listEntry, const QString& issueKey, bool done, const QString& localStatus, const QString& baseUrl, const std::function<void(QNetworkReply*)>& handleReply);
    void postYouTrackComment(const TodoListEntry& listEntry, const QString& issueKey, const QString& markdownComment, const QString& baseUrl);
    static QUrl buildYouTrackBrowserUrl(const TodoListEntry& listEntry, const QString& issueKey);

    // Jira actions
    void fetchJiraPriorities(const QString& baseUrl, const TodoListEntry& tempEntry, const QVariantMap& existingMapping);
    void fetchJiraStatuses(const QString& baseUrl, const TodoListEntry& tempEntry, const QVariantMap& existingMapping);
    void postJiraWorklog(const TodoListEntry& listEntry, qint64 taskId, qint64 activityLogId, const QString& issueKey, const QDateTime& startTimeUtc, quint32 runtimeSeconds, bool forceBearerAuth, const QString& baseUrl);
    void updateJiraDescription(const TodoListEntry& listEntry, const QString& issueKey, const QString& markdownDetails, bool forceBearerAuth, bool useV2Fallback, const QString& baseUrl);
    void updateJiraStatusRemote(const TodoListEntry& listEntry, const QString& issueKey, bool done, const QString& localStatus, bool forceBearerAuth, const QString& baseUrl);
    void postJiraComment(const TodoListEntry& listEntry, const QString& issueKey, const QString& markdownComment, bool forceBearerAuth, bool useV2Fallback, const QString& baseUrl);
    static QUrl buildJiraBrowserUrl(const TodoListEntry& listEntry, const QString& issueKey);

    void startSyncOperation();
    void endSyncOperation();
    void initProviders();

    QNetworkAccessManager m_nam;
    bool m_syncing = false;
    int m_activeSyncRequests = 0;
    QString m_lastStatusMessage;
    QHash<QString, QString> m_jiraBearerTokens;
    void sendOutboxEntry(const TodoListEntry& listEntry, const OutboxEntry& entry);
    void onRemoteChangeConfirmed(const QString& listId, const QString& issueKey, const QString& kind);
    // Deletes the outbox entry being sent, without treating the change as applied by the tracker.
    void dropOutboxInFlight(const QString& listId, const QString& issueKey, const QString& kind);
    OutboxSender m_outboxSender;
    QHash<QString, QList<qint64>> m_outboxInFlight;  // "<list>|<key>|<kind>" -> outbox ids sent by this process
    std::function<bool(const QString& listId, const QString& remoteKey)> m_activeTaskChecker;
    std::unordered_map<QString, std::unique_ptr<IssueTrackerProvider>> m_providers;

    friend class IssueTrackerProvider;
    friend class GitHubProvider;
    friend class GitLabProvider;
    friend class JiraProvider;
    friend class NextcloudProvider;
    friend class RedmineProvider;
    friend class TodoistProvider;
    friend class YouTrackProvider;
    friend class ::TestCore;
    friend class ::TestRemote;
    friend class ::TestTimer;
    friend class ::TestTrackerParsers;
    friend class ::TestTrackerSync;
    friend class ::TestTrackerWrites;
};

} // namespace gofi
