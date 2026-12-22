#pragma once

#include <QObject>
#include <QStringList>
#include <QUrl>
#include <QWidget>
#include <functional>
#include "FileJob.h"

// What the long operations call when they end; runs on the GUI thread, and not at all when the
// window that started them is gone by then.
using JobDone = std::function<void(const JobResult &result)>;

class FileOperations : public QObject {
    Q_OBJECT

public:
    explicit FileOperations(QObject *parent = nullptr);

    // These start in the background and return at once; progress shows in the TransferPanel.
    void copyFiles(const QStringList &sourcePaths, const QString &destinationDir, QWidget *window, JobDone done = {});
    void moveFiles(const QStringList &sourcePaths, const QString &destinationDir, QWidget *window, JobDone done = {});
    void moveToTrash(const QStringList &filePaths, QWidget *window, JobDone done = {});
    void restoreFromTrash(const QStringList &filePaths, QWidget *window, JobDone done = {});
    void deletePermanently(const QStringList &filePaths, QWidget *window, JobDone done = {});
    void emptyTrash(QWidget *window, JobDone done = {});   // asks first
    void extractArchives(const QStringList &archives, const QString &destinationDir, bool ownFolder, QWidget *window, JobDone done = {});
    void compressFiles(const QStringList &sourcePaths, const QString &archive, const QString &password, QWidget *window, JobDone done = {});
    static void start(FileJob *job, QWidget *window, JobDone done);

    static QString trashPath();
    static bool isTrashPath(const QString &path);
    static bool isTrashAvailable();
    // Phones, cameras, USB drives and network folders keep nothing in the Trash: what is
    // deleted there is deleted for good, after asking.
    enum class Storage { Local, Phone, Removable, Network };
    static Storage storageOf(const QString &path);
    static bool canTrash(const QString &path) { return storageOf(path) == Storage::Local; }
    // Asks before deleting for good; `where` names the device when the Trash was not an option.
    static bool confirmDelete(QWidget *window, const QStringList &paths, Storage where = Storage::Local);

    bool createNewFolder(const QString &parentDir, const QString &folderName, QString *errorMessage = nullptr);
    bool createNewFile(const QString &parentDir, const QString &fileName, QString *errorMessage = nullptr);
    // recordUndo=false for the internal steps of a multi-file rename, which records itself.
    static bool isSameEntry(const QString &path, const QString &other);
    bool renameFile(const QString &oldPath, const QString &newName, QString *errorMessage = nullptr,
                    bool recordUndo = true);
    // Symbolic links to each target inside destinationDir; returns the links it made.
    QStringList createSymlinks(const QStringList &targetPaths, const QString &destinationDir, QWidget *parentWidget = nullptr);

    static QString getDetailedErrorMessage(const QString &filePath, const QString &action);
    static void relaunchAsRoot(const QString &targetPath = QString());
    // False when the binary, or any directory above it, could be replaced without root.
    static bool isSafeToElevate(const QString &appPath, QString *reason = nullptr);
};
