#pragma once

#include <QSortFilterProxyModel>
#include <QRegularExpression>
#include <QSet>

class FileFilterProxyModel : public QSortFilterProxyModel {
    Q_OBJECT

public:
    explicit FileFilterProxyModel(QObject *parent = nullptr);

    void setSearchPattern(const QString &pattern, bool isRegex = false);
    QString searchPattern() const;
    bool isRegex() const;


    void setDirectoriesOnly(bool dirsOnly);
    bool directoriesOnly() const;

    void setNameFilters(const QStringList &filters);
    QStringList nameFilters() const;
    // Patterns taken as they are ("Makefile", "my *.txt"); none, or a "*", shows everything.
    void setGlobs(const QStringList &globs);
    void setFileTypeFilter(const QString &filterString);
    QString fileTypeFilter() const;

    int matchCount() const;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;

    // The model sorts, groups and nests; this only hides rows.
    void sort(int column, Qt::SortOrder order = Qt::AscendingOrder) override;

signals:
    void filterChanged(int matchingCount, int totalCount);

protected:
    bool filterAcceptsRow(int sourceRow, const QModelIndex &sourceParent) const override;

private:
    bool accepts(const QModelIndex &index) const;

    QString m_searchPattern;
    bool m_isRegex = false;
    bool m_directoriesOnly = false;
    QRegularExpression m_regex;
    QStringList m_nameFilters;
    void addGlob(const QString &glob);
    QSet<QString> m_suffixes;                    // "*.png" and friends, lower case: no regex needed
    QList<QRegularExpression> m_nameRegexes;     // every other pattern
    QString m_rawFilterString;
};
