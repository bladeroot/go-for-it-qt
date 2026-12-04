#pragma once

#include "TxtTask.h"
#include <QSortFilterProxyModel>
#include <optional>

namespace gofi {

class TaskFilterProxyModel : public QSortFilterProxyModel {
    Q_OBJECT
    Q_PROPERTY(QString filterQuery READ filterQuery WRITE setFilterQuery NOTIFY filterQueryChanged)
    Q_PROPERTY(QString statusFilter READ statusFilter WRITE setStatusFilter NOTIFY statusFilterChanged)
    // Only tasks of this tracker issue type (case-insensitive; empty: all). The search also takes "type:<name>".
    Q_PROPERTY(QString issueTypeFilter READ issueTypeFilter WRITE setIssueTypeFilter NOTIFY issueTypeFilterChanged)
    // Empty: every task of the source model; else only tasks whose TxtTask::statusGroup() matches.
    Q_PROPERTY(QString statusGroup READ statusGroup WRITE setStatusGroup NOTIFY statusGroupChanged)
    Q_PROPERTY(QString dueFilter READ dueFilter WRITE setDueFilter NOTIFY dueFilterChanged)
    Q_PROPERTY(int count READ rowCount NOTIFY countChanged)
    // Empty: the list's own (manual) order; else one of sortKeys(). Ties keep the manual order, and tasks
    // without a value (no key, priority, due date, type) stay at the end in both directions.
    Q_PROPERTY(QString sortKey READ sortKey WRITE setSortKey NOTIFY sortChanged)
    Q_PROPERTY(bool sortDescending READ sortDescending WRITE setSortDescending NOTIFY sortChanged)

public:
    enum class PrioConstraintType {
        Less,
        Greater,
        LessOrEqual,
        GreaterOrEqual,
        Equal,
        Between
    };

    struct PrioConstraint {
        PrioConstraintType type = PrioConstraintType::Equal;
        quint8 p1 = 0;
        quint8 p2 = 0;
    };

    explicit TaskFilterProxyModel(QObject* parent = nullptr);

    [[nodiscard]] QString filterQuery() const { return m_filterQuery; }
    void setFilterQuery(const QString& query);

    [[nodiscard]] QString statusFilter() const { return m_statusFilter; }
    void setStatusFilter(const QString& status);

    [[nodiscard]] QString issueTypeFilter() const { return m_issueTypeFilter; }
    void setIssueTypeFilter(const QString& type);

    [[nodiscard]] QString statusGroup() const { return m_statusGroup; }
    void setStatusGroup(const QString& group);

    [[nodiscard]] QString dueFilter() const { return m_dueFilter; }
    void setDueFilter(const QString& filter);

    [[nodiscard]] QDate referenceDate() const { return m_referenceDate.isValid() ? m_referenceDate : QDate::currentDate(); }
    void setReferenceDate(const QDate& date);

    // "tracker" (provider, list, then key), "key" (project, then number: HQD-9 before HQD-10), "status"
    // (workflow order), "priority", "due", "title", "type".
    static QStringList sortKeys();
    [[nodiscard]] QString sortKey() const { return m_sortKey; }
    void setSortKey(const QString& key);
    [[nodiscard]] bool sortDescending() const { return m_sortDescending; }
    void setSortDescending(bool descending);

    Q_INVOKABLE int mapToSourceRow(int proxyRow) const;
    Q_INVOKABLE int mapFromSourceRow(int sourceRow) const;

signals:
    void filterQueryChanged();
    void statusFilterChanged();
    void issueTypeFilterChanged();
    void statusGroupChanged();
    void dueFilterChanged();
    void countChanged();
    void sortChanged();

protected:
    [[nodiscard]] bool filterAcceptsRow(int sourceRow, const QModelIndex& sourceParent) const override;
    [[nodiscard]] bool lessThan(const QModelIndex& left, const QModelIndex& right) const override;

private:
    void parsePriorityConstraint(const QString& expr);
    [[nodiscard]] bool checkPriority(const TxtTask& task) const;

    QString m_filterQuery;
    QString m_statusFilter;
    QString m_issueTypeFilter;
    QString m_statusGroup;
    QString m_dueFilter;
    QDate m_referenceDate;
    QString m_sortKey;
    bool m_sortDescending = false;
    QVector<TxtPart> m_searchParts;
    std::optional<PrioConstraint> m_prioConstraint;
};

} // namespace gofi
