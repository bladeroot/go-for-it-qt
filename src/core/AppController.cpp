#include "AppController.h"
#include "CredentialStore.h"
#include "DatabaseManager.h"
#include <QCoreApplication>
#include <algorithm>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QProcess>
#include <QRegularExpression>
#include <QScreen>
#include <QSettings>
#include <QStandardPaths>
#include <QTimeZone>
#include <QUrl>
#include <QWindow>

namespace gofi {

AppController::AppController(const QString& logFilePath, const QString& customDbPath, QObject* parent)
    : QObject(parent)
    , m_settings(this)
    , m_translator(this)
    , m_shortcuts(this)
    , m_timer(&m_settings, this)
    , m_notifications(&m_settings, &m_timer, this)
    , m_databaseReady(customDbPath.isEmpty() ? DatabaseManager::instance().initialize() : DatabaseManager::instance().initialize(customDbPath))
    , m_listManager(this)
    , m_issueTracker(this)
    , m_taskManager(this)
    , m_todoProxy(this)
    , m_doneProxy(this)
    , m_waitingProxy(this)
    , m_onHoldProxy(this)
    , m_activityLog(logFilePath)
    , m_analytics(this)
    , m_ambient(&m_timer, this)
    , m_systemHooks(this, &m_settings, &m_timer, this)
    , m_desktopIntegration(this, &m_settings, &m_timer, this)
{
    if (!m_databaseReady) {
        qCritical() << "Error: Failed to initialize database at:" << (customDbPath.isEmpty() ? QStringLiteral("default") : customDbPath);
    }
    m_settings.setSupportedLanguages(m_translator.availableLanguageCodes());
    applyLanguageTranslator();
    connect(&m_settings, &SettingsManager::languageChanged, this, [this]() {
        applyLanguageTranslator();
        emit languageChanged();
    });
    connect(this, &AppController::languageChanged, &m_ambient, &AmbientSoundService::retranslate);

    // Restore the ambient sound chosen last time and remember later changes.
    m_ambient.setVolume(m_settings.ambientVolume());
    m_ambient.setAmbientMode(m_settings.ambientMode());
    connect(&m_ambient, &AmbientSoundService::ambientModeChanged, this, [this]() {
        m_settings.setAmbientMode(m_ambient.ambientMode());
    });
    connect(&m_ambient, &AmbientSoundService::volumeChanged, this, [this]() {
        m_settings.setAmbientVolume(m_ambient.volume());
    });

    m_todoProxy.setSourceModel(m_taskManager.todoModel());
    // hasNextTask/hasPreviousTask depend on the active row and on what the filter shows.
    connect(this, &AppController::activeTodoRowChanged, this, &AppController::taskNavigationChanged);
    connect(&m_todoProxy, &QAbstractItemModel::rowsInserted, this, &AppController::taskNavigationChanged);
    connect(&m_todoProxy, &QAbstractItemModel::rowsRemoved, this, &AppController::taskNavigationChanged);
    connect(&m_todoProxy, &QAbstractItemModel::rowsMoved, this, &AppController::taskNavigationChanged);
    connect(&m_todoProxy, &QAbstractItemModel::modelReset, this, &AppController::taskNavigationChanged);
    connect(&m_todoProxy, &QAbstractItemModel::layoutChanged, this, &AppController::taskNavigationChanged);
    m_doneProxy.setSourceModel(m_taskManager.doneModel());
    // To-Do, Waiting and On Hold are three views of the open tasks, split by status group.
    m_todoProxy.setStatusGroup(QStringLiteral("active"));
    m_waitingProxy.setSourceModel(m_taskManager.todoModel());
    m_waitingProxy.setStatusGroup(QStringLiteral("waiting"));
    m_onHoldProxy.setSourceModel(m_taskManager.todoModel());
    m_onHoldProxy.setStatusGroup(QStringLiteral("on_hold"));
    // One order for all task views, from the settings (GUI and TUI change it there).
    const auto applyTaskSort = [this]() {
        for (TaskFilterProxyModel* proxy : {&m_todoProxy, &m_doneProxy, &m_waitingProxy, &m_onHoldProxy}) {
            proxy->setSortDescending(m_settings.taskSortDescending());
            proxy->setSortKey(m_settings.taskSortKey());
        }
    };
    applyTaskSort();
    connect(&m_settings, &SettingsManager::taskSortChanged, this, applyTaskSort);

    connect(&m_timer, &TaskTimer::timerStopped, this, &AppController::onTimerStopped);
    connect(&m_timer, &TaskTimer::timerFinished, this, [this](bool wasBreak) {
        if (!wasBreak) {
            m_lastSessionCompletedPomodoro = true;
        }
    });
    connect(&m_timer, &TaskTimer::activeTaskTimeUpdated, this, &AppController::onActiveTaskTimeUpdated);
    connect(&m_notifications, &NotificationService::desktopNotification, this, [this](const QString& title, const QString& body) {
        m_desktopIntegration.showTrayMessage(title, body);
        emit notificationRequested(title, body);
    });
    connect(&m_desktopIntegration, &DesktopIntegration::showWindowRequested, this, &AppController::showWindowRequested);
    connect(&m_desktopIntegration, &DesktopIntegration::toggleMiniPlayerRequested, this, &AppController::toggleMiniPlayerRequested);
    connect(&m_desktopIntegration, &DesktopIntegration::quitRequested, this, &AppController::quitRequested);
    connect(&m_desktopIntegration, &DesktopIntegration::windowPositionReported, this,
            [this](const QString& role, const QPoint& pos) {
        if (role == QLatin1String(DesktopIntegration::MiniPlayerRole)) {
            m_settings.setMiniPlayerPosition(pos);
        } else if (role == QLatin1String(DesktopIntegration::MainWindowRole)) {
            m_settings.setMainWindowPosition(pos);
        }
    });
    connect(&m_issueTracker, &IssueTrackerService::listStatusMappingUpdated, &m_listManager, &ListManagerModel::updateListStatusMapping);

    m_issueTracker.setActiveTaskChecker([this](const QString& listId, const QString& remoteKey) {
        if (m_timer.isRunning() && m_timer.hasActiveTask()) {
            if (!remoteKey.isEmpty() && remoteKey == m_activeTaskRemoteKey) {
                if (listId.isEmpty() || m_activeTaskListId.isEmpty() || listId == m_activeTaskListId) {
                    return true;
                }
            }
        }
        return false;
    });

    connect(&m_issueTracker, &IssueTrackerService::listIssuesSynced, this, [this](const QString& listId, int) {
        retryPendingWorklogs(listId);  // the tracker is reachable again
        if (m_currentListId == listId) {
            m_taskManager.refresh();
            if (m_activeTodoRow < 0 && m_taskManager.todoModel()->rowCount() > 0) {
                setActiveTodoRow(0);
            } else {
                syncActiveTaskToTimer();
            }
        }
    });
    connect(&m_issueTracker, &IssueTrackerService::trackerChangesDetected, this,
            [this](const QString& listName, const QStringList& newIssues, const QStringList& statusChanges) {
        QStringList lines;
        if (!newIssues.isEmpty()) {
            lines.append(tr("New tasks (%1):").arg(newIssues.size()));
            for (int i = 0; i < qMin(3, static_cast<int>(newIssues.size())); ++i) {
                lines.append(QStringLiteral("• ") + newIssues.at(i));
            }
        }
        if (!statusChanges.isEmpty()) {
            lines.append(tr("Status changed (%1):").arg(statusChanges.size()));
            for (int i = 0; i < qMin(3, static_cast<int>(statusChanges.size())); ++i) {
                lines.append(QStringLiteral("• ") + statusChanges.at(i));
            }
        }
        if (!lines.isEmpty()) {
            m_notifications.notifyTaskEvent(
                tr("Updates in '%1'").arg(listName),
                lines.join(QLatin1Char('\n'))
            );
        }
    });

    connect(&m_issueTracker, &IssueTrackerService::blockersResolved, this,
            [this](const QString& listName, const QVariantList& resolved) {
        QStringList lines;
        for (const QVariant& v : resolved) {
            const QVariantMap r = v.toMap();
            const QString task = QStringLiteral("%1 %2").arg(r.value(QStringLiteral("key")).toString(),
                                                              r.value(QStringLiteral("summary")).toString());
            const QString blocker = r.value(QStringLiteral("blockerKey")).toString();
            lines.append(QStringLiteral("• ") + (r.value(QStringLiteral("stillBlocked")).toBool()
                ? tr("%1: %2 is closed, other blockers remain").arg(task, blocker)
                : tr("%1: %2 is closed, nothing blocks it any more").arg(task, blocker)));
        }
        m_notifications.notifyTaskEvent(tr("Blockers closed in '%1'").arg(listName), lines.join(QLatin1Char('\n')));
    });

    connect(&m_issueTracker, &IssueTrackerService::outboxChanged, this, &AppController::refreshPendingRemoteCount);
    connect(&m_issueTracker, &IssueTrackerService::worklogPosted, this, &AppController::refreshPendingRemoteCount);

    connect(&m_autoSyncTimer, &QTimer::timeout, this, &AppController::syncAllRemoteLists);
    connect(&m_settings, &SettingsManager::autoSyncChanged, this, &AppController::updateAutoSyncTimer);
    updateAutoSyncTimer();

    connect(&m_dueReminderTimer, &QTimer::timeout, this, &AppController::checkDueReminders);
    if (!QStandardPaths::isTestModeEnabled()) {
        m_dueReminderTimer.start(15 * 60 * 1000);
    }

    connect(m_taskManager.todoModel(), &TaskStoreModel::countChanged, this, &AppController::onTodoListCountChanged);
    connect(m_taskManager.todoModel(), &TaskStoreModel::tasksReordered, this, [this]() {
        if (m_activeTaskId >= 0) {
            const int found = findActiveTodoRowById(m_activeTaskId);
            if (found >= 0 && found != m_activeTodoRow) {
                m_activeTodoRow = found;
                emit activeTodoRowChanged();
            }
        }
    });
    connect(m_taskManager.todoModel(), &TaskStoreModel::unviewedTodoCountChanged, this, &AppController::todoCountsChanged);
    connect(m_taskManager.todoModel(), &TaskStoreModel::totalTodoCountChanged, this, [this]() {
        emit todoCountsChanged();
        emit totalTodoCountChanged();
    });
    connect(&m_listManager, &ListManagerModel::listRemoved, this, [this](const QString& id) {
        if (m_currentListId == id) {
            setShowingOverview(true);
        }
    });
    connect(&m_listManager, &ListManagerModel::listUpdated, this, [this](const QString& id) {
        if (m_currentListId == id && !m_isMultiListView) {
            selectListById(id);
        }
    });
    connect(&m_taskManager, &TaskManager::errorOccurred, this, [this](const QString& message) {
        qCritical() << "TaskManager database error:" << message;
        m_notifications.notifyTaskEvent(tr("Database Error"), message);
        emit databaseError(message);
    });
    connect(&m_listManager, &ListManagerModel::credentialsReloaded, this, [this](const QStringList&) {
        // Syncs that waited for the keyring prompt (or ran without the token) run now.
        if (isCurrentListRemote()) {
            syncCurrentList();
        }
    });
    connect(&m_listManager, &ListManagerModel::errorOccurred, this, [this](const QString& message) {
        qCritical() << "ListManager database error:" << message;
        m_notifications.notifyTaskEvent(tr("Database Error"), message);
        emit databaseError(message);
    });
    connect(&m_issueTracker, &IssueTrackerService::syncFailed, this, [this](const QString&, const QString& message) {
        if (message.contains(QStringLiteral("database"), Qt::CaseInsensitive)) {
            qCritical() << "IssueTracker database error:" << message;
            m_notifications.notifyTaskEvent(tr("Database Error"), message);
            emit databaseError(message);
        }
    });

    if (QCoreApplication::instance()) {
        connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, this, [this]() {
            if (m_timer.isRunning()) {
                m_timer.stop();
            }
        });
    }

    connect(&m_externalChangeTimer, &QTimer::timeout, this, [this]() {
        checkForExternalChanges();
        followCurrentDate(QDate::currentDate());
    });
    if (!QStandardPaths::isTestModeEnabled()) {
        m_externalChangeTimer.start(2000);
    }

    const QString lastId = m_settings.lastLoadedListId();
    if (!lastId.isEmpty() && m_listManager.indexOfId(lastId) >= 0) {
        selectListById(lastId);
    } else if (m_listManager.rowCount() > 0) {
        selectListById(m_listManager.entry(0).id);
    } else {
        m_showingOverview = true;
    }
    refreshPendingRemoteCount();
    // Baseline for checkForExternalChanges(): only later commits of other processes count.
    m_lastDataVersion = DatabaseManager::instance().dataVersion();
    m_listsSignature = DatabaseManager::instance().listsSignature();
}

bool AppController::checkForExternalChanges() {
    DatabaseManager& db = DatabaseManager::instance();
    const qint64 version = db.dataVersion();
    if (version < 0 || version == m_lastDataVersion) {
        return false;
    }
    m_lastDataVersion = version;
    refreshPendingRemoteCount();  // the other process may have queued, sent or posted something

    bool reloaded = false;
    // The lists only when they changed: reloading them also reads every token from the keyring.
    const QString signature = db.listsSignature();
    if (signature != m_listsSignature) {
        m_listsSignature = signature;
        m_listManager.reloadFromDatabase();
        reloaded = true;
        if (!m_isMultiListView && !m_currentListId.isEmpty() && m_listManager.indexOfId(m_currentListId) < 0) {
            setShowingOverview(true);
        }
    }
    if (m_taskManager.mergeFromDatabase()) {
        reloaded = true;
        if (m_activeTaskId >= 0) {
            const int found = findActiveTodoRowById(m_activeTaskId);
            if (found >= 0 && found != m_activeTodoRow) {
                m_activeTodoRow = found;
                emit activeTodoRowChanged();
            }
        }
        syncActiveTaskToTimer();
    }
    return reloaded;
}

AppController::~AppController() {
    if (m_timer.isRunning()) {
        m_timer.stop();
    }
}

void AppController::setShowingOverview(bool value) {
    if (m_showingOverview == value) return;
    m_showingOverview = value;
    emit showingOverviewChanged();
}

void AppController::setActiveTodoRow(int sourceRow) {
    const int count = m_taskManager.todoModel()->rowCount();
    const int clamped = (sourceRow >= 0 && sourceRow < count) ? sourceRow : (count > 0 ? 0 : -1);
    if (m_activeTodoRow == clamped) {
        syncActiveTaskToTimer();
        return;
    }
    if (m_timer.isRunning()) {
        m_timer.stop();
    }
    m_activeTodoRow = clamped;
    emit activeTodoRowChanged();
    syncActiveTaskToTimer();
}

bool AppController::isCurrentListRemote() const {
    if (m_isMultiListView) {
        for (int i = 0; i < m_listManager.rowCount(); ++i) {
            const TodoListEntry e = m_listManager.entry(i);
            if (m_activeFilterListIds.isEmpty() || m_activeFilterListIds.contains(e.id)) {
                if (e.provider != QStringLiteral("SQLite") && e.provider != QStringLiteral("Todo.txt")) {
                    return true;
                }
            }
        }
        return false;
    }
    return m_currentListProvider != QStringLiteral("SQLite")
        && m_currentListProvider != QStringLiteral("Todo.txt")
        && !m_currentListProvider.isEmpty();
}

QString AppController::currentFilterTitle() const {
    if (m_isMultiListView) {
        return m_currentFilterTitle.isEmpty() ? tr("All Lists") : m_currentFilterTitle;
    }
    return m_currentListName;
}

QString AppController::activeListFilter() const {
    if (m_isMultiListView) {
        if (m_activeFilterListIds.isEmpty()) {
            return QStringLiteral("__ALL__");
        }
        return m_activeFilterListIds.join(QLatin1Char(','));
    }
    return m_currentListId;
}

void AppController::selectListById(const QString& listId) {
    const int row = m_listManager.indexOfId(listId);
    if (row < 0) return;

    const TodoListEntry entry = m_listManager.entry(row);
    const bool sameList = (!m_isMultiListView && m_currentListId == entry.id);

    m_currentListId = entry.id;
    m_currentListName = entry.name;
    m_currentListProvider = entry.provider;
    m_currentListActivityLogPath = entry.activityLogPath;
    m_activeFilterListIds = QStringList{entry.id};
    m_isMultiListView = false;
    m_currentFilterTitle = entry.name;
    m_settings.setLastLoadedListId(entry.id);

    m_timer.setListTimerOverrides(entry.customSchedule, entry.reminderTime, !sameList);
    const bool isLocalList = (entry.provider == QStringLiteral("SQLite") || entry.provider == QStringLiteral("Todo.txt"));
    m_taskManager.setActiveList(
        entry.id,
        isLocalList,
        entry.addCreationDates
    );

    if (sameList) {
        if (m_activeTaskId >= 0) {
            const int found = findActiveTodoRowById(m_activeTaskId);
            if (found >= 0) {
                if (found != m_activeTodoRow) {
                    m_activeTodoRow = found;
                    emit activeTodoRowChanged();
                }
                syncActiveTaskToTimer();
            } else {
                setActiveTodoRow(m_taskManager.todoModel()->rowCount() > 0 ? 0 : -1);
            }
        } else if (m_activeTodoRow < 0 && m_taskManager.todoModel()->rowCount() > 0) {
            setActiveTodoRow(0);
        }
        setShowingOverview(false);
        emit currentListChanged();
        if (entry.provider != QStringLiteral("SQLite") && entry.provider != QStringLiteral("Todo.txt")) {
            m_issueTracker.syncListIssues(entry);
        }
        return;
    }

    setActiveTodoRow(m_taskManager.todoModel()->rowCount() > 0 ? 0 : -1);
    setShowingOverview(false);
    emit currentListChanged();

    if (entry.provider != QStringLiteral("SQLite") && entry.provider != QStringLiteral("Todo.txt")) {
        m_issueTracker.syncListIssues(entry);
    }
}

void AppController::showAllLists() {
    m_isMultiListView = true;
    m_activeFilterListIds.clear();
    m_currentFilterTitle = tr("All Lists");
    m_currentListName = tr("All Lists");
    m_currentListProvider = QStringLiteral("All");

    m_taskManager.setActiveLists(QStringList{QStringLiteral("__ALL__")}, m_currentListId, true);
    setActiveTodoRow(m_taskManager.todoModel()->rowCount() > 0 ? 0 : -1);
    setShowingOverview(false);
    emit currentListChanged();
    syncAllRemoteLists();
}

void AppController::showProviderLists(const QString& provider) {
    QStringList matchingIds;
    for (int i = 0; i < m_listManager.rowCount(); ++i) {
        const TodoListEntry e = m_listManager.entry(i);
        if (e.provider.compare(provider, Qt::CaseInsensitive) == 0) {
            matchingIds.append(e.id);
        }
    }
    if (matchingIds.isEmpty()) return;

    if (matchingIds.size() == 1) {
        selectListById(matchingIds.first());
        return;
    }

    m_isMultiListView = true;
    m_activeFilterListIds = matchingIds;
    m_currentFilterTitle = provider;
    m_currentListName = provider;
    m_currentListProvider = provider;

    m_taskManager.setActiveLists(matchingIds, matchingIds.first(), true);
    setActiveTodoRow(m_taskManager.todoModel()->rowCount() > 0 ? 0 : -1);
    setShowingOverview(false);
    emit currentListChanged();

    for (const QString& id : matchingIds) {
        const int idx = m_listManager.indexOfId(id);
        if (idx >= 0) {
            const TodoListEntry e = m_listManager.entry(idx);
            if (e.provider != QStringLiteral("SQLite") && e.provider != QStringLiteral("Todo.txt")) {
                m_issueTracker.syncListIssues(e);
            }
        }
    }
}

void AppController::setMultiListFilter(const QStringList& listIds, const QString& customTitle) {
    if (listIds.isEmpty()) {
        showAllLists();
        return;
    }
    if (listIds.size() == 1) {
        selectListById(listIds.first());
        return;
    }

    m_isMultiListView = true;
    m_activeFilterListIds = listIds;
    m_currentFilterTitle = customTitle.trimmed().isEmpty() ? tr("%1 Lists").arg(listIds.size()) : customTitle.trimmed();
    m_currentListName = m_currentFilterTitle;

    m_taskManager.setActiveLists(listIds, listIds.first(), true);
    setActiveTodoRow(m_taskManager.todoModel()->rowCount() > 0 ? 0 : -1);
    setShowingOverview(false);
    emit currentListChanged();
}

void AppController::syncCurrentList() {
    if (m_isMultiListView) {
        syncAllRemoteLists();
        return;
    }
    const int row = m_listManager.indexOfId(m_currentListId);
    if (row < 0) return;
    const TodoListEntry entry = m_listManager.entry(row);
    if (entry.provider != QStringLiteral("SQLite") && entry.provider != QStringLiteral("Todo.txt")) {
        m_issueTracker.syncListIssues(entry);
    } else {
        m_taskManager.refresh();
    }
}

void AppController::syncAllRemoteLists() {
    if (m_issueTracker.isSyncing()) return;
    for (int i = 0; i < m_listManager.rowCount(); ++i) {
        const TodoListEntry entry = m_listManager.entry(i);
        if (m_isMultiListView && !m_activeFilterListIds.isEmpty() && !m_activeFilterListIds.contains(entry.id)) {
            continue;
        }
        if (entry.provider != QStringLiteral("SQLite") && entry.provider != QStringLiteral("Todo.txt")) {
            m_issueTracker.syncListIssues(entry);
        }
    }
}

void AppController::addNewTask(const QString& simpleText) {
    m_taskManager.addNewTask(simpleText, m_settings.newTasksOnTop(), m_taskManager.addCreationDates());
    if (m_activeTodoRow < 0 && m_taskManager.todoModel()->rowCount() > 0) {
        setActiveTodoRow(0);
    }
    if (!simpleText.trimmed().isEmpty()) {
        m_notifications.notifyTaskEvent(tr("New task added"), simpleText.trimmed());
    }
}

bool AppController::toggleTaskDone(int view, int proxyRow) {
    const bool fromDoneList = view == DoneView;
    TaskFilterProxyModel& proxy = proxyFor(view);
    const int sourceRow = proxy.mapToSourceRow(proxyRow);
    if (sourceRow < 0) return false;
    return toggleTaskDoneSource(fromDoneList, sourceRow);
}

bool AppController::toggleTaskDoneSource(bool fromDoneList, int sourceRow) {
    TaskStoreModel* store = fromDoneList ? m_taskManager.doneModel() : m_taskManager.todoModel();
    if (sourceRow < 0 || sourceRow >= store->rowCount()) return false;

    const QModelIndex idx = store->index(sourceRow, 0);
    const QString desc = store->data(idx, TaskStoreModel::DescriptionRole).toString();
    const bool currentDone = store->data(idx, TaskStoreModel::DoneRole).toBool();
    const bool willBeDone = !currentDone;

    // Pre-fetch metadata BEFORE mutating the model
    const QString remoteKey = store->data(idx, TaskStoreModel::RemoteKeyRole).toString();
    const QString taskId = store->data(idx, TaskStoreModel::IdRole).toString();
    const QString listId = store->data(idx, TaskStoreModel::ListIdRole).toString();
    const QString effectiveListId = !listId.isEmpty() ? listId : m_currentListId;

    const qint64 timedTaskId = m_timer.activeTaskId();
    const qint64 targetTaskId = taskId.toLongLong();
    const bool isTimingThisTask = !fromDoneList && m_timer.isRunning() &&
        (sourceRow == m_activeTodoRow || (timedTaskId >= 0 && targetTaskId == timedTaskId));

    if (isTimingThisTask) {
        m_timer.flushActiveTaskSeconds();
    }

    if (!m_taskManager.toggleTaskDone(fromDoneList, sourceRow)) {
        return false;
    }

    if (isTimingThisTask && m_timer.isRunning()) {
        m_timer.stop();
    }

    m_notifications.notifyTaskEvent(
        tr("Task status changed"),
        QStringLiteral("%1 → %2").arg(desc, willBeDone ? tr("Done") : tr("To-Do"))
    );
    if (!remoteKey.isEmpty() && !effectiveListId.isEmpty()) {
        for (const TodoListEntry& listEntry : m_listManager.entries()) {
            if (listEntry.id == effectiveListId && listEntry.provider != QStringLiteral("SQLite") && listEntry.syncStatusToRemote) {
                m_issueTracker.queueStatusChange(listEntry, remoteKey, willBeDone, willBeDone ? QStringLiteral("done") : QStringLiteral("todo"));
                break;
            }
        }
    }
    if (willBeDone) {
        m_systemHooks.onTaskCompleted(desc, remoteKey, taskId);
    }
    return true;
}

bool AppController::changeTaskStatus(int view, int proxyRow, const QString& newStatus) {
    const bool fromDoneList = view == DoneView;
    TaskFilterProxyModel& proxy = proxyFor(view);
    const int sourceRow = proxy.mapToSourceRow(proxyRow);
    if (sourceRow < 0) return false;
    return changeTaskStatusSource(fromDoneList, sourceRow, newStatus);
}

bool AppController::changeTaskStatusSource(bool fromDoneList, int sourceRow, const QString& newStatus) {
    TaskStoreModel* store = fromDoneList ? m_taskManager.doneModel() : m_taskManager.todoModel();
    if (sourceRow < 0 || sourceRow >= store->rowCount()) return false;

    const QModelIndex idx = store->index(sourceRow, 0);
    const QString desc = store->data(idx, TaskStoreModel::DescriptionRole).toString();
    const QString oldStatus = store->data(idx, TaskStoreModel::StatusRole).toString();

    // Pre-fetch metadata and check for completion status case-insensitively BEFORE mutating model
    const QString remoteKey = store->data(idx, TaskStoreModel::RemoteKeyRole).toString();
    const QString taskId = store->data(idx, TaskStoreModel::IdRole).toString();
    const QString listId = store->data(idx, TaskStoreModel::ListIdRole).toString();
    const QString effectiveListId = !listId.isEmpty() ? listId : m_currentListId;
    const QString normNewStatus = TxtTask::normalizeStatus(newStatus);
    const bool wasClosed = TxtTask::isClosedStatus(oldStatus);
    const bool willBeClosed = TxtTask::isClosedStatus(normNewStatus);
    const bool willMoveToDone = (!fromDoneList && !wasClosed && willBeClosed);

    const qint64 timedTaskId = m_timer.activeTaskId();
    const qint64 targetTaskId = taskId.toLongLong();
    const bool isTimingThisTask = willMoveToDone && m_timer.isRunning() &&
        (sourceRow == m_activeTodoRow || (timedTaskId >= 0 && targetTaskId == timedTaskId));

    if (isTimingThisTask) {
        m_timer.flushActiveTaskSeconds();
    }

    if (!m_taskManager.setTaskStatus(fromDoneList, sourceRow, normNewStatus)) {
        return false;
    }

    if (isTimingThisTask && m_timer.isRunning()) {
        m_timer.stop();
    }

    if (oldStatus != normNewStatus) {
        m_notifications.notifyTaskEvent(
            tr("Task status changed"),
            QStringLiteral("%1: %2 → %3").arg(desc, oldStatus, normNewStatus)
        );
        if (!remoteKey.isEmpty() && !effectiveListId.isEmpty()) {
            for (const TodoListEntry& listEntry : m_listManager.entries()) {
                // Open <-> closed always; between open statuses only where the tracker can express it.
                if (listEntry.id == effectiveListId && listEntry.provider != QStringLiteral("SQLite") && listEntry.syncStatusToRemote
                    && (wasClosed != willBeClosed || IssueTrackerService::canSendStatus(listEntry, normNewStatus))) {
                    m_issueTracker.queueStatusChange(listEntry, remoteKey, willBeClosed, normNewStatus);
                    break;
                }
            }
        }
        if (willBeClosed && !wasClosed) {
            m_systemHooks.onTaskCompleted(desc, remoteKey, taskId);
        }
    }
    return true;
}

bool AppController::changeTaskPriority(int view, int proxyRow, const QString& priorityLetter) {
    const bool fromDoneList = view == DoneView;
    TaskFilterProxyModel& proxy = proxyFor(view);
    TaskStoreModel* store = fromDoneList ? m_taskManager.doneModel() : m_taskManager.todoModel();
    const int sourceRow = proxy.mapToSourceRow(proxyRow);
    if (sourceRow < 0) return false;

    quint8 prio = TxtTask::NoPriority;
    const QString p = priorityLetter.trimmed().toUpper();
    if (!p.isEmpty() && p != QStringLiteral("NONE") && p != QStringLiteral("CLEAR")) {
        const QChar ch = p.at(0);
        if (ch >= QLatin1Char('A') && ch <= QLatin1Char('Z')) {
            prio = static_cast<quint8>(ch.unicode() - 'A');
        }
    }

    const TxtTask before = store->taskAt(sourceRow);
    const QModelIndex idx = store->index(sourceRow, 0);
    if (!store->setData(idx, prio, TaskStoreModel::PriorityRole)) return false;
    queueTrackerEdits(before, store->taskAt(sourceRow));
    return true;
}

void AppController::queueTrackerEdits(const TxtTask& before, const TxtTask& after) {
    if (after.remoteKey().isEmpty()) return;
    const int listIdx = m_listManager.indexOfId(after.listId().isEmpty() ? m_currentListId : after.listId());
    if (listIdx < 0) return;
    const TodoListEntry listEntry = m_listManager.entry(listIdx);
    if (listEntry.provider == QStringLiteral("SQLite") || listEntry.provider == QStringLiteral("Todo.txt")) return;
    // Only a changed tracker title counts: editing a tag or the due date of the task leaves it alone.
    const QString oldTitle = IssueTrackerService::remoteTitleFromDescription(before.description(), before.remoteKey());
    const QString newTitle = IssueTrackerService::remoteTitleFromDescription(after.description(), after.remoteKey());
    if (!newTitle.isEmpty() && newTitle != oldTitle) {
        m_issueTracker.queueFieldChange(listEntry, after.remoteKey(), QString::fromLatin1(OutboxRepository::TitleKind), newTitle);
    }
    if (before.priority() != after.priority()) {
        const QString letter = after.priority() == TxtTask::NoPriority ? QStringLiteral("none")
                                                                       : QString(QChar(QLatin1Char('A').unicode() + after.priority()));
        m_issueTracker.queueFieldChange(listEntry, after.remoteKey(), QString::fromLatin1(OutboxRepository::PriorityKind), letter);
    }
}

bool AppController::updateTaskText(int view, int proxyRow, const QString& simpleText) {
    const bool fromDoneList = view == DoneView;
    TaskFilterProxyModel& proxy = proxyFor(view);
    TaskStoreModel* store = fromDoneList ? m_taskManager.doneModel() : m_taskManager.todoModel();
    const int sourceRow = proxy.mapToSourceRow(proxyRow);
    if (sourceRow < 0) return false;

    const TxtTask before = store->taskAt(sourceRow);
    if (!store->updateTaskText(sourceRow, simpleText)) {
        return false;
    }
    queueTrackerEdits(before, store->taskAt(sourceRow));
    if (!fromDoneList && sourceRow == m_activeTodoRow) {
        syncActiveTaskToTimer();
    }
    return true;
}

qint64 AppController::getTaskIdAt(int view, int proxyRow) const {
    const bool fromDoneList = view == DoneView;
    const TaskFilterProxyModel& proxy = proxyFor(view);
    const TaskStoreModel* store = fromDoneList ? m_taskManager.doneModel() : m_taskManager.todoModel();
    const int sourceRow = proxy.mapToSourceRow(proxyRow);
    if (sourceRow < 0 || sourceRow >= store->tasks().size()) return -1;
    return store->taskAt(sourceRow).id();
}

int AppController::findProxyRowByTaskId(int view, qint64 taskId) const {
    const bool fromDoneList = view == DoneView;
    if (taskId <= 0) return -1;
    const TaskFilterProxyModel& proxy = proxyFor(view);
    const TaskStoreModel* store = fromDoneList ? m_taskManager.doneModel() : m_taskManager.todoModel();
    const auto& tasks = store->tasks();
    for (int i = 0; i < tasks.size(); ++i) {
        if (tasks.at(i).id() == taskId) {
            return proxy.mapFromSourceRow(i);
        }
    }
    return -1;
}

QVariantMap AppController::getTaskDetailsAt(int view, int proxyRow) const {
    const bool fromDoneList = view == DoneView;
    const TaskFilterProxyModel& proxy = proxyFor(view);
    const TaskStoreModel* store = fromDoneList ? m_taskManager.doneModel() : m_taskManager.todoModel();
    const int sourceRow = proxy.mapToSourceRow(proxyRow);
    if (sourceRow < 0 || sourceRow >= store->tasks().size()) {
        return {};
    }
    const TxtTask task = store->taskAt(sourceRow);
    return {
        {QStringLiteral("id"), task.id()},
        {QStringLiteral("fromDoneList"), fromDoneList},
        {QStringLiteral("taskView"), view},
        {QStringLiteral("proxyRow"), proxyRow},
        {QStringLiteral("remoteKey"), task.remoteKey()},
        {QStringLiteral("description"), task.description()},
        {QStringLiteral("status"), task.status()},
        {QStringLiteral("details"), task.details()},
        {QStringLiteral("comments"), task.comments()},
        {QStringLiteral("webUrl"), getTaskBrowserUrl(task.listId(), task.remoteKey(), task.description()).toString()},
        {QStringLiteral("priorityString"), task.priorityString()},
        {QStringLiteral("dueDateString"), task.dueDateString()},
        {QStringLiteral("listId"), task.listId()}
    };
}

QVariantMap AppController::getActiveTaskDetails() {
    TaskStoreModel* store = m_taskManager.todoModel();
    int sourceRow = m_activeTodoRow;
    if (sourceRow < 0 || sourceRow >= store->tasks().size()) {
        const qint64 tid = m_timer.activeTaskId() > 0 ? m_timer.activeTaskId() : m_activeTaskId;
        if (tid > 0) {
            sourceRow = findActiveTodoRowById(tid);
        }
    }
    if (sourceRow < 0 || sourceRow >= store->tasks().size()) {
        return {};
    }
    store->markTaskViewed(sourceRow);
    const TxtTask task = store->taskAt(sourceRow);
    const int proxyRow = m_todoProxy.mapFromSourceRow(sourceRow);
    return {
        {QStringLiteral("id"), task.id()},
        {QStringLiteral("fromDoneList"), false},
        {QStringLiteral("proxyRow"), proxyRow},
        {QStringLiteral("remoteKey"), task.remoteKey()},
        {QStringLiteral("description"), task.description()},
        {QStringLiteral("status"), task.status()},
        {QStringLiteral("details"), task.details()},
        {QStringLiteral("comments"), task.comments()},
        {QStringLiteral("webUrl"), getTaskBrowserUrl(task.listId(), task.remoteKey(), task.description()).toString()},
        {QStringLiteral("priorityString"), task.priorityString()},
        {QStringLiteral("dueDateString"), task.dueDateString()},
        {QStringLiteral("listId"), task.listId()}
    };
}

bool AppController::updateTaskDetailsById(qint64 taskId, const QString& details) {
    if (taskId <= 0) return false;
    for (bool fromDone : {false, true}) {
        TaskStoreModel* store = fromDone ? m_taskManager.doneModel() : m_taskManager.todoModel();
        const auto& tasks = store->tasks();
        for (int i = 0; i < tasks.size(); ++i) {
            if (tasks.at(i).id() == taskId) {
                const TxtTask task = tasks.at(i);
                if (!store->updateTaskDetails(i, details)) {
                    return false;
                }
                const QString targetListId = task.listId().isEmpty() ? m_currentListId : task.listId();
                const int listIdx = m_listManager.indexOfId(targetListId);
                if (listIdx >= 0 && !task.remoteKey().isEmpty()) {
                    const TodoListEntry listEntry = m_listManager.entry(listIdx);
                    if (listEntry.provider != QStringLiteral("SQLite") && listEntry.provider != QStringLiteral("Todo.txt")) {
                        m_issueTracker.queueDescriptionChange(listEntry, task.remoteKey(), details);
                    }
                }
                return true;
            }
        }
    }
    return false;
}

bool AppController::addTaskCommentById(qint64 taskId, const QString& commentText) {
    if (commentText.trimmed().isEmpty() || taskId <= 0) return false;
    for (bool fromDone : {false, true}) {
        TaskStoreModel* store = fromDone ? m_taskManager.doneModel() : m_taskManager.todoModel();
        const auto& tasks = store->tasks();
        for (int i = 0; i < tasks.size(); ++i) {
            if (tasks.at(i).id() == taskId) {
                const TxtTask task = tasks.at(i);
                const QString targetListId = task.listId().isEmpty() ? m_currentListId : task.listId();
                const int listIdx = m_listManager.indexOfId(targetListId);
                QString author = QStringLiteral("Me");
                if (listIdx >= 0) {
                    const TodoListEntry listEntry = m_listManager.entry(listIdx);
                    if (!listEntry.serverUser.trimmed().isEmpty()) {
                        author = listEntry.serverUser.trimmed();
                    }
                }
                if (!store->appendTaskComment(i, author, commentText)) {
                    return false;
                }
                if (listIdx >= 0 && !task.remoteKey().isEmpty()) {
                    const TodoListEntry listEntry = m_listManager.entry(listIdx);
                    if (listEntry.provider != QStringLiteral("SQLite") && listEntry.provider != QStringLiteral("Todo.txt")) {
                        m_issueTracker.queueComment(listEntry, task.remoteKey(), commentText);
                    }
                }
                return true;
            }
        }
    }
    return false;
}

bool AppController::changeTaskPriorityById(qint64 taskId, const QString& priorityLetter) {
    if (taskId <= 0) return false;
    for (bool fromDone : {false, true}) {
        TaskStoreModel* store = fromDone ? m_taskManager.doneModel() : m_taskManager.todoModel();
        const auto& tasks = store->tasks();
        for (int i = 0; i < tasks.size(); ++i) {
            if (tasks.at(i).id() == taskId) {
                quint8 prio = TxtTask::NoPriority;
                const QString p = priorityLetter.trimmed().toUpper();
                if (!p.isEmpty() && p != QStringLiteral("NONE") && p != QStringLiteral("CLEAR")) {
                    const QChar ch = p.at(0);
                    if (ch >= QLatin1Char('A') && ch <= QLatin1Char('Z')) {
                        prio = static_cast<quint8>(ch.unicode() - 'A');
                    }
                }
                const TxtTask before = tasks.at(i);
                const QModelIndex idx = store->index(i, 0);
                if (!store->setData(idx, prio, TaskStoreModel::PriorityRole)) return false;
                queueTrackerEdits(before, store->taskAt(i));
                return true;
            }
        }
    }
    return false;
}

bool AppController::updateTaskDetails(int view, int proxyRow, const QString& details) {
    const bool fromDoneList = view == DoneView;
    TaskFilterProxyModel& proxy = proxyFor(view);
    TaskStoreModel* store = fromDoneList ? m_taskManager.doneModel() : m_taskManager.todoModel();
    const int sourceRow = proxy.mapToSourceRow(proxyRow);
    if (sourceRow < 0) return false;

    const TxtTask task = store->taskAt(sourceRow);
    if (!store->updateTaskDetails(sourceRow, details)) {
        return false;
    }

    const QString targetListId = task.listId().isEmpty() ? m_currentListId : task.listId();
    const int listIdx = m_listManager.indexOfId(targetListId);
    if (listIdx >= 0 && !task.remoteKey().isEmpty()) {
        const TodoListEntry listEntry = m_listManager.entry(listIdx);
        if (listEntry.provider != QStringLiteral("SQLite") && listEntry.provider != QStringLiteral("Todo.txt")) {
            m_issueTracker.queueDescriptionChange(listEntry, task.remoteKey(), details);
        }
    }
    return true;
}

bool AppController::addTaskComment(int view, int proxyRow, const QString& commentText) {
    const bool fromDoneList = view == DoneView;
    if (commentText.trimmed().isEmpty()) return false;
    TaskFilterProxyModel& proxy = proxyFor(view);
    TaskStoreModel* store = fromDoneList ? m_taskManager.doneModel() : m_taskManager.todoModel();
    const int sourceRow = proxy.mapToSourceRow(proxyRow);
    if (sourceRow < 0) return false;

    const TxtTask task = store->taskAt(sourceRow);
    const QString targetListId = task.listId().isEmpty() ? m_currentListId : task.listId();
    const int listIdx = m_listManager.indexOfId(targetListId);
    QString author = QStringLiteral("Me");
    if (listIdx >= 0) {
        const TodoListEntry listEntry = m_listManager.entry(listIdx);
        if (!listEntry.serverUser.trimmed().isEmpty()) {
            author = listEntry.serverUser.trimmed();
        }
    }
    if (!store->appendTaskComment(sourceRow, author, commentText)) {
        return false;
    }

    if (listIdx >= 0 && !task.remoteKey().isEmpty()) {
        const TodoListEntry listEntry = m_listManager.entry(listIdx);
        if (listEntry.provider != QStringLiteral("SQLite") && listEntry.provider != QStringLiteral("Todo.txt")) {
            m_issueTracker.queueComment(listEntry, task.remoteKey(), commentText);
        }
    }
    return true;
}

int AppController::unviewedTodoCount() const {
    return m_taskManager.todoModel()->unviewedTodoCount();
}

int AppController::totalTodoCount() const {
    return m_taskManager.todoModel()->totalTodoCount();
}

bool AppController::markTaskViewed(int view, int proxyRow) {
    const bool fromDoneList = view == DoneView;
    if (fromDoneList) return false;
    const int sourceRow = proxyFor(view).mapToSourceRow(proxyRow);
    if (sourceRow < 0) return false;
    return m_taskManager.todoModel()->markTaskViewed(sourceRow);
}

bool AppController::removeTask(int view, int proxyRow) {
    const bool fromDoneList = view == DoneView;
    TaskFilterProxyModel& proxy = proxyFor(view);
    TaskStoreModel* store = fromDoneList ? m_taskManager.doneModel() : m_taskManager.todoModel();
    const int sourceRow = proxy.mapToSourceRow(proxyRow);
    if (sourceRow < 0) return false;

    const qint64 timedTaskId = m_timer.activeTaskId();
    const qint64 removingTaskId = store->taskAt(sourceRow).id();
    const bool isTimingThisTask = !fromDoneList && m_timer.isRunning() &&
        (sourceRow == m_activeTodoRow || (timedTaskId >= 0 && removingTaskId == timedTaskId));

    const bool removingActive = (!fromDoneList && sourceRow == m_activeTodoRow);
    if (!store->removeAt(sourceRow)) {
        return false;
    }

    if (isTimingThisTask && m_timer.isRunning()) {
        m_timer.stop();
    }

    if (!fromDoneList) {
        if (removingActive) {
            const int count = m_taskManager.todoModel()->rowCount();
            m_activeTodoRow = count > 0 ? qBound(0, sourceRow, count - 1) : -1;
            emit activeTodoRowChanged();
            syncActiveTaskToTimer();
        } else if (m_activeTaskId >= 0) {
            const int found = findActiveTodoRowById(m_activeTaskId);
            if (found >= 0 && found != m_activeTodoRow) {
                m_activeTodoRow = found;
                emit activeTodoRowChanged();
            }
        }
    }
    return true;
}

void AppController::moveTaskRow(int view, int fromProxyRow, int toProxyRow) {
    if (!proxyFor(view).sortKey().isEmpty()) return;  // a sorted view has no manual order to change
    const bool fromDoneList = view == DoneView;
    TaskFilterProxyModel& proxy = proxyFor(view);
    TaskStoreModel* store = fromDoneList ? m_taskManager.doneModel() : m_taskManager.todoModel();
    const int fromSource = proxy.mapToSourceRow(fromProxyRow);
    const int toSource = proxy.mapToSourceRow(toProxyRow);
    if (fromSource < 0 || toSource < 0 || fromSource == toSource) return;

    store->moveItem(fromSource, toSource);
    if (!fromDoneList) {
        if (m_activeTaskId >= 0) {
            const int found = findActiveTodoRowById(m_activeTaskId);
            if (found >= 0 && found != m_activeTodoRow) {
                m_activeTodoRow = found;
                emit activeTodoRowChanged();
            }
        } else if (m_activeTodoRow == fromSource) {
            m_activeTodoRow = toSource;
            emit activeTodoRowChanged();
        }
    }
}

void AppController::moveActiveTaskByOffset(int delta) {
    const int count = m_taskManager.todoModel()->rowCount();
    if (m_activeTodoRow < 0 || m_activeTodoRow >= count) return;
    const int target = qBound(0, m_activeTodoRow + delta, count - 1);
    if (target != m_activeTodoRow) {
        m_taskManager.todoModel()->moveItem(m_activeTodoRow, target);
        m_activeTodoRow = target;
        emit activeTodoRowChanged();
    }
}

int AppController::adjacentVisibleTodoRow(int step) const {
    const int visible = m_todoProxy.rowCount();
    if (visible == 0) return -1;
    const int activeProxyRow = m_activeTodoRow >= 0 ? m_todoProxy.mapFromSourceRow(m_activeTodoRow) : -1;
    if (activeProxyRow >= 0) {
        const int target = activeProxyRow + step;
        return (target >= 0 && target < visible) ? m_todoProxy.mapToSourceRow(target) : -1;
    }
    // The active task is hidden by the filter (or there is none): take the nearest visible task
    // in that direction.
    if (step > 0) {
        for (int p = 0; p < visible; ++p) {
            const int src = m_todoProxy.mapToSourceRow(p);
            if (src > m_activeTodoRow) return src;
        }
        return -1;
    }
    if (m_activeTodoRow < 0) return -1;
    for (int p = visible - 1; p >= 0; --p) {
        const int src = m_todoProxy.mapToSourceRow(p);
        if (src < m_activeTodoRow) return src;
    }
    return -1;
}

void AppController::switchToNextTask() {
    const int row = adjacentVisibleTodoRow(1);
    if (row >= 0) setActiveTodoRow(row);
}

void AppController::switchToPreviousTask() {
    const int row = adjacentVisibleTodoRow(-1);
    if (row >= 0) setActiveTodoRow(row);
}

void AppController::markActiveTaskDone() {
    if (m_activeTodoRow < 0 || m_activeTodoRow >= m_taskManager.todoModel()->rowCount()) {
        return;
    }
    const bool wasRunning = m_timer.isRunning();
    toggleTaskDoneSource(false, m_activeTodoRow);

    if (wasRunning && m_timer.hasActiveTask() && (m_timer.isBreakActive() || !m_settings.resetTimerOnTaskSwitch())) {
        m_timer.start();
    }
}

void AppController::clearDoneTasks() {
    m_taskManager.clearDoneList();
}

void AppController::sortAllTasks() {
    m_taskManager.sortTasks();
    syncActiveTaskToTimer();
}

QString AppController::databasePath() const {
    return DatabaseManager::instance().databasePath();
}

QString AppController::configFilePath() const {
    QSettings s(QSettings::IniFormat, QSettings::UserScope, QStringLiteral("go-for-it-qt"), QStringLiteral("settings"));
    return s.fileName();
}

bool AppController::changeDatabasePath(const QString& newDbPath, bool copyExisting) {
    if (m_timer.isRunning()) {
        m_timer.stop();
    }
    if (!DatabaseManager::instance().relocateDatabase(newDbPath, copyExisting)) {
        return false;
    }
    m_listManager.reloadFromDatabase();
    if (m_listManager.rowCount() > 0) {
        selectListById(m_listManager.entry(0).id);
    }
    emit storagePathChanged();
    return true;
}

bool AppController::exportBackup(const QString& targetFilePath) {
    return DatabaseManager::instance().exportDatabaseBackup(targetFilePath);
}

QString AppController::readMarkdownFile(const QString& filePath) const {
    QString cleanPath = filePath.trimmed();
    if (cleanPath.startsWith(QStringLiteral("~/"))) {
        cleanPath = QDir::homePath() + cleanPath.mid(1);
    }
    QFile f(cleanPath);
    if (!f.exists() || !f.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return {};
    }
    return QString::fromUtf8(f.readAll());
}

bool AppController::importBackup(const QString& sourceFilePath) {
    if (m_timer.isRunning()) {
        m_timer.stop();
    }
    if (!DatabaseManager::instance().importDatabaseBackup(sourceFilePath)) {
        return false;
    }
    m_listManager.reloadFromDatabase();
    if (m_listManager.rowCount() > 0) {
        selectListById(m_listManager.entry(0).id);
    }
    emit storagePathChanged();
    return true;
}

QStringList AppController::remoteListsWithoutToken() const {
    QStringList names;
    for (int i = 0; i < m_listManager.rowCount(); ++i) {
        const TodoListEntry e = m_listManager.entry(i);
        const bool remote = e.provider != QStringLiteral("SQLite") && e.provider != QStringLiteral("Todo.txt");
        if (remote && e.apiToken.trimmed().isEmpty()) {
            names << e.name;
        }
    }
    return names;
}

TaskFilterProxyModel& AppController::proxyFor(int view) {
    switch (view) {
    case DoneView: return m_doneProxy;
    case WaitingView: return m_waitingProxy;
    case OnHoldView: return m_onHoldProxy;
    default: return m_todoProxy;
    }
}

const TaskFilterProxyModel& AppController::proxyFor(int view) const {
    return const_cast<AppController*>(this)->proxyFor(view);
}

void AppController::setFilterQueryForAllViews(const QString& query) {
    for (TaskFilterProxyModel* proxy : {&m_todoProxy, &m_doneProxy, &m_waitingProxy, &m_onHoldProxy}) {
        proxy->setFilterQuery(query);
    }
}

void AppController::setDueFilterForOpenViews(const QString& filter) {
    for (TaskFilterProxyModel* proxy : {&m_todoProxy, &m_waitingProxy, &m_onHoldProxy}) {
        proxy->setDueFilter(filter);
    }
}

QString AppController::backupImportedMessage() const {
    if (CredentialStore::instance().isUnlockInProgress()) {
        return tr("Backup imported. API tokens will be loaded once the keyring is unlocked.");
    }
    const QStringList missing = remoteListsWithoutToken();
    if (!missing.isEmpty()) {
        return tr("Backup imported. Backups do not include API tokens; enter them again for: %1").arg(missing.join(QStringLiteral(", ")));
    }
    return tr("Backup imported successfully.");
}

void AppController::onTimerStopped(const QDateTime& startTimeUtc, uint runtimeSeconds) {
    if (m_timer.isBreakActive() || runtimeSeconds == 0) {
        return;
    }
    const QDateTime stopUtc = QDateTime::currentDateTimeUtc();
    qint64 activeTaskId = -1;
    QString remoteKey;
    QString targetListId = m_currentListId;
    QString targetListName = m_currentListName;
    QString taskDescription = m_timer.activeTaskDescription();

    const qint64 timedTaskId = m_timer.activeTaskId();
    TxtTask taskInfo;
    bool foundTask = false;

    if (timedTaskId >= 0) {
        activeTaskId = timedTaskId;
        const int row = findActiveTodoRowById(timedTaskId);
        if (row >= 0 && row < m_taskManager.todoModel()->rowCount()) {
            taskInfo = m_taskManager.todoModel()->taskAt(row);
            foundTask = true;
        } else {
            for (int r = 0; r < m_taskManager.doneModel()->rowCount(); ++r) {
                if (m_taskManager.doneModel()->taskAt(r).id() == timedTaskId) {
                    taskInfo = m_taskManager.doneModel()->taskAt(r);
                    foundTask = true;
                    break;
                }
            }
            if (!foundTask) {
                const auto dbTask = DatabaseManager::instance().loadTask(timedTaskId);
                if (dbTask.has_value()) {
                    taskInfo = *dbTask;
                    foundTask = true;
                }
            }
        }
    } else if (m_activeTodoRow >= 0 && m_activeTodoRow < m_taskManager.todoModel()->rowCount()) {
        taskInfo = m_taskManager.todoModel()->taskAt(m_activeTodoRow);
        foundTask = true;
    }

    if (foundTask) {
        activeTaskId = taskInfo.id();
        remoteKey = taskInfo.remoteKey();
        if (!taskInfo.description().isEmpty()) {
            taskDescription = taskInfo.description();
        }
        if (!taskInfo.listId().isEmpty()) {
            targetListId = taskInfo.listId();
            targetListName = taskInfo.listName().isEmpty() ? m_currentListName : taskInfo.listName();
        }
    }

    if (targetListName.isEmpty() || targetListName == QStringLiteral("__ALL__")) {
        const int idx = m_listManager.indexOfId(targetListId);
        if (idx >= 0) {
            targetListName = m_listManager.entry(idx).name;
        } else if (!m_currentListName.isEmpty() && m_currentListName != QStringLiteral("__ALL__")) {
            targetListName = m_currentListName;
        }
    }

    const bool completedPomodoro = m_lastSessionCompletedPomodoro;
    m_lastSessionCompletedPomodoro = false;

    const qint64 logId = m_activityLog.logTask(
        targetListId,
        targetListName,
        activeTaskId,
        remoteKey,
        taskDescription,
        startTimeUtc,
        runtimeSeconds,
        stopUtc,
        completedPomodoro
    );

    if (logId < 0) {
        const QString errMsg = tr("Failed to save activity log record to database for '%1'.").arg(taskDescription);
        qCritical() << errMsg;
        m_notifications.notifyTaskEvent(tr("Database Error"), errMsg);
        emit databaseError(errMsg);
    }

    const int listIdx = m_listManager.indexOfId(targetListId);
    QString logPath;
    if (listIdx >= 0) {
        logPath = m_listManager.entry(listIdx).activityLogPath;
    }
    if (logPath.isEmpty() && m_currentListId == targetListId) {
        logPath = m_currentListActivityLogPath;
    }

    if (!logPath.isEmpty()) {
        ActivityLog::logTaskInFile(
            logPath,
            targetListName,
            taskDescription,
            startTimeUtc,
            runtimeSeconds,
            stopUtc
        );
    }

    if (listIdx >= 0 && !remoteKey.isEmpty() && logId >= 0) {
        const TodoListEntry listEntry = m_listManager.entry(listIdx);
        if (listEntry.provider != QStringLiteral("SQLite") && listEntry.provider != QStringLiteral("Todo.txt")
            && listEntry.autoWorklog) {
            // Pending until the tracker confirms it, so a failed post is sent again after a later sync.
            DatabaseManager::instance().markActivityWorklogPending(logId);
            DatabaseManager::instance().claimActivityWorklog(logId, 120);  // the other process (GUI/TUI) must not retry it now
            refreshPendingRemoteCount();
            m_retriedWorklogIds.insert(logId);  // in flight now: a sync finishing meanwhile must not post it again
            m_issueTracker.postWorklog(listEntry, activeTaskId, logId, remoteKey, startTimeUtc, runtimeSeconds);
        }
    }
}

void AppController::refreshPendingRemoteCount() {
    DatabaseManager& db = DatabaseManager::instance();
    const int count = db.isOpen() ? db.outbox().countOutbox() + db.activity().countPendingWorklogs() : 0;
    if (count != m_pendingRemoteCount) {
        m_pendingRemoteCount = count;
        emit pendingRemoteCountChanged();
    }
}

QVariantList AppController::pendingRemoteChanges() const {
    DatabaseManager& db = DatabaseManager::instance();
    const auto listName = [this](const QString& listId) {
        const int idx = m_listManager.indexOfId(listId);
        return idx >= 0 ? m_listManager.entry(idx).name : listId;
    };
    const auto statusName = [this](const QString& status) {
        if (status == QLatin1String("in_progress")) return tr("In Progress");
        if (status == QLatin1String("review")) return tr("In Review");
        if (status == QLatin1String("waiting")) return tr("Waiting for Reply");
        if (status == QLatin1String("blocked")) return tr("Blocked");
        if (status == QLatin1String("paused")) return tr("Paused");
        return tr("To-Do");
    };
    const auto when = [](const QDateTime& utc) {
        return utc.isValid() && utc.toSecsSinceEpoch() > 0 ? utc.toLocalTime().toString(QStringLiteral("yyyy-MM-dd hh:mm")) : QString();
    };
    struct Row { QDateTime created; QVariantMap map; };
    QVector<Row> rows;
    for (const OutboxEntry& e : db.outbox().loadAllOutbox()) {
        QString text;
        if (e.kind == QLatin1String(OutboxRepository::StatusKind)) {
            const QString status = e.payload.isEmpty() ? (e.done ? QStringLiteral("done") : QStringLiteral("todo")) : e.payload;
            text = status == QLatin1String("canceled") ? tr("Close as canceled")
                 : (e.done || status == QLatin1String("done")) ? tr("Close as done")
                 : tr("Status → %1").arg(statusName(status));
        } else if (e.kind == QLatin1String(OutboxRepository::DescriptionKind)) {
            text = tr("Description");
        } else if (e.kind == QLatin1String(OutboxRepository::TitleKind)) {
            text = tr("Title → %1").arg(e.payload);
        } else if (e.kind == QLatin1String(OutboxRepository::PriorityKind)) {
            text = tr("Priority → %1").arg(e.payload == QLatin1String("none") ? tr("none") : e.payload);
        } else {
            QString first = e.payload.trimmed().section(QLatin1Char('\n'), 0, 0);
            if (first.size() > 60) first = first.left(59) + QStringLiteral("…");
            text = tr("Comment: %1").arg(first);
        }
        const QDateTime created = QDateTime::fromSecsSinceEpoch(e.createdUtc, QTimeZone::UTC);
        rows.append({created, QVariantMap{
            {QStringLiteral("type"), e.kind}, {QStringLiteral("id"), e.id}, {QStringLiteral("listId"), e.listId},
            {QStringLiteral("listName"), listName(e.listId)}, {QStringLiteral("key"), e.issueKey}, {QStringLiteral("text"), text},
            {QStringLiteral("attempts"), e.attempts}, {QStringLiteral("created"), when(created)}, {QStringLiteral("stale"), false}}});
    }
    const QDateTime retryLimit = QDateTime::currentDateTimeUtc().addDays(-14);  // see retryPendingWorklogs()
    for (const ActivityRecord& r : db.loadPendingWorklogs(QString(), QDateTime())) {
        rows.append({r.startTimeUtc, QVariantMap{
            {QStringLiteral("type"), QStringLiteral("worklog")}, {QStringLiteral("id"), r.id}, {QStringLiteral("listId"), r.listId},
            {QStringLiteral("listName"), listName(r.listId)}, {QStringLiteral("key"), r.remoteKey},
            {QStringLiteral("text"), tr("Worklog %1").arg(AnalyticsService::formatDuration(r.runtimeSeconds))},
            {QStringLiteral("attempts"), 0}, {QStringLiteral("created"), when(r.startTimeUtc)},
            {QStringLiteral("stale"), r.startTimeUtc < retryLimit}}});
    }
    std::stable_sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.created < b.created; });
    QVariantList result;
    for (const Row& r : rows) result.append(r.map);
    return result;
}

bool AppController::discardPendingRemoteChange(const QString& type, qint64 id) {
    DatabaseManager& db = DatabaseManager::instance();
    const bool ok = type == QLatin1String("worklog") ? db.activity().discardPendingWorklog(id) : db.outbox().deleteOutboxEntry(id);
    refreshPendingRemoteCount();
    return ok;
}

void AppController::sendPendingRemoteChanges() {
    QSet<QString> listIds;
    for (const QVariant& v : pendingRemoteChanges()) {
        const QVariantMap m = v.toMap();
        listIds.insert(m.value(QStringLiteral("listId")).toString());
        // Asked for explicitly: a worklog already retried in this run may go once more (the claim still
        // keeps a post that is in flight from being sent twice).
        if (m.value(QStringLiteral("type")).toString() == QLatin1String("worklog")) {
            m_retriedWorklogIds.remove(m.value(QStringLiteral("id")).toLongLong());
        }
    }
    for (const QString& listId : listIds) {
        const int idx = m_listManager.indexOfId(listId);
        if (idx < 0) continue;
        const TodoListEntry entry = m_listManager.entry(idx);
        if (entry.provider != QStringLiteral("SQLite") && entry.provider != QStringLiteral("Todo.txt")) {
            m_issueTracker.syncListIssues(entry);
        }
    }
}

void AppController::retryPendingWorklogs(const QString& listId) {
    const int idx = m_listManager.indexOfId(listId);
    if (idx < 0) return;
    const TodoListEntry entry = m_listManager.entry(idx);
    if (entry.provider == QStringLiteral("SQLite") || entry.provider == QStringLiteral("Todo.txt") || !entry.autoWorklog) {
        return;
    }
    // Recent sessions only, each once per run: a tracker that keeps rejecting a worklog (deleted issue,
    // no permission) must not get it on every sync, and old sessions are not posted out of the blue.
    const QDateTime since = QDateTime::currentDateTimeUtc().addDays(-14);
    for (const ActivityRecord& r : DatabaseManager::instance().loadPendingWorklogs(listId, since)) {
        if (m_retriedWorklogIds.contains(r.id)) continue;
        m_retriedWorklogIds.insert(r.id);
        // GUI and TUI on one database: only the process that claims the worklog posts it.
        if (!DatabaseManager::instance().claimActivityWorklog(r.id, 120)) continue;
        m_issueTracker.postWorklog(entry, r.taskId, r.id, r.remoteKey, r.startTimeUtc, r.runtimeSeconds);
    }
}

void AppController::onActiveTaskTimeUpdated(uint totalSeconds) {
    const qint64 timedTaskId = m_timer.activeTaskId();
    bool ok = true;
    bool reportedByStore = false;
    if (timedTaskId >= 0) {
        const int row = findActiveTodoRowById(timedTaskId);
        if (row >= 0 && row < m_taskManager.todoModel()->rowCount()) {
            reportedByStore = true;
            ok = m_taskManager.todoModel()->setTaskTimerValue(row, totalSeconds);
        } else {
            bool foundInDone = false;
            for (int r = 0; r < m_taskManager.doneModel()->rowCount(); ++r) {
                if (m_taskManager.doneModel()->taskAt(r).id() == timedTaskId) {
                    reportedByStore = true;
                    ok = m_taskManager.doneModel()->setTaskTimerValue(r, totalSeconds);
                    foundInDone = true;
                    break;
                }
            }
            if (!foundInDone) {
                bool queryError = false;
                const auto existingTask = DatabaseManager::instance().loadTask(timedTaskId, &queryError);
                if (queryError) {
                    ok = false;
                } else if (existingTask.has_value()) {
                    ok = DatabaseManager::instance().updateTaskTimer(timedTaskId, totalSeconds);
                }
            }
        }
    } else if (m_activeTodoRow >= 0 && m_activeTodoRow < m_taskManager.todoModel()->rowCount()) {
        reportedByStore = true;
        ok = m_taskManager.todoModel()->setTaskTimerValue(m_activeTodoRow, totalSeconds);
    }

    if (!ok) {
        const QString err = tr("Failed to save task timer progress to database.");
        qWarning() << "AppController::onActiveTaskTimeUpdated database error:" << err;
        if (!reportedByStore) {
            m_notifications.notifyTaskEvent(tr("Database Error"), err);
            emit databaseError(err);
        }
    }
}

void AppController::onTodoListCountChanged() {
    const int count = m_taskManager.todoModel()->rowCount();
    if (count == 0) {
        if (m_timer.isRunning()) {
            m_timer.stop();
        }
        m_activeTodoRow = -1;
        m_activeTaskId = -1;
        emit activeTodoRowChanged();
        m_timer.clearActiveTask();
    } else {
        if (m_activeTaskId >= 0) {
            const int found = findActiveTodoRowById(m_activeTaskId);
            if (found >= 0) {
                if (m_activeTodoRow != found) {
                    m_activeTodoRow = found;
                    emit activeTodoRowChanged();
                }
            } else {
                if (m_timer.isRunning()) {
                    m_timer.stop();
                }
                m_activeTodoRow = qMin(qMax(0, m_activeTodoRow), count - 1);
                emit activeTodoRowChanged();
                syncActiveTaskToTimer();
            }
        } else if (m_activeTodoRow < 0 || m_activeTodoRow >= count) {
            if (m_timer.isRunning()) {
                m_timer.stop();
            }
            m_activeTodoRow = qMin(qMax(0, m_activeTodoRow), count - 1);
            emit activeTodoRowChanged();
            syncActiveTaskToTimer();
        } else {
            syncActiveTaskToTimer();
        }
    }
    checkDueReminders();
}

void AppController::applyLanguageTranslator() {
    if (!QCoreApplication::instance()) return;
    QCoreApplication::removeTranslator(&m_translator);
    const QString eff = m_settings.effectiveLanguage();
    if (eff != QStringLiteral("en")) {
        m_translator.setLanguageCode(eff);
        QCoreApplication::installTranslator(&m_translator);
    }
}

void AppController::reloadTranslations() {
    m_translator.reloadTranslations();
    m_settings.setSupportedLanguages(m_translator.availableLanguageCodes());
    applyLanguageTranslator();
    emit languageChanged();
}

void AppController::setMiniPlayerVisible(bool visible) {
    m_desktopIntegration.setMiniPlayerVisible(visible);
}

QVariantList AppController::availableLanguages() const {
    return m_translator.availableLanguagesModel();
}

QStringList AppController::availableLanguageCodes() const {
    return m_translator.availableLanguageCodes();
}

QString AppController::languageDisplayName(const QString& code) const {
    return m_translator.languageDisplayName(code);
}

void AppController::updateAutoSyncTimer() {
    const int mins = m_settings.autoSyncIntervalMinutes();
    if (mins > 0) {
        m_autoSyncTimer.start(mins * 60 * 1000);
    } else {
        m_autoSyncTimer.stop();
    }
}

int AppController::findActiveTodoRowById(qint64 taskId) const {
    if (taskId < 0) return -1;
    const QVector<TxtTask>& tasks = m_taskManager.todoModel()->tasks();
    for (int i = 0; i < tasks.size(); ++i) {
        if (tasks[i].id() == taskId) {
            return i;
        }
    }
    return -1;
}

void AppController::syncActiveTaskToTimer() {
    if (m_activeTodoRow < 0 || m_activeTodoRow >= m_taskManager.todoModel()->rowCount()) {
        m_activeTaskId = -1;
        m_activeTaskRemoteKey.clear();
        m_activeTaskListId.clear();
        m_timer.clearActiveTask();
        return;
    }
    const TxtTask task = m_taskManager.todoModel()->taskAt(m_activeTodoRow);
    m_activeTaskId = task.id();
    m_activeTaskRemoteKey = task.remoteKey();
    m_activeTaskListId = task.listId();
    m_timer.setActiveTask(task.id(), task.description(), task.timerValue(), task.duration());
}

QUrl AppController::getTaskBrowserUrl(const QString& listId, const QString& remoteKey, const QString& description) const {
    TodoListEntry listEntry;
    const int listIdx = m_listManager.indexOfId(listId);
    if (listIdx >= 0) {
        listEntry = m_listManager.entry(listIdx);
    }
    return IssueTrackerService::buildIssueBrowserUrl(listEntry, remoteKey, description);
}

QStringList AppController::availableIssueTypes() const {
    QSet<QString> seen;
    QStringList types;
    for (const TaskStoreModel* model : {m_taskManager.todoModel(), m_taskManager.doneModel()}) {
        for (int r = 0; r < model->rowCount(); ++r) {
            const QString type = model->taskAt(r).issueType();
            if (!type.isEmpty() && !seen.contains(type.toLower())) {
                seen.insert(type.toLower());
                types.append(type);
            }
        }
    }
    types.sort(Qt::CaseInsensitive);
    return types;
}

QVariantList AppController::getTaskLinksById(qint64 taskId) const {
    DatabaseManager& db = DatabaseManager::instance();
    const std::optional<TxtTask> task = db.loadTask(taskId);
    if (!task) return {};

    // Tracker tasks of every list, by key: a related issue may be a task of another list (a merge request
    // in a GitLab list referenced from a Jira task, and the other way round).
    const QVector<RemoteTaskRef> refs = db.tasks().loadRemoteTaskRefs();
    QHash<QString, const RemoteTaskRef*> byKey;
    for (const RemoteTaskRef& ref : refs) {
        if (ref.id != taskId && !byKey.contains(ref.remoteKey)) byKey.insert(ref.remoteKey, &ref);
    }
    const auto isMergeRequestKey = [](const QString& key) {
        return key.startsWith(QLatin1String("MR!")) || key.startsWith(QLatin1String("PR#"));
    };
    // A Redmine relation names only the issue number; an issue of another project than the one that reported
    // it may be stored under a different "RM#<project>#<id>" key in the same list.
    const auto findRef = [&](const QString& key) -> const RemoteTaskRef* {
        if (const RemoteTaskRef* ref = byKey.value(key, nullptr)) return ref;
        if (!key.startsWith(QLatin1String("RM#"))) return nullptr;
        const QString number = key.section(QLatin1Char('#'), -1);
        for (const RemoteTaskRef& ref : refs) {
            if (ref.id != taskId && ref.listId == task->listId() && ref.remoteKey.startsWith(QLatin1String("RM#"))
                && ref.remoteKey.section(QLatin1Char('#'), -1) == number) {
                return &ref;
            }
        }
        return nullptr;
    };

    QVariantList result;
    QSet<QString> seen{task->remoteKey()};
    const auto add = [&](QVariantMap link, const QString& url) {
        const QString reportedKey = link.value(QStringLiteral("key")).toString();
        if (reportedKey.isEmpty() || seen.contains(reportedKey)) return;
        const RemoteTaskRef* ref = findRef(reportedKey);
        const QString key = ref ? ref->remoteKey : reportedKey;
        if (seen.contains(key)) return;
        link.insert(QStringLiteral("key"), key);
        seen.insert(reportedKey);
        seen.insert(key);
        if (ref && link.value(QStringLiteral("summary")).toString().isEmpty()) {
            link.insert(QStringLiteral("summary"), ref->description);
        }
        if (ref && link.value(QStringLiteral("status")).toString().isEmpty()) {
            link.insert(QStringLiteral("status"), ref->status);
        }
        link.insert(QStringLiteral("url"), !url.isEmpty() ? url
                    : getTaskBrowserUrl(ref ? ref->listId : task->listId(), key, QString()).toString());
        link.insert(QStringLiteral("inList"), ref != nullptr);
        link.insert(QStringLiteral("listName"), ref ? ref->listName : QString());
        link.insert(QStringLiteral("closedInList"), ref && ref->done);
        const QString kind = link.value(QStringLiteral("kind")).toString();
        QString label = link.value(QStringLiteral("relation")).toString();
        if (kind == QLatin1String("parent")) label = tr("Parent");
        else if (kind == QLatin1String("subtask")) label = tr("Sub-task");
        else if (kind == QLatin1String("mr")) label = key.startsWith(QLatin1String("PR#")) ? tr("Pull request") : tr("Merge request");
        else if (kind == QLatin1String("mention")) label = tr("Mentions");
        link.insert(QStringLiteral("label"), label);
        result.append(link);
    };

    // 1. Links reported by the tracker.
    for (const QVariant& v : task->links()) add(v.toMap(), QString());

    // 1b. The other side of links that other tasks report: a merge request that closes this issue, a sub-task
    // whose parent this is, an issue that this one blocks (when only the other side is synced).
    if (!task->remoteKey().isEmpty()) {
        static const QHash<QString, QString> reverse{
            {QStringLiteral("closes"), QStringLiteral("closed by")},
            {QStringLiteral("blocks"), QStringLiteral("is blocked by")},
            {QStringLiteral("is blocked by"), QStringLiteral("blocks")},
            {QStringLiteral("depends on"), QStringLiteral("is required for")},
            {QStringLiteral("is required for"), QStringLiteral("depends on")},
            {QStringLiteral("duplicates"), QStringLiteral("is duplicated by")},
            {QStringLiteral("is duplicated by"), QStringLiteral("duplicates")},
            {QStringLiteral("precedes"), QStringLiteral("follows")},
            {QStringLiteral("follows"), QStringLiteral("precedes")},
            {QStringLiteral("copied to"), QStringLiteral("copied from")},
            {QStringLiteral("copied from"), QStringLiteral("copied to")},
            {QStringLiteral("relates to"), QStringLiteral("relates to")},
        };
        for (const RemoteTaskRef& ref : refs) {
            if (ref.id == taskId) continue;
            for (const QVariant& v : ref.links) {
                const QVariantMap l = v.toMap();
                const QString linkedKey = l.value(QStringLiteral("key")).toString();
                // The link names this task: by key, or for Redmine by number within the list.
                const bool namesThis = linkedKey == task->remoteKey()
                    || (linkedKey.startsWith(QLatin1String("RM#")) && task->remoteKey().startsWith(QLatin1String("RM#"))
                        && ref.listId == task->listId()
                        && linkedKey.section(QLatin1Char('#'), -1) == task->remoteKey().section(QLatin1Char('#'), -1));
                if (!namesThis) continue;
                const QString kind = l.value(QStringLiteral("kind")).toString();
                QVariantMap back{{QStringLiteral("key"), ref.remoteKey}};
                if (kind == QLatin1String("parent")) {
                    back.insert(QStringLiteral("kind"), QStringLiteral("subtask"));
                } else if (kind == QLatin1String("subtask")) {
                    back.insert(QStringLiteral("kind"), QStringLiteral("parent"));
                } else {
                    const QString relation = l.value(QStringLiteral("relation")).toString();
                    back.insert(QStringLiteral("kind"), isMergeRequestKey(ref.remoteKey) ? QStringLiteral("mr") : QStringLiteral("link"));
                    back.insert(QStringLiteral("relation"), reverse.value(relation.toLower(), relation));
                }
                add(back, QString());
            }
        }
    }

    QString text = task->description() + QLatin1Char('\n') + task->details();
    for (const QVariant& c : task->comments()) text += QLatin1Char('\n') + c.toMap().value(QStringLiteral("body")).toString();

    // 2. Merge / pull request URLs in the description and comments, keyed like the GitLab / GitHub lists do.
    static const QRegularExpression gitlabMr(QStringLiteral(R"(https?://[^/\s]+/([^\s?#]+?)/-/merge_requests/(\d+))"));
    for (auto it = gitlabMr.globalMatch(text); it.hasNext();) {
        const auto m = it.next();
        add(QVariantMap{{QStringLiteral("kind"), QStringLiteral("mr")},
                        {QStringLiteral("key"), QStringLiteral("MR!%1!%2").arg(m.captured(1), m.captured(2))}}, m.captured(0));
    }
    static const QRegularExpression githubPr(QStringLiteral(R"(https?://[^/\s]+/([^/\s]+)/([^/\s]+)/pull/(\d+))"));
    for (auto it = githubPr.globalMatch(text); it.hasNext();) {
        const auto m = it.next();
        add(QVariantMap{{QStringLiteral("kind"), QStringLiteral("mr")},
                        {QStringLiteral("key"), QStringLiteral("PR#%1/%2#%3").arg(m.captured(1), m.captured(2), m.captured(3))}}, m.captured(0));
    }

    // 3. Keys of other tracker tasks mentioned in the text (an MR title "HQD-650 Fix ..." names its issue).
    static const QRegularExpression issueKey(QStringLiteral(R"((?<![A-Za-z0-9_-])([A-Z][A-Z0-9_]+-\d+)(?![0-9]))"));
    for (auto it = issueKey.globalMatch(text); it.hasNext();) {
        const QString key = it.next().captured(1);
        if (byKey.contains(key)) {
            add(QVariantMap{{QStringLiteral("kind"), isMergeRequestKey(task->remoteKey()) ? QStringLiteral("link") : QStringLiteral("mention")},
                            {QStringLiteral("relation"), isMergeRequestKey(task->remoteKey()) ? tr("Task") : QString()},
                            {QStringLiteral("key"), key}}, QString());
        }
    }

    // 4. Merge / pull requests (tasks of GitLab / GitHub lists) that mention this task's key.
    if (!task->remoteKey().isEmpty() && !isMergeRequestKey(task->remoteKey())) {
        const QRegularExpression mention(QStringLiteral(R"((?<![A-Za-z0-9_-])%1(?![0-9]))").arg(QRegularExpression::escape(task->remoteKey())));
        for (const RemoteTaskRef& ref : refs) {
            if (isMergeRequestKey(ref.remoteKey) && (mention.match(ref.description).hasMatch() || mention.match(ref.details).hasMatch())) {
                add(QVariantMap{{QStringLiteral("kind"), QStringLiteral("mr")}, {QStringLiteral("key"), ref.remoteKey}}, QString());
            }
        }
    }
    return result;
}

QUrl AppController::taskBrowserUrl(int view, int proxyRow) const {
    const TaskFilterProxyModel* proxy = &proxyFor(view);
    if (proxyRow < 0 || proxyRow >= proxy->rowCount()) return QUrl();

    const QModelIndex idx = proxy->index(proxyRow, 0);
    const QString listId = proxy->data(idx, TaskStoreModel::ListIdRole).toString();
    const QString remoteKey = proxy->data(idx, TaskStoreModel::RemoteKeyRole).toString();
    const QString description = proxy->data(idx, TaskStoreModel::DescriptionRole).toString();

    return getTaskBrowserUrl(listId, remoteKey, description);
}

void AppController::openTaskInBrowser(int view, int proxyRow) {
    const QUrl url = taskBrowserUrl(view, proxyRow);
    if (!url.isValid() || url.isEmpty()) {
        m_notifications.notifyTaskEvent(tr("Go for It"), tr("No web URL available for this task."));
        return;
    }
    openUrlExternally(url);
}

void AppController::openUrlExternally(const QUrl& url) {
    if (!url.isValid() || url.isEmpty()) return;
    if (!TxtTask::isSafeUriScheme(url.scheme())) {
        m_issueTracker.setStatusMessage(tr("Refused to open unsafe URL scheme: %1").arg(url.scheme()));
        return;
    }
    const bool opened = QDesktopServices::openUrl(url);
    if (!opened) {
        QProcess::startDetached(QStringLiteral("xdg-open"), {url.toString()});
    }
    m_issueTracker.setStatusMessage(tr("Opening %1 in browser...").arg(url.toString()));
}

void AppController::followCurrentDate(const QDate& today) {
    // The proxies cache which rows pass "today"/"overdue"/"week"; pinning the date re-filters them when it changes.
    for (TaskFilterProxyModel* proxy : {&m_todoProxy, &m_doneProxy, &m_waitingProxy, &m_onHoldProxy}) {
        proxy->setReferenceDate(today);
    }
}

void AppController::checkDueReminders() {
    checkDueRemindersOn(QDate::currentDate());
}

void AppController::checkDueRemindersOn(const QDate& today) {
    TaskStoreModel* model = m_taskManager.todoModel();
    if (!model || !today.isValid()) return;

    // A new day starts a new round: overdue tasks are reminded again, and tasks reminded as
    // "due today" yesterday get their "overdue" reminder.
    if (m_dueRemindersDay != today) {
        m_notifiedDueReminders.clear();
        m_dueRemindersDay = today;
    }

    const int total = model->rowCount();
    for (int i = 0; i < total; ++i) {
        const TxtTask task = model->taskAt(i);
        if (task.isDone() || !task.dueDate().isValid()) continue;

        const bool isOverdue = task.isOverdue(today);
        if (!isOverdue && !task.isDueToday(today)) continue;
        // Keyed by due date too, so a postponed task is reminded again for its new date.
        const QString key = QStringLiteral("%1|%2|%3").arg(task.id()).arg(task.dueDate().toString(Qt::ISODate),
                                                           isOverdue ? QStringLiteral("overdue") : QStringLiteral("today"));
        if (m_notifiedDueReminders.contains(key)) continue;
        m_notifiedDueReminders.insert(key);

        if (isOverdue) {
            m_notifications.notifyTaskEvent(
                tr("Task Overdue"),
                tr("Task '%1' is overdue (was due %2)").arg(task.description(), task.dueDateString())
            );
        } else {
            m_notifications.notifyTaskEvent(
                tr("Task Due Today"),
                tr("Task '%1' is due today!").arg(task.description())
            );
        }
    }
}

void AppController::configureMiniPlayerWindow(QObject* windowObject, bool alwaysOnTop) {
    if (!windowObject) return;
    QWindow* win = qobject_cast<QWindow*>(windowObject);
    if (!win) return;

    if (win->parent()) {
        win->setParent(nullptr);
    }
    if (win->transientParent()) {
        win->setTransientParent(nullptr);
    }

    win->setFlag(Qt::WindowStaysOnTopHint, alwaysOnTop);

    if (m_desktopIntegration.kwinIntegrationAvailable()) {
        m_desktopIntegration.setKWinWindowProperties(win, alwaysOnTop);
    }
}

bool AppController::platformReportsWindowPosition(const QString& platformName) {
    return !platformName.startsWith(QStringLiteral("wayland"), Qt::CaseInsensitive);
}

bool AppController::windowPinningSupportedOn(const QString& platformName, bool kwinAvailable) {
    // X11 window managers honour Qt::WindowStaysOnTopHint; on Wayland only KWin (via its scripts) does.
    return platformReportsWindowPosition(platformName) || kwinAvailable;
}

bool AppController::windowPinningSupported() const {
    return windowPinningSupportedOn(QGuiApplication::platformName(), m_desktopIntegration.kwinIntegrationAvailable());
}

static bool isWaylandPlatform() {
    return !AppController::platformReportsWindowPosition(QGuiApplication::platformName());
}

static QList<QRect> availableScreenAreas() {
    QList<QRect> screenAreas;
    for (const QScreen* screen : QGuiApplication::screens()) {
        screenAreas.append(screen->availableGeometry());
    }
    return screenAreas;
}

void AppController::miniPlayerShown(QObject* windowObject) {
    QWindow* win = qobject_cast<QWindow*>(windowObject);
    if (!win) return;

    const std::optional<QPoint> position = DesktopIntegration::restorableWindowPosition(
        m_settings.miniPlayerPosition(), win->size(), availableScreenAreas());

    if (isWaylandPlatform()) {
        if (m_desktopIntegration.kwinIntegrationAvailable()) {
            m_desktopIntegration.startWindowTracking(QString::fromLatin1(DesktopIntegration::MiniPlayerRole), win, position);
        }
        return;
    }
    if (position && win->position() != *position) {
        win->setPosition(*position);
    }
}

void AppController::miniPlayerHidden() {
    m_desktopIntegration.stopWindowTracking(QString::fromLatin1(DesktopIntegration::MiniPlayerRole));
}

void AppController::mainWindowShown(QObject* windowObject) {
    QWindow* win = qobject_cast<QWindow*>(windowObject);
    if (!win || !isWaylandPlatform() || !m_desktopIntegration.kwinIntegrationAvailable()) return;
    const std::optional<QPoint> position = DesktopIntegration::restorableWindowPosition(
        m_settings.mainWindowPosition(), win->size(), availableScreenAreas());
    m_desktopIntegration.startWindowTracking(QString::fromLatin1(DesktopIntegration::MainWindowRole), win, position);
}

void AppController::mainWindowHidden() {
    m_desktopIntegration.stopWindowTracking(QString::fromLatin1(DesktopIntegration::MainWindowRole));
}

void AppController::persistMainWindowGeometry(QObject* windowObject) {
    QWindow* win = qobject_cast<QWindow*>(windowObject);
    if (!win) return;
    const bool knowsPosition = !isWaylandPlatform();
    m_settings.saveWindowGeometry(win->width(), win->height(), knowsPosition ? win->x() : -1, knowsPosition ? win->y() : -1);
}

void AppController::miniPlayerMoved(QObject* windowObject) {
    QWindow* win = qobject_cast<QWindow*>(windowObject);
    // On Wayland QWindow::position() is not the global position; KWin reports it instead.
    if (!win || !win->isVisible() || isWaylandPlatform()) return;
    m_settings.setMiniPlayerPosition(win->position());
}

} // namespace gofi
