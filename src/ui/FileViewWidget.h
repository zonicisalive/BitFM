#pragma once

#include <QSet>
#include <QWidget>
#include <QDeadlineTimer>
#include <QTimer>
#include <QTableView>
#include <QListView>
#include <QStackedWidget>
#include <QMenu>
#include <QItemSelection>
#include <QStyledItemDelegate>
#include <QLabel>
#include <functional>
#include "FileSystemModel.h"
#include "FileFilterProxyModel.h"
#include "FileOperations.h"

class FileRowDelegate;
class FileGridDelegate;

class FileViewWidget : public QWidget {
    Q_OBJECT

public:
    explicit FileViewWidget(FileSystemModel *model, FileFilterProxyModel *proxyModel, QWidget *parent = nullptr);

    void setViewMode(ViewMode mode);
    ViewMode viewMode() const;
    void sortBy(int column, Qt::SortOrder order);
    void setFollowsSettings(bool on) { m_followsSettings = on; }     // sorted as the settings say

    void setGridIconSize(int size);
    static constexpr int kDefaultZoom = 56;
    static int zoomStep(int size) { return qMax(6, size / 8); } // proportional: 24..192 in ~12 notches
    void fitNameColumn();
    void handleDroppedFiles(const QStringList &sourcePaths, const QString &destDir, Qt::DropAction action);
    bool commitRename(const QString &path, const QString &newName);   // from the editor in the view
    void setRenaming(bool on);
    // Unpacks entries of the archive on show to a private folder, then hands over the real files.
    void withRealFiles(const QStringList &archivePaths, const std::function<void(const QStringList &files)> &use);
    int gridIconSize() const;

    QStringList selectedPaths() const;
    void selectAll();
    void openSelected();
    void focusFirst();
    void focusView() { if (QAbstractItemView *v = currentActiveView()) v->setFocus(); }
    // In a file dialog letters jump to names and files are handed back instead of launched.
    void setPickerMode(bool on) { m_pickerMode = on; }
    void setMultipleSelection(bool multiple);
    void invertSelection();
    void showColumnMenu(const QPoint &pos);
    void selectAfterLoad(const QStringList &paths);   // apply once the model has reloaded
    void setSpringTarget(const QString &folder);      // folder hovered mid-drag, empty to cancel
    void selectFile(const QString &filePath);
    void selectFiles(const QStringList &filePaths);

    bool hasClipboardFiles() const;
    bool isPathCut(const QString &path) const;
    QStringList getClipboardPaths(bool *outIsCut = nullptr) const;
    void updateViews();

    FileSystemModel* sourceModel() const;
    FileFilterProxyModel* proxyModel() const;

signals:
    void openPathRequested(const QString &path);
    void locationPasted(const QString &text);      // in a file dialog only
    void openInNewTabRequested(const QString &path);
    void backRequested();
    void forwardRequested();
    void statusMessageRequested(const QString &message);
    void fileSelectionChanged(const QStringList &selectedPaths);
    void zoomChanged(int newSize);
    void previewRequested();
    void searchRequested();

protected:
    void contextMenuEvent(QContextMenuEvent *event) override;
    void dragEnterEvent(QDragEnterEvent *event) override;
    void dragMoveEvent(QDragMoveEvent *event) override;
    void dropEvent(QDropEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void showEvent(QShowEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;

    void updateGridGeometry();
    void applyZoom();

public slots:
    void onDuplicateAction();
    void onCreateLinkAction();
    void onPasteAsLinkAction();
    void onCopyPathAction();
    void onCopyUriAction();
    void onRenameAction();
    void onBatchRenameAction();
    void onTrashAction();
    void onDeletePermanentlyAction();
    void onCopyAction();
    void onCutAction();
    void onPasteAction();
    void onNewFolderAction();
    void onNewFileAction();
    void onPropertiesAction();
    void onSelectPatternAction();

private slots:
    void onItemDoubleClicked(const QModelIndex &proxyIndex);
    void onSelectionChanged(const QItemSelection &selected, const QItemSelection &deselected);
    void onCustomContextMenuRequested(const QPoint &pos);
    void onOpenInTerminalAction();

    // New features slots
    void onExtractHereAction();
    void onExtractToFolderAction();
    void onExtractToAction();
    void onCreateArchiveAction();
    void onGitDiffAction();
    void onGitLogAction();

private:
    bool handleKey(QKeyEvent *ke);
    void restoreAfterReload(const QString &path);
    void compressSelected(const QString &format);
    void showArchiveMenu(QMenu &menu, const QStringList &selected);
    void addCustomActions(QMenu &menu, const QStringList &selected);
    bool refuseInArchive();
    bool refuseToWrite();               // says so and returns true where nothing can be changed
    bool toggleFolderAt(const QPoint &pos);
    bool unfoldKey(int key);
    void updateGroupRows();
    void syncListFeatures();

    bool m_pickerMode = false;
    bool m_restoring = false;
    QString m_loadedPath;                 // folder the current selection belongs to
    QStringList m_lastSelection;
    int m_scrollBeforeReload = 0;
    QStringList m_selectAfterLoad;
    QTimer m_springTimer;                 // spring-loaded folders: hover while dragging to enter
    QString m_springPath;
    QString folderAtViewportPos(QObject *viewport, const QPoint &pos) const;
    QDeadlineTimer m_selectArmed;
    int m_renaming = 0;                   // name editors alive; a closed one lingers a moment
    bool m_hadGroups = false;
    QPoint m_dropPos;                     // where and how the last drop happened
    Qt::KeyboardModifiers m_dropModifiers;

    void setupTableView();
    void setupListView();
    void setupCompactView();

    FileSystemModel *m_sourceModel;
    FileFilterProxyModel *m_proxyModel;
    FileOperations m_fileOps;
    ViewMode m_viewMode = ViewMode::DetailedList;
    int m_currentGridSize = 56;

    QStackedWidget *m_stackedWidget;
    QTableView *m_tableView;
    QListView *m_listView;
    QListView *m_compactView = nullptr;
    FileRowDelegate *m_rowDelegate = nullptr;
    QAbstractItemView* currentActiveView() const;

    // Empty state placeholder
    QWidget *m_emptyStateWidget = nullptr;
    QLabel *m_emptyStateIcon = nullptr;
    QLabel *m_emptyStateText = nullptr;
    void updateEmptyState();

    // Clipboard state
    QStringList m_clipboardPaths;
    QStringList m_pendingSelectPaths;
    bool m_isCutOperation = false;
    bool m_followsSettings = true;
    mutable bool m_cutKnown = false;
    mutable QSet<QString> m_cutPaths;
    bool m_inUpdateGrid = false;
};
