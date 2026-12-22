#pragma once

#include <QObject>
#include <QString>
#include <QHash>
#include <QSet>
#include <QThreadPool>
#include <QMutex>

enum class GitFileState {
    None,
    Modified,
    Untracked,
    Staged,
    Deleted,
    Renamed,
    Ignored
};

class GitWorker;

class GitStatusProvider : public QObject {
    Q_OBJECT

public:
    static GitStatusProvider& instance();

    bool isGitRepository(const QString &dirPath) const;
    QString getRepoRoot(const QString &dirPath) const;
    QString getBranch(const QString &dirPath) const;
    GitFileState getFileState(const QString &filePath) const;

    void requestGitStatus(const QString &dirPath);

    // The only way to run git on a folder being browsed: refuses a repository whose own config
    // names commands. Blocks, and is false on failure too.
    static bool run(const QString &repoRoot, const QStringList &args, int msecs, QByteArray *output);

signals:
    void branchUpdated(const QString &dirPath, const QString &branchName, bool isClean);
    void statusUpdated(const QString &repoRoot);

private:
    friend class GitWorker;

    explicit GitStatusProvider(QObject *parent = nullptr);
    ~GitStatusProvider() override = default;

    mutable QMutex m_mutex;

    QHash<QString, QString> m_dirToRepoRoot;
    QHash<QString, QString> m_repoToBranch;
    QHash<QString, bool> m_repoClean;
    QHash<QString, GitFileState> m_fileStatuses; // absolute path -> GitFileState
    QSet<QString> m_pendingDirs;

    // Last member on purpose: its destructor waits for the workers, which touch everything above.
    QThreadPool m_threadPool;
};
