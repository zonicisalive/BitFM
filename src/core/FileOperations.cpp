#include "FileOperations.h"
#include "UndoManager.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStandardPaths>
#include <QDateTime>
#include <QUrl>
#include <QMessageBox>
#include <QApplication>
#include <QProcess>
#include <QPushButton>
#include <QStyle>
#include <QStorageInfo>
#include <cerrno>
#include <sys/stat.h>
#include <unistd.h>
#include <cstring>

FileOperations::FileOperations(QObject *parent)
    : QObject(parent)
{
}

// QFileInfo::exists() is false for dangling symlinks; they are still real entries.
static bool entryExists(const QFileInfo &fi) {
    return fi.exists() || fi.isSymLink();
}

#include "UserEnvironment.h"

QString FileOperations::trashPath() {
    return UserEnvironment::userTrashPath();
}

bool FileOperations::isTrashPath(const QString &path) {
    if (path.isEmpty()) return false;
    QString norm = QDir::cleanPath(path);
    QString userTrash = QDir::cleanPath(UserEnvironment::userTrashPath());
    return norm == userTrash || norm.startsWith(userTrash + "/");
}

bool FileOperations::isTrashAvailable() {
    QString tPath = trashPath();
    QDir dir(tPath);
    return dir.exists() || dir.mkpath(".");
}

FileOperations::Storage FileOperations::storageOf(const QString &path) {
    const QString clean = QDir::cleanPath(path);
    if (clean.startsWith(QString("/run/user/%1/gvfs/").arg(getuid()))) {
        const QString mount = clean.section('/', 5, 5);
        return mount.startsWith("mtp:") || mount.startsWith("gphoto2:") || mount.startsWith("afc:") ? Storage::Phone : Storage::Network;
    }
    QFileInfo fi(clean);
    while (!fi.exists() && fi.absolutePath() != fi.absoluteFilePath()) fi.setFile(fi.absolutePath());
    const QStorageInfo st(fi.absoluteFilePath());
    const QByteArray fs = st.fileSystemType().toLower();
    if (fs.contains("mtp") || fs.contains("gphoto") || fs.contains("ifuse")) return Storage::Phone;
    for (const char *net : { "nfs", "cifs", "smb", "sshfs", "davfs", "ftp", "9p", "afs", "ceph", "glusterfs" })
        if (fs.contains(net)) return Storage::Network;
    // A partition's directory sits inside its disk's, which says whether the disk can be pulled out.
    const QString dev = QFileInfo(QString::fromLocal8Bit(st.device())).fileName();
    if (dev.isEmpty()) return Storage::Local;
    QString node = QFileInfo("/sys/class/block/" + dev).canonicalFilePath();
    if (node.contains("/usb")) return Storage::Removable;   // USB disks often report "not removable"
    for (int up = 0; up < 2 && !node.isEmpty(); ++up, node = QFileInfo(node).absolutePath()) {
        QFile f(node + "/removable");
        if (f.open(QIODevice::ReadOnly)) return f.readAll().trimmed() == "1" ? Storage::Removable : Storage::Local;
    }
    return Storage::Local;
}

bool FileOperations::confirmDelete(QWidget *window, const QStringList &paths, Storage where) {
    if (paths.isEmpty()) return false;
    const QString what = paths.size() == 1 ? tr("\"%1\"").arg(QFileInfo(paths.first()).fileName()) : tr("%n items", "", paths.size());
    QString why;
    switch (where) {
        case Storage::Phone:     why = tr("Files on a phone or camera cannot be moved to the Trash."); break;
        case Storage::Removable: why = tr("Files on a removable drive are not moved to the Trash."); break;
        case Storage::Network:   why = tr("Files in a network folder cannot be moved to the Trash."); break;
        case Storage::Local:     break;
    }
    QMessageBox box(QMessageBox::Warning, tr("Delete Permanently"), tr("Permanently delete %1?").arg(what), QMessageBox::NoButton, window);
    box.setInformativeText((why.isEmpty() ? QString() : why + "\n") + tr("This cannot be undone."));
    QPushButton *del = box.addButton(tr("Delete"), QMessageBox::DestructiveRole);
    del->setProperty("class", "danger");
    del->style()->unpolish(del);    // the box has already styled it
    del->style()->polish(del);
    box.setDefaultButton(box.addButton(QMessageBox::Cancel));   // Enter must not delete by accident
    box.exec();
    return box.clickedButton() == del;
}

void FileOperations::start(FileJob *job, QWidget *window, JobDone done) {
    if (done) connect(job, &FileJob::finished, window ? static_cast<QObject*>(window) : &JobQueue::instance(),
                      [job, done]() { done(job->result()); });
    JobQueue::instance().enqueue(job, window);
}

void FileOperations::copyFiles(const QStringList &sourcePaths, const QString &destinationDir, QWidget *window, JobDone done) {
    if (!sourcePaths.isEmpty()) start(new TransferJob(TransferJob::Copy, sourcePaths, destinationDir), window, done);
}

void FileOperations::moveFiles(const QStringList &sourcePaths, const QString &destinationDir, QWidget *window, JobDone done) {
    if (sourcePaths.isEmpty()) return;
    auto *job = new TransferJob(TransferJob::Move, sourcePaths, destinationDir);
    // Recorded by the manager, not the window: a tab closed meanwhile must not cost the undo.
    connect(job, &FileJob::finished, &UndoManager::instance(), [job]() { UndoManager::instance().recordMove(job->result().moved); });
    start(job, window, done);
}

void FileOperations::moveToTrash(const QStringList &paths, QWidget *window, JobDone done) {
    QStringList filePaths, elsewhere;
    Storage where = Storage::Local;
    for (const QString &p : paths) {
        const Storage s = storageOf(p);
        if (s == Storage::Local) filePaths << p;
        else { elsewhere << p; where = s; }
    }
    if (!elsewhere.isEmpty() && confirmDelete(window, elsewhere, where)) deletePermanently(elsewhere, window, filePaths.isEmpty() ? done : JobDone());
    if (filePaths.isEmpty()) return;
    auto *job = new TransferJob(TransferJob::Trash, filePaths);
    connect(job, &FileJob::finished, &UndoManager::instance(), [job]() { UndoManager::instance().recordTrash(job->result().moved); });
    start(job, window, done);
}

void FileOperations::restoreFromTrash(const QStringList &filePaths, QWidget *window, JobDone done) {
    if (!filePaths.isEmpty()) start(new TransferJob(TransferJob::Restore, filePaths), window, done);
}

void FileOperations::deletePermanently(const QStringList &filePaths, QWidget *window, JobDone done) {
    if (!filePaths.isEmpty()) start(new TransferJob(TransferJob::Delete, filePaths), window, done);
}

void FileOperations::emptyTrash(QWidget *window, JobDone done) {
    const auto kinds = QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System;
    const QDir files(trashPath() + "/files"), info(trashPath() + "/info");
    QStringList all;
    for (const QString &name : files.entryList(kinds)) all << files.filePath(name);
    // Deleting an item takes its .trashinfo along; only those left without one are listed themselves.
    for (const QString &name : info.entryList(kinds))
        if (!name.endsWith(".trashinfo") || !entryExists(QFileInfo(files.filePath(name.chopped(10))))) all << info.filePath(name);
    if (all.isEmpty()) {
        QMessageBox::information(window, tr("Trash Empty"), tr("The Trash is already empty."));
        return;
    }
    if (QMessageBox::question(window, tr("Empty Trash"),
            tr("Are you sure you want to permanently delete all items in the Trash?\nThis action cannot be undone."),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes)
        deletePermanently(all, window, done);
}

void FileOperations::extractArchives(const QStringList &archives, const QString &destinationDir, bool ownFolder, QWidget *window, JobDone done) {
    if (!archives.isEmpty()) start(ArchiveJob::extract(archives, destinationDir, ownFolder), window, done);
}

void FileOperations::compressFiles(const QStringList &sourcePaths, const QString &archive, const QString &password, QWidget *window, JobDone done) {
    if (!sourcePaths.isEmpty()) start(ArchiveJob::compress(sourcePaths, archive, password), window, done);
}

QString FileOperations::getDetailedErrorMessage(const QString &filePath, const QString &action) {
    QFileInfo info(filePath);
    if (!entryExists(info) && !action.startsWith("create")) {
        return tr("File or directory '%1' does not exist.").arg(info.fileName());
    }

    if (errno == EACCES || errno == EPERM) {
        return tr("Permission Denied: You do not have permission to %1 '%2'.").arg(action, info.fileName());
    } else if (errno == ENOSPC) {
        return tr("Disk Full: No space left on the target device.");
    } else if (errno == EROFS) {
        return tr("Read-only Filesystem: Cannot %1 files on a read-only filesystem.").arg(action);
    } else if (errno == EBUSY) {
        return tr("Device or Resource Busy: '%1' is currently locked by another process.").arg(info.fileName());
    } else if (errno == EEXIST) {
        return tr("File '%1' already exists.").arg(info.fileName());
    }

    return tr("Failed to %1 '%2' (Error: %3).").arg(action, info.fileName(), QString::fromLocal8Bit(strerror(errno)));
}

static bool isValidName(const QString &name, QString *error) {
    if (!name.isEmpty() && !name.contains('/') && name != "." && name != "..") return true;
    if (error) *error = FileOperations::tr("'%1' is not a valid name.").arg(name);
    return false;
}

bool FileOperations::createNewFolder(const QString &parentDir, const QString &folderName, QString *errorMessage) {
    if (!isValidName(folderName, errorMessage)) return false;
    QDir dir(parentDir);
    if (dir.exists(folderName)) {
        if (errorMessage) *errorMessage = tr("A folder named '%1' already exists.").arg(folderName);
        return false;
    }

    if (!dir.mkdir(folderName)) {
        if (errorMessage) *errorMessage = getDetailedErrorMessage(dir.absoluteFilePath(folderName), "create folder");
        return false;
    }
    return true;
}

bool FileOperations::createNewFile(const QString &parentDir, const QString &fileName, QString *errorMessage) {
    if (!isValidName(fileName, errorMessage)) return false;
    QDir dir(parentDir);
    QString targetPath = dir.absoluteFilePath(fileName);

    if (entryExists(QFileInfo(targetPath))) {
        if (errorMessage) *errorMessage = tr("A file named '%1' already exists.").arg(fileName);
        return false;
    }

    QFile file(targetPath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
        if (errorMessage) *errorMessage = getDetailedErrorMessage(targetPath, "create file");
        return false;
    }
    file.close();
    return true;
}

QStringList FileOperations::createSymlinks(const QStringList &targetPaths, const QString &destinationDir, QWidget *parentWidget) {
    QStringList made;
    QStringList failed;
    const QDir dir(destinationDir);
    for (const QString &target : targetPaths) {
        const QFileInfo info(target);
        QString linkPath = dir.filePath(info.fileName());
        for (int n = 2; entryExists(QFileInfo(linkPath)); ++n)          // never clobber an existing entry
            linkPath = dir.filePath(tr("%1 (link %2)").arg(info.fileName()).arg(n));
        if (QFile::link(info.absoluteFilePath(), linkPath)) made << linkPath;
        else failed << info.fileName();
    }
    if (!failed.isEmpty() && parentWidget)
        QMessageBox::warning(parentWidget, tr("Link Error"),
                             tr("Could not create a link for: %1").arg(failed.join(", ")));
    return made;
}

// FAT and other file systems that ignore case find "photo.jpg" when asked for "Photo.jpg".
bool FileOperations::isSameEntry(const QString &path, const QString &other) {
    struct stat a, b;
    return QFileInfo(path).fileName().compare(QFileInfo(other).fileName(), Qt::CaseInsensitive) == 0
        && ::lstat(QFile::encodeName(path).constData(), &a) == 0 && ::lstat(QFile::encodeName(other).constData(), &b) == 0
        && a.st_ino == b.st_ino && a.st_dev == b.st_dev && a.st_nlink == 1;      // not two hard links
}

bool FileOperations::renameFile(const QString &oldPath, const QString &newName, QString *errorMessage, bool recordUndo) {
    if (!isValidName(newName, errorMessage)) return false;
    QFileInfo info(oldPath);
    QString targetPath = info.dir().absoluteFilePath(newName);

    if (entryExists(QFileInfo(targetPath)) && oldPath != targetPath && !isSameEntry(oldPath, targetPath)) {
        if (errorMessage) *errorMessage = tr("An item named '%1' already exists.").arg(newName);
        return false;
    }

    if (!QFile::rename(oldPath, targetPath)) {
        if (errorMessage) *errorMessage = getDetailedErrorMessage(oldPath, "rename");
        return false;
    }
    if (recordUndo) UndoManager::instance().recordRename(oldPath, targetPath);
    return true;
}

// Only a binary that the user cannot rewrite is safe to run as root: otherwise anything already
// running as them can swap it out and wait for the next "Open as Root" click.
bool FileOperations::isSafeToElevate(const QString &appPath, QString *why) {
    QString ignored;
    if (!why) why = &ignored;
    for (QFileInfo info(appPath); ; info = QFileInfo(info.absolutePath())) {
        const QFileInfo resolved(info.canonicalFilePath().isEmpty() ? info.absoluteFilePath()
                                                                    : info.canonicalFilePath());
        if (resolved.ownerId() != 0) {
            *why = QObject::tr("%1 is not owned by root.").arg(resolved.absoluteFilePath());
            return false;
        }
        if (resolved.permissions() & (QFileDevice::WriteGroup | QFileDevice::WriteOther)) {
            *why = QObject::tr("%1 is writable by other users.").arg(resolved.absoluteFilePath());
            return false;
        }
        if (resolved.absoluteFilePath() == "/") return true;
    }
}

void FileOperations::relaunchAsRoot(const QString &targetPath) {
    QString appPath = QCoreApplication::applicationFilePath();
    QString target = targetPath.isEmpty() ? QDir::homePath() : targetPath;

    QString why;
    if (!isSafeToElevate(appPath, &why)) {
        QMessageBox::warning(nullptr, QObject::tr("Cannot Open as Root"),
            QObject::tr("This copy of BitFM is installed where it can be modified without root, "
                        "so running it as root would be unsafe.\n\n%1\n\n"
                        "Reinstall with ./install.sh --system to use this feature.").arg(why));
        return;
    }

    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    QString wayland = env.value("WAYLAND_DISPLAY");
    QString display = env.value("DISPLAY");
    QString xauth = env.value("XAUTHORITY");
    QString xdgRuntime = env.value("XDG_RUNTIME_DIR");
    QString currentUser = UserEnvironment::realUserName();

    // Pass everything as argv: no shell, so paths with quotes/$ cannot break or inject.
    QStringList args = { "env" };
    if (!wayland.isEmpty()) {
        args << "WAYLAND_DISPLAY=" + wayland << "XDG_RUNTIME_DIR=" + xdgRuntime;
    } else {
        args << "DISPLAY=" + display << "XAUTHORITY=" + xauth;
    }
    args << "XDG_DATA_DIRS=/usr/local/share:/usr/share" << "SUDO_USER=" + currentUser << appPath << "--" << target;

    if (!QProcess::startDetached("pkexec", args)) {
        QStringList terms = { "foot", "kitty", "ptyxis", "alacritty", "gnome-terminal", "konsole", "xterm" };
        for (const QString &t : terms) {
            if (QProcess::startDetached(t, { "-e", "sudo", "--", appPath, target })) return;
        }
    }
}

