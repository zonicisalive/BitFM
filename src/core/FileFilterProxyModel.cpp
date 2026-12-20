#include "FileFilterProxyModel.h"
#include "FileSystemModel.h"
#include <QFileInfo>
#include <QDir>

FileFilterProxyModel::FileFilterProxyModel(QObject *parent)
    : QSortFilterProxyModel(parent)
{
}

void FileFilterProxyModel::setSearchPattern(const QString &pattern, bool isRegex) {
    m_searchPattern = pattern.trimmed();
    m_isRegex = isRegex;

    if (m_isRegex && !m_searchPattern.isEmpty()) {
        m_regex = QRegularExpression(m_searchPattern, QRegularExpression::CaseInsensitiveOption);
    } else {
        m_regex = QRegularExpression();
    }

    invalidate();

    int total = sourceModel() ? sourceModel()->rowCount() : 0;
    emit filterChanged(rowCount(), total);
}

QString FileFilterProxyModel::searchPattern() const {
    return m_searchPattern;
}

bool FileFilterProxyModel::isRegex() const {
    return m_isRegex;
}

void FileFilterProxyModel::setDirectoriesOnly(bool dirsOnly) {
    if (m_directoriesOnly != dirsOnly) {
        m_directoriesOnly = dirsOnly;
        invalidate();
    }
}

bool FileFilterProxyModel::directoriesOnly() const {
    return m_directoriesOnly;
}

void FileFilterProxyModel::setNameFilters(const QStringList &filters) {
    m_nameFilters = filters;
    m_nameRegexes.clear();
    bool matchAll = false;
    for (const QString &f : filters) {
        for (QString part : f.split(QRegularExpression("[;,\\s]+"), Qt::SkipEmptyParts)) {
            part = part.trimmed();
            if (part == "*" || part == "*.*") { matchAll = true; break; }
            if (part.startsWith('.')) part.prepend('*');      // ".txt" -> "*.txt"
            else if (!part.contains('*') && !part.contains('?')) part.prepend("*."); // "txt" -> "*.txt"
            m_nameRegexes.append(QRegularExpression(QRegularExpression::wildcardToRegularExpression(part),
                                                    QRegularExpression::CaseInsensitiveOption));
        }
        if (matchAll) break;
    }
    if (matchAll) m_nameRegexes.clear();
    invalidate();
    int total = sourceModel() ? sourceModel()->rowCount() : 0;
    emit filterChanged(rowCount(), total);
}

QStringList FileFilterProxyModel::nameFilters() const {
    return m_nameFilters;
}

void FileFilterProxyModel::setFileTypeFilter(const QString &filterString) {
    m_rawFilterString = filterString.trimmed();
    if (m_rawFilterString.isEmpty() || m_rawFilterString == "*" || m_rawFilterString == "*.*") {
        setNameFilters(QStringList());
        return;
    }

    QString patterns = m_rawFilterString;
    int openParen = m_rawFilterString.indexOf('(');
    int closeParen = m_rawFilterString.lastIndexOf(')');
    if (openParen != -1 && closeParen != -1 && closeParen > openParen) {
        patterns = m_rawFilterString.mid(openParen + 1, closeParen - openParen - 1);
    }

    setNameFilters(patterns.split(QRegularExpression("[;,\\s]+"), Qt::SkipEmptyParts));
}

QString FileFilterProxyModel::fileTypeFilter() const {
    return m_rawFilterString;
}

int FileFilterProxyModel::matchCount() const {
    return rowCount();
}

bool FileFilterProxyModel::filterAcceptsRow(int sourceRow, const QModelIndex &sourceParent) const {
    QModelIndex index = sourceModel()->index(sourceRow, FileSystemModel::ColName, sourceParent);
    if (!index.isValid()) return false;
    if (accepts(index)) return true;
    if (m_directoriesOnly || m_searchPattern.isEmpty() || !index.data(FileSystemModel::ExpandedRole).toBool()) return false;
    // An unfolded folder stays while anything under it matches.
    const int depth = index.data(FileSystemModel::DepthRole).toInt();
    for (int row = sourceRow + 1; row < sourceModel()->rowCount(); ++row) {
        const QModelIndex below = sourceModel()->index(row, FileSystemModel::ColName);
        if (below.data(FileSystemModel::DepthRole).toInt() <= depth) break;
        if (accepts(below)) return true;
    }
    return false;
}

bool FileFilterProxyModel::accepts(const QModelIndex &index) const {
    bool isDir = index.data(FileSystemModel::IsDirectoryRole).toBool();
    if (m_directoriesOnly && !isDir) {
        return false;
    }

    // Folders are always preserved and visible for navigation in file dialogs
    if (isDir) {
        if (!m_searchPattern.isEmpty()) {
            QString dirName = index.data(Qt::DisplayRole).toString();
            if (m_isRegex && m_regex.isValid()) return m_regex.match(dirName).hasMatch();
            return dirName.contains(m_searchPattern, Qt::CaseInsensitive);
        }
        return true;
    }

    QString fileName = index.data(Qt::DisplayRole).toString();

    // Check file extension / type filter if active
    if (!m_nameRegexes.isEmpty()) {
        bool any = false;
        for (const QRegularExpression &rx : m_nameRegexes) {
            if (rx.match(fileName).hasMatch()) { any = true; break; }
        }
        if (!any) return false;
    }

    // Check search pattern if active
    if (!m_searchPattern.isEmpty()) {
        if (m_isRegex && m_regex.isValid()) {
            return m_regex.match(fileName).hasMatch();
        }
        return fileName.contains(m_searchPattern, Qt::CaseInsensitive);
    }

    return true;
}

void FileFilterProxyModel::sort(int column, Qt::SortOrder order) {
    if (sourceModel()) sourceModel()->sort(column, order);
}

QVariant FileFilterProxyModel::data(const QModelIndex &index, int role) const {
    if (role != FileSystemModel::GroupTitleRole) return QSortFilterProxyModel::data(index, role);
    const QVariant group = QSortFilterProxyModel::data(index, FileSystemModel::GroupRole);
    if (!group.isValid()) return {};
    for (int row = index.row() - 1; row >= 0; --row) {        // past unfolded contents, to the item above
        const QVariant above = QSortFilterProxyModel::data(this->index(row, 0), FileSystemModel::GroupRole);
        if (!above.isValid()) continue;
        if (above == group) return {};
        break;
    }
    return FileSystemModel::groupTitle(static_cast<FileSystemModel*>(sourceModel())->groupBy(), group.toInt());
}
