#include "TaskFilterProxyModel.h"
#include "TaskStoreModel.h"

#include <QRegularExpression>

namespace gofi {

TaskFilterProxyModel::TaskFilterProxyModel(QObject* parent)
    : QSortFilterProxyModel(parent)
{
    connect(this, &QAbstractItemModel::rowsInserted, this, &TaskFilterProxyModel::countChanged);
    connect(this, &QAbstractItemModel::rowsRemoved, this, &TaskFilterProxyModel::countChanged);
    connect(this, &QAbstractItemModel::modelReset, this, &TaskFilterProxyModel::countChanged);
    connect(this, &QAbstractItemModel::layoutChanged, this, &TaskFilterProxyModel::countChanged);
}

namespace {

// "HQD-650" -> ("hqd-", 650), "GL#group/proj#12" -> ("gl#group/proj#", 12); no trailing number: (key, -1).
std::pair<QString, qint64> splitKey(const QString& key) {
    static const QRegularExpression trailingNumber(QStringLiteral("^(.*?)(\\d+)$"));
    const QRegularExpressionMatch m = trailingNumber.match(key);
    if (!m.hasMatch()) return {key.toLower(), -1};
    bool ok = false;
    const qint64 number = m.captured(2).toLongLong(&ok);
    return {m.captured(1).toLower(), ok ? number : -1};
}

int compareKeys(const QString& a, const QString& b) {
    const auto [prefixA, numberA] = splitKey(a);
    const auto [prefixB, numberB] = splitKey(b);
    if (const int c = prefixA.localeAwareCompare(prefixB); c != 0) return c;
    if (numberA != numberB) return numberA < numberB ? -1 : 1;
    return 0;
}

int statusRank(const QString& status) {
    static const QStringList order = {
        QStringLiteral("todo"), QStringLiteral("in_progress"), QStringLiteral("review"), QStringLiteral("waiting"),
        QStringLiteral("blocked"), QStringLiteral("paused"), QStringLiteral("done"), QStringLiteral("canceled")};
    const qsizetype i = order.indexOf(status);
    return i < 0 ? int(order.size()) : int(i);
}

QString titleOf(const TxtTask& task) {
    QString title = task.description();
    if (!task.remoteKey().isEmpty() && title.startsWith(task.remoteKey())) title = title.mid(task.remoteKey().size());
    title = title.trimmed();
    if (title.startsWith(QLatin1String("[MR]"))) title = title.mid(4).trimmed();  // merge request marker
    return title.toLower();
}

template <typename T>
int threeWay(const T& a, const T& b) {
    return a < b ? -1 : (b < a ? 1 : 0);
}

} // namespace

QStringList TaskFilterProxyModel::sortKeys() {
    return {QStringLiteral("tracker"), QStringLiteral("key"), QStringLiteral("status"), QStringLiteral("priority"),
            QStringLiteral("due"), QStringLiteral("title"), QStringLiteral("type")};
}

void TaskFilterProxyModel::setSortKey(const QString& key) {
    QString norm = key.trimmed().toLower();
    if (!sortKeys().contains(norm)) norm.clear();
    if (m_sortKey == norm) return;
    m_sortKey = norm;
    if (m_sortKey.isEmpty()) {
        sort(-1);  // back to the source (manual) order
    } else {
        invalidate();
        sort(0, Qt::AscendingOrder);  // the direction is applied in lessThan, so empty values stay last
    }
    emit sortChanged();
}

void TaskFilterProxyModel::setSortDescending(bool descending) {
    if (m_sortDescending == descending) return;
    m_sortDescending = descending;
    if (!m_sortKey.isEmpty()) {
        invalidate();
        sort(0, Qt::AscendingOrder);
    }
    emit sortChanged();
}

bool TaskFilterProxyModel::lessThan(const QModelIndex& left, const QModelIndex& right) const {
    const auto* store = qobject_cast<const TaskStoreModel*>(sourceModel());
    if (!store || m_sortKey.isEmpty()) return left.row() < right.row();
    const TxtTask a = store->taskAt(left.row());
    const TxtTask b = store->taskAt(right.row());

    bool missingA = false;
    bool missingB = false;
    int c = 0;
    if (m_sortKey == QLatin1String("tracker")) {
        const auto isLocal = [](const TxtTask& t) {  // local lists after the trackers
            return t.listProvider() == QLatin1String("SQLite") || t.listProvider() == QLatin1String("Todo.txt")
                || t.listProvider().isEmpty();
        };
        c = threeWay(isLocal(a), isLocal(b));
        if (c == 0) c = a.listProvider().toLower().localeAwareCompare(b.listProvider().toLower());
        if (c == 0) c = a.listName().toLower().localeAwareCompare(b.listName().toLower());
        missingA = a.remoteKey().isEmpty();
        missingB = b.remoteKey().isEmpty();
        if (c == 0 && missingA == missingB && !missingA) c = compareKeys(a.remoteKey(), b.remoteKey());
        if (c != 0) missingA = missingB = false;  // other trackers / lists: just ordered, not "missing"
    } else if (m_sortKey == QLatin1String("key")) {
        missingA = a.remoteKey().isEmpty();
        missingB = b.remoteKey().isEmpty();
        c = compareKeys(a.remoteKey(), b.remoteKey());
    } else if (m_sortKey == QLatin1String("status")) {
        c = threeWay(statusRank(a.status()), statusRank(b.status()));
        if (c == 0) c = a.status().localeAwareCompare(b.status());
    } else if (m_sortKey == QLatin1String("priority")) {
        missingA = a.priority() == TxtTask::NoPriority;
        missingB = b.priority() == TxtTask::NoPriority;
        c = threeWay(a.priority(), b.priority());
    } else if (m_sortKey == QLatin1String("due")) {
        missingA = !a.dueDate().isValid();
        missingB = !b.dueDate().isValid();
        c = threeWay(a.dueDate(), b.dueDate());
    } else if (m_sortKey == QLatin1String("title")) {
        c = titleOf(a).localeAwareCompare(titleOf(b));
    } else if (m_sortKey == QLatin1String("type")) {
        missingA = a.issueType().isEmpty();
        missingB = b.issueType().isEmpty();
        c = a.issueType().toLower().localeAwareCompare(b.issueType().toLower());
    }
    if (missingA != missingB) return missingB;  // tasks without a value go last in both directions
    if (missingA) c = 0;
    if (c == 0) return left.row() < right.row();  // ties keep the manual order
    return m_sortDescending ? c > 0 : c < 0;
}

void TaskFilterProxyModel::setStatusFilter(const QString& status) {
    const QString norm = status.trimmed().toLower();
    if (m_statusFilter == norm) return;
    #if QT_VERSION >= QT_VERSION_CHECK(6, 9, 0)
    beginFilterChange();
    #endif
    m_statusFilter = norm;
    #if QT_VERSION >= QT_VERSION_CHECK(6, 9, 0)
    endFilterChange(QSortFilterProxyModel::Direction::Rows);
    #else
    invalidateFilter();
    #endif
    emit statusFilterChanged();
    emit countChanged();
}

void TaskFilterProxyModel::setIssueTypeFilter(const QString& type) {
    const QString norm = type.trimmed().toLower();
    if (m_issueTypeFilter == norm) return;
    #if QT_VERSION >= QT_VERSION_CHECK(6, 9, 0)
    beginFilterChange();
    #endif
    m_issueTypeFilter = norm;
    #if QT_VERSION >= QT_VERSION_CHECK(6, 9, 0)
    endFilterChange(QSortFilterProxyModel::Direction::Rows);
    #else
    invalidateFilter();
    #endif
    emit issueTypeFilterChanged();
    emit countChanged();
}

void TaskFilterProxyModel::setStatusGroup(const QString& group) {
    const QString norm = group.trimmed().toLower();
    if (m_statusGroup == norm) return;
    #if QT_VERSION >= QT_VERSION_CHECK(6, 9, 0)
    beginFilterChange();
    #endif
    m_statusGroup = norm;
    #if QT_VERSION >= QT_VERSION_CHECK(6, 9, 0)
    endFilterChange(QSortFilterProxyModel::Direction::Rows);
    #else
    invalidateFilter();
    #endif
    emit statusGroupChanged();
    emit countChanged();
}

void TaskFilterProxyModel::setDueFilter(const QString& filter) {
    const QString norm = filter.trimmed().toLower();
    if (m_dueFilter == norm) return;
    #if QT_VERSION >= QT_VERSION_CHECK(6, 9, 0)
    beginFilterChange();
    #endif
    m_dueFilter = norm;
    #if QT_VERSION >= QT_VERSION_CHECK(6, 9, 0)
    endFilterChange(QSortFilterProxyModel::Direction::Rows);
    #else
    invalidateFilter();
    #endif
    emit dueFilterChanged();
    emit countChanged();
}

void TaskFilterProxyModel::setReferenceDate(const QDate& date) {
    if (m_referenceDate == date) return;
    #if QT_VERSION >= QT_VERSION_CHECK(6, 9, 0)
    beginFilterChange();
    #endif
    m_referenceDate = date;
    #if QT_VERSION >= QT_VERSION_CHECK(6, 9, 0)
    endFilterChange(QSortFilterProxyModel::Direction::Rows);
    #else
    invalidateFilter();
    #endif
    emit countChanged();
}

void TaskFilterProxyModel::setFilterQuery(const QString& query) {
    if (m_filterQuery == query) {
        return;
    }
    m_filterQuery = query;

    const QStringList tokens = query.toLower().split(QLatin1Char(' '), Qt::SkipEmptyParts);
#if QT_VERSION >= QT_VERSION_CHECK(6, 9, 0)
    beginFilterChange();
#endif
    m_searchParts.clear();
    m_prioConstraint.reset();

    for (const QString& token : tokens) {
        if (token.startsWith(QStringLiteral("project:")) && token.size() > 8) {
            m_searchParts.append({TxtPartType::Project, token.mid(8), {}});
        } else if (token.startsWith(QStringLiteral("context:")) && token.size() > 8) {
            m_searchParts.append({TxtPartType::Context, token.mid(8), {}});
        } else if (token.startsWith(QStringLiteral("priority:")) && token.size() > 9) {
            parsePriorityConstraint(token.mid(9));
        } else if (token.startsWith(QLatin1Char('+')) && token.size() > 1) {
            m_searchParts.append({TxtPartType::Project, token.mid(1), {}});
        } else if (token.startsWith(QLatin1Char('@')) && token.size() > 1) {
            m_searchParts.append({TxtPartType::Context, token.mid(1), {}});
        } else {
            const int colonIdx = token.indexOf(QLatin1Char(':'));
            if (colonIdx > 0 && colonIdx + 1 < token.size()) {
                m_searchParts.append({TxtPartType::Tag, token.mid(colonIdx + 1), token.left(colonIdx)});
            } else {
                m_searchParts.append({TxtPartType::Word, token, {}});
            }
        }
    }

#if QT_VERSION >= QT_VERSION_CHECK(6, 9, 0)
    endFilterChange(QSortFilterProxyModel::Direction::Rows);
#else
    invalidateFilter();
#endif
    emit filterQueryChanged();
    emit countChanged();
}

void TaskFilterProxyModel::parsePriorityConstraint(const QString& expr) {
    if (expr.isEmpty()) return;
    int offset = 0;
    PrioConstraintType pcType = PrioConstraintType::Equal;
    if (expr.startsWith(QStringLiteral(">="))) {
        pcType = PrioConstraintType::GreaterOrEqual;
        offset = 2;
    } else if (expr.startsWith(QLatin1Char('>'))) {
        pcType = PrioConstraintType::Greater;
        offset = 1;
    } else if (expr.startsWith(QStringLiteral("<="))) {
        pcType = PrioConstraintType::LessOrEqual;
        offset = 2;
    } else if (expr.startsWith(QLatin1Char('<'))) {
        pcType = PrioConstraintType::Less;
        offset = 1;
    }

    const QString rem = expr.mid(offset);
    if (rem.isEmpty() || rem.at(0) < QLatin1Char('a') || rem.at(0) > QLatin1Char('z')) {
        return;
    }
    const quint8 prio1 = static_cast<quint8>(rem.at(0).unicode() - 'a');
    if (rem.size() == 1) {
        m_prioConstraint = PrioConstraint{pcType, prio1, prio1};
    } else if (pcType == PrioConstraintType::Equal && rem.size() == 3 && rem.at(1) == QLatin1Char('-')) {
        if (rem.at(2) >= QLatin1Char('a') && rem.at(2) <= QLatin1Char('z')) {
            const quint8 prio2 = static_cast<quint8>(rem.at(2).unicode() - 'a');
            m_prioConstraint = PrioConstraint{
                PrioConstraintType::Between,
                qMax(prio1, prio2),
                qMin(prio1, prio2)
            };
        }
    }
}

bool TaskFilterProxyModel::checkPriority(const TxtTask& task) const {
    if (!m_prioConstraint.has_value()) {
        return true;
    }
    if (task.priority() >= TxtTask::NoPriority) {
        return false;
    }
    const PrioConstraint& c = *m_prioConstraint;
    switch (c.type) {
    case PrioConstraintType::Less:
        return task.priority() > c.p1;
    case PrioConstraintType::Greater:
        return task.priority() < c.p1;
    case PrioConstraintType::LessOrEqual:
        return task.priority() >= c.p1;
    case PrioConstraintType::GreaterOrEqual:
        return task.priority() <= c.p1;
    case PrioConstraintType::Between:
        return task.priority() <= c.p1 && task.priority() >= c.p2;
    case PrioConstraintType::Equal:
    default:
        return task.priority() == c.p1;
    }
}

int TaskFilterProxyModel::mapToSourceRow(int proxyRow) const {
    const QModelIndex proxyIdx = index(proxyRow, 0);
    if (!proxyIdx.isValid()) return -1;
    return mapToSource(proxyIdx).row();
}

int TaskFilterProxyModel::mapFromSourceRow(int sourceRow) const {
    if (!sourceModel()) return -1;
    const QModelIndex srcIdx = sourceModel()->index(sourceRow, 0);
    if (!srcIdx.isValid()) return -1;
    return mapFromSource(srcIdx).row();
}

bool TaskFilterProxyModel::filterAcceptsRow(int sourceRow, const QModelIndex& sourceParent) const {
    Q_UNUSED(sourceParent)
    const auto* store = qobject_cast<const TaskStoreModel*>(sourceModel());
    if (!store) {
        return true;
    }

    const TxtTask task = store->taskAt(sourceRow);
    if (!m_statusGroup.isEmpty() && TxtTask::statusGroup(task.status()) != m_statusGroup) {
        return false;
    }
    if (!m_statusFilter.isEmpty() && task.status() != m_statusFilter) {
        return false;
    }
    if (!m_issueTypeFilter.isEmpty() && task.issueType().toLower() != m_issueTypeFilter) {
        return false;
    }
    const QDate ref = referenceDate();
    if (!m_dueFilter.isEmpty() && m_dueFilter != QStringLiteral("all")) {
        if (m_dueFilter == QStringLiteral("today") && !task.isDueToday(ref)) return false;
        if (m_dueFilter == QStringLiteral("overdue") && !task.isOverdue(ref)) return false;
        if (m_dueFilter == QStringLiteral("week") && !task.isDueThisWeek(ref)) return false;
    }
    if (!checkPriority(task)) {
        return false;
    }
    if (m_searchParts.isEmpty()) {
        return true;
    }

    const QString descLower = task.description().toLower();
    const QVector<TxtPart>& parts = task.parts();

    for (const TxtPart& needle : m_searchParts) {
        if (needle.type == TxtPartType::Word) {
            if (!descLower.contains(needle.content)) {
                return false;
            }
        } else {
            bool matched = false;
            if (needle.type == TxtPartType::Tag && needle.tagName.toLower() == QStringLiteral("type")) {
                // "type:bug" matches the tracker issue type ("type:merge" also finds "Merge request").
                if (task.issueType().toLower().contains(needle.content)) matched = true;
            }
            if (needle.type == TxtPartType::Tag && needle.tagName.toLower() == QStringLiteral("due")) {
                if (needle.content == QStringLiteral("today") && task.isDueToday(ref)) matched = true;
                else if (needle.content == QStringLiteral("overdue") && task.isOverdue(ref)) matched = true;
                else if (needle.content == QStringLiteral("week") && task.isDueThisWeek(ref)) matched = true;
            }
            if (!matched) {
                for (const TxtPart& part : parts) {
                    if (part.type != needle.type) continue;
                    if (part.type == TxtPartType::Tag && part.tagName.toLower() != needle.tagName) continue;
                    if (part.content.toLower().contains(needle.content)) {
                        matched = true;
                        break;
                    }
                }
            }
            if (!matched && needle.type == TxtPartType::Tag) {
                const QString fullTag = needle.tagName + QLatin1Char(':') + needle.content;
                if (descLower.contains(fullTag)) {
                    matched = true;
                }
            }
            if (!matched) {
                return false;
            }
        }
    }
    return true;
}

} // namespace gofi
