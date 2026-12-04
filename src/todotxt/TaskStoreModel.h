#pragma once

#include "TxtTask.h"
#include <QAbstractListModel>
#include <QVector>
#include <functional>
#include <optional>

namespace gofi {

class TaskStoreModel : public QAbstractListModel {
    Q_OBJECT
    Q_PROPERTY(int count READ rowCount NOTIFY countChanged)
    Q_PROPERTY(bool doneByDefault READ doneByDefault CONSTANT)
    Q_PROPERTY(int unviewedTodoCount READ unviewedTodoCount NOTIFY unviewedTodoCountChanged)
    Q_PROPERTY(int totalTodoCount READ totalTodoCount NOTIFY totalTodoCountChanged)

public:
    enum Roles {
        IdRole = Qt::UserRole + 1,
        DescriptionRole,
        SimpleTextRole,
        DoneRole,
        StatusRole,
        PriorityRole,
        PriorityStringRole,
        TimerValueRole,
        DurationRole,
        TokensRole,
        RichTextRole,
        CreationDateRole,
        CompletionDateRole,
        RemoteKeyRole,
        DetailsRole,
        CommentsRole,
        LinksRole,
        IssueTypeRole,
        IsViewedRole,
        ListIdRole,
        ListNameRole,
        ListProviderRole,
        DueDateRole,
        DueDateStringRole,
        IsOverdueRole,
        IsDueTodayRole,
        IsDueThisWeekRole
    };

    explicit TaskStoreModel(bool doneByDefault = false, QObject* parent = nullptr);

    [[nodiscard]] bool doneByDefault() const noexcept { return m_doneByDefault; }

    [[nodiscard]] int rowCount(const QModelIndex& parent = QModelIndex()) const override;
    [[nodiscard]] QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    bool setData(const QModelIndex& index, const QVariant& value, int role = Qt::EditRole) override;
    [[nodiscard]] QHash<int, QByteArray> roleNames() const override;

    void appendTask(const TxtTask& task);
    void prependTask(const TxtTask& task);
    void setTasks(QVector<TxtTask> tasks);
    // Like setTasks, but when the same tasks come in the same order only the changed rows are updated
    // (no model reset: views keep their scroll position and editors). Returns true if anything changed.
    bool mergeTasks(QVector<TxtTask> tasks);
    void clear();
    void sortTasks();

    using ToggleDoneHandler = std::function<bool(int row, const TxtTask& task)>;
    // `fields`: TaskField flags of what changed.
    using UpdateTaskHandler = std::function<bool(int row, const TxtTask& task, unsigned fields)>;
    // Stores a new comment and returns the task's comments as stored (other processes may have added some).
    using AppendCommentHandler = std::function<std::optional<QVariantList>(int row, const TxtTask& task, const QVariantMap& comment)>;
    using UpdateTaskTimerHandler = std::function<bool(int row, const TxtTask& task)>;
    using RemoveTaskHandler = std::function<bool(int row, qint64 taskId)>;

    void setToggleDoneHandler(ToggleDoneHandler handler) { m_toggleDoneHandler = std::move(handler); }
    void setUpdateTaskHandler(UpdateTaskHandler handler) { m_updateTaskHandler = std::move(handler); }
    void setAppendCommentHandler(AppendCommentHandler handler) { m_appendCommentHandler = std::move(handler); }
    void setUpdateTaskTimerHandler(UpdateTaskTimerHandler handler) { m_updateTaskTimerHandler = std::move(handler); }
    void setRemoveTaskHandler(RemoveTaskHandler handler) { m_removeTaskHandler = std::move(handler); }

    Q_INVOKABLE bool removeAt(int row);
    Q_INVOKABLE void moveItem(int fromRow, int toRow);
    Q_INVOKABLE bool updateTaskText(int row, const QString& simpleText);
    Q_INVOKABLE bool setTaskStatus(int row, const QString& newStatus);
    Q_INVOKABLE bool updateTaskDetails(int row, const QString& details);
    Q_INVOKABLE bool appendTaskComment(int row, const QString& author, const QString& commentBody);

    [[nodiscard]] const QVector<TxtTask>& tasks() const noexcept { return m_tasks; }
    [[nodiscard]] TxtTask taskAt(int row) const;
    bool setTaskTimerValue(int row, quint32 seconds);
    [[nodiscard]] int unviewedTodoCount() const;
    [[nodiscard]] int totalTodoCount() const;
    Q_INVOKABLE bool markTaskViewed(int row);

signals:
    void countChanged();
    void unviewedTodoCountChanged();
    void totalTodoCountChanged();
    void taskDataChanged();
    void taskUpdated(int row, gofi::TxtTask task);
    void taskRemoved(qint64 taskId);
    void tasksReordered();
    void taskDoneToggled(gofi::TxtTask task);
    void taskBecameInvalid(int row);

private:
    QVector<TxtTask> m_tasks;
    bool m_doneByDefault = false;
    ToggleDoneHandler m_toggleDoneHandler;
    UpdateTaskHandler m_updateTaskHandler;
    AppendCommentHandler m_appendCommentHandler;
    UpdateTaskTimerHandler m_updateTaskTimerHandler;
    RemoveTaskHandler m_removeTaskHandler;
};

} // namespace gofi
