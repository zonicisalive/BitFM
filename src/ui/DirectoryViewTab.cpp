#include "DirectoryViewTab.h"
#include "ThemeManager.h"
#include "UserEnvironment.h"
#include "AppSettings.h"
#include "AppLauncher.h"
#include "Archive.h"
#include <QInputDialog>
#include <QVBoxLayout>
#include <QUrl>
#include <QDir>
#include <QFileInfo>
#include <QIcon>
#include <QMenu>
#include <QMessageBox>

DirectoryViewTab::DirectoryViewTab(QWidget *parent)
    : DirectoryViewTab(QDir::homePath(), parent) {}

DirectoryViewTab::DirectoryViewTab(const QString &initialPath, QWidget *parent)
    : QWidget(parent)
{
    m_fileModel  = new FileSystemModel(this);
    m_fileModel->setShowHidden(AppSettings::instance().showHiddenFiles());
    m_proxyModel = new FileFilterProxyModel(this);
    m_proxyModel->setSourceModel(m_fileModel);

    setupUi();
    m_fileView->setViewMode(static_cast<ViewMode>(AppSettings::instance().viewMode()));
    m_fileView->setGridIconSize(AppSettings::instance().zoomLevel());
    setFollowsSettings(!s_current);
    navigateTo(initialPath, false);

    // Keep all tabs in sync with global settings
    connect(&AppSettings::instance(), &AppSettings::showHiddenFilesChanged, this, [this](bool show) {
        m_fileModel->setShowHidden(show);
    });
    connect(&AppSettings::instance(), &AppSettings::viewModeChanged, this, [this](int mode) {
        if (!m_followsSettings) return;
        m_fileView->setViewMode(static_cast<ViewMode>(mode));
    });
    connect(&AppSettings::instance(), &AppSettings::zoomLevelChanged, this, [this](int level) {
        m_fileView->setGridIconSize(level);
    });

    m_searchDebounceTimer.setSingleShot(true);
    m_searchDebounceTimer.setInterval(180);
    connect(&m_searchDebounceTimer, &QTimer::timeout, this, [this]() {
        if (m_searchActive) m_fileModel->searchRecursive(m_lastSearchPattern, m_lastSearchRegex, m_lastSearchFilter);
    });
}

QPointer<DirectoryViewTab> DirectoryViewTab::s_current;

void DirectoryViewTab::setFollowsSettings(bool on) {
    m_followsSettings = on;
    m_fileView->setFollowsSettings(on);
    m_fileModel->setFollowsSettings(on);
}

// The settings hold the view of the tab in use, for the menus and for new tabs.
void DirectoryViewTab::takeOverSettings() {
    if (s_current == this) return;
    if (s_current) s_current->setFollowsSettings(false);
    s_current = this;
    shareView();
    setFollowsSettings(true);
}

void DirectoryViewTab::shareView() {
    const int mode = int(m_fileView->viewMode()), column = m_fileModel->sortColumn();
    const Qt::SortOrder order = m_fileModel->sortOrder();
    AppSettings &st = AppSettings::instance();
    st.setViewMode(mode);
    st.setSortColumn(column);
    st.setSortOrder(order);
}

void DirectoryViewTab::setupUi() {
    QVBoxLayout *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    m_errorBanner = new ErrorBannerWidget(this);
    layout->addWidget(m_errorBanner);

    m_trashBar = new TrashBarWidget(this);
    layout->addWidget(m_trashBar);

    m_fileView = new FileViewWidget(m_fileModel, m_proxyModel, this);
    layout->addWidget(m_fileView, 1);

    // Connections
    connect(m_fileView, &FileViewWidget::openInNewTabRequested, this, &DirectoryViewTab::openInNewTabRequested);
    connect(m_fileView, &FileViewWidget::backRequested, this, &DirectoryViewTab::navigateBack);
    connect(m_fileView, &FileViewWidget::forwardRequested, this, &DirectoryViewTab::navigateForward);
    connect(m_fileView, &FileViewWidget::openPathRequested, this, [this](const QString &path) {
        // Only for items listed here: going up out of the Trash is plain navigation.
        if (FileOperations::isTrashPath(m_currentPath) && path.startsWith(m_currentPath + "/")) {
            auto res = QMessageBox::question(this, tr("Restore Item"),
                tr("Do you want to restore '%1' from the Trash?").arg(QFileInfo(path).fileName()),
                QMessageBox::Yes | QMessageBox::No, QMessageBox::Yes);
            if (res == QMessageBox::Yes) {
                FileOperations ops;
                ops.restoreFromTrash({ path }, this);
            }
            return;
        }
        if (Archive::isPath(path)) {
            const FileItem *item = m_fileModel->itemAt(m_fileModel->findRowByPath(path));
            if (!item || item->isDirectory) { navigateTo(path); return; }
            m_fileView->withRealFiles({ path }, [this](const QStringList &files) {
                if (Archive::isBrowsable(files.first())) navigateTo(Archive::makePath(files.first()));   // an archive in an archive
                else AppLauncher::instance().openPath(files.first());
            });
        } else if (FileSystemModel::isVirtualPath(path) || QFileInfo(path).isDir()) {
            navigateTo(path);
        } else if (Archive::isBrowsable(path)) {
            navigateTo(Archive::makePath(path));
        } else {
            AppLauncher::instance().openPath(path);
        }
    });
    connect(m_fileView, &FileViewWidget::statusMessageRequested, this, &DirectoryViewTab::statusMessageRequested);
    connect(m_fileView, &FileViewWidget::fileSelectionChanged, this, [this](const QStringList &selected) {
        updateTrashBar();
        emit fileSelectionChanged(selected);
    });
    connect(m_fileView, &FileViewWidget::zoomChanged, this, &DirectoryViewTab::zoomChanged);
    connect(m_fileView, &FileViewWidget::previewRequested, this, &DirectoryViewTab::quickPreviewRequested);
    connect(m_fileView, &FileViewWidget::searchRequested, this, &DirectoryViewTab::openSearch);

    connect(m_fileModel, &FileSystemModel::directoryLoaded, this, &DirectoryViewTab::onDirectoryLoaded);
    connect(m_fileModel, &FileSystemModel::archivePasswordNeeded, this, &DirectoryViewTab::askArchivePassword);
    connect(m_fileModel, &FileSystemModel::searchRunningChanged, this, &DirectoryViewTab::searchRunningChanged);
    connect(m_fileModel, &FileSystemModel::directoryLoadError, this, &DirectoryViewTab::onDirectoryLoadError);

    connect(m_proxyModel, &FileFilterProxyModel::filterChanged, this, &DirectoryViewTab::onFilterChanged);

    connect(m_trashBar, &TrashBarWidget::restoreRequested, this, [this]() {
        QStringList sel = m_fileView->selectedPaths();
        if (sel.isEmpty()) {
            QString trashFiles = UserEnvironment::userTrashPath() + "/files";
            if (m_currentPath != QDir::cleanPath(trashFiles)) return;       // a folder in the Trash is not all of it
            QDir dir(trashFiles);
            for (const QFileInfo &fi : dir.entryInfoList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden)) {
                sel.append(fi.absoluteFilePath());
            }
        }
        if (!sel.isEmpty()) {
            FileOperations ops;
            ops.restoreFromTrash(sel, this);
        }
    });

    connect(m_trashBar, &TrashBarWidget::deleteRequested, this, [this]() {
        QStringList sel = m_fileView->selectedPaths();
        if (!sel.isEmpty()) {
            if (!FileOperations::confirmDelete(this, sel)) return;
            FileOperations ops;
            ops.deletePermanently(sel, this);
        }
    });

    connect(m_trashBar, &TrashBarWidget::emptyTrashRequested, this, [this]() {
        FileOperations ops;
        ops.emptyTrash(this);
    });
}

QString DirectoryViewTab::currentPath()       const { return m_currentPath; }
FileSystemModel* DirectoryViewTab::fileModel() const { return m_fileModel; }
FileFilterProxyModel* DirectoryViewTab::proxyModel() const { return m_proxyModel; }
FileViewWidget* DirectoryViewTab::fileView()  const { return m_fileView; }
bool DirectoryViewTab::canGoUp() const { return !FileSystemModel::parentOf(m_currentPath).isEmpty(); }
ErrorBannerWidget* DirectoryViewTab::errorBanner() const { return m_errorBanner; }
TrashBarWidget* DirectoryViewTab::trashBar() const { return m_trashBar; }
QStringList DirectoryViewTab::selectedPaths() const { return m_fileView->selectedPaths(); }

QString DirectoryViewTab::currentFolderName() const {
    if (m_currentPath == "/") return "/";
    QString archive, inner;
    if (Archive::splitPath(m_currentPath, &archive, &inner)) return QFileInfo(inner.isEmpty() ? archive : inner).fileName();
    QFileInfo info(m_currentPath);
    return info.fileName().isEmpty() ? m_currentPath : info.fileName();
}

bool DirectoryViewTab::navigateTo(const QString &path, bool recordHistory) {
    QString clean = QDir::cleanPath(path);
    if (clean.isEmpty()) return false;

    if (m_searchActive) {
        closeSearch();
    }

    // Remember how this folder was being viewed, so it looks the same next time.
    if (!m_currentPath.isEmpty() && m_currentPath != clean) {
        AppSettings::instance().rememberFolderView(m_currentPath, { int(m_fileView->viewMode()), m_fileModel->sortColumn(), m_fileModel->sortOrder() });
    }

    // Remember where the cursor was, so coming back here later lands on the same item.
    if (!m_currentPath.isEmpty() && m_currentPath != clean && m_fileView) {
        const QStringList sel = m_fileView->selectedPaths();
        if (!sel.isEmpty()) {
            if (m_lastSelected.size() > 500) m_lastSelected.clear();   // ponytail: plain cap, an LRU buys nothing here
            m_lastSelected.insert(m_currentPath, sel.first());
        }
    }
    // Going up selects the folder we came out of, however the move was triggered.
    if (FileSystemModel::parentOf(m_currentPath) == clean) {
        QString archive, inner;
        const bool leaving = Archive::splitPath(m_currentPath, &archive, &inner) && inner.isEmpty();
        m_lastSelected.insert(clean, leaving ? archive : m_currentPath);
    }

    if (m_pendingSelectPaths.isEmpty()) {
        const QString remembered = m_lastSelected.value(clean);
        if (!remembered.isEmpty()) m_pendingSelectPaths = { remembered };   // armed before the load, which may finish inside setDirectory()
    }

    // Only touch history/state once the model accepted the directory (missing or unreadable dirs emit directoryLoadError).
    if (!m_fileModel->setDirectory(clean)) {
        m_pendingSelectPaths.clear();
        return false;
    }

    if (recordHistory && !m_currentPath.isEmpty() && m_currentPath != clean) {
        m_backStack.push(m_currentPath);
        m_forwardStack.clear();
    }

    m_currentPath = clean;
    // Restore the folder's own view mode and sort, if it has one.
    if (const AppSettings::FolderView v = AppSettings::instance().folderView(clean); v.isValid()) {
        m_fileView->setViewMode(static_cast<ViewMode>(v.mode));
        m_fileView->sortBy(v.sortColumn, v.sortOrder);
        if (m_followsSettings) shareView();
    }
    updateNavigationButtons();
    updateTrashBar();
    emit pathChanged(m_currentPath);
    emit tabTitleChanged(currentFolderName());
    return true;
}

void DirectoryViewTab::navigateToAndSelect(const QString &filePath) {
    navigateToAndSelect(QStringList{ filePath });
}

void DirectoryViewTab::navigateToAndSelect(const QStringList &filePaths) {
    if (filePaths.isEmpty()) return;

    QString first = filePaths.first();
    if (first.startsWith("file://")) {
        first = QUrl(first).toLocalFile();
    }
    QFileInfo fi(first);
    QString targetDir = fi.isDir() ? fi.absoluteFilePath() : fi.absolutePath();

    m_pendingSelectPaths = filePaths;
    navigateTo(targetDir);
    if (m_fileView) {
        m_fileView->selectFiles(filePaths);
    }
}

void DirectoryViewTab::navigateBack() {
    if (m_backStack.isEmpty()) return;
    const QString from = m_currentPath;
    if (navigateTo(m_backStack.pop(), false)) m_forwardStack.push(from);
    updateNavigationButtons(); // a vanished directory is dropped from history
}
void DirectoryViewTab::navigateForward() {
    if (m_forwardStack.isEmpty()) return;
    const QString from = m_currentPath;
    if (navigateTo(m_forwardStack.pop(), false)) m_backStack.push(from);
    updateNavigationButtons();
}
void DirectoryViewTab::navigateUp() {
    if (const QString up = FileSystemModel::parentOf(m_currentPath); !up.isEmpty()) navigateTo(up);
}
void DirectoryViewTab::navigateHome() {
    navigateTo(UserEnvironment::realUserHome());
}
void DirectoryViewTab::refresh() { m_fileModel->refresh(); }

void DirectoryViewTab::toggleHiddenFiles() {
    AppSettings::instance().setShowHiddenFiles(!m_fileModel->showHidden());
}

void DirectoryViewTab::toggleViewMode() {
    if (!m_fileView) return;
    ViewMode current = m_fileView->viewMode();
    ViewMode newMode;
    if (current == ViewMode::IconGrid) {
        newMode = ViewMode::DetailedList;
    } else if (current == ViewMode::DetailedList) {
        newMode = ViewMode::Compact;
    } else {
        newMode = ViewMode::IconGrid;
    }

    m_fileView->setViewMode(newMode);
    AppSettings::instance().setViewMode(static_cast<int>(newMode));
}

void DirectoryViewTab::openSearch() {
    m_searchActive = true;
    emit searchOpenRequested();
}

void DirectoryViewTab::applySearch(const QString &pattern, bool isRegex, const SearchFilter &filter) {
    m_searchActive = true;
    m_lastSearchPattern = pattern.trimmed();
    m_lastSearchRegex = isRegex;
    m_lastSearchFilter = filter;

    if (m_lastSearchPattern.isEmpty() && !filter.narrows()) {
        m_searchDebounceTimer.stop();
        m_fileModel->cancelSearch();
        m_proxyModel->setSearchPattern(QString());
    } else {
        // 1. Instant 0ms local directory filter; it knows names only
        m_proxyModel->setSearchPattern(filter.isActive() ? QString() : m_lastSearchPattern, isRegex);
        // 2. Debounced background recursive search across subfolders
        m_searchDebounceTimer.start(filter.contents ? 400 : 180);
    }
}

// A path typed or pasted into the filter box is a destination, not a pattern: go there and put
// the cursor on the item, rather than filtering the current folder by its text. Only acted on
// when the user presses Enter, since every keystroke of a path is itself a valid path.
bool DirectoryViewTab::revealPath(const QString &text) {
    // A bare word is a search term, not a path
    if (!text.contains('/') && !UserEnvironment::looksLikePath(text)) return false;
    const QString base = m_currentPath.startsWith('/') ? m_currentPath : UserEnvironment::realUserHome();
    const QString candidate = UserEnvironment::resolveTypedPath(text, base);
    if (candidate.isEmpty()) return false;

    const QFileInfo info(candidate);
    if (!info.exists()) return false;
    if (info.isDir()) navigateTo(candidate);
    else navigateToAndSelect(candidate);
    return true;
}

void DirectoryViewTab::closeSearch() {
    if (!m_searchActive) return;
    m_searchActive = false;
    m_searchDebounceTimer.stop();
    m_lastSearchPattern.clear();
    if (m_fileModel) m_fileModel->cancelSearch();
    if (m_proxyModel) m_proxyModel->setSearchPattern(QString());
}

// Asked when even the list of files is encrypted.
void DirectoryViewTab::askArchivePassword(const QString &archive) {
    if (m_passwordDialog) return;
    auto *dlg = new QInputDialog(window());
    m_passwordDialog = dlg;
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    dlg->setWindowTitle(tr("Password Required"));
    const QString name = QFileInfo(archive).fileName();
    dlg->setLabelText(ArchiveCache::instance().password(archive).isEmpty()
        ? tr("'%1' is protected. Enter its password:").arg(name) : tr("That password does not open '%1'. Try again:").arg(name));
    dlg->setTextEchoMode(QLineEdit::Password);
    connect(dlg, &QDialog::finished, this, [this, dlg, archive](int result) {
        m_passwordDialog = nullptr;
        if (result == QDialog::Accepted && !dlg->textValue().isEmpty()) {
            ArchiveCache::instance().setPassword(archive, dlg->textValue());
            m_fileModel->refresh();
        } else if (Archive::isPath(m_currentPath)) {
            navigateTo(QFileInfo(archive).absolutePath());
        }
    });
    dlg->open();
}

void DirectoryViewTab::showErrorMessage(const QString &title, const QString &message) {
    m_errorBanner->showMessage(title, message, BannerType::Error);
}

void DirectoryViewTab::updateNavigationButtons() {
    emit navStateChanged(canGoBack(), canGoForward(), canGoUp());
}

void DirectoryViewTab::updateTrashBar() {
    if (!m_trashBar) return;
    if (FileOperations::isTrashPath(m_currentPath)) {
        m_trashBar->show();
        int totalItems = m_fileModel ? m_fileModel->rowCount() : 0;
        int selectedItems = m_fileView ? m_fileView->selectedPaths().size() : 0;
        m_trashBar->updateTrashState(totalItems, selectedItems);
    } else {
        m_trashBar->hide();
    }
}

void DirectoryViewTab::onDirectoryLoaded(const QString &, int itemCount) {
    m_errorBanner->hideMessage();
    updateTrashBar();
    if (!m_pendingSelectPaths.isEmpty() && m_fileView) {
        m_fileView->selectFiles(m_pendingSelectPaths);
        m_pendingSelectPaths.clear();
    }
    if (m_searchActive) {
        if (m_fileModel->isSearching()) {
            m_proxyModel->setSearchPattern(QString());
            emit searchMatchCount(itemCount, itemCount);
        } else {
            emit searchMatchCount(m_proxyModel->matchCount(), itemCount);
        }
    }
}

void DirectoryViewTab::onDirectoryLoadError(const QString &path, const QString &errorMessage) {
    // The open folder was deleted or unmounted: step back to what is left of its path.
    if (path == m_currentPath && path.startsWith('/') && !QFileInfo::exists(path))
        navigateTo(UserEnvironment::nearestExistingDir(path), false);
    m_errorBanner->showMessage(tr("Cannot Access Folder"), errorMessage, BannerType::Error);
    emit statusMessageRequested(errorMessage);
}

void DirectoryViewTab::onFilterChanged(int matching, int total) {
    if (m_searchActive) emit searchMatchCount(matching, total);
}
