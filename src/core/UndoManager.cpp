#include "UndoManager.h"
#include "TagManager.h"
#include "FileJob.h"
#include "FileOperations.h"
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QPointer>

UndoManager& UndoManager::instance() {
    static UndoManager mgr;
    return mgr;
}

static void keep(QVector<UndoManager::Entry> &stack, const UndoManager::Entry &entry, int limit) {
    if (entry.pairs.isEmpty()) return;
    stack.append(entry);
    if (stack.size() > limit) stack.removeFirst();
}

// The pairs are where each item really ended up, so a skipped or renamed item cannot make undo
// drag an unrelated file back.
void UndoManager::record(Entry::Kind kind, const Pairs &pairs) {
    Entry e { kind, {} };
    for (const auto &[from, to] : pairs)
        if (QDir::cleanPath(from) != QDir::cleanPath(to)) e.pairs.append({ from, to });
    if (e.pairs.isEmpty()) return;
    if (kind != Entry::Trash) TagManager::instance().followMoves(e.pairs);     // from the Trash an item returns to its old place
    keep(m_undo, e, kMaxEntries);
    m_redo.clear();          // a new action starts a new history
    emit changed();
}

void UndoManager::recordMove(const Pairs &moved) { record(Entry::Move, moved); }
void UndoManager::recordTrash(const Pairs &trashed) { record(Entry::Trash, trashed); }
void UndoManager::recordRenameBatch(const Pairs &pairs) { record(Entry::Rename, pairs); }
void UndoManager::recordRename(const QString &oldPath, const QString &newPath) { record(Entry::Rename, { { oldPath, newPath } }); }

QString UndoManager::describe(const Entry &e) {
    const int n = e.pairs.size();
    switch (e.kind) {
        case Entry::Rename: return n == 1 ? tr("Rename of \"%1\"").arg(QFileInfo(e.pairs.first().first).fileName())
                                          : tr("Rename of %n item(s)", "", n);
        case Entry::Trash:  return tr("Trashing of %n item(s)", "", n);
        default:            return tr("Move of %n item(s)", "", n);
    }
}

static UndoManager::Pairs swapped(const UndoManager::Pairs &pairs) {
    UndoManager::Pairs out;
    for (const auto &[a, b] : pairs) out.append({ b, a });
    return out;
}

// Two steps through temporary names, so "a <-> b" and "1 -> 2 -> 3" chains cannot collide.
static UndoManager::Pairs renameAll(const UndoManager::Pairs &pairs, QString *error) {
    struct Parked { QString from, temp, wanted; };
    QVector<Parked> parked;
    UndoManager::Pairs done;
    FileOperations ops;
    const QString stamp = QString::number(QDateTime::currentMSecsSinceEpoch());
    for (const auto &[from, to] : pairs) {
        const QString temp = QString(".bitfm-undo-%1-%2").arg(stamp).arg(parked.size());
        if (ops.renameFile(from, temp, error, false)) parked.append({ from, QFileInfo(from).dir().filePath(temp), to });
    }
    for (const Parked &p : parked) {
        if (ops.renameFile(p.temp, QFileInfo(p.wanted).fileName(), error, false)) done.append({ p.from, p.wanted });
        else ops.renameFile(p.temp, QFileInfo(p.from).fileName(), nullptr, false);    // never leave a temporary name behind
    }
    return done;
}

void UndoManager::step(bool redo, QWidget *window, const Done &done) {
    QVector<Entry> &from = redo ? m_redo : m_undo;
    if (m_busy || from.isEmpty()) return;
    const Entry e = from.takeLast();
    // What has to happen now, as source -> target.
    const Pairs todo = redo ? e.pairs : swapped(e.pairs);

    // result holds what really moved; it becomes the entry that reverses this step.
    auto settle = [this, redo, e, todo](const Pairs &result) {
        QSet<QString> reached;                  // what was not can still be undone, if it is still there
        for (const auto &pair : result) reached << pair.first;
        Pairs rest;
        for (const auto &pair : todo)
            if (!reached.contains(pair.first) && (QFileInfo::exists(pair.first) || QFileInfo(pair.first).isSymLink())) rest << pair;
        if (!rest.isEmpty()) keep(redo ? m_redo : m_undo, { e.kind, redo ? rest : swapped(rest) }, kMaxEntries);
        if (result.isEmpty()) return;
        if (e.kind != Entry::Trash) TagManager::instance().followMoves(result);
        keep(redo ? m_undo : m_redo, { e.kind, redo ? result : swapped(result) }, kMaxEntries);
    };

    if (e.kind == Entry::Rename) {
        QString error;
        const Pairs result = renameAll(todo, &error);
        settle(result);
        emit changed();
        if (done) done(!error.isEmpty() ? error : redo ? tr("Redone") : tr("Undone"));
        return;
    }

    QStringList sources;
    for (const auto &pair : todo) sources << pair.first;
    auto *job = e.kind == Entry::Move ? new TransferJob(TransferJob::Move, todo)
                                      : new TransferJob(redo ? TransferJob::Trash : TransferJob::Restore, sources);
    m_busy = true;
    emit changed();
    const QPointer<QWidget> guard(window);
    connect(job, &FileJob::finished, this, [this, redo, job, settle, done, guard]() {
        m_busy = false;
        const JobResult &r = job->result();
        settle(r.moved);
        emit changed();
        if (done && guard) done(r.ok ? (redo ? tr("Redone") : tr("Undone")) : r.message);
    });
    JobQueue::instance().enqueue(job, window);
}
