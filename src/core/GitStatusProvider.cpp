#include "GitStatusProvider.h"
#include <QProcess>
#include <QFileInfo>
#include <QFile>
#include <QRunnable>
#include <QMetaObject>

// git runs commands named in the repository's OWN config, so browsing a folder someone else
// prepared is enough to execute them: core.fsmonitor is run by `status`, and a filter.<n>.clean
// driver is run for any path with a `filter` attribute. A repository that asks for any of these
// gets no git integration at all, rather than a shell.
static bool repoConfigIsSafe(const QString &repoRoot) {
    static const QStringList dangerous = {
        "core.fsmonitor", "core.hookspath", "core.sshcommand", "core.pager", "core.editor",
        "core.askpass", "credential.helper", "diff.external", "init.templatedir",
        "uploadpack.packobjectshook", "sequence.editor",
    };
    // Everything git itself would read, with the files the config includes and config.worktree:
    // asking for --local alone leaves both out. Only the user's and the system's own are trusted.
    QProcess cfg;
    cfg.start("git", { "-C", repoRoot, "config", "--includes", "--show-scope", "--name-only", "--list", "-z" });
    if (!cfg.waitForFinished(1500) || cfg.exitCode() != 0) return false;    // unreadable config: assume unsafe
    const QStringList out = QString::fromUtf8(cfg.readAllStandardOutput()).toLower().split(QChar('\0'));
    for (qsizetype i = 0; i + 1 < out.size(); i += 2) {
        if (out[i] == "global" || out[i] == "system") continue;
        const QString &key = out[i + 1];
        if (dangerous.contains(key)) return false;
        // filter.<driver>.clean/.smudge and diff.<driver>.textconv name commands too.
        if (key.startsWith("filter.") || (key.startsWith("diff.") && key.endsWith(".textconv"))) return false;
    }
    return true;
}

bool GitStatusProvider::run(const QString &repoRoot, const QStringList &args, int msecs, QByteArray *output) {
    if (!repoConfigIsSafe(repoRoot)) return false;
    QProcess git;
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert("GIT_NO_LAZY_FETCH", "1");        // a partial clone would run its remote's upload-pack
    env.insert("GIT_TERMINAL_PROMPT", "0");
    git.setProcessEnvironment(env);
    // Belt and braces for the keys that name a command. A signature check runs gpg.program.
    git.start("git", QStringList{ "-C", repoRoot, "--no-optional-locks", "--no-pager",
                                  "-c", "core.fsmonitor=", "-c", "core.hooksPath=/dev/null",
                                  "-c", "log.showSignature=false" } + args);
    if (!git.waitForFinished(msecs) || git.exitCode() != 0) return false;
    if (output) *output = git.readAllStandardOutput();
    return true;
}

class GitWorker : public QRunnable {
public:
    GitWorker(const QString &dirPath, GitStatusProvider *provider)
        : m_dirPath(dirPath), m_provider(provider)
    {
        setAutoDelete(true);
    }

    void run() override {
        // Always drop the pending marker, on every exit path, or the dir is never re-scanned.
        struct PendingGuard {
            GitStatusProvider *p; QString d;
            ~PendingGuard() { QMutexLocker l(&p->m_mutex); p->m_pendingDirs.remove(d); }
        } pendingGuard{ m_provider, m_dirPath };

        // 1. Check if git repo
        QProcess rootProc;
        rootProc.start("git", { "-C", m_dirPath, "rev-parse", "--show-toplevel" });
        if (!rootProc.waitForFinished(1500)) return;
        QString repoRoot = rootProc.exitCode() == 0 ? QString::fromUtf8(rootProc.readAllStandardOutput()) : QString();
        if (repoRoot.endsWith('\n')) repoRoot.chop(1);

        // 2. Get current branch and status. An unsafe repository shows no badges and runs nothing.
        QByteArray branchOut, statusOut;
        if (repoRoot.isEmpty() || !GitStatusProvider::run(repoRoot, { "branch", "--show-current" }, 1500, &branchOut)) {
            QMetaObject::invokeMethod(m_provider, [provider = m_provider, dir = m_dirPath]() {     // it may have been one before
                { QMutexLocker locker(&provider->m_mutex); if (!provider->m_dirToRepoRoot.remove(dir)) return; }
                emit provider->branchUpdated(dir, QString(), true);
            }, Qt::QueuedConnection);
            return;
        }
        QString branch = QString::fromUtf8(branchOut).trimmed();
        if (branch.isEmpty()) branch = "HEAD";
        // A submodule has a config of its own, which looking inside it would obey.
        if (!GitStatusProvider::run(repoRoot, { "status", "--porcelain", "-z", "-uall", "--ignore-submodules=dirty" }, 3000, &statusOut))
            return; // timeout/failure: keep the previous badges instead of reporting a clean repo

        // git answers with the real path; the folder may be open through a link to it.
        const QString real = QFileInfo(m_dirPath).canonicalFilePath(), below = real.mid(repoRoot.size());
        if (real != m_dirPath && real.startsWith(repoRoot) && m_dirPath.endsWith(below))
            repoRoot = m_dirPath.left(m_dirPath.size() - below.size());

        QHash<QString, GitFileState> statuses;
        const QList<QByteArray> entries = statusOut.split('\0');
        const bool isClean = statusOut.isEmpty();
        for (qsizetype i = 0; i < entries.size(); ++i) {
            if (entries[i].size() < 4) continue;
            const QByteArray code = entries[i].left(2);
            const QString path = repoRoot + "/" + QFile::decodeName(entries[i].mid(3));
            if (code.contains('R') || code.contains('C')) ++i;      // followed by the old name
            GitFileState state = GitFileState::None;
            if (code == "??") state = GitFileState::Untracked;
            else if (code.contains('M') || code.contains('U') || code.contains('T')) state = GitFileState::Modified;
            else if (code.contains('A')) state = GitFileState::Staged;
            else if (code.contains('D')) state = GitFileState::Deleted;
            else if (code.contains('R') || code.contains('C')) state = GitFileState::Renamed;
            if (state != GitFileState::None) statuses.insert(path, state);
        }

        QString dir = m_dirPath;
        QMetaObject::invokeMethod(m_provider, [provider = m_provider, dir, repoRoot, branch, isClean, statuses]() {
            {
                QMutexLocker locker(&provider->m_mutex);
                provider->m_dirToRepoRoot.insert(dir, repoRoot);
                provider->m_repoToBranch.insert(repoRoot, branch);
                provider->m_repoClean.insert(repoRoot, isClean);
                // Replace, don't merge: committed/reverted files must lose their badge
                const QString prefix = repoRoot + "/";
                for (auto it = provider->m_fileStatuses.begin(); it != provider->m_fileStatuses.end();) {
                    if (it.key().startsWith(prefix)) it = provider->m_fileStatuses.erase(it);
                    else ++it;
                }
                for (auto it = statuses.begin(); it != statuses.end(); ++it) {
                    provider->m_fileStatuses.insert(it.key(), it.value());
                }
            }
            emit provider->branchUpdated(dir, branch, isClean);
            emit provider->statusUpdated(repoRoot);
        }, Qt::QueuedConnection);
    }

private:
    QString m_dirPath;
    GitStatusProvider *m_provider;
};

GitStatusProvider& GitStatusProvider::instance() {
    static GitStatusProvider inst;
    return inst;
}

GitStatusProvider::GitStatusProvider(QObject *parent)
    : QObject(parent)
{
    m_threadPool.setMaxThreadCount(2);
}

bool GitStatusProvider::isGitRepository(const QString &dirPath) const {
    QMutexLocker locker(&m_mutex);
    return m_dirToRepoRoot.contains(dirPath) && !m_dirToRepoRoot.value(dirPath).isEmpty();
}

QString GitStatusProvider::getRepoRoot(const QString &dirPath) const {
    QMutexLocker locker(&m_mutex);
    return m_dirToRepoRoot.value(dirPath);
}

QString GitStatusProvider::getBranch(const QString &dirPath) const {
    QMutexLocker locker(&m_mutex);
    QString root = m_dirToRepoRoot.value(dirPath);
    return root.isEmpty() ? QString() : m_repoToBranch.value(root);
}

GitFileState GitStatusProvider::getFileState(const QString &filePath) const {
    QMutexLocker locker(&m_mutex);
    return m_fileStatuses.value(filePath, GitFileState::None);
}

void GitStatusProvider::requestGitStatus(const QString &dirPath) {
    if (dirPath.isEmpty()) return;

    QMutexLocker locker(&m_mutex);
    if (m_pendingDirs.contains(dirPath)) return;
    m_pendingDirs.insert(dirPath);

    GitWorker *worker = new GitWorker(dirPath, this);
    m_threadPool.start(worker);
}
