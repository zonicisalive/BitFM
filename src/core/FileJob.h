#pragma once

#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QList>
#include <QMutex>
#include <QObject>
#include <QPair>
#include <QPointer>
#include <QSet>
#include <QStringList>
#include <QThread>
#include <QVector>
#include <QWaitCondition>
#include <QWidget>
#include <atomic>

struct JobQuestion {
    enum Kind { Conflict, Error, Confirm, Password } kind = Error;
    QString source;        // Conflict: the incoming item; Password: the archive
    QString target;        // Conflict: what is already there
    QString text;
    bool offerAll = true;
};

struct JobAnswer {
    enum Choice { Cancel, Skip, Rename, Overwrite, Retry, Yes, No } choice = Cancel;
    bool applyToAll = false;
    QString text;          // the password
};

struct JobProgress {
    QString stage;         // "Preparing…" and the like; empty while working through items
    QString item;
    qint64 bytes = 0, totalBytes = 0;
    int items = 0, totalItems = 0;
    int percent = -1;      // set by archive tools, which report nothing else
};

struct JobResult {
    bool ok = false;
    bool canceled = false;
    QString message;                           // one line for the status bar
    QString error;                             // shown in a box when not empty
    QVector<QPair<QString, QString>> moved;    // where each item was -> where it is now, for undo
    QStringList created;
    QString password;                          // the one that opened the archive
};

// One file operation on its own thread. The object itself lives on the GUI thread; only run()
// and the protected helpers are called from the worker.
class FileJob : public QObject {
    Q_OBJECT

public:
    explicit FileJob(const QString &title) : m_title(title) {}

    QString title() const { return m_title; }
    JobProgress progress() const { QMutexLocker lock(&m_mutex); return m_progress; }
    const JobResult& result() const { return m_result; }   // once finished() has been emitted

    bool isPaused() const { return m_paused; }
    bool isCanceled() const { return m_canceled; }
    bool isRunning() const { return m_thread != nullptr; }
    // Long transfers wait their turn; renames, trashing and deleting start at once.
    virtual bool isHeavy() const { return true; }

    void cancel();
    void setPaused(bool paused);
    void answer(const JobAnswer &answer);

signals:
    void question(const JobQuestion &question);
    void pausedChanged(bool paused);
    void finished();

protected:
    virtual void run() = 0;
    bool checkpoint();                          // sleeps while paused; false once cancelled
    JobAnswer ask(const JobQuestion &question);
    void stage(const QString &text) { QMutexLocker lock(&m_mutex); m_progress.stage = text; }

    QString m_title;
    JobResult m_result;
    JobProgress m_progress;                     // guarded by m_mutex
    mutable QMutex m_mutex;

private:
    friend class JobQueue;
    QWaitCondition m_wake;
    std::atomic<bool> m_canceled { false };
    std::atomic<bool> m_paused { false };
    bool m_answered = false;
    JobAnswer m_answer;
    QThread *m_thread = nullptr;
    QPointer<QWidget> m_window;
};

// Copies, moves, trashes, restores and deletes.
class TransferJob : public FileJob {
    Q_OBJECT

public:
    enum Kind { Copy, Move, Trash, Restore, Delete };
    TransferJob(Kind kind, const QStringList &sources, const QString &destinationDir = QString());
    // Exact source -> target pairs, which is what undo and redo need.
    TransferJob(Kind kind, const QVector<QPair<QString, QString>> &items);

    bool isHeavy() const override { return m_heavy; }

    static QString uniqueName(const QString &dir, const QString &name, bool isDir, const QString &word = QString());

protected:
    TransferJob(const QString &title) : FileJob(title) {}
    void run() override;

    void placeItem(const QString &source, QString target);  // asks about conflicts, then copies or moves
    bool copyEntry(const QString &source, const QString &target, bool overwrite);
    bool moveEntry(const QString &source, const QString &target, bool overwrite, bool *merged = nullptr);
    bool removeTree(const QString &path, bool countItems = false);
    void finishWrites();                                    // flush to disk, only then drop the originals

    Kind m_kind = Copy;
    QString m_destDir;
    int m_failed = 0, m_skipped = 0, m_done = 0;
    bool m_wrote = false;                                   // there is something to flush

private:
    bool copyFileOnce(const QString &source, const QString &target, bool overwrite, QString *error);
    bool displaced(const QString &source, const QString &target, bool move);
    bool retry(const QString &path, const QString &text);   // asks; true to try again
    void count(const QString &path);
    void trashItem(const QString &path);
    void restoreItem(const QString &path);
    void advance(const QString &item, qint64 bytes, int items);

    QVector<QPair<QString, QString>> m_items;               // an empty target means "into m_destDir"
    QString m_root;                                         // top-level source being worked on
    bool m_heavy = true;
    bool m_verify = false;
    bool m_skipAllErrors = false;
    bool m_conflictForAll = false;
    JobAnswer::Choice m_conflictChoice = JobAnswer::Skip;
    QStringList m_removeAfterSync;                          // originals whose copy is complete
    QStringList m_rmdirAfterSync;                           // merged folders, gone once empty
    QVector<QPair<QString, QString>> m_movedByCopy;         // confirmed once the original is gone
};

// Packs and unpacks. Extraction goes to a hidden folder first and is moved into place when it is
// complete, so a wrong password, a broken archive or Cancel leaves nothing behind.
class ArchiveJob : public TransferJob {
    Q_OBJECT

public:
    // entries: names inside the archive as it spells them; empty for everything. Each archive goes
    // into destinationDir, or into a folder of its own there.
    static ArchiveJob* extract(const QStringList &archives, const QString &destinationDir, bool ownFolder);
    static ArchiveJob* extractEntries(const QString &archive, const QString &password, const QStringList &rawNames,
                                      const QStringList &innerPaths, const QString &destinationDir);
    static ArchiveJob* compress(const QStringList &sources, const QString &archive, const QString &password = QString());

    bool isHeavy() const override { return true; }

protected:
    void run() override;

private:
    using TransferJob::TransferJob;
    void extractOne(const QString &archive);
    void compressAll();
    int runTool(const QString &program, const QStringList &args, const QString &workDir, const QString &password,
                QString *output, const QString &stdoutFile = QString());

    bool m_compress = false;
    bool m_ownFolder = false;
    QStringList m_sources;
    QString m_archive;
    QString m_password;
    QStringList m_rawNames, m_innerPaths;
};

class JobQueue : public QObject {
    Q_OBJECT

public:
    static JobQueue& instance();

    void enqueue(FileJob *job, QWidget *window);   // takes ownership; questions are asked over window
    const QList<FileJob*>& jobs() const { return m_jobs; }
    bool isBusy() const { return !m_jobs.isEmpty(); }
    void cancelAllAndWait();
    void waitUntilIdle();                          // keeps the event loop running

signals:
    void jobAdded(FileJob *job);
    void jobFinished(FileJob *job);
    void idle();

private:
    JobQueue() = default;
    void startNext();
    void start(FileJob *job);
    void onQuestion(FileJob *job, const JobQuestion &question);

    QList<FileJob*> m_jobs;
};
