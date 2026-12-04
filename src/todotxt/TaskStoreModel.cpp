#include "TaskStoreModel.h"
#include <QDateTime>
#include <QVariantMap>
#include <algorithm>

namespace gofi {

TaskStoreModel::TaskStoreModel(bool doneByDefault, QObject* parent)
    : QAbstractListModel(parent)
    , m_doneByDefault(doneByDefault)
{
}

int TaskStoreModel::rowCount(const QModelIndex& parent) const {
    if (parent.isValid()) {
        return 0;
    }
    return static_cast<int>(m_tasks.size());
}

QVariant TaskStoreModel::data(const QModelIndex& index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= m_tasks.size()) {
        return {};
    }
    const TxtTask& t = m_tasks.at(index.row());
    switch (role) {
    case IdRole:
        return t.id();
    case Qt::DisplayRole:
    case DescriptionRole:
        return t.description();
    case SimpleTextRole:
        return t.toSimpleTxt();
    case DoneRole:
        return t.isDone();
    case StatusRole:
        return t.status();
    case PriorityRole:
        return t.priority();
    case PriorityStringRole:
        return t.priorityString();
    case TimerValueRole:
        return t.timerValue();
    case DurationRole:
        return t.duration();
    case TokensRole:
        return t.tokensVariantList();
    case RichTextRole:
        return t.richText();
    case CreationDateRole:
        return t.creationDate().toString(Qt::ISODate);
    case CompletionDateRole:
        return t.completionDate().toString(Qt::ISODate);
    case RemoteKeyRole:
        return t.remoteKey();
    case DetailsRole:
        return t.details();
    case CommentsRole:
        return t.comments();
    case LinksRole:
        return t.links();
    case IssueTypeRole:
        return t.issueType();
    case IsViewedRole:
        return t.isViewed();
    case ListIdRole:
        return t.listId();
    case ListNameRole:
        return t.listName();
    case ListProviderRole:
        return t.listProvider();
    case DueDateRole:
    case DueDateStringRole:
        return t.dueDateString();
    case IsOverdueRole:
        return t.isOverdue();
    case IsDueTodayRole:
        return t.isDueToday();
    case IsDueThisWeekRole:
        return t.isDueThisWeek();
    default:
        return {};
    }
}

bool TaskStoreModel::setData(const QModelIndex& index, const QVariant& value, int role) {
    if (!index.isValid() || index.row() < 0 || index.row() >= m_tasks.size()) {
        return false;
    }
    TxtTask& t = m_tasks[index.row()];
    switch (role) {
    case DoneRole: {
        const bool newDone = value.toBool();
        if (t.isDone() == newDone) return false;
        TxtTask updatedTask = t;
        updatedTask.setDone(newDone);
        if (m_toggleDoneHandler) {
            if (!m_toggleDoneHandler(index.row(), updatedTask)) {
                return false;
            }
        } else {
            t.setDone(newDone);
        }
        emit taskDoneToggled(updatedTask);
        return true;
    }
    case StatusRole: {
        const QString newStatus = value.toString().trimmed().toLower();
        if (newStatus.isEmpty() || t.status() == newStatus) return false;
        const bool oldDone = t.isDone();
        const bool willBeDone = TxtTask::isClosedStatus(newStatus);
        if (oldDone != willBeDone) {
            TxtTask updatedTask = t;
            updatedTask.setStatus(newStatus);
            if (m_toggleDoneHandler) {
                if (!m_toggleDoneHandler(index.row(), updatedTask)) {
                    return false;
                }
            } else {
                t.setStatus(newStatus);
            }
            emit taskDoneToggled(updatedTask);
            return true;
        } else {
            TxtTask updatedTask = t;
            updatedTask.setStatus(newStatus);
            if (m_updateTaskHandler && !m_updateTaskHandler(index.row(), updatedTask, TaskField::Status)) {
                return false;
            }
            t.setStatus(newStatus);
            emit dataChanged(index, index, {DoneRole, StatusRole, CompletionDateRole});
            emit taskUpdated(index.row(), t);
            emit taskDataChanged();
            emit unviewedTodoCountChanged();
            emit totalTodoCountChanged();
            return true;
        }
    }
    case IsViewedRole: {
        const bool v = value.toBool();
        if (t.isViewed() == v) return false;
        TxtTask updated = t;
        updated.setViewed(v);
        if (m_updateTaskHandler && !m_updateTaskHandler(index.row(), updated, TaskField::Viewed)) {
            return false;
        }
        t.setViewed(v);
        emit dataChanged(index, index, {IsViewedRole});
        emit taskUpdated(index.row(), t);
        emit taskDataChanged();
        emit unviewedTodoCountChanged();
        return true;
    }
    case SimpleTextRole:
    case DescriptionRole: {
        TxtTask updated = t;
        updated.updateFromSimpleTxt(value.toString());
        if (!updated.isValid()) {
            emit taskBecameInvalid(index.row());
            return true;
        }
        if (m_updateTaskHandler && !m_updateTaskHandler(index.row(), updated, TaskField::Text)) {
            return false;
        }
        t = updated;
        emit dataChanged(index, index, {DescriptionRole, SimpleTextRole, PriorityRole, PriorityStringRole, DurationRole, TokensRole, RichTextRole, DueDateRole, DueDateStringRole, IsOverdueRole, IsDueTodayRole, IsDueThisWeekRole});
        emit taskUpdated(index.row(), t);
        emit taskDataChanged();
        return true;
    }
    case TimerValueRole: {
        const quint32 sec = value.toUInt();
        if (t.timerValue() == sec) return false;
        TxtTask updated = t;
        updated.setTimerValue(sec);
        if (m_updateTaskTimerHandler) {
            if (!m_updateTaskTimerHandler(index.row(), updated)) {
                return false;
            }
        } else if (m_updateTaskHandler && !m_updateTaskHandler(index.row(), updated, TaskField::All)) {
            return false;
        }
        t.setTimerValue(sec);
        emit dataChanged(index, index, {TimerValueRole});
        emit taskUpdated(index.row(), t);
        emit taskDataChanged();
        return true;
    }
    case DetailsRole: {
        const QString d = value.toString();
        if (t.details() == d) return false;
        TxtTask updated = t;
        updated.setDetails(d);
        if (m_updateTaskHandler && !m_updateTaskHandler(index.row(), updated, TaskField::Details)) {
            return false;
        }
        t.setDetails(d);
        emit dataChanged(index, index, {DetailsRole});
        emit taskUpdated(index.row(), t);
        emit taskDataChanged();
        return true;
    }
    case PriorityRole: {
        const quint8 prio = static_cast<quint8>(value.toUInt());
        if (t.priority() == prio) return false;
        TxtTask updated = t;
        updated.setPriority(prio);
        if (m_updateTaskHandler && !m_updateTaskHandler(index.row(), updated, TaskField::Priority)) {
            return false;
        }
        t.setPriority(prio);
        emit dataChanged(index, index, {PriorityRole, PriorityStringRole, SimpleTextRole});
        emit taskUpdated(index.row(), t);
        emit taskDataChanged();
        return true;
    }
    default:
        return false;
    }
}

QHash<int, QByteArray> TaskStoreModel::roleNames() const {
    return {
        {IdRole, "taskId"},
        {DescriptionRole, "description"},
        {SimpleTextRole, "simpleText"},
        {DoneRole, "done"},
        {StatusRole, "taskStatus"},
        {PriorityRole, "priority"},
        {PriorityStringRole, "priorityString"},
        {TimerValueRole, "timerValue"},
        {DurationRole, "duration"},
        {TokensRole, "tokens"},
        {RichTextRole, "richText"},
        {CreationDateRole, "creationDate"},
        {CompletionDateRole, "completionDate"},
        {RemoteKeyRole, "remoteKey"},
        {DetailsRole, "details"},
        {CommentsRole, "comments"},
        {LinksRole, "links"},
        {IssueTypeRole, "issueType"},
        {IsViewedRole, "isViewed"},
        {ListIdRole, "listId"},
        {ListNameRole, "listName"},
        {ListProviderRole, "listProvider"},
        {DueDateRole, "dueDate"},
        {DueDateStringRole, "dueDateString"},
        {IsOverdueRole, "isOverdue"},
        {IsDueTodayRole, "isDueToday"},
        {IsDueThisWeekRole, "isDueThisWeek"}
    };
}

void TaskStoreModel::appendTask(const TxtTask& task) {
    const int pos = static_cast<int>(m_tasks.size());
    beginInsertRows(QModelIndex(), pos, pos);
    m_tasks.append(task);
    endInsertRows();
    emit countChanged();
    emit taskDataChanged();
    emit unviewedTodoCountChanged();
    emit totalTodoCountChanged();
}

void TaskStoreModel::prependTask(const TxtTask& task) {
    beginInsertRows(QModelIndex(), 0, 0);
    m_tasks.prepend(task);
    endInsertRows();
    emit countChanged();
    emit taskDataChanged();
    emit unviewedTodoCountChanged();
    emit totalTodoCountChanged();
}

void TaskStoreModel::setTasks(QVector<TxtTask> tasks) {
    beginResetModel();
    m_tasks = std::move(tasks);
    endResetModel();
    emit countChanged();
    emit unviewedTodoCountChanged();
    emit totalTodoCountChanged();
}

static bool sameTaskContent(const TxtTask& a, const TxtTask& b) {
    return a.id() == b.id() && a.description() == b.description() && a.status() == b.status()
        && a.isDone() == b.isDone() && a.priority() == b.priority() && a.timerValue() == b.timerValue()
        && a.duration() == b.duration() && a.details() == b.details() && a.comments() == b.comments()
        && a.isViewed() == b.isViewed() && a.remoteKey() == b.remoteKey() && a.listName() == b.listName()
        && a.links() == b.links() && a.issueType() == b.issueType();
}

bool TaskStoreModel::mergeTasks(QVector<TxtTask> tasks) {
    bool sameRows = tasks.size() == m_tasks.size();
    for (int i = 0; sameRows && i < tasks.size(); ++i) {
        sameRows = tasks.at(i).id() == m_tasks.at(i).id();
    }
    if (!sameRows) {
        setTasks(std::move(tasks));
        emit taskDataChanged();
        return true;
    }
    bool changed = false;
    for (int i = 0; i < tasks.size(); ++i) {
        if (sameTaskContent(tasks.at(i), m_tasks.at(i))) continue;
        m_tasks[i] = tasks.at(i);
        emit dataChanged(index(i, 0), index(i, 0));
        emit taskUpdated(i, m_tasks[i]);
        changed = true;
    }
    if (changed) {
        emit taskDataChanged();
        emit unviewedTodoCountChanged();
        emit totalTodoCountChanged();
    }
    return changed;
}

void TaskStoreModel::clear() {
    if (m_tasks.isEmpty()) return;
    beginResetModel();
    m_tasks.clear();
    endResetModel();
    emit countChanged();
    emit taskDataChanged();
    emit unviewedTodoCountChanged();
    emit totalTodoCountChanged();
}

void TaskStoreModel::sortTasks() {
    if (m_tasks.size() <= 1) return;
    beginResetModel();
    std::stable_sort(m_tasks.begin(), m_tasks.end(), [](const TxtTask& a, const TxtTask& b) {
        return a.compare(b) < 0;
    });
    endResetModel();
    emit tasksReordered();
    emit taskDataChanged();
}

bool TaskStoreModel::removeAt(int row) {
    if (row < 0 || row >= m_tasks.size()) return false;
    const qint64 removedId = m_tasks.at(row).id();
    if (m_removeTaskHandler) {
        if (!m_removeTaskHandler(row, removedId)) {
            return false;
        }
    }
    beginRemoveRows(QModelIndex(), row, row);
    m_tasks.removeAt(row);
    endRemoveRows();
    emit countChanged();
    if (removedId >= 0) {
        emit taskRemoved(removedId);
    }
    emit taskDataChanged();
    emit unviewedTodoCountChanged();
    emit totalTodoCountChanged();
    return true;
}

void TaskStoreModel::moveItem(int fromRow, int toRow) {
    if (fromRow < 0 || fromRow >= m_tasks.size() || toRow < 0 || toRow >= m_tasks.size() || fromRow == toRow) {
        return;
    }
    const int dest = (toRow > fromRow) ? (toRow + 1) : toRow;
    if (!beginMoveRows(QModelIndex(), fromRow, fromRow, QModelIndex(), dest)) {
        return;
    }
    m_tasks.move(fromRow, toRow);
    endMoveRows();
    emit tasksReordered();
    emit taskDataChanged();
}

bool TaskStoreModel::updateTaskText(int row, const QString& simpleText) {
    return setData(index(row, 0), simpleText, SimpleTextRole);
}

bool TaskStoreModel::setTaskStatus(int row, const QString& newStatus) {
    return setData(index(row, 0), newStatus, StatusRole);
}

bool TaskStoreModel::updateTaskDetails(int row, const QString& details) {
    return setData(index(row, 0), details, DetailsRole);
}

bool TaskStoreModel::appendTaskComment(int row, const QString& author, const QString& commentBody) {
    if (row < 0 || row >= m_tasks.size() || commentBody.trimmed().isEmpty()) {
        return false;
    }
    TxtTask updated = m_tasks[row];
    QVariantList comments = updated.comments();
    comments.append(QVariantMap{
        {QStringLiteral("author"), author.trimmed().isEmpty() ? QStringLiteral("Me") : author.trimmed()},
        {QStringLiteral("created"), QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm"))},
        {QStringLiteral("body"), commentBody.trimmed()}
    });
    if (m_appendCommentHandler) {
        const auto stored = m_appendCommentHandler(row, updated, comments.last().toMap());
        if (!stored) {
            return false;
        }
        comments = *stored;
    }
    updated.setComments(comments);

    m_tasks[row] = updated;
    const QModelIndex idx = index(row, 0);
    emit dataChanged(idx, idx, {CommentsRole});
    emit taskUpdated(row, m_tasks[row]);
    emit taskDataChanged();
    return true;
}

TxtTask TaskStoreModel::taskAt(int row) const {
    if (row < 0 || row >= m_tasks.size()) {
        return {};
    }
    return m_tasks.at(row);
}

bool TaskStoreModel::setTaskTimerValue(int row, quint32 seconds) {
    return setData(index(row, 0), seconds, TimerValueRole);
}

int TaskStoreModel::unviewedTodoCount() const {
    int count = 0;
    for (const auto& t : m_tasks) {
        if (!t.isDone() && (t.status() == QStringLiteral("todo") || t.status().isEmpty()) && !t.isViewed()) {
            ++count;
        }
    }
    return count;
}

int TaskStoreModel::totalTodoCount() const {
    int count = 0;
    for (const auto& t : m_tasks) {
        if (!t.isDone() && (t.status() == QStringLiteral("todo") || t.status().isEmpty())) {
            ++count;
        }
    }
    return count;
}

bool TaskStoreModel::markTaskViewed(int row) {
    if (row < 0 || row >= m_tasks.size()) return false;
    if (m_tasks.at(row).isViewed()) return true;
    return setData(index(row, 0), true, IsViewedRole);
}

} // namespace gofi
