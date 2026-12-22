#include "FileSystemModel.h"
#include "MemoryTrim.h"
#include <QHash>
#include <QSet>
#include "Archive.h"
#include "AppSettings.h"
#include "TagManager.h"
#include "UserEnvironment.h"
#include <QElapsedTimer>
#include <QDir>
#include <QFileInfo>
#include <QMimeData>
#include <QUrl>
#include <QPainter>
#include <QPixmap>
#include <QDirIterator>
#include <QSocketNotifier>
#include <QThreadPool>
#include <QRegularExpression>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fts.h>
#include <sys/inotify.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <sys/vfs.h>

FileSystemModel::FileSystemModel(QObject *parent)
    : QAbstractTableModel(parent)
{
    m_watcherDebounceTimer.setSingleShot(true);
    m_watcherDebounceTimer.setInterval(100); // 100ms debounce
    connect(&m_watcherDebounceTimer, &QTimer::timeout, this, [this]() {
        if (!m_isSearching) refresh();   // a busy folder must not restart a running search over and over
    });

    m_thumbnailBatchTimer.setSingleShot(true);
    m_thumbnailBatchTimer.setInterval(50); // 50ms batching for thumbnail updates
    connect(&m_thumbnailBatchTimer, &QTimer::timeout, this, &FileSystemModel::onProcessThumbnailBatch);

    connect(&m_watcher, &QFileSystemWatcher::directoryChanged,
            this, &FileSystemModel::onDirectoryChangedByWatcher);

    connect(&ThumbnailProvider::instance(), &ThumbnailProvider::thumbnailReady,
            this, &FileSystemModel::onThumbnailReady);

    connect(&RecentFilesProvider::instance(), &RecentFilesProvider::recentFilesChanged, this, [this]() {
        if (m_currentPath == "recent:") refresh();
    });

    connect(&TagManager::instance(), &TagManager::tagsChanged, this, [this]() {
        if (m_currentPath.startsWith("tag:") || m_currentPath.startsWith("tags:")) refresh();
    });

    m_writtenTimer.setSingleShot(true);
    m_writtenTimer.setInterval(700);
    connect(&m_writtenTimer, &QTimer::timeout, this, &FileSystemModel::showWrites);
    m_inotify = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (m_inotify >= 0) connect(new QSocketNotifier(m_inotify, QSocketNotifier::Read, this), &QSocketNotifier::activated, this, &FileSystemModel::readWrites);

    AppSettings &settings = AppSettings::instance();
    m_sortColumn = settings.sortColumn();
    m_sortOrder = settings.sortOrder();
    m_foldersFirst = settings.foldersFirst();
    m_groupBy = static_cast<GroupBy>(settings.groupBy());
    connect(&settings, &AppSettings::sortingChanged, this, [this](int column, Qt::SortOrder order) {
        m_foldersFirst = AppSettings::instance().foldersFirst();
        if (m_followsSettings) sort(column, order);
        else sort(m_sortColumn, m_sortOrder);
    });
    connect(&settings, &AppSettings::groupByChanged, this, [this](int mode) { setGroupBy(static_cast<GroupBy>(mode)); });

    connect(&ArchiveCache::instance(), &ArchiveCache::changed, this, [this](const QString &file) {
        QString mine;
        if (Archive::splitPath(m_currentPath, &mine) && mine == file) refresh();
    });
}

int FileSystemModel::rowCount(const QModelIndex &parent) const {
    if (parent.isValid()) return 0;
    return static_cast<int>(m_items.size());
}

int FileSystemModel::columnCount(const QModelIndex &parent) const {
    if (parent.isValid()) return 0;
    return ColumnCount;
}

static int groupOf(GroupBy mode, const FileItem &item, const QDate &today) {
    if (mode == GroupBy::None) return 0;
    if (mode == GroupBy::Type) return static_cast<int>(categoryOf(item.mimeTypeName, item.isDirectory));
    const QDate day = item.lastModified.date();
    if (!day.isValid()) return 7;
    if (day >= today) return 0;
    if (day == today.addDays(-1)) return 1;
    if (day >= today.addDays(1 - today.dayOfWeek())) return 2;
    if (day >= today.addDays(-6 - today.dayOfWeek())) return 3;
    if (day.year() == today.year() && day.month() == today.month()) return 4;
    return day.year() == today.year() ? 5 : 6;
}

QString FileSystemModel::groupTitle(GroupBy mode, int group) {
    static const char *types[] = { QT_TRANSLATE_NOOP("FileSystemModel", "Folders"), QT_TRANSLATE_NOOP("FileSystemModel", "Documents"),
        QT_TRANSLATE_NOOP("FileSystemModel", "Images"), QT_TRANSLATE_NOOP("FileSystemModel", "Audio"), QT_TRANSLATE_NOOP("FileSystemModel", "Videos"),
        QT_TRANSLATE_NOOP("FileSystemModel", "Archives"), QT_TRANSLATE_NOOP("FileSystemModel", "Code"), QT_TRANSLATE_NOOP("FileSystemModel", "Programs"),
        QT_TRANSLATE_NOOP("FileSystemModel", "Other") };
    static const char *dates[] = { QT_TRANSLATE_NOOP("FileSystemModel", "Today"), QT_TRANSLATE_NOOP("FileSystemModel", "Yesterday"),
        QT_TRANSLATE_NOOP("FileSystemModel", "This Week"), QT_TRANSLATE_NOOP("FileSystemModel", "Last Week"), QT_TRANSLATE_NOOP("FileSystemModel", "This Month"),
        QT_TRANSLATE_NOOP("FileSystemModel", "This Year"), QT_TRANSLATE_NOOP("FileSystemModel", "Older"), QT_TRANSLATE_NOOP("FileSystemModel", "No Date") };
    return tr(mode == GroupBy::Type ? types[qBound(0, group, 8)] : dates[qBound(0, group, 7)]);
}

QVariant FileSystemModel::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= m_items.size()) {
        return QVariant();
    }

    const FileItem &item = m_items[index.row()];

    switch (role) {
        case Qt::DisplayRole:
            switch (index.column()) {
                case ColName:
                    return FileItem::displayName(item.name);
                case ColSize:
                    return item.isDirectory && item.folderSize >= 0 ? FileItem::formatFileSize(item.folderSize) : item.formattedSize;
                case ColType:
                    return item.mimeComment.isEmpty() ? (item.isDirectory ? tr("Folder") : tr("File")) : item.mimeComment;
                case ColModified:
                    return item.lastModified.isValid() ? item.lastModified.toString("yyyy-MM-dd hh:mm") : "--";
                case ColPermissions:
                    return item.permissionsString;
                default:
                    return QVariant();
            }

        case Qt::DecorationRole:
            if (index.column() == ColName) {
                if (!item.isDirectory && item.absolutePath.startsWith('/') && ThumbnailProvider::isSupportedMime(item.mimeTypeName)) {
                    if (ThumbnailProvider::instance().hasThumbnail(item.absolutePath, item.lastModified)) {
                        return ThumbnailProvider::instance().getThumbnail(item.absolutePath);
                    }
                    ThumbnailProvider::instance().requestThumbnail(item.absolutePath, item.mimeTypeName);
                }
                return item.icon;
            }
            return QVariant();

        case Qt::TextAlignmentRole:
            if (index.column() == ColSize) {
                return static_cast<int>(Qt::AlignRight | Qt::AlignVCenter);
            }
            return static_cast<int>(Qt::AlignLeft | Qt::AlignVCenter);

        case Qt::ToolTipRole:
            return item.absolutePath + '\n' +
                   tr("Type: %1").arg(item.mimeComment.isEmpty() ? item.mimeTypeName : item.mimeComment) + '\n' +
                   tr("Size: %1").arg(item.isDirectory && item.folderSize >= 0 ? FileItem::formatFileSize(item.folderSize) : item.formattedSize) + '\n' +
                   tr("Modified: %1").arg(item.lastModified.isValid() ? item.lastModified.toString("yyyy-MM-dd hh:mm:ss") : "--") + '\n' +
                   tr("Permissions: %1").arg(item.permissionsString) +
                   (item.isSymlink ? '\n' + tr("Target: %1").arg(item.symlinkTarget) : QString());

        case Qt::EditRole:
            return index.column() == ColName ? QVariant(item.name) : QVariant();

        // What a screen reader says for the row.
        case Qt::AccessibleTextRole: {
            if (index.column() != ColName) return data(index, Qt::DisplayRole);
            QStringList parts { item.name, item.mimeComment.isEmpty() ? (item.isDirectory ? tr("Folder") : tr("File")) : item.mimeComment };
            if (!item.formattedSize.isEmpty()) parts << item.formattedSize;
            if (item.isSymlink) parts << tr("link");
            if (canUnfold(item)) parts << (item.isExpanded ? tr("unfolded") : tr("folded"));
            return parts.join(", ");
        }

        case GroupRole:      return m_groupBy == GroupBy::None || item.depth > 0 ? QVariant() : QVariant(item.group);
        case DepthRole:      return item.depth;
        case ExpandableRole: return canUnfold(item);
        case ExpandedRole:   return item.isExpanded;

        case PathRole:
            return item.absolutePath;

        case IsDirectoryRole:
            return item.isDirectory;

        case IsSymlinkRole:
            return item.isSymlink;

        case SizeBytesRole:
            return item.sizeBytes;

        case LastModifiedRole:
            return item.lastModified;

        case MimeTypeRole:
            return item.mimeTypeName;

        case MimeCommentRole:
            return item.mimeComment.isEmpty() ? (item.isDirectory ? tr("Folder") : tr("File")) : item.mimeComment;

        case FormattedSizeRole:
            return item.formattedSize;

        default:
            return QVariant();
    }
}

QVariant FileSystemModel::headerData(int section, Qt::Orientation orientation, int role) const {
    if (orientation == Qt::Horizontal) {
        if (role == Qt::DisplayRole) {
            switch (section) {
                case ColName:
                    return tr("Name");
                case ColSize:
                    return tr("Size");
                case ColType:
                    return tr("Type");
                case ColModified:
                    return tr("Date Modified");
                case ColPermissions:
                    return tr("Permissions");
                default:
                    return QVariant();
            }
        }
        if (role == Qt::TextAlignmentRole) {
            if (section == ColSize) {
                return static_cast<int>(Qt::AlignRight | Qt::AlignVCenter);
            }
            return static_cast<int>(Qt::AlignLeft | Qt::AlignVCenter);
        }
    }
    return QVariant();
}

Qt::ItemFlags FileSystemModel::flags(const QModelIndex &index) const {
    Qt::ItemFlags defaultFlags = QAbstractTableModel::flags(index);
    if (index.isValid()) {
        const FileItem *item = itemForIndex(index);
        if (!item || !item->absolutePath.startsWith('/')) return defaultFlags;     // tags and archive contents stay put
        Qt::ItemFlags flags = defaultFlags | Qt::ItemIsDragEnabled;
        if (item->isDirectory) flags |= Qt::ItemIsDropEnabled;
        if (index.column() == ColName) flags |= Qt::ItemIsEditable;
        return flags;
    }
    return defaultFlags | Qt::ItemIsDropEnabled;
}

void FileSystemModel::sort(int column, Qt::SortOrder order) {
    if (column < 0 || column >= ColumnCount) return;
    
    m_sortColumn = column;
    m_sortOrder = order;
    resortKeepingIndexes();
}

void FileSystemModel::resortKeepingIndexes() {
    emit layoutAboutToBeChanged();
    const QModelIndexList oldIdx = persistentIndexList();
    QStringList oldPaths;
    oldPaths.reserve(oldIdx.size());
    for (const QModelIndex &i : oldIdx) {
        oldPaths.append(i.row() >= 0 && i.row() < m_items.size() ? m_items[i.row()].absolutePath : QString());
    }
    sortInternal();
    QModelIndexList newIdx;
    newIdx.reserve(oldIdx.size());
    for (int k = 0; k < oldIdx.size(); ++k) {
        int row = m_pathToRow.value(oldPaths[k], -1);
        newIdx.append(row >= 0 ? index(row, oldIdx[k].column()) : QModelIndex());
    }
    changePersistentIndexList(oldIdx, newIdx);
    emit layoutChanged();
}

// Case-insensitive and number-aware, so "file2" comes before "file10".
const QCollator& FileSystemModel::naturalOrder() {
    static const QCollator collator = []() {
        QCollator c;
        c.setNumericMode(true);
        c.setCaseSensitivity(Qt::CaseInsensitive);
        return c;
    }();
    return collator;
}

// The order of two items in the same folder.
bool FileSystemModel::isBefore(const FileItem &x, const FileItem &y) const {
    if (x.depth == 0 && x.group != y.group) return x.group < y.group;
    if (m_foldersFirst && x.isDirectory != y.isDirectory) return x.isDirectory;

    const FileItem &a = m_sortOrder == Qt::AscendingOrder ? x : y;
    const FileItem &b = m_sortOrder == Qt::AscendingOrder ? y : x;
    int order = 0;
    switch (m_sortColumn) {
        case ColSize:        order = a.effectiveSize() < b.effectiveSize() ? -1 : a.effectiveSize() > b.effectiveSize(); break;
        case ColType:        order = naturalOrder().compare(a.mimeComment, b.mimeComment); break;
        case ColModified:    order = a.lastModified < b.lastModified ? -1 : a.lastModified > b.lastModified; break;
        case ColPermissions: order = QString::compare(a.permissionsString, b.permissionsString); break;
        default:             order = naturalOrder().compare(a.name, b.name); break;
    }
    if (order != 0) return order < 0;
    return QString::compare(x.name, y.name, Qt::CaseInsensitive) < 0;   // tie-break keeps order stable across refreshes
}

void FileSystemModel::sortInternal() {
    const QDate today = QDate::currentDate();
    bool nested = false;
    for (FileItem &item : m_items) {
        item.group = groupOf(m_groupBy, item, today);
        nested |= item.depth > 0;
    }
    auto before = [this](const FileItem &x, const FileItem &y) { return isBefore(x, y); };
    if (!nested) {
        std::stable_sort(m_items.begin(), m_items.end(), before);
    } else {
        // Sort each folder's contents on its own, then put them right below their folder.
        QHash<QString, QVector<FileItem>> byParent;
        for (FileItem &item : m_items) byParent[item.treeParent].append(std::move(item));
        for (auto &list : byParent) std::stable_sort(list.begin(), list.end(), before);
        m_items.clear();
        std::function<void(const QString&)> place = [&](const QString &parent) {
            const QVector<FileItem> list = byParent.take(parent);
            for (const FileItem &item : list) {
                m_items.append(item);
                if (item.isExpanded) place(item.absolutePath);
            }
        };
        place(QString());
    }
    rebuildRowLookup();
}

void FileSystemModel::rebuildRowLookup() {
    m_pathToRow.clear();
    for (int i = 0; i < m_items.size(); ++i) m_pathToRow.insert(m_items[i].absolutePath, i);
}

void FileSystemModel::setGroupBy(GroupBy mode) {
    if (m_groupBy == mode) return;
    m_groupBy = mode;
    resortKeepingIndexes();
}

void FileSystemModel::setTreeEnabled(bool on) {
    if (m_treeEnabled == on) return;
    m_treeEnabled = on;
    if (on || m_expanded.isEmpty()) return;
    m_expanded.clear();
    refresh();
}

void FileSystemModel::setExpanded(const QString &folder, bool on) {
    const int row = findRowByPath(folder);
    if (row < 0 || !canUnfold(m_items[row]) || m_items[row].isExpanded == on) return;

    if (on) {
        m_expanded.insert(folder);
        m_items[row].isExpanded = true;
        QVector<FileItem> children = readFolder(folder);
        for (FileItem &child : children) { child.depth = m_items[row].depth + 1; child.treeParent = folder; }
        appendUnfolded(children);          // folders below that were left open
        if (!children.isEmpty()) {
            // Sorted by the same code as everything else: let it order the block by itself.
            m_items.swap(children);
            for (FileItem &item : m_items) if (item.treeParent == folder) item.treeParent.clear();
            sortInternal();
            for (FileItem &item : m_items) if (item.treeParent.isEmpty()) item.treeParent = folder;
            m_items.swap(children);
            beginInsertRows(QModelIndex(), row + 1, row + children.size());
            m_items.insert(row + 1, children.size(), FileItem());
            std::move(children.begin(), children.end(), m_items.begin() + row + 1);
            rebuildRowLookup();
            endInsertRows();
        }
        rebuildRowLookup();
    } else {
        m_expanded.remove(folder);
        m_items[row].isExpanded = false;
        int last = row;
        while (last + 1 < m_items.size() && m_items[last + 1].depth > m_items[row].depth) ++last;
        if (last > row) {
            beginRemoveRows(QModelIndex(), row + 1, last);
            m_items.remove(row + 1, last - row);
            rebuildRowLookup();
            endRemoveRows();
        }
    }
    emit dataChanged(index(row, 0), index(row, ColumnCount - 1));
    updateWatches();
    measureFolders();
}

void FileSystemModel::setReloadsPaused(bool paused) {
    m_reloadsPaused = paused;
    if (paused) return;
    if (m_heldResults) std::exchange(m_heldResults, nullptr)();
    if (std::exchange(m_reloadPending, false)) refresh();
}

void FileSystemModel::setFolderSizesEnabled(bool on) {
    if (m_folderSizes == on) return;
    m_folderSizes = on;
    if (on) { measureFolders(); return; }
    ++m_measureId;
    for (FileItem &item : m_items) item.folderSize = -1;
    if (!m_items.isEmpty()) emit dataChanged(index(0, ColSize), index(m_items.size() - 1, ColSize));
}

// Everything below a folder, staying on its filesystem. -1 when it would mean crawling a network
// share or a kernel filesystem, or when stopped.
static qint64 folderSize(const QByteArray &path, const std::function<bool()> &keepGoing) {
    struct statfs fs;
    if (::statfs(path.constData(), &fs) != 0) return -1;
    switch (static_cast<quint32>(fs.f_type)) {
        case 0x6969: case 0x517B: case 0xFE534D42u: case 0xFF534D42u: case 0x65735546: case 0x01021997:   // nfs, smb, cifs, fuse, 9p
        case 0x9FA0: case 0x62656572: return -1;                                                          // proc, sysfs
    }
    char *roots[] = { const_cast<char*>(path.constData()), nullptr };
    FTS *tree = ::fts_open(roots, FTS_PHYSICAL | FTS_XDEV | FTS_NOCHDIR, nullptr);
    if (!tree) return -1;
    qint64 total = 0;
    while (const FTSENT *e = ::fts_read(tree)) {
        if (!keepGoing()) { total = -1; break; }
        if (e->fts_info == FTS_F) total += e->fts_statp->st_size;
    }
    ::fts_close(tree);
    return total;
}

// Counts the folders on show in the background, one after the other.
void FileSystemModel::measureFolders() {
    const uint id = ++m_measureId;
    if (!m_folderSizes || m_isSearching || !m_currentPath.startsWith('/')) return;

    // Remembered for a while, so going back and forth does not walk the disk each time.
    struct Known { qint64 size; qint64 when; QDateTime modified; };
    static QHash<QString, Known> known;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (known.size() > 5000) known.clear();

    QStringList todo;
    for (int row = 0; row < m_items.size(); ++row) {
        FileItem &item = m_items[row];
        if (!item.isDirectory || item.isSymlink) continue;
        const auto it = known.constFind(item.absolutePath);
        if (it != known.cend()) item.folderSize = it->size;
        if (it == known.cend() || now - it->when > 30000 || it->modified != item.lastModified) todo << item.absolutePath;
    }
    if (m_sortColumn == ColSize) resortKeepingIndexes();
    if (todo.isEmpty()) return;

    static QThreadPool *pool = []() { auto *p = new QThreadPool; p->setMaxThreadCount(2); return p; }();   // leaked: exit must not wait for it
    auto alive = m_alive;
    pool->start([this, alive, id, todo]() {
        auto wanted = [&]() { return alive->alive && m_measureId == id; };
        for (const QString &path : todo) {
            QMutexLocker guard(&alive->mutex);
            if (!wanted()) return;
            guard.unlock();
            const qint64 size = folderSize(QFile::encodeName(path), [alive]() { return alive->alive.load(); });
            guard.relock();
            if (!wanted()) return;
            const bool last = path == todo.last();
            QMetaObject::invokeMethod(this, [this, id, path, size, last]() {
                if (m_measureId != id) return;
                if (const int row = findRowByPath(path); row >= 0) {
                    if (size >= 0) known.insert(path, { size, QDateTime::currentMSecsSinceEpoch(), m_items[row].lastModified });
                    m_items[row].folderSize = size;
                    emit dataChanged(index(row, ColSize), index(row, ColSize));
                }
                if (last && m_sortColumn == ColSize) resortKeepingIndexes();
            }, Qt::QueuedConnection);
        }
    });
}

QStringList FileSystemModel::mimeTypes() const {
    return { "text/uri-list", "text/plain", "x-special/nautilus-clipboard", "x-special/gnome-copied-files", "application/x-kde-cutselection" };
}

QMimeData *FileSystemModel::mimeData(const QModelIndexList &indexes) const {
    QMimeData *mimeData = new QMimeData();
    QList<QUrl> urls;
    QStringList paths;
    QSet<int> processedRows;

    for (const QModelIndex &idx : indexes) {
        if (!idx.isValid() || processedRows.contains(idx.row())) continue;
        processedRows.insert(idx.row());
        if (idx.row() >= 0 && idx.row() < m_items.size()) {
            QString p = m_items[idx.row()].absolutePath;
            urls.append(QUrl::fromLocalFile(p));
            paths.append(p);
        }
    }

    mimeData->setUrls(urls);
    QString nautilusData = "copy\n" + QUrl::toStringList(urls).join("\n") + "\n";
    mimeData->setData("x-special/nautilus-clipboard", nautilusData.toUtf8());
    mimeData->setData("x-special/gnome-copied-files", nautilusData.toUtf8());
    mimeData->setData("application/x-kde-cutselection", QByteArray("0"));
    mimeData->setText(paths.join("\n"));
    return mimeData;
}

Qt::DropActions FileSystemModel::supportedDropActions() const {
    return Qt::CopyAction | Qt::MoveAction | Qt::LinkAction;
}

FileSystemModel::~FileSystemModel() {
    m_isSearching = false;
    if (m_inotify >= 0) ::close(m_inotify);
    QMutexLocker lock(&m_alive->mutex);
    m_alive->alive = false;
}

bool FileSystemModel::canDropMimeData(const QMimeData *data, Qt::DropAction, int, int, const QModelIndex &) const {
    return data && data->hasUrls() && m_currentPath.startsWith('/');
}

bool FileSystemModel::dropMimeData(const QMimeData *data, Qt::DropAction action, int, int, const QModelIndex &parent) {
    if (!canDropMimeData(data, action, 0, 0, parent)) return false;
    QString target = m_currentPath;
    if (parent.isValid() && parent.row() >= 0 && parent.row() < m_items.size() && m_items[parent.row()].isDirectory) {
        target = m_items[parent.row()].absolutePath;
    }
    QStringList paths;
    for (const QUrl &u : data->urls()) {
        if (u.isLocalFile()) paths.append(u.toLocalFile());
    }
    if (paths.isEmpty()) return false;
    emit filesDropped(paths, target, action);
    return true;
}

bool FileSystemModel::setDirectory(const QString &path) {
    // Any pending search belongs to the folder being left.
    m_isSearching = false;
    setSearchRunning(false);
    if (path != m_currentPath) m_expanded.clear();
    ++m_alive->searchId;
    if (path == "recent:" || path == "recent://" || path.startsWith("tag:") || path.startsWith("tags:") || path == "tags" || path == "tag" || Archive::isPath(path)) {
        if (Archive::isPath(path) && !Archive::splitPath(path, nullptr)) {
            emit directoryLoadError(path, tr("The archive does not exist or has been removed."));
            return false;
        }
        ThumbnailProvider::instance().cancelAllRequests();
        m_pendingThumbnailUpdates.clear();
        if (path == "recent://") m_currentPath = "recent:";
        else if (path == "tags://" || path == "tags" || path == "tag" || path == "tags:" || path == "tag:") m_currentPath = "tags:";
        else m_currentPath = path;
        refresh();
        emit directoryChanged(m_currentPath);
        return true;
    }

    QString cleanPath = QDir::cleanPath(path);
    if (cleanPath.isEmpty()) {
        cleanPath = QDir::homePath();
    }

    QFileInfo checkInfo(cleanPath);
    if (!checkInfo.exists()) {
        emit directoryLoadError(cleanPath, tr("Directory does not exist or has been removed."));
        return false;
    }

    if (!checkInfo.isReadable()) {
        emit directoryLoadError(cleanPath, tr("Permission Denied: You do not have permission to read this folder."));
        return false;
    }

    // Cancel old pending thumbnail jobs when leaving directory
    ThumbnailProvider::instance().cancelAllRequests();
    m_pendingThumbnailUpdates.clear();

    m_currentPath = cleanPath;

    refresh();
    emit directoryChanged(m_currentPath);
    return true;
}

QString FileSystemModel::currentDirectory() const {
    return m_currentPath;
}

void FileSystemModel::setShowHidden(bool show) {
    if (m_showHidden != show) {
        m_showHidden = show;
        refresh();
    }
}

bool FileSystemModel::showHidden() const {
    return m_showHidden;
}

QString FileSystemModel::parentOf(const QString &path) {
    if (Archive::isPath(path)) return Archive::parentPath(path);
    if (!path.startsWith('/') || QDir::cleanPath(path) == "/") return QString();   // Recent and Tags have nothing above
    return QFileInfo(QDir::cleanPath(path)).absolutePath();
}

// The folder itself and whatever is unfolded in it.
void FileSystemModel::updateWatches() {
    QSet<QString> wanted;
    if (m_currentPath.startsWith('/')) {
        wanted = m_expanded;
        wanted << m_currentPath;
    }
    const QStringList now = m_watcher.directories();
    const QSet<QString> have(now.cbegin(), now.cend());
    if (const QStringList drop = (have - wanted).values(); !drop.isEmpty()) m_watcher.removePaths(drop);
    if (const QStringList add = (wanted - have).values(); !add.isEmpty()) m_watcher.addPaths(add);

    // The watcher above tells of names that come and go, not of a file growing or being saved in place.
    if (m_inotify < 0) return;
    for (auto it = m_writeWatches.begin(); it != m_writeWatches.end(); ) {
        if (wanted.contains(it.key())) { ++it; continue; }
        ::inotify_rm_watch(m_inotify, it.value());
        it = m_writeWatches.erase(it);
    }
    for (const QString &dir : std::as_const(wanted)) {
        if (m_writeWatches.contains(dir)) continue;
        const int id = ::inotify_add_watch(m_inotify, QFile::encodeName(dir).constData(), IN_MODIFY | IN_CLOSE_WRITE | IN_ONLYDIR);
        if (id >= 0) m_writeWatches.insert(dir, id);
    }
}

void FileSystemModel::readWrites() {
    alignas(inotify_event) char buffer[16384];
    for (ssize_t n; (n = ::read(m_inotify, buffer, sizeof buffer)) > 0; ) {
        for (const char *at = buffer; at < buffer + n; ) {
            const auto *e = reinterpret_cast<const inotify_event*>(at);
            at += sizeof(inotify_event) + e->len;
            if (!e->len) continue;
            const QString dir = m_writeWatches.key(e->wd);
            if (dir.isEmpty()) continue;
            bool &done = m_written[dir + (dir.endsWith('/') ? "" : "/") + QFile::decodeName(e->name)];
            done = e->mask & IN_CLOSE_WRITE;
        }
    }
    if (!m_written.isEmpty() && !m_writtenTimer.isActive()) m_writtenTimer.start();
}

void FileSystemModel::showWrites() {
    if (m_reloadsPaused) { m_writtenTimer.start(); return; }
    const auto written = std::exchange(m_written, {});
    for (auto it = written.cbegin(); it != written.cend(); ++it) {
        const int row = findRowByPath(it.key());
        if (row < 0 || m_items[row].isDirectory) continue;
        const QFileInfo info(it.key());
        FileItem &item = m_items[row];
        if (item.depth == 0) m_totalSize += info.size() - item.sizeBytes;
        item.sizeBytes = info.size();
        item.formattedSize = FileItem::formatFileSize(item.sizeBytes);
        if (it.value()) item.lastModified = info.lastModified();     // a new time makes a new thumbnail, so only once it is whole
        emit dataChanged(index(row, 0), index(row, ColumnCount - 1));
    }
}

const FileItem* FileSystemModel::itemAt(int row) const {
    if (row >= 0 && row < m_items.size()) {
        return &m_items[row];
    }
    return nullptr;
}

const FileItem* FileSystemModel::itemForIndex(const QModelIndex &index) const {
    if (index.isValid() && index.row() >= 0 && index.row() < m_items.size()) {
        return &m_items[index.row()];
    }
    return nullptr;
}

int FileSystemModel::findRowByPath(const QString &filePath) const {
    return m_pathToRow.value(filePath, -1);
}

int FileSystemModel::totalItemCount() const { return static_cast<int>(m_items.size()); }
int FileSystemModel::fileCount() const { return m_fileCount; }
int FileSystemModel::folderCount() const { return m_folderCount; }
qint64 FileSystemModel::totalSizeBytes() const { return m_totalSize; }

QString FileSystemModel::getFolderIconName(const QString &folderPath, const QString &folderName) {
    QString normPath = QDir::cleanPath(folderPath);
    QString homePath = QDir::cleanPath(UserEnvironment::realUserHome());
    if (normPath == homePath) return "user-home";
    if (normPath == "/") return "drive-harddisk-root";

    QString trashBase = QDir::cleanPath(UserEnvironment::userTrashPath());
    if (normPath == trashBase || normPath == trashBase + "/files") return "user-trash";

    // XDG standard user directories
    static const QString dlPath = QDir::cleanPath(QStandardPaths::writableLocation(QStandardPaths::DownloadLocation));
    static const QString docPath = QDir::cleanPath(QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation));
    static const QString picPath = QDir::cleanPath(QStandardPaths::writableLocation(QStandardPaths::PicturesLocation));
    static const QString musicPath = QDir::cleanPath(QStandardPaths::writableLocation(QStandardPaths::MusicLocation));
    static const QString vidPath = QDir::cleanPath(QStandardPaths::writableLocation(QStandardPaths::MoviesLocation));
    static const QString deskPath = QDir::cleanPath(QStandardPaths::writableLocation(QStandardPaths::DesktopLocation));
    static const QString templPath = QDir::cleanPath(QStandardPaths::writableLocation(QStandardPaths::TemplatesLocation));
    static const QString pubPath = QDir::cleanPath(QStandardPaths::writableLocation(QStandardPaths::PublicShareLocation));

    if (!dlPath.isEmpty() && normPath == dlPath) return "folder-download";
    if (!docPath.isEmpty() && normPath == docPath) return "folder-documents";
    if (!picPath.isEmpty() && normPath == picPath) return "folder-pictures";
    if (!musicPath.isEmpty() && normPath == musicPath) return "folder-music";
    if (!vidPath.isEmpty() && normPath == vidPath) return "folder-videos";
    if (!deskPath.isEmpty() && normPath == deskPath) return "user-desktop";
    if (!templPath.isEmpty() && normPath == templPath) return "folder-templates";
    if (!pubPath.isEmpty() && normPath == pubPath) return "folder-publicshare";

    QString name = folderName.trimmed().toLower();
    if (name.isEmpty()) name = QFileInfo(folderPath).fileName().toLower();

    if (name == "downloads" || name == "download") return "folder-download";
    if (name == "pictures" || name == "photos" || name == "images" || name == "screenshots" || name == "camera" || name == "wallpapers" || name == "wallpaper") return "folder-pictures";
    if (name == "documents" || name == "docs" || name == "document" || name == "papers") return "folder-documents";
    if (name == "music" || name == "audio" || name == "songs" || name == "sound" || name == "sounds") return "folder-music";
    if (name == "videos" || name == "movies" || name == "video" || name == "clips" || name == "films") return "folder-videos";
    if (name == "desktop") return "user-desktop";
    if (name == "trash" || name == ".trash") return "user-trash";
    if (name == "templates") return "folder-templates";
    if (name == "public" || name == "publicshare" || name == "shared") return "folder-publicshare";
    if (name == ".git" || name == "git" || name == "github" || name == "gitlab") return "folder-git";
    if (name == "code" || name == "development" || name == "dev" || name == "projects" || name == "workspace" || name == "repos" || name == "repositories" || name == "src" || name == "source") return "folder-development";
    if (name == ".config" || name == "config" || name == "settings") return "folder-config";
    if (name == "games" || name == "gaming") return "folder-games";
    if (name == "steam" || name == ".steam") return "folder-steam";
    if (name == "backups" || name == "backup" || name == "archive" || name == "archives") return "folder-backup";
    if (name == "notes" || name == "obsidian" || name == "journal") return "folder-notes";
    if (name == "torrents" || name == "torrent") return "folder-torrent";
    if (name == ".cache" || name == "cache" || name == "temp" || name == "tmp") return "folder-temp";
    if (name == "root" || name == "etc" || name == "usr" || name == "var" || name == "sys" || name == "proc" || name == "boot") return "folder-root";

    if (!normPath.isEmpty() && QFile::exists(normPath + "/.git")) {
        return "folder-git";
    }

    return "folder";
}

QIcon FileSystemModel::getFolderIcon(const QString &folderPath, const QString &folderName) {
    QString iconName = getFolderIconName(folderPath, folderName);
    
    QStringList fallbacks;
    if (iconName == "folder-download") fallbacks = { "folder-downloads", "folder" };
    else if (iconName == "folder-pictures") fallbacks = { "folder-images", "folder-photo", "folder" };
    else if (iconName == "folder-documents") fallbacks = { "folder-txt", "folder" };
    else if (iconName == "folder-music") fallbacks = { "folder-sound", "folder" };
    else if (iconName == "folder-videos") fallbacks = { "folder-video", "folder" };
    else if (iconName == "user-desktop") fallbacks = { "folder-desktop", "folder" };
    else if (iconName == "user-home") fallbacks = { "folder-home", "folder" };
    else if (iconName == "user-trash") fallbacks = { "folder-trash", "folder" };
    else if (iconName == "folder-publicshare") fallbacks = { "folder-public", "folder" };
    else if (iconName == "folder-git") fallbacks = { "folder-github", "folder-development", "folder-code", "folder" };
    else if (iconName == "folder-development") fallbacks = { "folder-code", "folder-git", "folder" };
    else if (iconName == "folder-config") fallbacks = { "preferences-system", "folder" };
    else if (iconName == "folder-games") fallbacks = { "applications-games", "folder" };
    else if (iconName == "folder-backup") fallbacks = { "folder-tar", "folder" };
    else if (iconName == "folder-notes") fallbacks = { "folder-obsidian", "folder-txt", "folder" };
    else if (iconName == "folder-temp") fallbacks = { "folder-cache", "folder" };
    else if (iconName == "folder-root") fallbacks = { "drive-harddisk-root", "folder-system", "folder" };
    else fallbacks = { "folder-open" };

    if (QIcon::hasThemeIcon(iconName)) {
        return QIcon::fromTheme(iconName);
    }
    for (const QString &fb : fallbacks) {
        if (QIcon::hasThemeIcon(fb)) {
            return QIcon::fromTheme(fb);
        }
    }

    return QIcon::fromTheme("folder", QIcon::fromTheme("folder-open"));
}

void FileSystemModel::onDirectoryChangedByWatcher(const QString &path) {
    if (path == m_currentPath || m_expanded.contains(path)) {
        m_watcherDebounceTimer.start();
    }
}

void FileSystemModel::onThumbnailReady(const QString &filePath, const QIcon &/*icon*/) {
    m_pendingThumbnailUpdates.insert(filePath);
    if (!m_thumbnailBatchTimer.isActive()) {
        m_thumbnailBatchTimer.start();
    }
}

void FileSystemModel::onProcessThumbnailBatch() {
    if (m_pendingThumbnailUpdates.isEmpty() || m_items.isEmpty()) return;

    for (const QString &path : m_pendingThumbnailUpdates) {
        int row = m_pathToRow.value(path, -1);
        if (row >= 0 && row < m_items.size()) {
            QModelIndex idx = index(row, ColName);
            emit dataChanged(idx, idx, { Qt::DecorationRole });
        }
    }
    m_pendingThumbnailUpdates.clear();
}

bool FileSystemModel::isSearching() const {
    return m_isSearching;
}

void FileSystemModel::setSearchRunning(bool on) {
    if (m_searchRunning == on) return;
    m_searchRunning = on;
    emit searchRunningChanged(on);
}

void FileSystemModel::cancelSearch() {
    if (m_isSearching) {
        m_isSearching = false;
        m_alive->searchId++;
        setSearchRunning(false);
        loadDirectoryInternal();
    }
}

// Thousands of rows say the same few things (kind, permissions), so they share one string each.
static QString shared(const QString &text) {
    thread_local QSet<QString> known;
    if (known.size() > 2000) known.clear();
    return *known.insert(text);
}

// Kind names come out of translated XML files; ask for each only once.
static QString commentOf(const QMimeType &mime) {
    thread_local QHash<QString, QString> known;
    auto it = known.constFind(mime.name());
    if (it == known.constEnd()) it = known.insert(mime.name(), mime.comment().isEmpty() ? mime.name() : mime.comment());
    return *it;
}

FileItem FileSystemModel::makeItem(const QFileInfo &info, const QMimeDatabase &db, bool countHidden) {
    FileItem item;
    item.name = info.fileName();
    item.absolutePath = info.absoluteFilePath();
    item.isDirectory = info.isDir();
    item.isSymlink = info.isSymLink();
    item.isHidden = info.isHidden();
    item.isExecutable = info.isExecutable();
    item.isReadable = info.isReadable();
    item.isWritable = info.isWritable();
    item.lastModified = info.lastModified();
    item.permissionsString = shared(permissionString(info.permissions()));

    if (item.isSymlink) {
        item.symlinkTarget = info.symLinkTarget();
        if (!QFile::exists(item.symlinkTarget)) {
            item.mimeTypeName = "inode/broken-symlink";
            item.mimeComment = tr("Broken Link");
            return item;
        }
    }
    if (item.isDirectory) {
        // Many links to one huge folder would count it over and over, so a link's count stops early.
        const int most = item.isSymlink ? 1000 : INT_MAX;
        int count = 0;
        if (DIR *dir = ::opendir(QFile::encodeName(item.absolutePath).constData())) {
            while (const dirent *e = count < most ? ::readdir(dir) : nullptr)
                if (e->d_name[0] != '.' || (countHidden && strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0)) ++count;
            ::closedir(dir);
        }
        item.formattedSize = count == most ? tr("%1+ items").arg(count) : (count == 0) ? tr("Empty") : (count == 1 ? tr("1 item") : tr("%1 items").arg(count));
        item.mimeTypeName = "inode/directory";
        item.mimeComment = tr("Folder");
    } else {
        item.sizeBytes = info.size();
        item.formattedSize = shared(FileItem::formatFileSize(item.sizeBytes));
        const QMimeType mime = db.mimeTypeForFile(info);
        item.mimeTypeName = shared(mime.name());
        item.mimeComment = commentOf(mime);
    }
    return item;
}

// Icons belong to the GUI thread.
void FileSystemModel::setIcon(FileItem &item, const QMimeDatabase &db) {
    if (item.mimeTypeName == "inode/broken-symlink") {
        item.icon = QIcon::fromTheme("emblem-unreadable", QIcon::fromTheme("dialog-warning"));
    } else if (item.isDirectory) {
        item.icon = getFolderIcon(item.absolutePath, item.name);
    } else {
        const QMimeType mime = db.mimeTypeForName(item.mimeTypeName);
        item.icon = QIcon::fromTheme(mime.iconName(), QIcon::fromTheme(mime.genericIconName(), QIcon::fromTheme("text-x-generic")));
    }
}

// True when the file is readable text holding the words, or matching the expression.
static bool textMatches(const QFileInfo &info, const QString &text, const QRegularExpression &rx) {
    constexpr qint64 kLimit = 50 * 1024 * 1024;
    if (!info.isFile() || info.size() == 0 || info.size() > kLimit) return false;
    QFile file(info.filePath());
    if (!file.open(QIODevice::ReadOnly)) return false;
    QByteArray data = file.read(8192);
    if (data.contains('\0')) return false;                  // not text
    data += file.readAll();
    if (data.contains('\0')) return false;
    // Plain ASCII words, which is nearly every search, need no decoding.
    if (rx.pattern().isEmpty() && std::all_of(text.cbegin(), text.cend(), [](QChar c) { return c.unicode() < 128; }))
        return ::strcasestr(data.constData(), text.toLatin1().constData()) != nullptr;
    const QString content = QString::fromUtf8(data);
    return rx.pattern().isEmpty() ? content.contains(text, Qt::CaseInsensitive) : rx.match(content).hasMatch();
}

static bool passes(const SearchFilter &f, const QFileInfo &info, const QMimeDatabase &db) {
    if (f.days > 0 && info.lastModified() < QDate::currentDate().addDays(1 - f.days).startOfDay()) return false;
    if (f.minSize > 0 || f.maxSize > 0) {
        if (info.isDir() || info.size() < f.minSize || (f.maxSize > 0 && info.size() > f.maxSize)) return false;
    }
    if (f.category >= 0) {
        const bool dir = info.isDir();
        if (dir != (f.category == int(FileCategory::Folder))) return false;
        if (!dir && int(categoryOf(db.mimeTypeForFile(info).name(), false)) != f.category) return false;
    }
    return true;
}

void FileSystemModel::searchRecursive(const QString &pattern, bool isRegex, const SearchFilter &filter) {
    if (pattern.trimmed().isEmpty() && !filter.narrows()) {
        cancelSearch();
        return;
    }
    if (isVirtualPath(m_currentPath)) return;

    // One more letter can only narrow a finished search, so filter its rows and leave the disk alone.
    const bool narrower = m_isSearching && m_searchComplete && !isRegex && !m_searchRegex && !filter.contents && filter == m_searchFilter
                       && !m_searchPattern.isEmpty() && pattern != m_searchPattern && pattern.contains(m_searchPattern, Qt::CaseInsensitive);
    m_searchPattern = pattern;
    const uint searchId = ++m_alive->searchId;
    if (narrower) {
        QVector<FileItem> kept;
        for (const FileItem &item : std::as_const(m_items)) if (item.name.contains(pattern, Qt::CaseInsensitive)) kept << item;
        adopt(std::move(kept));
        emit directoryLoaded(m_currentPath, static_cast<int>(m_items.size()));
        return;
    }

    m_isSearching = true;
    m_searchComplete = false;
    m_searchRegex = isRegex;
    m_searchFilter = filter;
    m_expanded.clear();
    ++m_measureId;
    setSearchRunning(true);
    const QString rootPath = m_currentPath;
    const bool showHidden = m_showHidden;

    // One thread of its own at the lowest priority for processor and disk: anything else goes first.
    static QThreadPool *pool = []() { auto *p = new QThreadPool; p->setMaxThreadCount(1); p->setExpiryTimeout(-1); return p; }();
    auto alive = m_alive;
    pool->start([this, alive, searchId, rootPath, pattern, isRegex, showHidden, filter]() {
        static thread_local const bool quiet = []() {
            const auto tid = static_cast<id_t>(::syscall(SYS_gettid));
            ::setpriority(PRIO_PROCESS, tid, 19);
            constexpr int idleClass = 3 << 13;               // IOPRIO_PRIO_VALUE(IOPRIO_CLASS_IDLE, 0)
            return ::syscall(SYS_ioprio_set, 1, 0, idleClass) == 0;
        }();
        Q_UNUSED(quiet)

        QVector<FileItem> found;
        const QMimeDatabase mimeDb;
        QRegularExpression rx;
        if (isRegex) rx = QRegularExpression(pattern, QRegularExpression::CaseInsensitiveOption | QRegularExpression::MultilineOption);
        if (!rx.isValid()) rx = QRegularExpression(QRegularExpression::escape(pattern), QRegularExpression::CaseInsensitiveOption);   // half-typed
        const bool useRx = !rx.pattern().isEmpty();
        constexpr int kMaxHits = 3000;

        // Shows what there is so far. The guard keeps ~FileSystemModel from running between the check and the use of `this`.
        auto deliver = [&](bool finished) {
            QMutexLocker lock(&alive->mutex);
            if (!alive->alive) return;
            auto show = [this, searchId, rootPath, items = found, finished]() mutable {
                if (!m_isSearching || m_alive->searchId != searchId) return;
                for (FileItem &item : items) setIcon(item, m_mimeDb);
                if (finished) { m_searchComplete = items.size() < kMaxHits; setSearchRunning(false); }
                adopt(std::move(items));
                emit directoryLoaded(rootPath, static_cast<int>(m_items.size()));
            };
            QMetaObject::invokeMethod(this, [this, show]() mutable {
                if (m_reloadsPaused) m_heldResults = show;       // new rows would close the name editor
                else show();
            }, Qt::QueuedConnection);
        };

        // Level by level, so the nearest matches come first. readdir gives name and kind in one go;
        // the costly part, asking for a file's details, is done for matching names only.
        QList<QByteArray> folders { QFile::encodeName(rootPath) };
        QElapsedTimer sinceShown;
        sinceShown.start();
        qsizetype shown = 0;
        while (!folders.isEmpty() && found.size() < kMaxHits) {
            const QByteArray folder = folders.takeFirst();
            DIR *dir = ::opendir(folder.constData());
            if (!dir) continue;
            const QByteArray prefix = folder.endsWith('/') ? folder : folder + '/';
            while (const dirent *e = ::readdir(dir)) {
                if (!alive->alive || alive->searchId != searchId) { ::closedir(dir); return; }
                if (e->d_name[0] == '.' && (!showHidden || !e->d_name[1] || (e->d_name[1] == '.' && !e->d_name[2]))) continue;
                const QByteArray path = prefix + e->d_name;
                bool isDir = e->d_type == DT_DIR;
                if (e->d_type == DT_UNKNOWN) {                // a few filesystems do not say
                    struct stat st;
                    isDir = ::lstat(path.constData(), &st) == 0 && S_ISDIR(st.st_mode);
                }
                if (isDir && path != "/proc" && path != "/sys" && path != "/dev") folders << path;
                if (filter.contents && (isDir || e->d_type == DT_FIFO || e->d_type == DT_SOCK)) continue;

                const QString name = QFile::decodeName(e->d_name);
                if (!filter.contents && !(useRx ? rx.match(name).hasMatch() : name.contains(pattern, Qt::CaseInsensitive))) continue;
                const QFileInfo info(QFile::decodeName(path));
                if (filter.narrows() && !passes(filter, info, mimeDb)) continue;
                if (filter.contents && !pattern.isEmpty() && !textMatches(info, pattern, rx)) continue;
                found << makeItem(info, mimeDb, showHidden);
                if (found.size() >= kMaxHits) break;
            }
            ::closedir(dir);
            if (found.size() != shown && sinceShown.elapsed() > 500) {
                shown = found.size();
                deliver(false);
                sinceShown.restart();
            }
        }
        deliver(true);
    });
}

void FileSystemModel::refresh() {
    if (m_reloadsPaused) { m_reloadPending = true; return; }
    if (m_isSearching) {
        m_searchComplete = false;
        searchRecursive(m_searchPattern, m_searchRegex, m_searchFilter);   // deleted or renamed hits must not linger
        return;
    }
    loadDirectoryInternal();
}

void FileSystemModel::adopt(QVector<FileItem> items) {
    beginResetModel();
    MemoryTrim::soon();       // the rows before, and whatever loading these took
    m_items = std::move(items);
    m_items.squeeze();
    m_fileCount = m_folderCount = 0;
    m_totalSize = 0;
    for (const FileItem &item : std::as_const(m_items)) {
        if (item.depth > 0) continue;          // the status bar counts this folder, not what is unfolded in it
        if (item.isDirectory) m_folderCount++;
        else { m_fileCount++; m_totalSize += item.sizeBytes; }
    }
    sortInternal();
    endResetModel();
}

QVector<FileItem> FileSystemModel::readFolder(const QString &folder) const {
    QDir::Filters filters = QDir::AllEntries | QDir::NoDotAndDotDot | QDir::System;
    if (m_showHidden) filters |= QDir::Hidden;
    QVector<FileItem> items;
    for (const QFileInfo &info : QDir(folder).entryInfoList(filters, QDir::NoSort)) {
        items.append(makeItem(info, m_mimeDb, m_showHidden));
        setIcon(items.last(), m_mimeDb);
    }
    return items;
}

// Adds the contents of every unfolded folder in the list, and of those inside them.
void FileSystemModel::appendUnfolded(QVector<FileItem> &items) const {
    if (m_expanded.isEmpty()) return;
    for (qsizetype i = 0; i < items.size(); ++i) {         // grows as it goes
        if (!items[i].isDirectory || items[i].isExpanded || !m_expanded.contains(items[i].absolutePath)) continue;
        items[i].isExpanded = true;
        const QString folder = items[i].absolutePath;
        const int depth = items[i].depth + 1;
        for (FileItem child : readFolder(folder)) {
            child.depth = depth;
            child.treeParent = folder;
            items.append(child);
        }
    }
}

bool FileSystemModel::loadArchive() {
    QString file, inner;
    if (!Archive::splitPath(m_currentPath, &file, &inner)) {
        emit directoryLoadError(m_currentPath, tr("The archive does not exist or has been removed."));
        return false;
    }
    ArchiveCache &cache = ArchiveCache::instance();
    const ArchiveCache::State state = cache.state(file);
    QVector<FileItem> items;
    if (state == ArchiveCache::Ready) {
        for (const Archive::Entry &e : cache.children(file, inner)) {
            FileItem item;
            item.name = e.path.section('/', -1);
            item.absolutePath = Archive::makePath(file, e.path);
            item.isDirectory = e.isDir;
            item.isSymlink = e.isLink;
            item.isWritable = false;
            item.isHidden = item.name.startsWith('.');
            item.lastModified = e.modified;
            item.permissionsString = e.permissions;
            if (e.isDir) {
                item.mimeTypeName = "inode/directory";
                item.mimeComment = tr("Folder");
            } else {
                item.sizeBytes = e.size;
                item.formattedSize = FileItem::formatFileSize(e.size);
                const QMimeType mime = m_mimeDb.mimeTypeForFile(item.name, QMimeDatabase::MatchExtension);
                item.mimeTypeName = mime.name();
                item.mimeComment = mime.comment().isEmpty() ? mime.name() : mime.comment();
            }
            setIcon(item, m_mimeDb);
            items.append(item);
        }
    }
    adopt(std::move(items));
    emit directoryLoaded(m_currentPath, static_cast<int>(m_items.size()));
    if (state == ArchiveCache::NeedsPassword) emit archivePasswordNeeded(file);
    else if (state == ArchiveCache::Failed) emit directoryLoadError(m_currentPath, tr("Cannot read this archive. %1").arg(cache.error(file)));
    return true;
}

void FileSystemModel::loadDirectoryInternal() {
    if (m_currentPath.isEmpty()) return;
    updateWatches();
    if (Archive::isPath(m_currentPath)) { loadArchive(); return; }

    QVector<FileItem> newItems;

    if (m_currentPath == "tags:" || m_currentPath == "tags://" || m_currentPath == "tag:" || m_currentPath == "tag://") {
        for (const TagInfo &t : TagManager::availableTags()) {
            FileItem item;
            item.name = t.displayName;
            item.absolutePath = "tag:" + t.name;
            item.isDirectory = true;
            item.type = FileType::Directory;
            item.mimeTypeName = "inode/directory";
            item.mimeComment = tr("Color Tag Folder");

            QStringList files = TagManager::instance().getFilesForTag(t.name);
            item.formattedSize = tr("%1 item(s)").arg(files.size());

            QPixmap pix(64, 64);
            pix.fill(Qt::transparent);
            QPainter p(&pix);
            p.setRenderHint(QPainter::Antialiasing, true);

            QIcon folderIcon = QIcon::fromTheme("folder", QIcon::fromTheme("folder-open"));
            folderIcon.paint(&p, QRect(0, 0, 64, 64));

            p.setBrush(t.color);
            p.setPen(QPen(QColor(0, 0, 0, 160), 1.5));
            p.drawEllipse(38, 38, 22, 22);
            p.end();

            item.icon = QIcon(pix);
            newItems.append(item);
        }
    } else if (m_currentPath.startsWith("recent:") || m_currentPath.startsWith("tag:")) {
        RecentFilesProvider::instance().update();
        const QStringList paths = m_currentPath.startsWith("recent:") ? RecentFilesProvider::instance().recentFilePaths(80)
                                                                      : TagManager::instance().getFilesForTag(m_currentPath.mid(4));
        for (const QString &p : paths) {
            const QFileInfo info(p);
            if (!info.exists()) continue;
            newItems.append(makeItem(info, m_mimeDb, m_showHidden));
            setIcon(newItems.last(), m_mimeDb);
        }
    } else {
        QFileInfo dirInfo(m_currentPath);
        if (!dirInfo.exists()) {
            emit directoryLoadError(m_currentPath, tr("'%1' no longer exists.").arg(dirInfo.fileName()));
            return;
        }
        if (!dirInfo.isReadable()) {
            emit directoryLoadError(m_currentPath, tr("Permission Denied: Cannot access '%1'.").arg(dirInfo.fileName()));
            return;
        }
        newItems = readFolder(m_currentPath);
        appendUnfolded(newItems);
    }

    adopt(std::move(newItems));
    measureFolders();
    emit directoryLoaded(m_currentPath, static_cast<int>(m_items.size()));
}

QString FileSystemModel::permissionString(const QFile::Permissions &p) {
    QString perm = "---------";
    if (p & QFile::ReadOwner)   perm[0] = 'r';
    if (p & QFile::WriteOwner)  perm[1] = 'w';
    if (p & QFile::ExeOwner)    perm[2] = 'x';
    if (p & QFile::ReadGroup)   perm[3] = 'r';
    if (p & QFile::WriteGroup)  perm[4] = 'w';
    if (p & QFile::ExeGroup)    perm[5] = 'x';
    if (p & QFile::ReadOther)   perm[6] = 'r';
    if (p & QFile::WriteOther)  perm[7] = 'w';
    if (p & QFile::ExeOther)    perm[8] = 'x';
    return perm;
}
