#pragma once

#include <QDateTime>
#include <QHash>
#include <QObject>
#include <QStringList>
#include <QVector>
#include <functional>

// What BitFM knows about archives. The unpacking itself is done by 7z, tar and friends.
// A location inside one is written "archive:/path/file.zip!/folder".
namespace Archive {

struct Entry {
    QString path;          // cleaned: no leading "./" or "/", no trailing "/"
    QString rawName;       // as the archive spells it; empty for folders it only implies
    bool isDir = false;
    bool isLink = false;
    qint64 size = 0;
    QDateTime modified;
    QString permissions;
};

struct Listing {
    QVector<Entry> entries;
    bool needsPassword = false;
    QString error;
};

bool isArchive(const QString &file);
bool isTar(const QString &file);
bool isBrowsable(const QString &file);      // more than a single compressed file, and a tool to list it
QString baseName(const QString &file);      // "a.tar.gz" -> "a"

inline bool isPath(const QString &path) { return path.startsWith("archive:"); }
QString makePath(const QString &file, const QString &inner = QString());
bool splitPath(const QString &path, QString *file, QString *inner = nullptr);
QString parentPath(const QString &path);    // leaves the archive for its folder at the top

// Runs a tool without a shell. The password goes in through stdin, never the command line, where
// every process on the machine could read it. poll() is called several times a second with fresh
// output; returning false stops the tool. Returns the exit code, or -1 if it never ran or was stopped.
int run(const QString &program, const QStringList &args, const QString &workDir, const QString &password,
        QString *output, const std::function<bool(const QString &chunk, qint64 pid)> &poll,
        const QString &stdoutFile = QString());
bool wantsPassword(const QString &output);

Listing list(const QString &file, const QString &password);   // blocking: call it off the GUI thread

} // namespace Archive

// Listings of the archives being browsed, read in the background and kept for the session.
class ArchiveCache : public QObject {
    Q_OBJECT

public:
    static ArchiveCache& instance();

    enum State { Loading, Ready, NeedsPassword, Failed };
    State state(const QString &file);                                // starts reading when needed
    QVector<Archive::Entry> children(const QString &file, const QString &inner) const;
    QStringList rawNames(const QString &file, const QStringList &innerPaths) const;
    QString password(const QString &file) const { return m_archives.value(file).password; }
    void setPassword(const QString &file, const QString &password);  // reads again with it
    void rememberPassword(const QString &file, const QString &password) { if (m_archives.contains(file)) m_archives[file].password = password; }
    QString error(const QString &file) const { return m_archives.value(file).listing.error; }

signals:
    void changed(const QString &file);

private:
    struct Item {
        QString stamp;       // size and time of the file the listing belongs to
        State state = Loading;
        QString password;
        Archive::Listing listing;
    };
    void read(const QString &file);
    QHash<QString, Item> m_archives;
};
