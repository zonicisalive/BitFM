#include "Archive.h"
#include "Sandbox.h"
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QPointer>
#include <QProcess>
#include <QRegularExpression>
#include <QSet>
#include <QStandardPaths>
#include <QThread>

namespace Archive {

static bool hasTool(const char *name) { return !QStandardPaths::findExecutable(QString::fromLatin1(name)).isEmpty(); }

bool isTar(const QString &file) {
    static const QRegularExpression rx("\\.(tar|tar\\.(gz|xz|bz2|zst|lz|lzma|z)|tgz|txz|tbz2?|tzst)$", QRegularExpression::CaseInsensitiveOption);
    return rx.match(QFileInfo(file).fileName()).hasMatch();
}

bool isArchive(const QString &file) {
    static const QSet<QString> known { "zip", "7z", "rar", "iso", "gz", "xz", "bz2", "zst" };
    return isTar(file) || known.contains(QFileInfo(file).suffix().toLower());
}

bool isBrowsable(const QString &file) {
    if (isTar(file)) return true;
    static const QSet<QString> known { "zip", "7z", "rar", "iso" };
    return known.contains(QFileInfo(file).suffix().toLower()) && hasTool("7z");
}

QString baseName(const QString &file) {
    QString base = QFileInfo(file).completeBaseName();
    if (base.endsWith(".tar", Qt::CaseInsensitive)) base.chop(4);
    return base.isEmpty() ? QFileInfo(file).fileName() : base;
}

QString makePath(const QString &file, const QString &inner) {
    return "archive:" + file + "!" + (inner.isEmpty() ? QString() : "/" + inner);
}

bool splitPath(const QString &path, QString *file, QString *inner) {
    if (!isPath(path)) return false;
    const QString rest = path.mid(8);
    // File and folder names may contain "!" themselves, so the split is where a real file ends.
    for (qsizetype i = rest.indexOf('!'); i > 0; i = rest.indexOf('!', i + 1)) {
        if (i + 1 < rest.size() && rest[i + 1] != '/') continue;
        if (!QFileInfo(rest.left(i)).isFile()) continue;
        if (file) *file = rest.left(i);
        if (inner) *inner = rest.mid(i + 2);
        return true;
    }
    return false;
}

QString parentPath(const QString &path) {
    QString file, inner;
    if (!splitPath(path, &file, &inner)) return QString();
    if (inner.isEmpty()) return QFileInfo(file).absolutePath();
    const qsizetype slash = inner.lastIndexOf('/');
    return makePath(file, slash < 0 ? QString() : inner.left(slash));
}

int run(const QString &program, const QStringList &args, const QString &workDir, const QString &password,
        QString *output, const std::function<bool(const QString &, qint64)> &poll, const QString &stdoutFile) {
    QProcess proc;
    if (!workDir.isEmpty()) proc.setWorkingDirectory(workDir);
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert("LC_ALL", "C.UTF-8");        // messages are matched below
    env.insert("XZ_OPT", "-T0");
    proc.setProcessEnvironment(env);
    if (stdoutFile.isEmpty()) proc.setProcessChannelMode(QProcess::MergedChannels);
    else proc.setStandardOutputFile(stdoutFile);
    if (password.isEmpty()) proc.setStandardInputFile(QProcess::nullDevice());   // a password prompt ends the tool

    proc.start(program, args);
    if (!proc.waitForStarted(5000)) {
        if (output) *output = proc.errorString();
        return -1;
    }
    if (!password.isEmpty()) {
        proc.write((password + "\n" + password + "\n").toUtf8());   // packing asks twice
        proc.closeWriteChannel();
    }
    auto drain = [&]() {
        const QByteArray raw = stdoutFile.isEmpty() ? proc.readAllStandardOutput() : proc.readAllStandardError();
        const QString chunk = QString::fromUtf8(raw);
        if (output) *output += chunk;
        return chunk;
    };
    while (proc.state() != QProcess::NotRunning && !proc.waitForFinished(100)) {
        const QString chunk = drain();
        if (poll && !poll(chunk, proc.processId())) {
            proc.terminate();                // lets zip remove its own temporary file
            if (!proc.waitForFinished(1500)) { proc.kill(); proc.waitForFinished(1500); }
            return -1;
        }
    }
    drain();
    return proc.exitStatus() == QProcess::NormalExit ? proc.exitCode() : -1;
}

bool wantsPassword(const QString &output) {
    static const QRegularExpression rx("enter password|wrong password|incorrect password|encrypted file|encrypted archive",
                                       QRegularExpression::CaseInsensitiveOption);
    return rx.match(output).hasMatch();
}

static QString cleanName(QString name) {
    while (name.startsWith("./")) name.remove(0, 2);
    while (name.startsWith('/')) name.remove(0, 1);
    while (name.endsWith('/')) name.chop(1);
    // A name that climbs out with ".." is never shown, so it can never be picked for extraction.
    return name == "." || name.split('/').contains("..") ? QString() : name;
}

// GNU tar escapes odd characters as C does when asked for --quoting-style=escape.
static QString unescape(const QString &s) {
    if (!s.contains('\\')) return s;
    QByteArray out;
    const QByteArray in = s.toUtf8();
    for (int i = 0; i < in.size(); ++i) {
        if (in[i] != '\\' || i + 1 >= in.size()) { out += in[i]; continue; }
        const char c = in[++i];
        if (c >= '0' && c <= '7') {
            int v = 0, n = 0;
            for (; n < 3 && i < in.size() && in[i] >= '0' && in[i] <= '7'; ++n, ++i) v = v * 8 + (in[i] - '0');
            --i;
            out += char(v);
        } else {
            const int at = QByteArray("abfnrtv").indexOf(c);
            out += at >= 0 ? "\a\b\f\n\r\t\v"[at] : c;
        }
    }
    return QString::fromUtf8(out);
}

// Kilobytes can describe millions of empty files, which would then all be held in memory.
static std::function<bool(const QString &, qint64)> upTo(qint64 *seen) {
    return [seen](const QString &chunk, qint64) { return (*seen += chunk.size()) < (64 << 20); };
}
static Listing tooLong() {
    Listing l;
    l.error = QCoreApplication::translate("Archive", "It holds too many files to list. It can still be extracted.");
    return l;
}

static Listing listTar(const QString &file) {
    Listing l;
    QString out;
    qint64 seen = 0;
    const auto [tool, args] = Sandbox::wrap("tar", { "-tvf", file, "--full-time", "--quoting-style=escape", "--numeric-owner" }, { file });
    const int rc = run(tool, args, QString(), QString(), &out, upTo(&seen));
    if (seen >= (64 << 20)) return tooLong();
    static const QRegularExpression rx("^([-dlhbcps])(\\S{9})\\S*\\s+\\S+\\s+(\\d+|\\d+,\\d+)\\s+(\\d{4}-\\d\\d-\\d\\d \\d\\d:\\d\\d:\\d\\d)(?:\\.\\d+)? (.*)$");
    for (const QString &line : out.split('\n', Qt::SkipEmptyParts)) {
        const auto m = rx.match(line);
        if (!m.hasMatch()) continue;
        Entry e;
        const QChar type = m.captured(1)[0];
        QString name = m.captured(5);
        if (type == 'l') name = name.section(" -> ", 0, 0);
        else if (type == 'h') name = name.section(" link to ", 0, 0);
        e.rawName = unescape(name);
        e.path = cleanName(e.rawName);
        e.isDir = type == 'd';
        e.isLink = type == 'l';
        e.size = m.captured(3).toLongLong();
        e.modified = QDateTime::fromString(m.captured(4), "yyyy-MM-dd hh:mm:ss");
        e.permissions = m.captured(2);
        l.entries << e;
    }
    if (rc != 0 && l.entries.isEmpty()) l.error = out.trimmed().right(300);
    return l;
}

static Listing list7z(const QString &file, const QString &password) {
    Listing l;
    QString out;
    qint64 seen = 0;
    const QString real = QFileInfo(file).canonicalFilePath();
    // The folder, not the file alone: an archive can come in several parts.
    const auto [tool, args] = Sandbox::wrap("7z", { "l", "-slt", "-ba", "-sccUTF-8", "--", real }, { QFileInfo(real).absolutePath() });
    const int rc = run(tool, args, QString(), password, &out, upTo(&seen));
    if (seen >= (64 << 20)) return tooLong();
    Entry e;
    bool open = false;
    auto flush = [&]() { if (open && !e.path.isEmpty()) l.entries << e; open = false; e = Entry(); };
    for (const QString &line : out.split('\n')) {
        const qsizetype eq = line.indexOf(" = ");
        const QString key = line.left(eq), value = eq < 0 ? QString() : line.mid(eq + 3).trimmed();
        if (key == "Path") {
            flush();
            open = true;
            e.rawName = line.mid(eq + 3);
            if (e.rawName.endsWith('\r')) e.rawName.chop(1);
            e.path = cleanName(e.rawName);
        } else if (!open) continue;
        else if (key == "Folder") e.isDir = value == "+";
        else if (key == "Size") e.size = value.toLongLong();
        else if (key == "Modified") e.modified = QDateTime::fromString(value.left(19), "yyyy-MM-dd hh:mm:ss");
        else if (key == "Attributes") {
            if (value.startsWith('D')) e.isDir = true;
            static const QRegularExpression mode("([dl-])([r-][w-][xsS-][r-][w-][xsS-][r-][w-][xtT-])$");
            const auto m = mode.match(value);
            if (m.hasMatch()) { e.permissions = m.captured(2); e.isLink = m.captured(1) == "l"; }
        }
    }
    flush();
    if (rc != 0 && l.entries.isEmpty()) {
        l.needsPassword = wantsPassword(out);
        l.error = out.trimmed().right(300);
    }
    return l;
}

Listing list(const QString &file, const QString &password) {
    return isTar(file) ? listTar(file) : list7z(file, password);
}

} // namespace Archive

ArchiveCache& ArchiveCache::instance() {
    static auto *cache = new ArchiveCache;   // never destroyed: a listing may still be running at exit
    return *cache;
}

static QString stampOf(const QString &file) {
    const QFileInfo fi(file);
    return QString("%1-%2").arg(fi.size()).arg(fi.lastModified().toMSecsSinceEpoch());
}

ArchiveCache::State ArchiveCache::state(const QString &file) {
    const auto it = m_archives.constFind(file);
    if (it == m_archives.cend() || it->stamp != stampOf(file)) {
        if (m_archives.size() > 8) m_archives.clear();   // ponytail: plain cap, an LRU buys nothing here
        read(file);
    }
    return m_archives.value(file).state;
}

void ArchiveCache::setPassword(const QString &file, const QString &password) {
    m_archives[file].password = password;
    read(file);
}

void ArchiveCache::read(const QString &file) {
    Item &item = m_archives[file];
    item.state = Loading;
    item.stamp = stampOf(file);
    item.listing = {};
    const QString password = item.password, stamp = item.stamp;
    QThread *thread = QThread::create([this, file, password, stamp]() {
        Archive::Listing l = Archive::list(file, password);
        QMetaObject::invokeMethod(this, [this, file, password, stamp, l = std::move(l)]() {
            const auto it = m_archives.find(file);
            if (it == m_archives.end() || it->stamp != stamp || it->password != password) return;   // superseded
            it->listing = l;
            it->state = l.needsPassword ? NeedsPassword : !l.error.isEmpty() ? Failed : Ready;
            emit changed(file);
        }, Qt::QueuedConnection);
    });
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start();
}

QVector<Archive::Entry> ArchiveCache::children(const QString &file, const QString &inner) const {
    QVector<Archive::Entry> out;
    QHash<QString, int> seen;
    const QString prefix = inner.isEmpty() ? QString() : inner + "/";
    for (const Archive::Entry &e : m_archives.value(file).listing.entries) {
        if (!e.path.startsWith(prefix) || e.path.size() == prefix.size()) continue;
        const QString rest = e.path.mid(prefix.size());
        const qsizetype slash = rest.indexOf('/');
        Archive::Entry child = e;
        if (slash >= 0) {                        // deeper down: all it tells us is that the folder exists
            child = {};
            child.path = prefix + rest.left(slash);
            child.isDir = true;
        }
        const auto it = seen.constFind(child.path);
        if (it == seen.cend()) { seen.insert(child.path, out.size()); out << child; }
        else if (slash < 0) out[*it] = child;    // the real entry beats the implied one, the last copy wins
    }
    return out;
}

QStringList ArchiveCache::rawNames(const QString &file, const QStringList &innerPaths) const {
    QStringList out;
    for (const Archive::Entry &e : m_archives.value(file).listing.entries) {
        for (const QString &p : innerPaths)
            if (e.path == p || e.path.startsWith(p + "/")) { out << e.rawName; break; }
    }
    return out;
}
