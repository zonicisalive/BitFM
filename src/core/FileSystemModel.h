#pragma once

#include <QCollator>

#include <QAbstractTableModel>
#include <QFileSystemWatcher>
#include <QMimeDatabase>
#include <QTimer>
#include <QFile>
#include <functional>
#include <memory>
#include <atomic>
#include <QMutex>
#include <QSet>
#include "VfsTypes.h"
#include "ThumbnailProvider.h"
#include "RecentFilesProvider.h"

class FileSystemModel : public QAbstractTableModel {
    Q_OBJECT

public:
    enum Columns {
        ColName = 0,
        ColSize,
        ColType,
        ColModified,
        ColPermissions,
        ColumnCount
    };

    enum CustomRoles {
        PathRole = Qt::UserRole + 1,
        IsDirectoryRole,
        IsSymlinkRole,
        SizeBytesRole,
        LastModifiedRole,
        MimeTypeRole,
        FileItemRole,
        MimeCommentRole,
        FormattedSizeRole,
        GroupRole,           // rank of the item's group; unset without grouping and inside folders
        GroupTitleRole,      // from the proxy: set on the first visible item of each group
        DepthRole,
        ExpandableRole,
        ExpandedRole
    };

    explicit FileSystemModel(QObject *parent = nullptr);
    ~FileSystemModel() override;

    // QAbstractItemModel interface
    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    int columnCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QVariant headerData(int section, Qt::Orientation orientation, int role = Qt::DisplayRole) const override;
    Qt::ItemFlags flags(const QModelIndex &index) const override;
    void sort(int column, Qt::SortOrder order = Qt::AscendingOrder) override;
    int sortColumn() const { return m_sortColumn; }
    Qt::SortOrder sortOrder() const { return m_sortOrder; }
    void setFollowsSettings(bool on) { m_followsSettings = on; }     // sorted as the settings say

    // Drag and Drop (Wayland wl_data_device & X11)
    QStringList mimeTypes() const override;
    QMimeData *mimeData(const QModelIndexList &indexes) const override;
    Qt::DropActions supportedDropActions() const override;
    bool canDropMimeData(const QMimeData *data, Qt::DropAction action, int row, int column, const QModelIndex &parent) const override;
    bool dropMimeData(const QMimeData *data, Qt::DropAction action, int row, int column, const QModelIndex &parent) override;

    // Navigation and Filtering
    bool setDirectory(const QString &path);
    QString currentDirectory() const;
    
    void setShowHidden(bool show);
    bool showHidden() const;

    static const QCollator& naturalOrder();   // case-insensitive, number-aware name ordering
    void setGroupBy(GroupBy mode);
    static QString groupTitle(GroupBy mode, int group);
    GroupBy groupBy() const { return m_groupBy; }

    // List view unfolds folders in place. Their contents become further rows, so the model stays flat.
    void setTreeEnabled(bool on);
    void setExpanded(const QString &folder, bool on);
    void setFolderSizesEnabled(bool on);

    // Hold reloads back while a name is being edited, or the editor would vanish mid-word.
    void setReloadsPaused(bool paused);

    const FileItem* itemAt(int row) const;
    const FileItem* itemForIndex(const QModelIndex &index) const;
    static bool isVirtualPath(const QString &path) { return path.startsWith("recent:") || path.startsWith("tag:") || path.startsWith("tags:") || path.startsWith("archive:"); }
    static QString parentOf(const QString &path);   // empty when there is nothing above
    int findRowByPath(const QString &filePath) const;

    int totalItemCount() const;
    int fileCount() const;
    int folderCount() const;
    qint64 totalSizeBytes() const;

    static QIcon getFolderIcon(const QString &folderPath, const QString &folderName = QString());
    static QString getFolderIconName(const QString &folderPath, const QString &folderName = QString());

    void searchRecursive(const QString &pattern, bool isRegex = false, const SearchFilter &filter = {});
    void cancelSearch();
    bool isSearching() const;                  // showing search results, finished or not

public slots:
    void refresh();

signals:
    void filesDropped(const QStringList &sourcePaths, const QString &targetDir, Qt::DropAction action);
    void directoryLoaded(const QString &path, int itemCount);
    void directoryChanged(const QString &path);
    void searchRunningChanged(bool running);
    void archivePasswordNeeded(const QString &archive);
    void directoryLoadError(const QString &path, const QString &errorMessage);

private slots:
    void onDirectoryChangedByWatcher(const QString &path);
    void onThumbnailReady(const QString &filePath, const QIcon &icon);
    void onProcessThumbnailBatch();

private:
    void loadDirectoryInternal();
    bool loadArchive();
    bool canUnfold(const FileItem &item) const { return m_treeEnabled && !m_isSearching && item.isDirectory && item.absolutePath.startsWith('/'); }
    void adopt(QVector<FileItem> items);       // replaces the rows
    static FileItem makeItem(const QFileInfo &info, const QMimeDatabase &db, bool countHidden);   // no icon: any thread
    static void setIcon(FileItem &item, const QMimeDatabase &db);
    QVector<FileItem> readFolder(const QString &folder) const;
    void appendUnfolded(QVector<FileItem> &items) const;
    bool isBefore(const FileItem &x, const FileItem &y) const;
    void rebuildRowLookup();
    void updateWatches();
    void measureFolders();
    void setSearchRunning(bool on);
    void sortInternal();
    void resortKeepingIndexes();
    static QString permissionString(const QFile::Permissions &p);

    QString m_currentPath;
    bool m_showHidden = false;
    bool m_foldersFirst = true;
    GroupBy m_groupBy = GroupBy::None;
    bool m_treeEnabled = false;
    QSet<QString> m_expanded;
    bool m_folderSizes = false;
    std::atomic<uint> m_measureId { 0 };
    bool m_reloadsPaused = false, m_reloadPending = false;
    bool m_followsSettings = true;
    std::function<void()> m_heldResults;       // of a search, while a name is being typed
    int m_inotify = -1;
    QHash<QString, int> m_writeWatches;
    QHash<QString, bool> m_written;            // path, and whether its writer is done
    QTimer m_writtenTimer;
    void readWrites();
    void showWrites();
    int m_sortColumn = ColName;
    Qt::SortOrder m_sortOrder = Qt::AscendingOrder;

    std::atomic<bool> m_isSearching { false };
    QString m_searchPattern;
    bool m_searchRegex = false;
    SearchFilter m_searchFilter;
    bool m_searchRunning = false;
    bool m_searchComplete = false;             // the rows are every match for m_searchPattern
    struct AliveGuard { QMutex mutex; std::atomic<bool> alive { true }; std::atomic<uint> searchId { 0 }; };
    std::shared_ptr<AliveGuard> m_alive = std::make_shared<AliveGuard>();

    QVector<FileItem> m_items;
    QHash<QString, int> m_pathToRow;
    QMimeDatabase m_mimeDb;
    QFileSystemWatcher m_watcher;
    QTimer m_watcherDebounceTimer;
    QTimer m_thumbnailBatchTimer;
    QSet<QString> m_pendingThumbnailUpdates;

    int m_fileCount = 0;
    int m_folderCount = 0;
    qint64 m_totalSize = 0;
};
