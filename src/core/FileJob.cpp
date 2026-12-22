#include "FileJob.h"
#include "Sandbox.h"
#include "Archive.h"
#include "AppSettings.h"
#include "ConflictResolutionDialog.h"
#include "UserEnvironment.h"
#include "VfsTypes.h"
#include <QCheckBox>
#include <QCoreApplication>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QInputDialog>
#include <QMessageBox>
#include <QPushButton>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QStorageInfo>
#include <QTemporaryFile>
#include <QUrl>
#include <cerrno>
#include <climits>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <functional>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

// Old disks and archives hold names that are not UTF-8. Qt leaves those out of every listing, and a
// move that does not see a file deletes it with its folder. So such a name is carried as text with
// each odd byte as a lone surrogate, which no real name contains, and turned back on the way out.
static bool isOddByte(const QString &s, qsizetype i) {
    return s[i].unicode() >= 0xDC80 && s[i].unicode() <= 0xDCFF && (i == 0 || !s[i - 1].isHighSurrogate());
}
static QByteArray enc(const QString &path) {
    QByteArray out;
    qsizetype from = 0;
    for (qsizetype i = 0; i < path.size(); ++i) {
        if (!isOddByte(path, i)) continue;
        out += QFile::encodeName(path.mid(from, i - from)) + char(path[i].unicode() & 0xFF);
        from = i + 1;
    }
    return from ? out + QFile::encodeName(path.mid(from)) : QFile::encodeName(path);
}
static QString dec(const QByteArray &name) {
    const QString plain = QFile::decodeName(name);
    if (QFile::encodeName(plain) == name) return plain;
    QString out;
    for (const char c : name) out += uchar(c) < 0x80 ? QChar(uchar(c)) : QChar(0xDC00 + uchar(c));
    return out;
}
static QString osError(int err) { return QString::fromLocal8Bit(strerror(err)); }
static QString nameOf(const QString &path) { return QFileInfo(path).fileName(); }

static bool statOf(const QString &path, struct stat *st) { return ::lstat(enc(path).constData(), st) == 0; }
static bool exists(const QString &path) { struct stat st; return statOf(path, &st); }   // dangling links count too

static bool isSameOrInside(const QString &outer, const QString &path) {
    QString co = QFileInfo(outer).canonicalFilePath(), cp = QFileInfo(path).canonicalFilePath();
    if (co.isEmpty() || cp.isEmpty()) { co = QDir::cleanPath(outer); cp = QDir::cleanPath(path); }
    return cp == co || cp.startsWith(co.endsWith('/') ? co : co + "/");
}

static QStringList namesIn(const QString &dir) {
    QStringList names;
    DIR *d = ::opendir(enc(dir).constData());
    if (!d) return names;
    while (const dirent *e = ::readdir(d))
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0) names << dec(e->d_name);
    ::closedir(d);
    return names;
}

static QString hiddenSibling(const QString &path, const char *word) {
    static std::atomic<int> counter { 0 };
    return QFileInfo(path).absolutePath() + QString("/.bitfm-%1-%2-%3").arg(word).arg(QCoreApplication::applicationPid()).arg(counter++);
}

// ── FileJob ───────────────────────────────────────────────────────────────────

void FileJob::cancel() {
    {
        QMutexLocker lock(&m_mutex);
        m_canceled = true;
        m_paused = false;
        m_wake.wakeAll();
    }
    emit pausedChanged(false);   // lets the queue drop a job that never started
}

void FileJob::setPaused(bool paused) {
    {
        QMutexLocker lock(&m_mutex);
        if (m_paused == paused || m_canceled) return;
        m_paused = paused;
        m_wake.wakeAll();
    }
    emit pausedChanged(paused);
}

void FileJob::answer(const JobAnswer &answer) {
    QMutexLocker lock(&m_mutex);
    m_answer = answer;
    m_answered = true;
    m_wake.wakeAll();
}

bool FileJob::checkpoint() {
    if (!m_paused) return !m_canceled;
    QMutexLocker lock(&m_mutex);
    while (m_paused && !m_canceled) m_wake.wait(&m_mutex);
    return !m_canceled;
}

JobAnswer FileJob::ask(const JobQuestion &q) {
    {
        QMutexLocker lock(&m_mutex);
        m_answered = false;
    }
    emit question(q);
    QMutexLocker lock(&m_mutex);
    while (!m_answered && !m_canceled) m_wake.wait(&m_mutex);
    return m_canceled ? JobAnswer() : m_answer;
}

// ── TransferJob ───────────────────────────────────────────────────────────────

static QString titleFor(TransferJob::Kind kind, int n) {
    switch (kind) {
        case TransferJob::Copy:    return QObject::tr("Copying %n item(s)", "", n);
        case TransferJob::Move:    return QObject::tr("Moving %n item(s)", "", n);
        case TransferJob::Trash:   return QObject::tr("Moving %n item(s) to Trash", "", n);
        case TransferJob::Restore: return QObject::tr("Restoring %n item(s)", "", n);
        default:                   return QObject::tr("Deleting %n item(s)", "", n);
    }
}

// An unfolded folder is selected together with what is in it, and brings that along anyway.
static QStringList outermost(const QStringList &paths) {
    const QSet<QString> all(paths.cbegin(), paths.cend());
    QStringList out;
    for (const QString &path : paths) {
        bool inside = false;
        for (qsizetype i = path.lastIndexOf('/'); i > 0 && !inside; i = path.lastIndexOf('/', i - 1)) inside = all.contains(path.left(i));
        if (!inside) out << path;
    }
    return out;
}

TransferJob::TransferJob(Kind kind, const QStringList &sources, const QString &destinationDir)
    : FileJob(titleFor(kind, sources.size())), m_kind(kind), m_destDir(destinationDir)
{
    for (const QString &s : outermost(sources)) m_items.append({ QDir::cleanPath(s), QString() });
    m_verify = AppSettings::instance().option("transfers/verify", false);
    // Moves inside one filesystem are renames and take no time, so they need not queue.
    m_heavy = kind == Copy;
    if (kind == Move) {
        struct stat dst, src;
        const bool known = ::stat(enc(destinationDir).constData(), &dst) == 0;
        for (const QString &s : sources)
            if (!known || !statOf(s, &src) || src.st_dev != dst.st_dev) m_heavy = true;
    }
}

TransferJob::TransferJob(Kind kind, const QVector<QPair<QString, QString>> &items)
    : FileJob(titleFor(kind, items.size())), m_kind(kind), m_items(items), m_heavy(false)
{
    if (!items.isEmpty()) m_destDir = QFileInfo(items.first().second).absolutePath();
    struct stat src, dst;
    for (const auto &[from, to] : items)
        if (statOf(from, &src) && ::stat(enc(QFileInfo(to).absolutePath()).constData(), &dst) == 0 && src.st_dev != dst.st_dev) m_heavy = true;
    m_verify = AppSettings::instance().option("transfers/verify", false);
}

// "photo.jpg" -> "photo (2).jpg", or "photo (copy).jpg" with a word. Folders, dotfiles and
// ".tar.gz" keep their names in one piece.
QString TransferJob::uniqueName(const QString &dir, const QString &name, bool isDir, const QString &word) {
    static const QRegularExpression tail("^(.+?)((?:\\.tar)?\\.[^. /]+)$", QRegularExpression::CaseInsensitiveOption);
    QString base = name, ext;
    if (const auto m = tail.match(name); !isDir && m.hasMatch()) {
        ext = m.captured(2);
        if (!ext.startsWith(".tar.", Qt::CaseInsensitive)) ext = name.mid(name.lastIndexOf('.'));
        base = name.left(name.size() - ext.size());
    }
    for (int n = word.isEmpty() ? 2 : 1; ; ++n) {
        const QString tag = word.isEmpty() ? QString::number(n) : n == 1 ? word : QString("%1 %2").arg(word).arg(n);
        const QString path = dir + (dir.endsWith('/') ? "" : "/") + QString("%1 (%2)%3").arg(base, tag, ext);
        if (!exists(path)) return path;
    }
}

void TransferJob::advance(const QString &item, qint64 bytes, int items) {
    QMutexLocker lock(&m_mutex);
    if (!item.isEmpty()) m_progress.item = item;
    m_progress.bytes += bytes;
    m_progress.items += items;
}

void TransferJob::count(const QString &path) {
    if (!checkpoint()) return;
    struct stat st;
    if (!statOf(path, &st)) return;
    {
        QMutexLocker lock(&m_mutex);
        m_progress.totalItems++;
        if (S_ISREG(st.st_mode)) m_progress.totalBytes += st.st_size;
    }
    if (S_ISDIR(st.st_mode))
        for (const QString &name : namesIn(path)) count(path + "/" + name);
}

bool TransferJob::retry(const QString &path, const QString &text) {
    if (isCanceled()) return false;
    if (!m_skipAllErrors) {
        const JobAnswer a = ask({ JobQuestion::Error, path, {}, text });
        if (a.choice == JobAnswer::Retry) return true;
        if (a.choice == JobAnswer::Cancel) { cancel(); return false; }
        m_skipAllErrors = a.applyToAll;
    }
    m_failed++;
    return false;
}

void TransferJob::run() {
    struct stat dst;
    const bool needsDest = m_kind == Copy || m_kind == Move;
    if (needsDest && ::stat(enc(m_destDir).constData(), &dst) != 0) {
        m_result.error = tr("Destination directory '%1' does not exist.").arg(m_destDir);
        return;
    }

    // Only work that really moves bytes is worth measuring first.
    if ((m_heavy && needsDest) || m_kind == Delete) {
        stage(tr("Preparing…"));
        for (const auto &item : m_items) count(item.first);
        qint64 needed = 0;
        for (const auto &item : m_items) {
            struct stat st;
            if (m_kind == Move && statOf(item.first, &st) && st.st_dev == dst.st_dev) { needed = 0; break; }
            needed = m_progress.totalBytes;
        }
        // Running out of room halfway leaves a half-copied tree, so ask before starting.
        const QStorageInfo target(m_destDir);
        if (needsDest && !isCanceled() && target.isValid() && target.bytesAvailable() >= 0 && needed > target.bytesAvailable()) {
            const JobAnswer a = ask({ JobQuestion::Confirm, {}, {}, tr("This needs %1 but only %2 is free on %3.\n\nContinue anyway?")
                .arg(FileItem::formatFileSize(needed), FileItem::formatFileSize(target.bytesAvailable()), target.displayName()), false });
            if (a.choice != JobAnswer::Yes) cancel();
        }
        stage(QString());
    }

    for (const auto &[source, target] : m_items) {
        if (!checkpoint()) break;
        m_root = source;
        if (!exists(source)) {                       // gone since it was selected
            m_failed++;
            continue;
        }
        switch (m_kind) {
            case Trash:   trashItem(source); break;
            case Restore: restoreItem(source); break;
            case Delete:
                if (removeTree(source, true)) {
                    m_done++;
                    if (const QString trash = UserEnvironment::userTrashPath(); QFileInfo(source).absolutePath() == trash + "/files")
                        QFile::remove(trash + "/info/" + nameOf(source) + ".trashinfo");
                }
                break;
            default: placeItem(source, target); break;
        }
    }
    finishWrites();

    m_result.ok = !isCanceled() && m_failed == 0;
    const int n = m_done;
    if (isCanceled()) m_result.message = tr("Canceled after %n item(s)", "", n);
    else switch (m_kind) {
        case Copy:    m_result.message = tr("Copied %n item(s)", "", n); break;
        case Move:    m_result.message = tr("Moved %n item(s)", "", n); break;
        case Trash:   m_result.message = tr("Moved %n item(s) to Trash", "", n); break;
        case Restore: m_result.message = tr("Restored %n item(s)", "", n); break;
        case Delete:  m_result.message = tr("Deleted %n item(s)", "", n); break;
    }
    if (m_skipped) m_result.message += ", " + tr("%n skipped", "", m_skipped);
    if (m_failed) m_result.message += ", " + tr("%n failed", "", m_failed);
}

void TransferJob::placeItem(const QString &source, QString target) {
    const QFileInfo src(source);
    struct stat st;
    const bool isDir = statOf(source, &st) && S_ISDIR(st.st_mode);
    const bool move = m_kind == Move;
    const QString destDir = target.isEmpty() ? m_destDir : QFileInfo(target).absolutePath();
    if (target.isEmpty()) target = QDir(destDir).absoluteFilePath(src.fileName());

    // The same item, perhaps reached through a link to its folder: nothing to move, and a copy
    // beside the original is a duplicate.
    const bool sameItem = QDir::cleanPath(target) == source ||
        (exists(target) && QFileInfo(src.absolutePath()).canonicalFilePath() == QFileInfo(destDir).canonicalFilePath()
                        && QFileInfo(target).fileName() == src.fileName());
    if (sameItem && move) { m_done++; return; }
    if (sameItem) target = uniqueName(destDir, src.fileName(), isDir, tr("copy"));

    if (isDir && isSameOrInside(source, destDir)) {
        retry(source, move ? tr("Cannot move '%1' into itself.").arg(src.fileName()) : tr("Cannot copy '%1' into itself.").arg(src.fileName()));
        return;
    }

    bool overwrite = false;
    if (exists(target)) {
        JobAnswer::Choice choice = m_conflictChoice;
        if (!m_conflictForAll) {
            const JobAnswer a = ask({ JobQuestion::Conflict, source, target, {} });
            choice = a.choice;
            m_conflictForAll = a.applyToAll;
            m_conflictChoice = choice;
        }
        if (choice == JobAnswer::Cancel) { cancel(); return; }
        if (choice == JobAnswer::Skip) { m_skipped++; return; }
        if (choice == JobAnswer::Rename) target = uniqueName(destDir, QFileInfo(target).fileName(), isDir);
        else overwrite = true;
    }

    advance(src.fileName(), 0, 0);
    bool merged = overwrite && isDir;
    const qsizetype pending = m_removeAfterSync.size();
    const bool ok = move ? moveEntry(source, target, overwrite, &merged) : copyEntry(source, target, overwrite);
    if (!ok) return;
    if (move && !merged) {
        if (m_removeAfterSync.size() > pending) m_movedByCopy.append({ source, target });   // not moved until the original goes
        else m_result.moved.append({ source, target });
    }
    m_result.created << target;
    m_done++;
}

// Something of another kind is in the way (a file where a folder goes, or the reverse). Set it
// aside and delete it only once its replacement is complete.
bool TransferJob::displaced(const QString &source, const QString &target, bool move) {
    if (isSameOrInside(target, m_root)) {
        m_failed++;          // it holds the very thing being transferred
        return false;
    }
    const QString aside = hiddenSibling(target, "replaced");
    if (::rename(enc(target).constData(), enc(aside).constData()) != 0) {
        retry(target, tr("Cannot replace '%1': %2").arg(nameOf(target), osError(errno)));
        return false;
    }
    const bool ok = move ? moveEntry(source, target, false) : copyEntry(source, target, false);
    if (ok) m_removeAfterSync << aside;
    else {
        removeTree(target);
        ::rename(enc(aside).constData(), enc(target).constData());
    }
    return ok;
}

bool TransferJob::moveEntry(const QString &source, const QString &target, bool overwrite, bool *merged) {
    if (merged) *merged = false;
    forever {
        if (!checkpoint()) return false;
        struct stat src, dst;
        if (!statOf(source, &src)) { m_failed++; return false; }
        const bool there = statOf(target, &dst);
        if (there && overwrite && S_ISDIR(src.st_mode) != S_ISDIR(dst.st_mode)) return displaced(source, target, true);

        if (there && overwrite && S_ISDIR(src.st_mode)) {
            if (merged) *merged = true;
            bool ok = true;
            for (const QString &name : namesIn(source)) {
                const QString to = target + "/" + name;
                // Merging "x/foo/foo" into "x/foo" would land an item on one of its own parents.
                if (exists(to) && isSameOrInside(to, source)) { m_failed++; ok = false; continue; }
                ok &= moveEntry(source + "/" + name, to, true);
                if (isCanceled()) return false;
            }
            if (ok) m_rmdirAfterSync << source;
            return ok;
        }

        // RENAME_NOREPLACE closes the gap between looking and renaming; not every filesystem has it.
        int rc = ::renameat2(AT_FDCWD, enc(source).constData(), AT_FDCWD, enc(target).constData(), overwrite ? 0 : RENAME_NOREPLACE);
        if (rc != 0 && (errno == EINVAL || errno == ENOSYS) && (overwrite || !there))
            rc = ::rename(enc(source).constData(), enc(target).constData());
        if (rc == 0) {
            struct stat left;   // renaming onto a hard link of the same file does nothing at all
            if (there && src.st_ino == dst.st_ino && src.st_dev == dst.st_dev && statOf(source, &left)) ::unlink(enc(source).constData());
            advance(source, 0, 1);
            return true;
        }
        if (errno == EXDEV) {
            if (!copyEntry(source, target, overwrite)) return false;
            m_removeAfterSync << source;
            return true;
        }
        if (!retry(source, tr("Cannot move '%1': %2").arg(nameOf(source), osError(errno)))) return false;
    }
}

bool TransferJob::copyEntry(const QString &source, const QString &target, bool overwrite) {
    if (!checkpoint()) return false;
    struct stat src, dst;
    if (!statOf(source, &src)) {
        return retry(source, tr("'%1' is no longer there.").arg(nameOf(source))) && copyEntry(source, target, overwrite);
    }
    const bool there = statOf(target, &dst);
    if (there && overwrite && S_ISDIR(src.st_mode) != S_ISDIR(dst.st_mode)) return displaced(source, target, false);
    advance(source, 0, 0);

    if (S_ISDIR(src.st_mode)) {
        DIR *probe = nullptr;
        while (!(probe = ::opendir(enc(source).constData())))
            if (!retry(source, tr("Cannot read folder '%1': %2").arg(nameOf(source), osError(errno)))) return false;
        ::closedir(probe);
        if (!there)
            while (::mkdir(enc(target).constData(), 0700) != 0)
                if (!retry(target, tr("Cannot create folder '%1': %2").arg(nameOf(target), osError(errno)))) return false;
        advance({}, 0, 1);
        bool ok = true;
        for (const QString &name : namesIn(source)) {
            const QString from = source + "/" + name;
            if (from == target) continue;
            ok &= copyEntry(from, target + "/" + name, overwrite);
            if (isCanceled()) return false;
        }
        if (!there) {
            ::chmod(enc(target).constData(), src.st_mode & 0777);
            const timespec times[2] = { src.st_atim, src.st_mtim };
            ::utimensat(AT_FDCWD, enc(target).constData(), times, 0);
        }
        return ok;
    }

    const qint64 bytesBefore = m_progress.bytes;
    forever {
        QString error;
        if (S_ISLNK(src.st_mode)) {     // keep the link's own text, so relative links stay relative
            QByteArray text(PATH_MAX, 0);
            const ssize_t n = ::readlink(enc(source).constData(), text.data(), text.size() - 1);
            const QString made = there ? hiddenSibling(target, "link") : target;
            if (there && !overwrite) error = osError(EEXIST);
            else if (n < 0 || ::symlink(text.constData(), enc(made).constData()) != 0) error = osError(errno);
            else if (there && ::rename(enc(made).constData(), enc(target).constData()) != 0) { error = osError(errno); ::unlink(enc(made).constData()); }
        } else if (S_ISREG(src.st_mode)) {
            copyFileOnce(source, target, overwrite, &error);
        } else {
            error = tr("it is a device, pipe or socket");
        }
        if (isCanceled()) return false;
        if (error.isEmpty()) { advance({}, 0, 1); return true; }
        {
            QMutexLocker lock(&m_mutex);
            m_progress.bytes = bytesBefore;
        }
        if (!retry(source, tr("Cannot copy '%1': %2").arg(nameOf(source), error))) return false;
    }
}

namespace {
struct Fd {                             // closes itself on every way out
    int fd;
    ~Fd() { if (fd >= 0) ::close(fd); }
    operator int() const { return fd; }
};
}

bool TransferJob::copyFileOnce(const QString &source, const QString &target, bool overwrite, QString *error) {
    auto fail = [error](const QString &text) { *error = text; return false; };

    Fd in { ::open(enc(source).constData(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC) };
    struct stat st;
    if (in < 0 || ::fstat(in, &st) != 0) return fail(osError(errno));
    if (!S_ISREG(st.st_mode)) return fail(tr("it is not a regular file"));

    const bool replacing = exists(target);
    if (replacing && !overwrite) return fail(osError(EEXIST));
    // Replace in one step at the end, so an interrupted copy never costs the old file.
    const QString writePath = replacing ? hiddenSibling(target, "part") : target;
    Fd out { ::open(enc(writePath).constData(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600) };
    if (out < 0) return fail(osError(errno));
    auto undo = [&](const QString &text) { ::unlink(enc(writePath).constData()); return fail(text); };

    QCryptographicHash hash(QCryptographicHash::Blake2b_256);
    const bool cloned = st.st_size > 0 && ::ioctl(out, FICLONE, in.fd) == 0;   // Btrfs, XFS: shares the blocks, instantly
    if (cloned) {
        advance({}, st.st_size, 0);
    } else {
        constexpr qint64 kChunk = 1024 * 1024, kFlush = 64 * kChunk;
        static thread_local QByteArray buffer(kChunk, Qt::Uninitialized);
        qint64 done = 0, flushed = 0;
        forever {
            if (!checkpoint()) return undo(osError(ECANCELED));
            const ssize_t n = ::read(in, buffer.data(), buffer.size());
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) return undo(osError(errno));
            if (n == 0) break;
            for (ssize_t w = 0; w < n; ) {
                const ssize_t k = ::write(out, buffer.constData() + w, n - w);
                if (k < 0 && errno == EINTR) continue;
                if (k <= 0) return undo(osError(k < 0 ? errno : EIO));
                w += k;
            }
            if (m_verify) hash.addData(QByteArrayView(buffer.constData(), n));
            done += n;
            advance({}, n, 0);
            // Start writing back as we go. Otherwise a slow USB stick shows 100 % with
            // gigabytes still waiting in memory.
            if (done - flushed >= kFlush) {
                ::sync_file_range(out, flushed, done - flushed, SYNC_FILE_RANGE_WRITE);
                flushed = done;
            }
        }
        m_wrote = true;
    }

    if (m_verify && !cloned) {
        if (::fsync(out) != 0) return undo(osError(errno));
        ::posix_fadvise(out, 0, 0, POSIX_FADV_DONTNEED);      // read it back from the disk, not from memory
        QCryptographicHash check(QCryptographicHash::Blake2b_256);
        QByteArray buffer(1024 * 1024, Qt::Uninitialized);
        ::lseek(out, 0, SEEK_SET);
        for (ssize_t n; (n = ::read(out, buffer.data(), buffer.size())) != 0; ) {
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) return undo(osError(errno));
            if (!checkpoint()) return undo(osError(ECANCELED));
            check.addData(QByteArrayView(buffer.constData(), n));
        }
        if (check.result() != hash.result()) return undo(tr("the copy does not match the original"));
    }

    ::fchmod(out, st.st_mode & 0777);
    const timespec times[2] = { st.st_atim, st.st_mtim };
    ::futimens(out, times);
    const int closed = ::close(out.fd);      // network filesystems report a full disk only here
    const int closeError = errno;
    out.fd = -1;
    if (closed != 0 && closeError != EINTR) return undo(osError(closeError));
    if (replacing && ::rename(enc(writePath).constData(), enc(target).constData()) != 0) return undo(osError(errno));
    return true;
}

// "Done" means on the disk: a USB stick can be pulled out right after, and a moved original is
// deleted only when its copy is safe.
void TransferJob::finishWrites() {
    if (m_wrote && (!isCanceled() || !m_removeAfterSync.isEmpty())) {
        stage(tr("Finishing writes to disk…"));
        Fd dir { ::open(enc(m_destDir).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC) };
        if (dir >= 0 && ::syncfs(dir) != 0 && (errno == EIO || errno == ENOSPC || errno == EDQUOT)) {
            m_result.error = tr("The disk reported an error while saving: %1\nOriginals were left in place.").arg(osError(errno));
            m_failed++;
            return;
        }
    }
    QSet<QString> kept;
    for (const QString &path : std::as_const(m_removeAfterSync)) if (!removeTree(path)) kept << path;
    for (const QString &path : std::as_const(m_rmdirAfterSync)) ::rmdir(enc(path).constData());   // stays if anything is left in it
    for (const auto &pair : std::as_const(m_movedByCopy)) if (!kept.contains(pair.first)) m_result.moved << pair;
    if (!kept.isEmpty()) {
        m_failed += kept.size();
        m_result.error = tr("Copied, but the original could not be removed: %1").arg(QStringList(kept.cbegin(), kept.cend()).join(", "));
    }
    stage(QString());
}

// Works on open folders rather than paths, so a folder swapped for a link meanwhile is not followed.
static bool removeAt(int dirFd, const QByteArray &name, const std::function<bool()> &step, int *firstError) {
    if (!step()) return false;
    if (::unlinkat(dirFd, name.constData(), 0) == 0) return true;
    if (errno != EISDIR && errno != EPERM) { if (!*firstError) *firstError = errno; return false; }
    const int unlinkError = errno;
    const int fd = ::openat(dirFd, name.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) { if (!*firstError) *firstError = errno == ENOTDIR ? unlinkError : errno; return false; }
    DIR *dir = ::fdopendir(fd);
    QList<QByteArray> names;
    while (const dirent *e = ::readdir(dir))
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0) names << e->d_name;
    bool ok = true;
    for (const QByteArray &n : names) ok &= removeAt(::dirfd(dir), n, step, firstError);
    ::closedir(dir);
    if (!ok) return false;
    if (::unlinkat(dirFd, name.constData(), AT_REMOVEDIR) == 0) return true;
    if (!*firstError) *firstError = errno;
    return false;
}

bool TransferJob::removeTree(const QString &path, bool countItems) {
    forever {
        int error = 0;
        const QString shown = nameOf(path);
        const bool ok = removeAt(AT_FDCWD, enc(path), [&]() {
            if (!countItems) return true;         // tidying up is never left half done
            advance(shown, 0, 1);
            return checkpoint();
        }, &error);
        if (ok) return true;
        if (!countItems || !retry(path, tr("Cannot delete '%1': %2").arg(shown, osError(error)))) return false;
    }
}

void TransferJob::trashItem(const QString &path) {
    const QString trash = UserEnvironment::userTrashPath();
    const QString files = trash + "/files", info = trash + "/info";
    const QFileInfo fi(path);
    QString error;
    if (isSameOrInside(path, trash)) {          // no "delete instead?" here: that would take the Trash with it
        m_failed++;
        m_result.error = tr("'%1' contains the Trash itself, so it cannot be moved there.").arg(fi.fileName());
        return;
    }
    if (!QDir().mkpath(files) || !QDir().mkpath(info)) error = tr("the Trash folder cannot be created");
    else {
        advance(fi.fileName(), 0, 0);
        // Claiming the .trashinfo name first is what reserves a name in the Trash.
        QString name = fi.fileName();
        QFile meta;
        for (int n = 2; ; ++n) {
            meta.setFileName(info + "/" + name + ".trashinfo");
            if (!exists(files + "/" + name) && meta.open(QIODevice::WriteOnly | QIODevice::NewOnly)) break;
            if (!exists(files + "/" + name) && !exists(meta.fileName())) { error = meta.errorString(); break; }
            name = QString("%1.%2").arg(fi.fileName()).arg(n);
        }
        if (error.isEmpty()) {
            meta.write("[Trash Info]\nPath=" + QUrl::toPercentEncoding(fi.absoluteFilePath(), "/") +
                       "\nDeletionDate=" + QDateTime::currentDateTime().toString("yyyy-MM-ddThh:mm:ss").toLatin1() + "\n");
            meta.close();
            // ponytail: the spec wants $topdir/.Trash-$uid on other volumes; copying home is the simple fallback.
            m_destDir = files;
            const QString target = files + "/" + name;
            const qsizetype pending = m_removeAfterSync.size();
            if (moveEntry(path, target, false)) {
                (m_removeAfterSync.size() > pending ? m_movedByCopy : m_result.moved).append({ path, target });
                m_done++;
                return;
            }
            removeTree(target);
            meta.remove();
            return;        // moveEntry has already asked about the error
        }
    }
    const JobAnswer a = m_conflictForAll ? JobAnswer { m_conflictChoice, true, {} }
        : ask({ JobQuestion::Confirm, path, {}, tr("Could not move '%1' to Trash: %2.\n\nDelete it permanently instead?").arg(fi.fileName(), error) });
    m_conflictForAll = a.applyToAll;
    m_conflictChoice = a.choice;
    if (a.choice == JobAnswer::Yes && removeTree(path, true)) m_done++;
    else m_failed++;
}

void TransferJob::restoreItem(const QString &path) {
    // Only what was trashed has a record. Something inside it may share its name with another item's.
    if (QFileInfo(path).absolutePath() != QDir::cleanPath(UserEnvironment::userTrashPath() + "/files")) {
        m_failed++;
        m_result.error = tr("'%1' is inside a folder in the Trash. Restore that folder instead.").arg(nameOf(path));
        return;
    }
    const QString infoFile = UserEnvironment::userTrashPath() + "/info/" + nameOf(path) + ".trashinfo";
    QString original;
    if (QFile f(infoFile); f.open(QIODevice::ReadOnly)) {
        while (!f.atEnd()) {
            const QByteArray line = f.readLine().trimmed();
            if (!line.startsWith("Path=")) continue;
            // Anyone able to drop a file in the trash can choose this path, so a relative one or one
            // climbing out with .. is refused and the item lands in the home directory instead.
            const QString raw = QUrl::fromPercentEncoding(line.mid(5));
            if (raw.startsWith('/') && !raw.split('/').contains("..")) original = QDir::cleanPath(raw);
            break;
        }
    }
    if (original.isEmpty()) original = QDir(UserEnvironment::realUserHome()).filePath(nameOf(path));
    const QFileInfo to(original);
    QDir().mkpath(to.absolutePath());
    if (exists(original)) original = uniqueName(to.absolutePath(), to.fileName(), QFileInfo(path).isDir(), tr("restored"));
    m_destDir = to.absolutePath();
    const qsizetype pending = m_removeAfterSync.size();
    if (!moveEntry(path, original, false)) return;
    QFile::remove(infoFile);
    (m_removeAfterSync.size() > pending ? m_movedByCopy : m_result.moved).append({ path, original });
    m_done++;
}

// ── ArchiveJob ────────────────────────────────────────────────────────────────

ArchiveJob* ArchiveJob::extract(const QStringList &archives, const QString &destinationDir, bool ownFolder) {
    auto *job = new ArchiveJob(archives.size() == 1 ? tr("Extracting %1").arg(nameOf(archives.first()))
                                                    : tr("Extracting %n archive(s)", "", archives.size()));
    job->m_kind = Move;        // the last step moves finished files out of the staging folder
    job->m_sources = archives;
    job->m_destDir = destinationDir;
    job->m_ownFolder = ownFolder;
    return job;
}

ArchiveJob* ArchiveJob::extractEntries(const QString &archive, const QString &password, const QStringList &rawNames,
                                       const QStringList &innerPaths, const QString &destinationDir) {
    ArchiveJob *job = extract({ archive }, destinationDir, false);
    job->m_password = password;
    job->m_rawNames = rawNames;
    job->m_innerPaths = outermost(innerPaths);
    return job;
}

ArchiveJob* ArchiveJob::compress(const QStringList &sources, const QString &archive, const QString &password) {
    auto *job = new ArchiveJob(tr("Compressing to %1").arg(nameOf(archive)));
    job->m_compress = true;
    job->m_sources = outermost(sources);
    job->m_archive = archive;
    job->m_password = password;
    job->m_destDir = QFileInfo(archive).absolutePath();
    return job;
}

// The tool may be running inside a sandbox, which does not pass signals on.
static void signalTree(qint64 pid, int signal) {
    ::kill(pid, signal);
    QFile children(QString("/proc/%1/task/%1/children").arg(pid));
    if (!children.open(QIODevice::ReadOnly)) return;
    for (const QByteArray &child : children.readAll().split(' ')) if (child.toLongLong() > 1) signalTree(child.toLongLong(), signal);
}

int ArchiveJob::runTool(const QString &program, const QStringList &args, const QString &workDir, const QString &password,
                        QString *output, const QString &stdoutFile) {
    // A small archive can unpack to more than any disk holds, and the temporary folder is often memory.
    const QStorageInfo room(m_compress ? QFileInfo(m_archive).absolutePath() : m_destDir);
    const qint64 reserve = m_compress ? 0 : room.fileSystemType() == "tmpfs" ? room.bytesAvailable() / 2
                                          : qMin<qint64>(256 << 20, room.bytesTotal() / 20);
    bool stopped = false, full = false;
    const int rc = Archive::run(program, args, workDir, password, output, [&](const QString &chunk, qint64 pid) {
        if (isPaused() != stopped) {
            stopped = !stopped;
            signalTree(pid, stopped ? SIGSTOP : SIGCONT);
        }
        if (isCanceled()) return false;
        if (reserve > 0 && QStorageInfo(m_destDir).bytesAvailable() < reserve) { full = true; return false; }
        static const QRegularExpression percent("(\\d{1,3})%");
        QMutexLocker lock(&m_mutex);
        for (auto it = percent.globalMatch(chunk); it.hasNext(); ) m_progress.percent = qMin(100, it.next().captured(1).toInt());
        const QString last = chunk.trimmed().section('\n', -1);
        if (m_progress.percent < 0 && !last.isEmpty()) m_progress.item = last.section(QRegularExpression("^\\s*(adding|updating): "), -1);
        return true;
    }, stdoutFile);
    if (full && output) *output = tr("There is not enough free space to unpack it.");
    return rc;
}

void ArchiveJob::run() {
    if (m_compress) { compressAll(); return; }
    for (const QString &archive : std::as_const(m_sources)) {
        if (!checkpoint()) break;
        extractOne(archive);
    }
    finishWrites();
    m_result.moved.clear();      // out of the staging folder: nothing undo could put back
    const bool declined = m_failed == 0 && m_done == 0 && m_skipped > 0;      // no password given, or every item skipped
    m_result.ok = !isCanceled() && m_failed == 0 && !declined;
    m_result.message = isCanceled() || declined ? tr("Extraction canceled") : m_result.ok ? tr("Extracted %n item(s)", "", m_done) : tr("Extraction failed");
}

void ArchiveJob::extractOne(const QString &archive) {
    auto has = [](const char *tool) { return !QStandardPaths::findExecutable(QString::fromLatin1(tool)).isEmpty(); };
    auto fail = [this, &archive](const QString &text) {
        m_failed++;
        m_result.error += (m_result.error.isEmpty() ? "" : "\n\n") + tr("Cannot extract '%1'.\n%2").arg(nameOf(archive), text.trimmed().right(600));
    };

    QDir().mkpath(m_destDir);
    QByteArray staging = enc(m_destDir + "/.bitfm-extract-XXXXXX");
    if (!::mkdtemp(staging.data())) { fail(osError(errno)); return; }
    const QString stage = QFile::decodeName(staging);

    const QString ext = QFileInfo(archive).suffix().toLower();
    QTemporaryFile listFile;                 // any number of names, without a command-line limit
    if (!m_rawNames.isEmpty() && listFile.open()) {
        const char end = Archive::isTar(archive) ? '\0' : '\n';
        for (const QString &name : std::as_const(m_rawNames)) listFile.write(name.toUtf8() + end);
        listFile.flush();
    }

    QString password = m_password, output;
    const QString real = QFileInfo(archive).canonicalFilePath();     // where a link leads
    // The archive's folder, since it can come in several parts, and nothing to write to but the staging one.
    auto unpack = [&](const QString &program, const QStringList &args, const QString &secret, const QString &stdoutFile = {}) {
        QStringList readable { QFileInfo(real).absolutePath() };
        if (!listFile.fileName().isEmpty()) readable << listFile.fileName();
        const auto [tool, argv] = Sandbox::wrap(program, args, readable, { stage });
        return runTool(tool, argv, {}, secret, &output, stdoutFile);
    };
    bool unpacked = false;
    while (!unpacked && checkpoint()) {
        output.clear();
        {
            QMutexLocker lock(&m_mutex);
            m_progress = {};
            m_progress.item = nameOf(archive);
        }
        int rc = -1;
        static const QHash<QString, const char*> single { { "gz", "gzip" }, { "xz", "xz" }, { "bz2", "bzip2" }, { "zst", "zstd" } };
        if (Archive::isTar(archive)) {
            QStringList args { "-xvf", real, "-C", stage, "--no-same-owner" };
            if (!m_rawNames.isEmpty()) args << "--no-recursion" << "--null" << "-T" << listFile.fileName();
            rc = unpack("tar", args, QString());
        } else if (const char *tool = single.value(ext)) {        // one compressed file, not a tar
            rc = unpack(tool, { "-dc", real }, QString(), stage + "/" + Archive::baseName(archive));
        } else if (has("7z")) {
            QStringList args { "x", "-y", "-bsp1", "-sccUTF-8", "-scsUTF-8", "-spd", "-o" + stage, real };
            if (!m_rawNames.isEmpty()) args << "-i@" + listFile.fileName();
            rc = unpack("7z", args, password);
            if (rc == 1) rc = 0;                                   // warnings only
        } else if (ext == "zip" && has("unzip")) {
            rc = unpack("unzip", { "-n", real, "-d", stage }, QString());
            if (output.contains("unable to get password") || output.contains("need PK compat")) {
                fail(tr("It is protected by a password. Install 7zip (the 7z command) to open it."));
                break;
            }
        } else if (ext == "rar" && has("unrar")) {
            rc = unpack("unrar", { "x", "-o-", "-p-", real, stage + "/" }, QString());
        } else if (has("bsdtar")) {
            rc = unpack("bsdtar", { "-xvf", real, "-C", stage }, QString());
        } else {
            fail(tr("Install 7zip (the 7z command) to open this kind of archive."));
            break;
        }
        if (isCanceled()) break;
        if (rc == 0) { unpacked = true; break; }

        if (Archive::wantsPassword(output)) {
            const JobAnswer a = ask({ JobQuestion::Password, archive, {}, password.isEmpty()
                ? tr("'%1' is protected. Enter its password:").arg(nameOf(archive))
                : tr("That password does not open '%1'. Try again:").arg(nameOf(archive)), false });
            if (a.choice != JobAnswer::Yes) { if (!isCanceled()) m_skipped++; break; }
            password = a.text;
            removeTree(stage);                 // a wrong password leaves empty or garbled files
            if (!QDir().mkdir(stage)) { fail(osError(errno)); break; }
            continue;
        }
        fail(output);
        break;
    }

    if (unpacked) {
        m_wrote = true;
        m_result.password = password;
        m_password = password;                 // archives unpacked together usually share one
        if (UserEnvironment::isElevated()) {   // an archive may not hand out setuid programs
            std::function<void(const QString&)> strip = [&](const QString &dir) {
                for (const QString &name : namesIn(dir)) {
                    struct stat st;
                    const QString p = dir + "/" + name;
                    if (!statOf(p, &st) || S_ISLNK(st.st_mode)) continue;
                    ::chmod(enc(p).constData(), st.st_mode & 0777);
                    if (S_ISDIR(st.st_mode)) strip(p);
                }
            };
            strip(stage);
        }
        const QString base = m_destDir;
        if (m_ownFolder) {
            QString own = base + "/" + Archive::baseName(archive);
            if (exists(own)) own = uniqueName(base, Archive::baseName(archive), true);
            if (QDir().mkdir(own)) { m_destDir = own; m_result.created << own; }
        }
        QStringList items;
        if (m_innerPaths.isEmpty()) for (const QString &name : namesIn(stage)) items << stage + "/" + name;
        else for (const QString &inner : std::as_const(m_innerPaths)) items << stage + "/" + inner;
        for (const QString &item : std::as_const(items)) {
            if (!checkpoint()) break;
            if (exists(item)) placeItem(item, QString());
            else m_failed++;
        }
        m_destDir = base;
    }
    ::rmdir(staging.constData());
    if (exists(stage)) {                       // folders from an archive can be read-only
        std::function<void(const QString&)> open = [&](const QString &dir) {
            struct stat st;
            if (!statOf(dir, &st) || !S_ISDIR(st.st_mode)) return;
            ::chmod(enc(dir).constData(), 0700);
            for (const QString &name : namesIn(dir)) open(dir + "/" + name);
        };
        open(stage);
        removeTree(stage);
    }
}

void ArchiveJob::compressAll() {
    const QString name = nameOf(m_archive), lower = name.toLower();
    QString workDir = QFileInfo(m_sources.first()).absolutePath();       // the folder all of them are in
    for (const QString &s : std::as_const(m_sources))
        while (workDir != "/" && !s.startsWith(workDir + "/")) workDir = QFileInfo(workDir).absolutePath();
    const QString part = hiddenSibling(m_archive, "pack") + (Archive::isTar(m_archive) ? ".tar" : "." + QFileInfo(name).suffix());
    QStringList names;
    for (const QString &s : std::as_const(m_sources)) {
        QString rel = QDir(workDir).relativeFilePath(s);
        names << (rel.startsWith('-') || rel.startsWith('@') ? "./" + rel : rel);   // never an option or a list file
    }
    auto has = [](const char *tool) { return !QStandardPaths::findExecutable(QString::fromLatin1(tool)).isEmpty(); };

    // A link is packed as a link: following it would put files from anywhere, a private key say, into
    // an archive meant for someone else. And 7z waits forever on a pipe.
    std::function<QString(const QString&)> special = [&](const QString &path) -> QString {
        struct stat st;
        if (isCanceled() || !statOf(path, &st)) return {};
        if (S_ISDIR(st.st_mode)) {
            for (const QString &inside : namesIn(path)) if (const QString found = special(path + "/" + inside); !found.isEmpty()) return found;
            return {};
        }
        return S_ISREG(st.st_mode) || S_ISLNK(st.st_mode) ? QString() : path;
    };
    if (!Archive::isTar(m_archive))
        for (const QString &s : std::as_const(m_sources))
            if (const QString found = special(s); !found.isEmpty()) {
                m_result.error = tr("Cannot create '%1'.\n%2").arg(name, tr("'%1' is a device, pipe or socket. Only .tar archives can hold those.").arg(nameOf(found)));
                return;
            }

    QString program, output;
    QStringList args;
    if (Archive::isTar(m_archive)) {
        program = "tar";
        const QString filter = lower.endsWith("xz") ? "-J" : lower.endsWith("zst") ? "--zstd" : lower.endsWith("bz2") ? "-j" : lower.endsWith(".tar") ? QString() : "-z";
        args << "-cv";
        if (!filter.isEmpty()) args << filter;
        args << "-f" << part << "--" << names;
    } else if (has("7z")) {
        program = "7z";
        args << "a" << "-bsp1" << "-sccUTF-8" << "-spd" << "-snl" << (lower.endsWith(".zip") ? "-tzip" : "-t7z");
        if (!m_password.isEmpty()) args << "-p" << (lower.endsWith(".zip") ? "-mem=AES256" : "-mhe=on");   // 7z hides the file names too
        args << "--" << part << names;
    } else if (lower.endsWith(".zip") && m_password.isEmpty() && has("zip")) {
        program = "zip";
        args << "-r" << "-y" << part << names;
    } else if (m_password.isEmpty() && has("bsdtar")) {
        program = "bsdtar";
        args << "-acf" << part << "--" << names;
    } else {
        m_result.error = tr("Install 7zip (the 7z command) to create this kind of archive.");
        return;
    }

    const int rc = runTool(program, args, workDir, m_password, &output);
    // 1 from tar and 7z: something changed or could not be read while packing. Say so, do not hide it.
    if (isCanceled() || rc != 0 || !exists(part)) {
        ::unlink(enc(part).constData());
        m_result.message = isCanceled() ? tr("Compression canceled") : tr("Compression failed");
        if (!isCanceled()) m_result.error = tr("Cannot create '%1'.\n%2").arg(name, output.trimmed().right(600));
        return;
    }
    QString target = m_archive;
    if (::renameat2(AT_FDCWD, enc(part).constData(), AT_FDCWD, enc(target).constData(), RENAME_NOREPLACE) != 0) {
        if (exists(target)) target = uniqueName(m_destDir, name, false);      // taken while we were packing
        if (::rename(enc(part).constData(), enc(target).constData()) != 0) {
            m_result.error = osError(errno);
            ::unlink(enc(part).constData());
            return;
        }
    }
    m_result.created << target;
    m_result.ok = true;
    m_result.message = tr("Created %1").arg(nameOf(target));
}

// ── JobQueue ──────────────────────────────────────────────────────────────────

JobQueue& JobQueue::instance() {
    static JobQueue *queue = []() {
        auto *q = new JobQueue;
        // A worker must not outlive the application, nor leave half a file behind.
        connect(qApp, &QCoreApplication::aboutToQuit, q, &JobQueue::cancelAllAndWait);
        return q;
    }();
    return *queue;
}

void JobQueue::enqueue(FileJob *job, QWidget *window) {
    job->setParent(this);
    job->m_window = window;
    m_jobs << job;
    connect(job, &FileJob::question, this, [this, job](const JobQuestion &q) { onQuestion(job, q); }, Qt::QueuedConnection);
    connect(job, &FileJob::pausedChanged, this, &JobQueue::startNext);     // a paused job lets the next one go
    emit jobAdded(job);
    startNext();
}

// One long transfer at a time: two copies fighting over a disk both take longer.
void JobQueue::startNext() {
    bool busy = false;
    for (FileJob *job : std::as_const(m_jobs)) busy |= job->isHeavy() && job->isRunning() && !job->isPaused();
    const QList<FileJob*> jobs = m_jobs;
    for (FileJob *job : jobs) {
        if (job->isRunning() || job->isPaused() || (job->isHeavy() && busy && !job->isCanceled())) continue;
        busy |= job->isHeavy();
        start(job);
    }
}

void JobQueue::start(FileJob *job) {
    job->m_thread = QThread::create([job]() {
        if (!job->isCanceled()) job->run();
        job->m_result.canceled = job->isCanceled();
    });
    connect(job->m_thread, &QThread::finished, this, [this, job]() {
        m_jobs.removeOne(job);
        job->m_thread->deleteLater();
        if (!job->result().error.isEmpty() && !job->result().canceled) {
            auto *box = new QMessageBox(QMessageBox::Warning, job->title(), job->result().error, QMessageBox::Ok,
                                        job->m_window && job->m_window->isVisible() ? job->m_window->window() : nullptr);
            box->setAttribute(Qt::WA_DeleteOnClose);
            box->open();
        }
        emit job->finished();
        emit jobFinished(job);
        job->deleteLater();
        startNext();
        if (m_jobs.isEmpty()) emit idle();
    });
    job->m_thread->start();
}

void JobQueue::cancelAllAndWait() {
    const QList<FileJob*> jobs = m_jobs;
    for (FileJob *job : jobs) job->cancel();
    for (FileJob *job : jobs) if (job->m_thread) job->m_thread->wait();
}

void JobQueue::waitUntilIdle() {
    while (isBusy()) {
        QEventLoop loop;
        connect(this, &JobQueue::idle, &loop, &QEventLoop::quit);
        loop.exec();
    }
}

// Nothing here blocks: the worker sleeps until answer(), and the rest of the app carries on.
void JobQueue::onQuestion(FileJob *job, const JobQuestion &q) {
    if (job->isCanceled()) return;
    QWidget *parent = job->m_window && job->m_window->isVisible() ? job->m_window->window() : nullptr;
    QPointer<FileJob> guard(job);
    QDialog *dialog = nullptr;

    if (q.kind == JobQuestion::Conflict) {
        auto *dlg = new ConflictResolutionDialog(q.source, q.target, parent);
        connect(dlg, &QDialog::finished, this, [guard, dlg]() {
            static const QHash<ConflictAction, JobAnswer::Choice> choices {
                { ConflictAction::Overwrite, JobAnswer::Overwrite }, { ConflictAction::Skip, JobAnswer::Skip },
                { ConflictAction::Rename, JobAnswer::Rename }, { ConflictAction::Cancel, JobAnswer::Cancel } };
            if (guard) guard->answer({ choices.value(dlg->selectedAction()), dlg->applyToAll(), {} });
        });
        dialog = dlg;
    } else if (q.kind == JobQuestion::Password) {
        auto *dlg = new QInputDialog(parent);
        dlg->setWindowTitle(tr("Password Required"));
        dlg->setLabelText(q.text);
        dlg->setTextEchoMode(QLineEdit::Password);
        connect(dlg, &QDialog::finished, this, [guard, dlg](int r) {
            if (guard) guard->answer({ r == QDialog::Accepted && !dlg->textValue().isEmpty() ? JobAnswer::Yes : JobAnswer::Skip, false, dlg->textValue() });
        });
        dialog = dlg;
    } else {
        const bool confirm = q.kind == JobQuestion::Confirm;
        auto *box = new QMessageBox(confirm ? QMessageBox::Question : QMessageBox::Warning, job->title(), q.text,
                                    confirm ? QMessageBox::Yes | QMessageBox::No : QMessageBox::Retry | QMessageBox::Ignore | QMessageBox::Cancel, parent);
        if (!confirm) box->button(QMessageBox::Ignore)->setText(tr("Skip"));
        box->setDefaultButton(confirm ? QMessageBox::No : QMessageBox::Ignore);
        if (q.offerAll) box->setCheckBox(new QCheckBox(tr("Do this for all remaining items"), box));
        connect(box, &QDialog::finished, this, [guard, box, confirm]() {
            const auto std = box->standardButton(box->clickedButton());
            const JobAnswer::Choice c = std == QMessageBox::Yes ? JobAnswer::Yes : confirm ? JobAnswer::No
                : std == QMessageBox::Retry ? JobAnswer::Retry : std == QMessageBox::Ignore ? JobAnswer::Skip : JobAnswer::Cancel;
            if (guard) guard->answer({ c, box->checkBox() && box->checkBox()->isChecked(), {} });
        });
        dialog = box;
    }
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    connect(job, &FileJob::finished, dialog, &QWidget::close);
    dialog->open();
}
