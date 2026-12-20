#pragma once

#include <QObject>
#include <QPair>
#include <QStringList>
#include <QVector>
#include <QWidget>
#include <functional>

// Remembers the last few reversible file operations so Ctrl+Z can put things back and
// Ctrl+Shift+Z can do them again. Only operations that restore data are recorded: moves, renames
// and trashing. Copying and creating are not undoable, because undoing them would delete data.
class UndoManager : public QObject {
    Q_OBJECT

public:
    static UndoManager& instance();

    using Pairs = QVector<QPair<QString, QString>>;   // where each item was -> where it is now
    struct Entry {
        enum Kind { Move, Rename, Trash } kind = Move;
        Pairs pairs;
    };

    void recordMove(const Pairs &moved);
    void recordRename(const QString &oldPath, const QString &newPath);
    void recordRenameBatch(const Pairs &pairs);       // one entry for the whole batch
    void recordTrash(const Pairs &trashed);

    bool canUndo() const { return !m_busy && !m_undo.isEmpty(); }
    bool canRedo() const { return !m_busy && !m_redo.isEmpty(); }
    QString undoDescription() const { return m_undo.isEmpty() ? QString() : describe(m_undo.last()); }
    QString redoDescription() const { return m_redo.isEmpty() ? QString() : describe(m_redo.last()); }

    // Run in the background like any other file operation; done gets a line for the status bar.
    using Done = std::function<void(const QString &message)>;
    void undo(QWidget *window, const Done &done = {}) { step(false, window, done); }
    void redo(QWidget *window, const Done &done = {}) { step(true, window, done); }

signals:
    void changed();

private:
    UndoManager() = default;
    void record(Entry::Kind kind, const Pairs &pairs);
    void step(bool redo, QWidget *window, const Done &done);
    static QString describe(const Entry &entry);

    QVector<Entry> m_undo, m_redo;
    bool m_busy = false;
    static constexpr int kMaxEntries = 20;
};
