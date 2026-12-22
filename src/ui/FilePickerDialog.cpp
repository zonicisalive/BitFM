#include "FilePickerDialog.h"
#include <QPainter>
#include "CardDialog.h"
#include "HeaderBar.h"
#include "TransferPanel.h"
#include "ThemeManager.h"
#include "AppSettings.h"
#include "UserEnvironment.h"
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QToolBar>
#include <QFileInfo>
#include <QDir>
#include <QMessageBox>
#include <QInputDialog>
#include <QShortcut>
#include <QKeySequence>
#include <QToolTip>
#include <QSettings>
#include <QRegularExpression>
#include <QCheckBox>
#include <QGridLayout>
#include <QMenu>
#include <QMimeDatabase>

FilePickerDialog::FilePickerDialog(PickerMode mode, const QString &initialPath,
                                   const QString &defaultName, QWidget *parent)
    : QDialog(parent), m_mode(mode), m_defaultName(defaultName)
{
    // Without a folder from the caller, reopen where the last file was picked.
    m_initialPath = initialPath.isEmpty() ? QSettings().value("picker/lastFolder").toString() : QFileInfo(initialPath).absoluteFilePath();
    if (m_initialPath.isEmpty()) m_initialPath = UserEnvironment::realUserHome();
    if (QFileInfo(m_initialPath).isFile()) {
        if (m_defaultName.isEmpty()) m_defaultName = QFileInfo(m_initialPath).fileName();
        m_initialPath = QFileInfo(m_initialPath).absolutePath();
    }

    if (m_mode == PickerMode::SaveFile) {
        setWindowTitle(tr("Save File — BitFM"));
    } else if (m_mode == PickerMode::OpenFile) {
        setWindowTitle(tr("Open File — BitFM"));
    } else {
        setWindowTitle(tr("Select Folder — BitFM"));
    }

    resize(880, 580);
    setMinimumSize(680, 440);

    if (m_mode == PickerMode::SaveFile && m_defaultName.isEmpty()) {
        m_defaultName = "Untitled";
    }

    m_fileModel = new FileSystemModel(this);
    m_fileModel->setShowHidden(AppSettings::instance().showHiddenFiles());
    m_proxyModel = new FileFilterProxyModel(this);
    m_proxyModel->setSourceModel(m_fileModel);
    if (m_mode == PickerMode::ChooseFolder) {
        m_proxyModel->setDirectoriesOnly(true);
    }

    setupUi();
    if (!navigateTo(UserEnvironment::nearestExistingDir(m_initialPath), false))
        navigateTo(UserEnvironment::realUserHome(), false);

    if (m_fileNameEdit) {
        m_fileNameEdit->setFocus();
        if (m_mode == PickerMode::ChooseFolder) {
            m_fileNameEdit->selectAll();
        } else {
            // Typing replaces the name and keeps the extension, all of it for ".tar.gz"
            const qsizetype suffix = QMimeDatabase().suffixForFileName(m_defaultName).size();
            const qsizetype dot = suffix > 0 ? m_defaultName.size() - suffix - 1 : m_defaultName.lastIndexOf('.');
            m_fileNameEdit->setSelection(0, int(dot > 0 ? dot : m_defaultName.size()));
        }
    }
}

void FilePickerDialog::setupUi() {
    QVBoxLayout *mainLayout = new QVBoxLayout(this);
    mainLayout->setContentsMargins(0, 0, 0, 0);
    mainLayout->setSpacing(0);

    mainLayout->setContentsMargins(8, 8, 8, 8);
    mainLayout->setSpacing(8);

    // 1. Header bar (nav + breadcrumb/search + picker tools), same widget as the main window
    m_header = new HeaderBar(false, this);
    m_breadcrumbBar = m_header->breadcrumb();
    m_searchBar = m_header->searchBar();
    connect(m_header, &HeaderBar::backRequested,    this, &FilePickerDialog::navigateBack);
    connect(m_header, &HeaderBar::forwardRequested, this, &FilePickerDialog::navigateForward);
    connect(m_header, &HeaderBar::upRequested,      this, &FilePickerDialog::navigateUp);
    connect(m_header, &HeaderBar::homeRequested,    this, &FilePickerDialog::navigateHome);

    m_actSearch = new QAction(ThemeManager::glyph("edit-find", "search"), tr("Search (Ctrl+F)"), this);
    m_actSearch->setCheckable(true);
    connect(m_actSearch, &QAction::triggered, this, &FilePickerDialog::toggleSearch);
    m_actNewFolder = new QAction(ThemeManager::glyph("folder-new"), tr("New Folder (Ctrl+Shift+N)"), this);
    connect(m_actNewFolder, &QAction::triggered, this, &FilePickerDialog::createNewFolder);
    m_actToggleHidden = new QAction(ThemeManager::glyph("view-hidden"), tr("Show Hidden Files (Ctrl+H)"), this);
    m_actToggleHidden->setCheckable(true);
    m_actToggleHidden->setChecked(m_fileModel->showHidden());
    connect(&AppSettings::instance(), &AppSettings::showHiddenFilesChanged, this, [this](bool on) {
        m_fileModel->setShowHidden(on);
        m_actToggleHidden->setChecked(on);
    });
    connect(m_actToggleHidden, &QAction::triggered, this, &FilePickerDialog::toggleHiddenFiles);
    m_actToggleViewMode = new QAction(ThemeManager::glyph("view-list-icons"), tr("Toggle View Mode"), this);
    connect(m_actToggleViewMode, &QAction::triggered, this, &FilePickerDialog::toggleViewMode);
    m_header->setToolActions({ m_actSearch, m_actNewFolder, m_actToggleHidden, m_actToggleViewMode });

    connect(m_breadcrumbBar, &BreadcrumbBar::pathChanged, this, &FilePickerDialog::goToLocation);
    connect(m_breadcrumbBar, &BreadcrumbBar::pathNavigationError, this, [this](const QString &, const QString &msg) {
        showLocationError(msg);
    });
    connect(m_fileModel, &FileSystemModel::directoryLoadError, this, [this](const QString &path, const QString &msg) {
        // The open folder was deleted or unmounted: step back to what is left of its path.
        if (path == m_fileModel->currentDirectory() && path.startsWith('/') && !QFileInfo::exists(path))
            navigateTo(UserEnvironment::nearestExistingDir(path), false);
        showLocationError(msg);
    });

    connect(m_searchBar, &SearchBarWidget::searchChanged, this, &FilePickerDialog::onSearchChanged);
    connect(m_proxyModel, &FileFilterProxyModel::filterChanged, this, &FilePickerDialog::onFilterChanged);
    // Enter in the search field: "sub/dir" style text is a location; otherwise open the only match or move on to the list.
    connect(m_searchBar, &SearchBarWidget::searchSubmitted, this, [this](const QString &text) {
        if (text.isEmpty()) return;
        if (text.contains('/')) {
            const QString path = UserEnvironment::resolveTypedPath(text, baseDir());
            if (QFileInfo::exists(path)) { closeSearch(); goToLocation(path); }
            else showLocationError(tr("The path '%1' does not exist.").arg(text));
            return;
        }
        if (m_proxyModel->rowCount() == 1) {
            const QString only = m_proxyModel->index(0, 0).data(FileSystemModel::PathRole).toString();
            closeSearch();
            goToLocation(only);
        } else {
            m_fileView->focusFirst();
        }
    });
    connect(m_searchBar, &SearchBarWidget::searchClosed, this, &FilePickerDialog::closeSearch);
    connect(m_fileModel, &FileSystemModel::searchRunningChanged, m_searchBar, &SearchBarWidget::setBusy);
    m_searchDebounceTimer.setSingleShot(true);
    connect(&m_searchDebounceTimer, &QTimer::timeout, this, [this]() {
        if (m_searchBar->isActive()) {
            m_fileModel->searchRecursive(m_lastSearchPattern, m_lastSearchRegex, m_searchBar->filter());
        }
    });

    // 3. Center Splitter with Places Sidebar + FileView
    QSplitter *splitter = new QSplitter(Qt::Horizontal, this);
    splitter->setHandleWidth(8);
    splitter->setChildrenCollapsible(false);

    m_sidebar = new SidebarWidget(this);
    m_sidebar->hideMenu();
    m_sidebar->setMinimumWidth(160);
    m_sidebar->setMaximumWidth(240);
    connect(m_sidebar, &SidebarWidget::locationSelected, this, [this](const QString &path) { navigateTo(path); });
    connect(m_sidebar, &SidebarWidget::locationInNewTabRequested, this, [this](const QString &path) { navigateTo(path); });   // no tabs here
    splitter->addWidget(m_sidebar);

    auto *contentCard = new CardWidget(this);
    auto *contentLayout = new QVBoxLayout(contentCard);
    contentLayout->setContentsMargins(1, 1, 1, 1);
    contentLayout->setSpacing(0);
    contentLayout->addWidget(m_header);

    m_fileView = new FileViewWidget(m_fileModel, m_proxyModel, contentCard);
    m_fileView->setPickerMode(true);
    m_fileView->setMultipleSelection(false);
    m_fileView->setViewMode(static_cast<ViewMode>(qBound(0, QSettings().value("picker/viewMode", int(ViewMode::IconGrid)).toInt(), 2)));
    connect(m_fileView, &FileViewWidget::openPathRequested, this, [this](const QString &path) {
        QTimer::singleShot(0, this, [this, path]() {
            if (FileSystemModel::isVirtualPath(path) || QFileInfo(path).isDir()) {
                navigateTo(path);
            } else if (m_mode != PickerMode::ChooseFolder) {
                if (!m_autoPaths.contains(path)) setAutoName({ path });   // Enter on several files keeps them all
                onActionAccept();
            }
        });
    });
    connect(m_fileView, &FileViewWidget::fileSelectionChanged, this, &FilePickerDialog::onFileSelectionChanged);
    connect(m_fileView, &FileViewWidget::locationPasted, this, &FilePickerDialog::editLocation);
    connect(m_fileView, &FileViewWidget::searchRequested, this, &FilePickerDialog::toggleSearch);
    contentLayout->addWidget(m_fileView, 1);
    splitter->addWidget(contentCard);

    connect(m_fileModel, &FileSystemModel::directoryLoaded, this, &FilePickerDialog::onDirectoryLoaded);

    splitter->setStretchFactor(0, 0);
    splitter->setStretchFactor(1, 1);
    splitter->setSizes({180, 700});
    mainLayout->addWidget(splitter, 1);
    mainLayout->addWidget(new TransferPanel(this));

    // 4. Bottom Control Bar
    QWidget *bottomBar = new QWidget(this);
    bottomBar->setObjectName("bottomBar");
    bottomBar->setStyleSheet(ThemeManager::css("QWidget#bottomBar { background: transparent; }"));

    QVBoxLayout *botVLayout = new QVBoxLayout(bottomBar);
    botVLayout->setContentsMargins(4, 0, 4, 0);
    botVLayout->setSpacing(8);

    // One grid for both rows, so the name and the type line up
    auto *row1 = new QGridLayout();
    row1->setHorizontalSpacing(8);
    row1->setVerticalSpacing(8);
    row1->setColumnStretch(1, 1);
    QLabel *fnLabel = new QLabel((m_mode == PickerMode::ChooseFolder) ? tr("Folder:") : tr("File name:"), bottomBar);
    fnLabel->setStyleSheet(ThemeManager::css("color: " + QString(ThemeManager::TEXT_PRIMARY) + "; font-weight: 500; min-width: 70px;"));
    m_fileNameEdit = new QLineEdit(bottomBar);
    m_fileNameEdit->setObjectName("FileNameEdit");
    m_fileNameEdit->setText(m_defaultName);
    m_fileNameEdit->setStyleSheet(ThemeManager::css(
        "QLineEdit {"
        "  background-color: " + ThemeManager::fieldColor() + ";"
        "  color: " + QString(ThemeManager::TEXT_PRIMARY) + ";"
        "  border: 1px solid " + QString(ThemeManager::BORDER) + ";"
        "  border-radius: 6px;"
        "  padding: 6px 10px;"
        "  font-size: 13px;"
        "}"
        "QLineEdit:focus {"
        "  border: 1px solid " + QString(ThemeManager::ACCENT) + ";"
        "}"
    ));
    // Enter reaches the default button by itself; handling it here too would answer twice.
    connect(m_fileNameEdit, &QLineEdit::textEdited, this, [this](const QString &text) {
        if (m_mode == PickerMode::SaveFile || !BreadcrumbBar::isPastedLocation(text)) return;
        m_fileNameEdit->clear();
        goToLocation(UserEnvironment::resolveTypedPath(text, baseDir()));
    });
    row1->addWidget(fnLabel, 0, 0);
    row1->addWidget(m_fileNameEdit, 0, 1);
    botVLayout->addLayout(row1);

    // Row 2: Filter combo & Buttons
    QHBoxLayout *row2 = new QHBoxLayout();
    QLabel *typeLabel = new QLabel(tr("Files of type:"), bottomBar);
    typeLabel->setStyleSheet(ThemeManager::css("color: " + QString(ThemeManager::TEXT_SECONDARY) + "; min-width: 70px;"));
    m_filterCombo = new QComboBox(bottomBar);
    m_filterCombo->addItem(tr("All Files (*)"), "*");
    m_filterCombo->addItem(tr("Documents (*.pdf, *.txt, *.md, *.docx)"), "*.pdf;*.txt;*.md;*.docx");
    m_filterCombo->addItem(tr("Images (*.png, *.jpg, *.jpeg, *.webp, *.svg)"), "*.png;*.jpg;*.jpeg;*.webp;*.svg");
    m_filterCombo->addItem(tr("Audio & Video (*.mp4, *.mkv, *.mp3, *.wav)"), "*.mp4;*.mkv;*.mp3;*.wav");
    m_filterCombo->setStyleSheet(ThemeManager::css(
        "QComboBox {"
        "  background-color: " + ThemeManager::fieldColor() + ";"
        "  color: " + QString(ThemeManager::TEXT_PRIMARY) + ";"
        "  border: 1px solid " + QString(ThemeManager::BORDER) + ";"
        "  border-radius: 6px;"
        "  padding: 4px 8px;"
        "}"
    ));
    m_filterCombo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_filterCombo->setMinimumContentsLength(10);
    m_filterCombo->setMaximumWidth(320);
    m_filterCombo->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);

    connect(m_filterCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int idx) {
        if (idx < 0) return;
        if (m_ownFilters) { m_proxyModel->setGlobs(m_filterCombo->itemData(idx).toStringList()); return; }
        QString filterData = m_filterCombo->itemData(idx).toString();
        if (filterData.isEmpty()) filterData = m_filterCombo->itemText(idx);
        m_proxyModel->setFileTypeFilter(filterData);
    });

    if (m_mode == PickerMode::ChooseFolder) {
        typeLabel->hide();
        m_filterCombo->hide();
    } else {
        row1->addWidget(typeLabel, 1, 0);
        row2->addWidget(m_filterCombo, 10);
    }
    row2->addStretch(1);

    m_cancelBtn = new QPushButton(tr("Cancel"), bottomBar);
    m_cancelBtn->setStyleSheet(ThemeManager::css(
        "QPushButton {"
        "  background: " + QString(ThemeManager::BG_BASE) + ";"
        "  color: " + QString(ThemeManager::TEXT_PRIMARY) + ";"
        "  border: 1px solid " + QString(ThemeManager::BORDER) + ";"
        "  border-radius: 6px;"
        "  padding: 6px 16px;"
        "  font-weight: 500;"
        "}"
        "QPushButton:hover { background: " + QString(ThemeManager::BG_HOVER) + "; }"
    ));
    connect(m_cancelBtn, &QPushButton::clicked, this, &QDialog::reject);

    QString actionText = (m_mode == PickerMode::SaveFile) ? tr("Save") : ((m_mode == PickerMode::ChooseFolder) ? tr("Select Folder") : tr("Open"));
    m_acceptBtn = new QPushButton(actionText, bottomBar);
    m_acceptBtn->setDefault(true);
    m_acceptBtn->setStyleSheet(ThemeManager::css(
        "QPushButton {"
        "  background: " + QString(ThemeManager::ACCENT) + ";"
        "  color: " + QString(ThemeManager::ON_ACCENT) + ";"
        "  border: none;"
        "  border-radius: 6px;"
        "  padding: 6px 20px;"
        "  font-weight: 600;"
        "}"
        "QPushButton:hover { background: " + QColor(ThemeManager::ACCENT).lighter(112).name() + "; }"
    ));
    connect(m_acceptBtn, &QPushButton::clicked, this, &FilePickerDialog::onActionAccept);

    row2->addWidget(m_cancelBtn);
    row2->addWidget(m_acceptBtn);
    if (m_mode == PickerMode::ChooseFolder) row1->addLayout(row2, 1, 0, 1, 2);
    else row1->addLayout(row2, 1, 1);
    m_choiceRow = row1;

    mainLayout->addWidget(bottomBar);

    // Global Shortcuts within Dialog
    new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_F), this, SLOT(toggleSearch()));
    // Like every GTK/KDE chooser: "/" or "~" starts typing a location, Ctrl+L edits the current one.
    new QShortcut(QKeySequence(Qt::Key_Slash), this, [this]() { editLocation("/"); });
    new QShortcut(QKeySequence(Qt::Key_AsciiTilde), this, [this]() { editLocation("~/"); });
    new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_L), this, [this]() { editLocation(QString()); });
    new QShortcut(QKeySequence(Qt::Key_F5), this, [this]() { m_fileModel->refresh(); });
    new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_R), this, [this]() { m_fileModel->refresh(); });
    new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_H), this, SLOT(toggleHiddenFiles()));
    new QShortcut(QKeySequence(Qt::ALT | Qt::Key_Left), this, SLOT(navigateBack()));
    new QShortcut(QKeySequence(Qt::ALT | Qt::Key_Right), this, SLOT(navigateForward()));
    new QShortcut(QKeySequence(Qt::ALT | Qt::Key_Up), this, SLOT(navigateUp()));
    new QShortcut(QKeySequence(Qt::ALT | Qt::Key_Home), this, SLOT(navigateHome()));
    new QShortcut(QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_N), this, SLOT(createNewFolder()));
    new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_1), this, [this]() { m_fileView->setViewMode(ViewMode::IconGrid); QSettings().setValue("picker/viewMode", int(ViewMode::IconGrid)); });
    new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_2), this, [this]() { m_fileView->setViewMode(ViewMode::DetailedList); QSettings().setValue("picker/viewMode", int(ViewMode::DetailedList)); });
    new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_3), this, [this]() { m_fileView->setViewMode(ViewMode::Compact); QSettings().setValue("picker/viewMode", int(ViewMode::Compact)); });
}

void FilePickerDialog::updateNavButtons() {
    const QString dir = m_fileModel->currentDirectory();
    m_actNewFolder->setEnabled(dir.startsWith('/') && QFileInfo(dir).isWritable());
    if (m_header) m_header->setNavState(!m_backStack.isEmpty(), !m_forwardStack.isEmpty(), dir.startsWith('/') && dir != "/");
}

void FilePickerDialog::paintEvent(QPaintEvent *) {
    QPainter p(this);
    p.fillRect(rect(), ThemeManager::toColor(ThemeManager::BG_BACKDROP));
}

bool FilePickerDialog::navigateTo(const QString &path, bool recordHistory) {
    if (path.isEmpty()) return false;
    const bool isVirtual = FileSystemModel::isVirtualPath(path);   // Recent and Tags
    if (!isVirtual && !QFileInfo(path).isDir()) {
        showLocationError(tr("The folder '%1' does not exist.").arg(path));
        return false;
    }
    const QString previous = m_fileModel->currentDirectory();
    if (!m_fileModel->setDirectory(path)) return false; // unreadable: keep breadcrumb/history on the folder still shown
    const QString current = m_fileModel->currentDirectory();
    closeSearch();   // the search belonged to the folder being left
    if (recordHistory && !previous.isEmpty() && previous != current) {
        m_backStack.push(previous);
        m_forwardStack.clear();
    }
    m_breadcrumbBar->setPath(current);
    m_sidebar->highlightPath(current);
    updateNavButtons();

    if (m_mode == PickerMode::ChooseFolder) {
        setAutoName(isVirtual ? QStringList() : QStringList{ current });
    } else if (previous != current) {
        // A name taken from a file in the old folder means nothing here; one being saved stays.
        if (m_mode == PickerMode::OpenFile && nameIsAuto()) setAutoName({});
        m_autoName.clear();
        m_autoPaths.clear();
    }
    return true;
}

void FilePickerDialog::navigateBack() {
    if (m_backStack.isEmpty()) return;
    const QString from = m_fileModel->currentDirectory();
    if (navigateTo(m_backStack.pop(), false)) m_forwardStack.push(from);
    updateNavButtons();   // a vanished folder is dropped from history
}

void FilePickerDialog::navigateForward() {
    if (m_forwardStack.isEmpty()) return;
    const QString from = m_fileModel->currentDirectory();
    if (navigateTo(m_forwardStack.pop(), false)) m_backStack.push(from);
    updateNavButtons();
}

void FilePickerDialog::navigateUp() {
    QDir dir(m_fileModel->currentDirectory());
    if (dir.path().startsWith('/') && dir.cdUp()) navigateTo(dir.absolutePath());
}

void FilePickerDialog::navigateHome() {
    navigateTo(UserEnvironment::realUserHome());
}

void FilePickerDialog::toggleSearch() {
    if (!m_searchBar || !m_header) return;
    if (m_header->isSearchShown()) {
        closeSearch();
    } else {
        m_header->showSearch(true);
        if (m_actSearch) m_actSearch->setChecked(true);
    }
}

void FilePickerDialog::closeSearch() {
    m_searchDebounceTimer.stop();
    m_fileModel->cancelSearch();
    m_proxyModel->setSearchPattern(QString());
    if (m_header->isSearchShown()) m_header->showSearch(false);
    if (m_actSearch) m_actSearch->setChecked(false);
}

void FilePickerDialog::editLocation(const QString &prefix) {
    closeSearch();
    if (prefix.isEmpty()) m_breadcrumbBar->activateEditMode();
    else m_breadcrumbBar->editPath(prefix);
}

// A typed or pasted location: folders open, files open their folder with the file selected.
void FilePickerDialog::goToLocation(const QString &path) {
    const QFileInfo fi(path);
    m_fileView->focusView();       // Enter and the arrow keys now belong to the files
    if (!fi.isFile()) { navigateTo(path); return; }
    navigateTo(fi.absolutePath());
    m_fileView->selectFile(fi.absoluteFilePath());
    if (m_mode != PickerMode::ChooseFolder) setAutoName({ fi.absoluteFilePath() });
}

void FilePickerDialog::showLocationError(const QString &message) {
    QToolTip::showText(m_header->mapToGlobal(QPoint(m_header->width() / 3, m_header->height())), message, m_header);
}

// Fills the name field on the user's behalf and remembers what it stands for, so accepting can tell
// a name the user typed from one that merely mirrors the selection.
void FilePickerDialog::setAutoName(const QStringList &paths) {
    QStringList names;
    for (const QString &p : paths) {
        const QString name = QFileInfo(p).fileName();
        names << (name.isEmpty() ? p : name);
    }
    m_autoPaths = paths;
    m_autoName = names.size() > 1 ? "\"" + names.join("\" \"") + "\"" : names.join(QString());
    m_fileNameEdit->setText(m_autoName);
}

bool FilePickerDialog::nameIsAuto() const {
    return !m_autoPaths.isEmpty() && m_fileNameEdit->text().trimmed() == m_autoName.trimmed();
}

// Where a relative name in the name field points; Recent and Tags are not folders.
QString FilePickerDialog::baseDir() const {
    const QString dir = m_fileModel->currentDirectory();
    return dir.startsWith('/') ? dir : UserEnvironment::realUserHome();
}

void FilePickerDialog::finish(const QStringList &paths) {
    m_resultPaths = paths;
    const QFileInfo first(paths.first());
    QSettings().setValue("picker/lastFolder", m_mode == PickerMode::ChooseFolder ? first.absoluteFilePath() : first.absolutePath());
    accept();
}

void FilePickerDialog::toggleHiddenFiles() {
    AppSettings::instance().setShowHiddenFiles(!m_fileModel->showHidden());
}

void FilePickerDialog::toggleViewMode() {
    if (!m_fileView) return;
    if (m_fileView->viewMode() == ViewMode::IconGrid) {
        m_fileView->setViewMode(ViewMode::DetailedList);
    } else if (m_fileView->viewMode() == ViewMode::DetailedList) {
        m_fileView->setViewMode(ViewMode::Compact);
    } else {
        m_fileView->setViewMode(ViewMode::IconGrid);
    }
    QSettings().setValue("picker/viewMode", int(m_fileView->viewMode()));
}

void FilePickerDialog::createNewFolder() {
    if (!m_fileModel->currentDirectory().startsWith('/')) return;
    bool ok = false;
    QString name = QInputDialog::getText(this, tr("New Folder"), tr("Folder name:"), QLineEdit::Normal, tr("New Folder"), &ok);
    if (ok && !name.trimmed().isEmpty()) {
        QString currentDir = m_fileModel->currentDirectory();
        QDir dir(currentDir);
        if (dir.mkdir(name.trimmed())) {
            m_fileModel->refresh();
            m_fileView->selectFile(dir.filePath(name.trimmed()));
        } else {
            QMessageBox::warning(this, tr("Error"), tr("Could not create folder '%1'.").arg(name));
        }
    }
}

void FilePickerDialog::onFileSelectionChanged(const QStringList &selectedPaths) {
    const QString currentDir = m_fileModel->currentDirectory();
    m_sidebar->highlightPath(selectedPaths.isEmpty() ? currentDir : selectedPaths.first());

    QStringList wanted;   // what this dialog can return out of the selection
    for (const QString &p : selectedPaths) {
        if (!FileSystemModel::isVirtualPath(p) && QFileInfo(p).isDir() == (m_mode == PickerMode::ChooseFolder)) wanted << QFileInfo(p).absoluteFilePath();
    }
    if (!wanted.isEmpty()) setAutoName(wanted);
    else if (m_mode == PickerMode::ChooseFolder) setAutoName(currentDir.startsWith('/') ? QStringList{ currentDir } : QStringList());
    else if (m_mode == PickerMode::OpenFile && !selectedPaths.isEmpty() && nameIsAuto()) setAutoName({});   // moved on to a folder
}

void FilePickerDialog::onSearchChanged(const QString &pattern, bool isRegex) {
    m_lastSearchPattern = pattern.trimmed();
    m_lastSearchRegex = isRegex;

    const SearchFilter &filter = m_searchBar->filter();
    if (m_lastSearchPattern.isEmpty() && !filter.narrows()) {
        m_searchDebounceTimer.stop();
        m_fileModel->cancelSearch();
        m_proxyModel->setSearchPattern(QString());
    } else {
        // 1. Instant 0ms local directory filter
        m_proxyModel->setSearchPattern(filter.isActive() ? QString() : m_lastSearchPattern, isRegex);
        // 2. Debounced recursive search
        m_searchDebounceTimer.start(filter.contents ? 400 : 180);
    }
}

void FilePickerDialog::onFilterChanged(int matching, int total) {
    if (m_searchBar && m_searchBar->isActive()) {
        m_searchBar->updateMatchCount(matching, total);
    }
}

void FilePickerDialog::onDirectoryLoaded(const QString &, int itemCount) {
    if (m_searchBar && m_searchBar->isActive()) {
        if (m_fileModel->isSearching()) {
            m_proxyModel->setSearchPattern(QString());
            m_searchBar->updateMatchCount(m_proxyModel->matchCount(), m_proxyModel->matchCount());   // hits the type filter lets through
        } else {
            m_searchBar->updateMatchCount(m_proxyModel->matchCount(), itemCount);
        }
    }
}

void FilePickerDialog::onActionAccept() {
    if (!isVisible()) return;   // already answered
    const QString text = m_fileNameEdit->text().trimmed();
    const bool inRealFolder = m_fileModel->currentDirectory().startsWith('/');

    // The name mirrors the selection: return exactly those items, wherever a search found them.
    if (nameIsAuto() && m_mode != PickerMode::SaveFile) {
        finish(m_multiple ? m_autoPaths : QStringList{ m_autoPaths.first() });
        return;
    }

    if (m_mode == PickerMode::ChooseFolder) {
        if (text.isEmpty() && !inRealFolder) {
            QMessageBox::warning(this, tr("No Folder Selected"), tr("Please select or enter a folder."));
            return;
        }
        const QString path = text.isEmpty() ? m_fileModel->currentDirectory() : UserEnvironment::resolveTypedPath(text, baseDir());
        if (!QFileInfo(path).isDir()) {
            QMessageBox::warning(this, tr("Folder Not Found"), tr("The folder does not exist: %1").arg(path));
            return;
        }
        finish({ path });
        return;
    }

    if (m_mode == PickerMode::OpenFile) {
        if (text.isEmpty()) {
            const QStringList selected = m_fileView->selectedPaths();
            if (selected.size() == 1) navigateTo(selected.first());   // Open on a folder goes into it
            else QMessageBox::warning(this, tr("No File Selected"), tr("Please select or enter a file name."));
            return;
        }
        // Several names are written as "a.txt" "b.txt"; a single one needs no quotes.
        QStringList names;
        static const QRegularExpression quoted("\"([^\"]+)\"");
        const QString whole = UserEnvironment::resolveTypedPath(text, baseDir());
        if (!QFileInfo::exists(whole))
            for (auto it = quoted.globalMatch(text); it.hasNext();) names << it.next().captured(1);
        if (names.isEmpty()) names << text;

        QStringList paths;
        for (const QString &name : names) {
            const QString path = UserEnvironment::resolveTypedPath(name, baseDir());
            if (QFileInfo(path).isDir() && names.size() == 1) {
                if (navigateTo(path)) m_fileNameEdit->clear();
                return;
            }
            if (!QFileInfo::exists(path) || QFileInfo(path).isDir()) {
                QMessageBox::warning(this, tr("File Not Found"), tr("The file does not exist: %1").arg(path));
                return;
            }
            paths << path;
        }
        finish(m_multiple ? paths : QStringList{ paths.first() });
        return;
    }

    // Save
    if (text.isEmpty()) {
        QMessageBox::warning(this, tr("No File Name"), tr("Please enter a file name."));
        return;
    }
    if (!nameIsAuto() && !inRealFolder && !UserEnvironment::looksLikePath(text)) {
        QMessageBox::warning(this, tr("No Folder Selected"), tr("Please choose a folder to save in."));
        return;
    }
    const QString path = nameIsAuto() ? m_autoPaths.first() : UserEnvironment::resolveTypedPath(text, baseDir());
    const QFileInfo target(path);
    if (target.isDir()) {
        if (navigateTo(path)) m_fileNameEdit->setText(m_defaultName);
        return;
    }
    const QFileInfo folder(target.absolutePath());
    if (!folder.isDir() || text.endsWith('/')) {
        QMessageBox::warning(this, tr("Folder Not Found"), tr("The folder does not exist: %1").arg(text.endsWith('/') ? path : folder.filePath()));
        return;
    }
    if (target.exists() ? !target.isWritable() : !folder.isWritable()) {
        QMessageBox::warning(this, tr("Permission Denied"), tr("You do not have permission to write to: %1").arg(target.exists() ? path : folder.filePath()));
        return;
    }
    if (target.exists() || target.isSymLink()) {        // a link to nothing yet still says where the file goes
        const QString leads = target.isSymLink() ? "\n" + tr("It is a link to: %1").arg(target.symLinkTarget()) : QString();
        const auto res = QMessageBox::question(this, tr("Confirm Overwrite"),
            tr("A file named \"%1\" already exists in this folder.\nDo you want to replace it?").arg(target.fileName()) + leads,
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
        if (res != QMessageBox::Yes) return;
    }
    finish({ path });
}

QString FilePickerDialog::selectedPath() const {
    return m_resultPaths.value(0);
}

QStringList FilePickerDialog::selectedPaths() const {
    return m_resultPaths;
}

void FilePickerDialog::setMultipleSelection(bool multiple) {
    m_multiple = multiple && m_mode != PickerMode::SaveFile;
    m_fileView->setMultipleSelection(m_multiple);
}

bool FilePickerDialog::isMultipleSelection() const {
    return m_multiple;
}

// The portal hands us the caller's own filters, so they replace the generic list entirely:
// a page asking for images must not offer "All Files".
void FilePickerDialog::setNameFilters(const QList<QPair<QString, QStringList>> &filters, int currentIndex) {
    if (!m_filterCombo || filters.isEmpty()) return;
    m_filterCombo->blockSignals(true);
    m_filterCombo->clear();
    for (const auto &[name, globs] : filters) {
        // A MIME wildcard such as image/* expands to hundreds of globs, so only short
        // lists are spelled out; the rest show the caller's own name for the filter.
        const bool spellOut = !globs.isEmpty() && globs.size() <= 6 && !name.contains('(');
        const QString label = spellOut ? QString("%1 (%2)").arg(name, globs.join(' ')) : name;
        m_filterCombo->addItem(label, globs);
        m_filterCombo->setItemData(m_filterCombo->count() - 1, globs.join(' '), Qt::ToolTipRole);
    }
    m_filterCombo->setCurrentIndex(qBound(0, currentIndex, m_filterCombo->count() - 1));
    m_filterCombo->show();
    m_filterCombo->blockSignals(false);
    m_ownFilters = true;
    m_proxyModel->setGlobs(m_filterCombo->currentData().toStringList());
}

int FilePickerDialog::currentNameFilter() const {
    return m_ownFilters ? m_filterCombo->currentIndex() : -1;
}

void FilePickerDialog::addChoice(const QString &id, const QString &label, const QList<QPair<QString, QString>> &options, const QString &initial) {
    const int row = m_choiceRow->rowCount();
    if (options.isEmpty()) {
        auto *check = new QCheckBox(QString(label).replace('&', "&&"), this);
        check->setChecked(initial == "true");
        m_choiceRow->addWidget(check, row, 1);
        m_choices.append({ id, check });
        return;
    }
    auto *text = new QLabel(label, this);
    text->setTextFormat(Qt::PlainText);
    text->setStyleSheet(ThemeManager::css("color: " + QString(ThemeManager::TEXT_SECONDARY) + ";"));
    auto *combo = new QComboBox(this);
    combo->setStyleSheet(m_filterCombo->styleSheet());
    for (const auto &[value, name] : options) combo->addItem(name, value);
    combo->setCurrentIndex(qMax(0, combo->findData(initial)));
    m_choiceRow->addWidget(text, row, 0);
    m_choiceRow->addWidget(combo, row, 1, Qt::AlignLeft);
    m_choices.append({ id, combo });
}

QList<QPair<QString, QString>> FilePickerDialog::choices() const {
    QList<QPair<QString, QString>> out;
    for (const auto &[id, w] : m_choices) {
        if (auto *check = qobject_cast<QCheckBox*>(w)) out.append({ id, check->isChecked() ? "true" : "false" });
        else out.append({ id, static_cast<QComboBox*>(w)->currentData().toString() });
    }
    return out;
}

void FilePickerDialog::cancel() {
    for (QMenu *menu : findChildren<QMenu*>()) if (menu->isVisible()) menu->close();
    for (QDialog *open : findChildren<QDialog*>()) if (open->isVisible()) open->reject();
    reject();
}

void FilePickerDialog::setAcceptLabel(const QString &label) {
    QString text = label;
    static const QRegularExpression mnemonic("_(.)");
    text.replace(mnemonic, "\\1");   // GTK mnemonics mean nothing here; "__" is a real underscore
    if (text.isEmpty()) return;
    const QString shown = m_acceptBtn->fontMetrics().elidedText(text, Qt::ElideRight, 200);
    if (shown != text) m_acceptBtn->setToolTip(text);
    m_acceptBtn->setText(QString(shown).replace('&', "&&"));
}

void FilePickerDialog::setFilter(const QString &filter) {
    if (!filter.isEmpty() && m_filterCombo) {
        int found = m_filterCombo->findData(filter);
        if (found == -1) found = m_filterCombo->findText(filter);
        if (found != -1) {
            m_filterCombo->setCurrentIndex(found);
        } else {
            m_filterCombo->insertItem(0, filter, filter);
            m_filterCombo->setCurrentIndex(0);
        }
        m_proxyModel->setFileTypeFilter(filter);
    }
}
