#include "TaskManager.h"
#include "../core/DatabaseManager.h"

namespace gofi {

TaskManager::TaskManager(QObject* parent)
    : QObject(parent)
    , m_todoStore(false, this)
    , m_doneStore(true, this)
{
    m_todoStore.setToggleDoneHandler([this](int row, const TxtTask& task) {
        return toggleTodoTaskDone(row, task);
    });
    m_doneStore.setToggleDoneHandler([this](int row, const TxtTask& task) {
        return toggleDoneTaskDone(row, task);
    });

    m_todoStore.setUpdateTaskHandler([this](int row, const TxtTask& task, unsigned fields) {
        return updateTaskInDatabase(row, task, fields);
    });
    m_doneStore.setUpdateTaskHandler([this](int row, const TxtTask& task, unsigned fields) {
        return updateTaskInDatabase(row, task, fields);
    });
    const auto appendComment = [this](int, const TxtTask& task, const QVariantMap& comment) -> std::optional<QVariantList> {
        if (task.id() < 0) return task.comments() + QVariantList{comment};
        auto stored = DatabaseManager::instance().appendTaskComment(task.id(), comment);
        if (!stored) emit errorOccurred(tr("Failed to update task in database."));
        return stored;
    };
    m_todoStore.setAppendCommentHandler(appendComment);
    m_doneStore.setAppendCommentHandler(appendComment);

    m_todoStore.setUpdateTaskTimerHandler([this](int row, const TxtTask& task) {
        return updateTaskTimerInDatabase(row, task);
    });
    m_doneStore.setUpdateTaskTimerHandler([this](int row, const TxtTask& task) {
        return updateTaskTimerInDatabase(row, task);
    });

    m_todoStore.setRemoveTaskHandler([this](int row, qint64 taskId) {
        return deleteTaskFromDatabase(false, row, taskId);
    });
    m_doneStore.setRemoveTaskHandler([this](int row, qint64 taskId) {
        return deleteTaskFromDatabase(true, row, taskId);
    });

    connect(&m_todoStore, &TaskStoreModel::tasksReordered, this, &TaskManager::onTodoTasksReordered);
    connect(&m_doneStore, &TaskStoreModel::tasksReordered, this, &TaskManager::onDoneTasksReordered);

    connect(&m_todoStore, &TaskStoreModel::taskBecameInvalid, &m_todoStore, &TaskStoreModel::removeAt);
    connect(&m_doneStore, &TaskStoreModel::taskBecameInvalid, &m_doneStore, &TaskStoreModel::removeAt);
}

void TaskManager::setActiveList(const QString& listId,
                                bool addDefaultTodosIfNew,
                                bool addCreationDates)
{
    m_listId = listId;
    m_listIds = QStringList{listId};
    m_addCreationDates = addCreationDates;
    loadFromDatabase(addDefaultTodosIfNew);
}

void TaskManager::setActiveLists(const QStringList& listIds,
                                 const QString& primaryListId,
                                 bool addCreationDates)
{
    m_listIds = listIds;
    m_listId = primaryListId.isEmpty() ? (listIds.isEmpty() ? QString() : listIds.first()) : primaryListId;
    m_addCreationDates = addCreationDates;
    loadFromDatabase(false);
}

void TaskManager::addNewTask(const QString& simpleText, bool onTop, bool addCreationDate) {
    const QString trimmed = simpleText.trimmed();
    if (trimmed.isEmpty() || m_listId.isEmpty()) {
        return;
    }
    TxtTask task = TxtTask::fromSimpleTxt(trimmed, false, addCreationDate && m_addCreationDates);
    if (!task.isValid()) {
        return;
    }

    if (onTop) {
        const qint64 newId = DatabaseManager::instance().insertTaskOnTopAndReorder(m_listId, task, m_todoStore.tasks());
        if (newId < 0) {
            emit errorOccurred(tr("Failed to save new task to SQLite database."));
            loadFromDatabase(false);
            return;
        }
        task.setId(newId);
        m_todoStore.prependTask(task);
    } else {
        int order = 0;
        for (int i = 0; i < m_todoStore.rowCount(); ++i) {
            const TxtTask t = m_todoStore.taskAt(i);
            const QString lid = !t.listId().isEmpty() ? t.listId() : m_listId;
            if (lid == m_listId) {
                ++order;
            }
        }
        const qint64 newId = DatabaseManager::instance().insertTask(m_listId, task, order);
        if (newId < 0) {
            emit errorOccurred(tr("Failed to save new task to SQLite database."));
            loadFromDatabase(false);
            return;
        }
        task.setId(newId);
        m_todoStore.appendTask(task);
    }
}

bool TaskManager::toggleTaskDone(bool fromDoneList, int sourceRow) {
    TaskStoreModel* sourceStore = fromDoneList ? &m_doneStore : &m_todoStore;
    TaskStoreModel* destStore = fromDoneList ? &m_todoStore : &m_doneStore;
    if (sourceRow < 0 || sourceRow >= sourceStore->rowCount()) {
        return false;
    }

    TxtTask task = sourceStore->taskAt(sourceRow);
    const bool willBeDone = !fromDoneList;
    task.setDone(willBeDone);
    const QString targetListId = !task.listId().isEmpty() ? task.listId() : m_listId;
    int newOrder = 0;
    for (int i = 0; i < destStore->rowCount(); ++i) {
        const TxtTask t = destStore->taskAt(i);
        const QString lid = !t.listId().isEmpty() ? t.listId() : m_listId;
        if (lid == targetListId) {
            newOrder++;
        }
    }

    QMap<QString, QVector<TxtTask>> remainingPerList;
    for (int i = 0; i < sourceStore->rowCount(); ++i) {
        if (i == sourceRow) continue;
        const TxtTask t = sourceStore->taskAt(i);
        const QString lid = !t.listId().isEmpty() ? t.listId() : m_listId;
        if (!lid.isEmpty()) {
            remainingPerList[lid].append(t);
        }
    }

    if (!DatabaseManager::instance().moveTaskDoneAndReorder(task, newOrder, remainingPerList, fromDoneList)) {
        emit errorOccurred(tr("Failed to update task status in database."));
        return false;
    }

    m_movingBetweenStores = true;
    sourceStore->removeAt(sourceRow);
    destStore->appendTask(task);
    m_movingBetweenStores = false;
    return true;
}

bool TaskManager::setTaskStatus(bool fromDoneList, int sourceRow, const QString& newStatus) {
    TaskStoreModel* store = fromDoneList ? &m_doneStore : &m_todoStore;
    if (sourceRow < 0 || sourceRow >= store->rowCount()) {
        return false;
    }

    TxtTask task = store->taskAt(sourceRow);
    const QString oldStatus = task.status();
    const QString normNewStatus = TxtTask::normalizeStatus(newStatus);
    const bool wasClosed = TxtTask::isClosedStatus(oldStatus);
    const bool willBeClosed = TxtTask::isClosedStatus(normNewStatus);

    if (wasClosed != willBeClosed) {
        task.setStatus(normNewStatus);
        TaskStoreModel* destStore = willBeClosed ? &m_doneStore : &m_todoStore;
        const QString targetListId = !task.listId().isEmpty() ? task.listId() : m_listId;
        int newOrder = 0;
        for (int i = 0; i < destStore->rowCount(); ++i) {
            const TxtTask t = destStore->taskAt(i);
            const QString lid = !t.listId().isEmpty() ? t.listId() : m_listId;
            if (lid == targetListId) {
                newOrder++;
            }
        }

        QMap<QString, QVector<TxtTask>> remainingPerList;
        for (int i = 0; i < store->rowCount(); ++i) {
            if (i == sourceRow) continue;
            const TxtTask t = store->taskAt(i);
            const QString lid = !t.listId().isEmpty() ? t.listId() : m_listId;
            if (!lid.isEmpty()) {
                remainingPerList[lid].append(t);
            }
        }

        if (!DatabaseManager::instance().moveTaskDoneAndReorder(task, newOrder, remainingPerList, wasClosed)) {
            emit errorOccurred(tr("Failed to update task status in database."));
            return false;
        }

        m_movingBetweenStores = true;
        store->removeAt(sourceRow);
        destStore->appendTask(task);
        m_movingBetweenStores = false;
        return true;
    } else {
        task.setStatus(normNewStatus);
        if (!DatabaseManager::instance().updateTaskFields(task, TaskField::Status)) {
            emit errorOccurred(tr("Failed to update task in database."));
            return false;
        }
        m_suppressStoreTaskUpdated = true;
        store->setTaskStatus(sourceRow, normNewStatus);
        m_suppressStoreTaskUpdated = false;
        return true;
    }
}

void TaskManager::clearDoneList() {
    const QStringList targetLists = !m_listIds.isEmpty() ? m_listIds : (!m_listId.isEmpty() ? QStringList{m_listId} : QStringList{QStringLiteral("__ALL__")});
    if (!DatabaseManager::instance().deleteDoneTasks(targetLists)) {
        emit errorOccurred(tr("Failed to delete completed tasks from database."));
        loadFromDatabase(false);
        return;
    }
    m_movingBetweenStores = true;
    m_doneStore.clear();
    m_movingBetweenStores = false;
}

void TaskManager::sortTasks() {
    m_todoStore.sortTasks();
    m_doneStore.sortTasks();
}

bool TaskManager::mergeFromDatabase() {
    if (m_listIds.isEmpty() && m_listId.isEmpty()) return false;
    DatabaseManager& db = DatabaseManager::instance();
    const QStringList queryIds = m_listIds.isEmpty() ? QStringList{m_listId} : m_listIds;
    const bool todoChanged = m_todoStore.mergeTasks(db.loadTasks(queryIds, false));
    const bool doneChanged = m_doneStore.mergeTasks(db.loadTasks(queryIds, true));
    return todoChanged || doneChanged;
}

void TaskManager::refresh() {
    loadFromDatabase(false);
    emit refreshed();
}

bool TaskManager::toggleTodoTaskDone(int row, const TxtTask& task) {
    if (m_movingBetweenStores) return false;
    const QString targetListId = !task.listId().isEmpty() ? task.listId() : m_listId;
    int newOrder = 0;
    for (int i = 0; i < m_doneStore.rowCount(); ++i) {
        const TxtTask t = m_doneStore.taskAt(i);
        const QString lid = !t.listId().isEmpty() ? t.listId() : m_listId;
        if (lid == targetListId) {
            newOrder++;
        }
    }

    QMap<QString, QVector<TxtTask>> remainingPerList;
    for (int i = 0; i < m_todoStore.rowCount(); ++i) {
        if (i == row) continue;
        const TxtTask t = m_todoStore.taskAt(i);
        const QString lid = !t.listId().isEmpty() ? t.listId() : m_listId;
        if (!lid.isEmpty()) {
            remainingPerList[lid].append(t);
        }
    }

    if (!DatabaseManager::instance().moveTaskDoneAndReorder(task, newOrder, remainingPerList, false)) {
        emit errorOccurred(tr("Failed to update task status in database."));
        loadFromDatabase(false);
        return false;
    }
    m_movingBetweenStores = true;
    m_todoStore.removeAt(row);
    m_doneStore.appendTask(task);
    m_movingBetweenStores = false;
    return true;
}

bool TaskManager::toggleDoneTaskDone(int row, const TxtTask& task) {
    if (m_movingBetweenStores) return false;
    const QString targetListId = !task.listId().isEmpty() ? task.listId() : m_listId;
    int newOrder = 0;
    for (int i = 0; i < m_todoStore.rowCount(); ++i) {
        const TxtTask t = m_todoStore.taskAt(i);
        const QString lid = !t.listId().isEmpty() ? t.listId() : m_listId;
        if (lid == targetListId) {
            newOrder++;
        }
    }

    QMap<QString, QVector<TxtTask>> remainingPerList;
    for (int i = 0; i < m_doneStore.rowCount(); ++i) {
        if (i == row) continue;
        const TxtTask t = m_doneStore.taskAt(i);
        const QString lid = !t.listId().isEmpty() ? t.listId() : m_listId;
        if (!lid.isEmpty()) {
            remainingPerList[lid].append(t);
        }
    }

    if (!DatabaseManager::instance().moveTaskDoneAndReorder(task, newOrder, remainingPerList, true)) {
        emit errorOccurred(tr("Failed to update task status in database."));
        loadFromDatabase(false);
        return false;
    }
    m_movingBetweenStores = true;
    m_doneStore.removeAt(row);
    m_todoStore.appendTask(task);
    m_movingBetweenStores = false;
    return true;
}

bool TaskManager::updateTaskInDatabase(int row, const TxtTask& task, unsigned fields) {
    Q_UNUSED(row)
    if (m_suppressStoreTaskUpdated) {
        return true;
    }
    if (!DatabaseManager::instance().updateTaskFields(task, fields)) {
        emit errorOccurred(tr("Failed to update task in database."));
        loadFromDatabase(false);
        return false;
    }
    return true;
}

bool TaskManager::updateTaskTimerInDatabase(int row, const TxtTask& task) {
    Q_UNUSED(row)
    if (m_suppressStoreTaskUpdated) {
        return true;
    }
    if (task.id() >= 0) {
        if (!DatabaseManager::instance().updateTaskTimer(task.id(), task.timerValue())) {
            emit errorOccurred(tr("Failed to update task timer in database."));
            return false;
        }
    }
    return true;
}

bool TaskManager::deleteTaskFromDatabase(bool isDone, int row, qint64 taskId) {
    if (m_movingBetweenStores) {
        return true;
    }
    TaskStoreModel& store = isDone ? m_doneStore : m_todoStore;
    if (row < 0 || row >= store.rowCount()) {
        return false;
    }
    const TxtTask task = store.taskAt(row);
    const QString targetListId = !task.listId().isEmpty() ? task.listId() : m_listId;

    QVector<TxtTask> remainingTasks;
    for (int i = 0; i < store.rowCount(); ++i) {
        if (i == row) continue;
        const TxtTask t = store.taskAt(i);
        const QString lid = !t.listId().isEmpty() ? t.listId() : m_listId;
        if (lid == targetListId) {
            remainingTasks.append(t);
        }
    }

    if (taskId >= 0) {
        if (!DatabaseManager::instance().deleteTaskAndReorder(taskId, targetListId, isDone, remainingTasks)) {
            emit errorOccurred(tr("Failed to delete task from database."));
            loadFromDatabase(false);
            return false;
        }
    }
    return true;
}

void TaskManager::onTodoTasksReordered() {
    updateTasksOrders(false, m_todoStore.tasks());
}

void TaskManager::onDoneTasksReordered() {
    updateTasksOrders(true, m_doneStore.tasks());
}

bool TaskManager::updateTasksOrders(bool done, const QVector<TxtTask>& tasks) {
    if (tasks.isEmpty()) return true;
    QMap<QString, QVector<TxtTask>> tasksByList;
    for (const TxtTask& t : tasks) {
        const QString lid = !t.listId().isEmpty() ? t.listId() : m_listId;
        if (!lid.isEmpty()) {
            tasksByList[lid].append(t);
        }
    }
    bool allSucceeded = true;
    for (auto it = tasksByList.cbegin(); it != tasksByList.cend(); ++it) {
        if (!DatabaseManager::instance().replaceListTasksOrders(it.key(), done, it.value())) {
            allSucceeded = false;
        }
    }
    if (!allSucceeded) {
        emit errorOccurred(tr("Failed to update tasks order in database."));
        loadFromDatabase(false);
        return false;
    }
    return true;
}

void TaskManager::loadFromDatabase(bool addDefaultsIfEmpty) {
    if (m_listIds.isEmpty() && m_listId.isEmpty()) {
        m_todoStore.clear();
        m_doneStore.clear();
        return;
    }

    DatabaseManager& db = DatabaseManager::instance();
    if (m_listIds.size() == 1 && !m_listId.isEmpty() && addDefaultsIfEmpty && !db.isOnboardingCompleted(m_listId) && db.countAllTasksInList(m_listId) == 0) {
        const QStringList defaults = {
            QStringLiteral("Choose a task from the list or add a new one @GoForIt"),
            QStringLiteral("Switch to the Timer tab and start working +Productivity duration:25m"),
            QStringLiteral("(A) Mark completed tasks as done @GoForIt")
        };
        if (!db.beginTransaction()) {
            emit errorOccurred(tr("Failed to start database transaction for initial tasks."));
        } else {
            bool allOk = true;
            for (int i = 0; i < defaults.size(); ++i) {
                TxtTask t = TxtTask::fromSimpleTxt(defaults.at(i), false, m_addCreationDates);
                if (db.insertTask(m_listId, t, i) < 0) {
                    allOk = false;
                    break;
                }
            }
            if (allOk) {
                if (!db.commitTransaction()) {
                    db.rollbackTransaction();
                    emit errorOccurred(tr("Failed to commit initial tasks transaction."));
                } else {
                    db.setOnboardingCompleted(m_listId);
                }
            } else {
                db.rollbackTransaction();
                emit errorOccurred(tr("Failed to save initial tasks to database."));
            }
        }
    } else if (!m_listId.isEmpty() && !db.isOnboardingCompleted(m_listId) && db.countAllTasksInList(m_listId) > 0) {
        db.setOnboardingCompleted(m_listId);
    }

    const QStringList queryIds = m_listIds.isEmpty() ? QStringList{m_listId} : m_listIds;
    m_todoStore.setTasks(db.loadTasks(queryIds, false));
    m_doneStore.setTasks(db.loadTasks(queryIds, true));
}

} // namespace gofi
