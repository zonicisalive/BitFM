#include "PortalBackend.h"
#include <QDialog>
#include <QDBusArgument>
#include "FilePickerDialog.h"
#include "AppSettings.h"
#include "MemoryTrim.h"
#include "ThumbnailProvider.h"
#include <QPixmapCache>
#include "ThemeManager.h"
#include <QDateTime>
#include <QSettings>
#include <QDBusConnection>
#include <QDBusError>
#include <QUrl>
#include <QDir>
#include <QFileInfo>
#include <QApplication>
#include <QMimeDatabase>
#include <QMimeType>
#include <QWindow>
#include <QScreen>
#include <QCursor>
#include <QGuiApplication>
#include <QDebug>
#include <memory>
#include <QDBusMetaType>
#include <QSet>
#include <QThread>
#include <QTimer>

// The structures the portal passes around, spelled as D-Bus signatures: (us), (sa(us)), (ss), (ssa(ss)s).
struct PortalPattern { uint type = 0; QString value; };
struct PortalFilter { QString name; QList<PortalPattern> patterns; };
struct PortalPair { QString id, value; };
struct PortalChoice { QString id, label; QList<PortalPair> options; QString initial; };
Q_DECLARE_METATYPE(PortalPattern)
Q_DECLARE_METATYPE(PortalFilter)
Q_DECLARE_METATYPE(PortalPair)
Q_DECLARE_METATYPE(PortalChoice)

static QDBusArgument &operator<<(QDBusArgument &a, const PortalPattern &p) { a.beginStructure(); a << p.type << p.value; a.endStructure(); return a; }
static const QDBusArgument &operator>>(const QDBusArgument &a, PortalPattern &p) { a.beginStructure(); a >> p.type >> p.value; a.endStructure(); return a; }
static QDBusArgument &operator<<(QDBusArgument &a, const PortalFilter &f) { a.beginStructure(); a << f.name << f.patterns; a.endStructure(); return a; }
static const QDBusArgument &operator>>(const QDBusArgument &a, PortalFilter &f) { a.beginStructure(); a >> f.name >> f.patterns; a.endStructure(); return a; }
static QDBusArgument &operator<<(QDBusArgument &a, const PortalPair &p) { a.beginStructure(); a << p.id << p.value; a.endStructure(); return a; }
static const QDBusArgument &operator>>(const QDBusArgument &a, PortalPair &p) { a.beginStructure(); a >> p.id >> p.value; a.endStructure(); return a; }
static QDBusArgument &operator<<(QDBusArgument &a, const PortalChoice &c) { a.beginStructure(); a << c.id << c.label << c.options << c.initial; a.endStructure(); return a; }
static const QDBusArgument &operator>>(const QDBusArgument &a, PortalChoice &c) { a.beginStructure(); a >> c.id >> c.label >> c.options >> c.initial; a.endStructure(); return a; }

// An option of exactly the expected type, or an empty one: the caller may be anybody.
template <typename T> static T readOption(const QVariantMap &options, const char *key, const char *signature) {
    const QVariant v = options.value(key);
    if (v.metaType() != QMetaType::fromType<QDBusArgument>()) return {};
    const QDBusArgument arg = v.value<QDBusArgument>();
    return arg.currentSignature() == signature ? qdbus_cast<T>(arg) : T();
}

PortalFileChooserAdaptor::PortalFileChooserAdaptor(QObject *parent)
    : QDBusAbstractAdaptor(parent)
{
    qDBusRegisterMetaType<PortalPattern>();
    qDBusRegisterMetaType<QList<PortalPattern>>();
    qDBusRegisterMetaType<PortalFilter>();
    qDBusRegisterMetaType<QList<PortalFilter>>();
    qDBusRegisterMetaType<PortalPair>();
    qDBusRegisterMetaType<QList<PortalPair>>();
    qDBusRegisterMetaType<PortalChoice>();
    qDBusRegisterMetaType<QList<PortalChoice>>();
    setAutoRelaySignals(true);
}

// This service outlives many main windows, so look again at what they have changed since last time.
static void ensureThemeLoaded() {
    static bool loaded = false;
    static QDateTime seen;
    const QDateTime saved = QFileInfo(QSettings().fileName()).lastModified();
    if (!loaded) ThemeManager::applyTheme(*qApp);
    else if (saved != seen) {
        AppSettings::instance().reload();
        ThemeManager::instance().reload();
    }
    loaded = true;
    seen = QFileInfo(QSettings().fileName()).lastModified();
}

// Paths come as bytes with a trailing zero.
static QString pathOption(const QVariantMap &options, const char *key) {
    const QVariant v = options.value(key);
    if (v.typeId() == QMetaType::QString) return v.toString();
    QByteArray bytes = v.toByteArray();
    if (const qsizetype end = bytes.indexOf('\0'); end >= 0) bytes.truncate(end);
    return QFile::decodeName(bytes);
}

static QString extractFolder(const QVariantMap &options) {
    const QString folder = pathOption(options, "current_folder");
    if (!folder.isEmpty() && QDir(folder).exists()) return folder;
    const QString file = pathOption(options, "current_file");
    return file.isEmpty() ? QString() : QFileInfo(file).absolutePath();
}

// ── Caller-supplied options ──────────────────────────────────────────────────

// A MIME type from the caller becomes the glob patterns our filter model understands.
// "image/*" expands to the patterns of every known image type.
// Any other type takes its descendants along: a C++ file is text/plain too.
static QStringList globsForMime(const QString &mime) {
    static QMimeDatabase db;
    static QHash<QString, QStringList> known;
    if (mime == "*" || mime == "*/*" || mime == "application/octet-stream") return { "*" };
    if (const auto it = known.constFind(mime); it != known.constEnd()) return *it;
    QStringList globs;
    const QMimeType wanted = db.mimeTypeForName(mime);
    const QString prefix = mime.endsWith("/*") ? mime.left(mime.size() - 1) : QString();
    if (prefix.isEmpty() && !wanted.isValid()) return {};
    for (const QMimeType &type : db.allMimeTypes())
        if (prefix.isEmpty() ? type.inherits(wanted.name()) : type.name().startsWith(prefix)) globs << type.globPatterns();
    globs.removeDuplicates();
    if (known.size() < 256) known.insert(mime, globs);
    return globs;
}

static QStringList globsOf(const PortalFilter &filter) {
    QStringList globs;
    for (const PortalPattern &p : filter.patterns) {
        if (globs.size() >= 4096) break;   // the caller may be a sandboxed app: keep this bounded
        globs << (p.type == 0 ? QStringList{ p.value } : globsForMime(p.value));
    }
    globs.removeDuplicates();
    return globs;
}

static QList<PortalFilter> extractFilters(const QVariantMap &options) {
    QList<PortalFilter> filters = readOption<QList<PortalFilter>>(options, "filters", "a(sa(us))");
    if (filters.size() > 32) filters.resize(32);
    // A current filter may also come alone, and is then the only one.
    if (filters.isEmpty() && options.contains("current_filter")) {
        const auto only = readOption<PortalFilter>(options, "current_filter", "(sa(us))");
        if (!only.patterns.isEmpty()) filters << only;
    }
    return filters;
}

// Which of those filters should start selected.
static int currentFilterIndex(const QVariantMap &options, const QList<PortalFilter> &filters) {
    const QString wanted = readOption<PortalFilter>(options, "current_filter", "(sa(us))").name;
    for (int i = 0; i < filters.size(); ++i)
        if (filters[i].name == wanted) return i;
    return 0;
}

// True parenting needs xdg-foreign on Wayland, which Qt does not expose; there the dialog is
// at least raised, focused and placed on the screen the pointer is on, so it cannot open
// behind the caller. On X11 the window really becomes transient for the caller.
static void applyCallerOptions(FilePickerDialog &dlg, const QString &parentWindow, const QVariantMap &options) {
    dlg.setAcceptLabel(options.value("accept_label").toString());

    QList<QPair<QString, QStringList>> filters;
    const QList<PortalFilter> asked = extractFilters(options);
    for (const PortalFilter &f : asked) filters.append({ f.name, globsOf(f) });
    if (!filters.isEmpty()) dlg.setNameFilters(filters, currentFilterIndex(options, asked));

    QList<PortalChoice> choices = readOption<QList<PortalChoice>>(options, "choices", "a(ssa(ss)s)");
    if (choices.size() > 8) choices.resize(8);
    for (const PortalChoice &c : choices) {
        QList<QPair<QString, QString>> values;
        for (const PortalPair &o : c.options) values.append({ o.id, o.value });
        dlg.addChoice(c.id, c.label, values, c.initial);
    }

    if (parentWindow.startsWith("x11:") && QGuiApplication::platformName().startsWith("xcb")) {
        bool ok = false;
        const WId id = parentWindow.mid(4).toULongLong(&ok, 16);
        if (ok && id) {
            dlg.winId();   // makes sure the dialog has a window handle to parent
            if (QWindow *self = dlg.windowHandle()) {
                if (QWindow *caller = QWindow::fromWinId(id)) {
                    self->setTransientParent(caller);
                    // Not setParent(): on a QWindow that would move the caller's window into ours.
                    QObject::connect(&dlg, &QObject::destroyed, caller, &QObject::deleteLater);
                }
            }
        }
    }

    if (QScreen *screen = QGuiApplication::screenAt(QCursor::pos())) {
        const QRect area = screen->availableGeometry();
        dlg.move(area.center() - QPoint(dlg.width() / 2, dlg.height() / 2));
    }
    dlg.raise();
    dlg.activateWindow();
}

// Exports a Request object at `handle` for the lifetime of the dialog so Close() cancels it.
class ScopedPortalRequest {
public:
    ScopedPortalRequest(const QDBusObjectPath &handle, FilePickerDialog *dlg) : m_path(handle.path()) {
        // Only ever export under the portal's own request tree, whatever the caller asked for.
        if (!m_path.startsWith("/org/freedesktop/portal/desktop/request/")) { m_path.clear(); return; }
        auto *adaptor = new PortalRequestAdaptor(&m_obj);
        QObject::connect(adaptor, &PortalRequestAdaptor::closeRequested, dlg, &FilePickerDialog::cancel);
        m_registered = !m_path.isEmpty() && QDBusConnection::sessionBus().registerObject(m_path, &m_obj);
    }
    ~ScopedPortalRequest() { if (m_registered) QDBusConnection::sessionBus().unregisterObject(m_path); }
private:
    QString m_path;
    QObject m_obj;
    bool m_registered = false;
};

// A dialog can be closed from outside while a question or menu of its own is still on the stack;
// wait until only the main loop is running before taking it apart.
static void deleteWhenIdle(FilePickerDialog *dlg) {
    QTimer::singleShot(50, dlg, [dlg]() {
        if (QThread::currentThread()->loopLevel() > 1) { deleteWhenIdle(dlg); return; }
        delete dlg;
        for (const QWidget *w : QApplication::topLevelWidgets()) if (qobject_cast<const FilePickerDialog*>(w)) return;
        QPixmapCache::clear();             // the service may now sit idle for days
        ThumbnailProvider::instance().clearCache();
        MemoryTrim::soon();
    });
}

void PortalFileChooserAdaptor::ask(FilePickerDialog *dlg, const QDBusObjectPath &handle, const QString &parentWindow, const QString &title,
                                   const QVariantMap &options, const QDBusMessage &message, const Answer &answer)
{
    message.setDelayedReply(true);
    if (!title.isEmpty()) dlg->setWindowTitle(title + " — BitFM");
    auto request = std::make_shared<ScopedPortalRequest>(handle, dlg);
    connect(dlg, &QDialog::finished, this, [dlg, request, options, message, answer](int code) mutable {
        QVariantMap results;
        const bool ok = code == QDialog::Accepted && !dlg->selectedPaths().isEmpty() && answer(results);
        if (ok) {
            const QList<PortalFilter> filters = extractFilters(options);
            if (const int i = dlg->currentNameFilter(); i >= 0 && i < filters.size()) results["current_filter"] = QVariant::fromValue(filters[i]);
            QList<PortalPair> choices;
            for (const auto &[id, value] : dlg->choices()) choices.append({ id, value });
            if (!choices.isEmpty()) results["choices"] = QVariant::fromValue(choices);
        } else {
            results.clear();
        }
        request.reset();
        QDBusConnection::sessionBus().send(message.createReply({ QVariant(ok ? 0u : 1u), QVariant(results) }));
        deleteWhenIdle(dlg);
    });
    applyCallerOptions(*dlg, parentWindow, options);
    dlg->show();
    dlg->raise();
    dlg->activateWindow();
}

static QString uriOf(const QString &path) { return QUrl::fromLocalFile(path).toString(QUrl::FullyEncoded); }

uint PortalFileChooserAdaptor::OpenFile(const QDBusObjectPath &handle, const QString &, const QString &parentWindow,
                                        const QString &title, const QVariantMap &options, const QDBusMessage &message, QVariantMap &)
{
    ensureThemeLoaded();
    const bool isDirectory = options.value("directory", false).toBool();
    auto *dlg = new FilePickerDialog(isDirectory ? PickerMode::ChooseFolder : PickerMode::OpenFile, extractFolder(options));
    dlg->setMultipleSelection(options.value("multiple", false).toBool());
    QVariantMap callerOptions = options;
    if (isDirectory) {                       // folder picking has no file filters
        callerOptions.remove("filters");
        callerOptions.remove("current_filter");
    }
    ask(dlg, handle, parentWindow, title, callerOptions, message, [dlg](QVariantMap &results) {
        QStringList uris;
        for (const QString &p : dlg->selectedPaths()) uris << uriOf(p);
        results["uris"] = uris;
        results["writable"] = true;          // without it a sandboxed app may read the file but never save it
        return true;
    });
    return 0;
}

uint PortalFileChooserAdaptor::SaveFile(const QDBusObjectPath &handle, const QString &, const QString &parentWindow,
                                        const QString &title, const QVariantMap &options, const QDBusMessage &message, QVariantMap &)
{
    ensureThemeLoaded();
    // current_name comes from the calling application, which may be sandboxed: keep only the
    // file name so it cannot point the save somewhere else entirely.
    QString name = QFileInfo(options.value("current_name").toString()).fileName();
    if (name.isEmpty()) name = QFileInfo(pathOption(options, "current_file")).fileName();
    if (name == "." || name == "..") name.clear();
    auto *dlg = new FilePickerDialog(PickerMode::SaveFile, extractFolder(options), name);
    ask(dlg, handle, parentWindow, title, options, message, [dlg](QVariantMap &results) {
        results["uris"] = QStringList{ uriOf(dlg->selectedPath()) };
        return true;
    });
    return 0;
}

// Pick a folder, return one URI per requested file name inside it, in the same order.
uint PortalFileChooserAdaptor::SaveFiles(const QDBusObjectPath &handle, const QString &, const QString &parentWindow,
                                         const QString &title, const QVariantMap &options, const QDBusMessage &message, QVariantMap &)
{
    ensureThemeLoaded();
    auto *dlg = new FilePickerDialog(PickerMode::ChooseFolder, extractFolder(options));
    QList<QByteArray> names = readOption<QList<QByteArray>>(options, "files", "aay");
    if (names.isEmpty()) for (const QVariant &v : options.value("files").toList()) names << v.toByteArray();
    ask(dlg, handle, parentWindow, title, options, message, [dlg, names](QVariantMap &results) {
        const QDir dir(dlg->selectedPath());
        QStringList uris;
        QSet<QString> taken;
        for (QByteArray raw : names) {
            if (raw.endsWith('\0')) raw.chop(1);
            QString name = QFileInfo(QFile::decodeName(raw)).fileName();
            if (name.isEmpty() || name == "." || name == "..") name = "Untitled";
            // The caller writes without asking, so never hand it a file that is already there.
            const QString suffix = QMimeDatabase().suffixForFileName(name);
            const QString ext = suffix.isEmpty() ? QString() : "." + suffix;
            const QString stem = name.chopped(ext.size());
            const auto used = [&](const QString &n) { const QFileInfo fi(dir.filePath(n)); return taken.contains(n) || fi.exists() || fi.isSymLink(); };
            for (int n = 1; used(name); ++n) name = QString("%1 (%2)%3").arg(stem).arg(n).arg(ext);
            taken.insert(name);
            uris << uriOf(dir.filePath(name));
        }
        results["uris"] = uris;
        return true;
    });
    return 0;
}

PortalBackend::PortalBackend(QObject *parent)
    : QObject(parent), m_adaptor(new PortalFileChooserAdaptor(this))
{
}

bool PortalBackend::registerService() {
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) {
        qWarning() << "Cannot connect to D-Bus session bus.";
        return false;
    }

    if (!bus.registerService("org.freedesktop.impl.portal.desktop.bitfm")) {
        qWarning() << "Cannot register D-Bus service org.freedesktop.impl.portal.desktop.bitfm:" << bus.lastError().message();
        return false;
    }

    if (!bus.registerObject("/org/freedesktop/portal/desktop", this)) {
        qWarning() << "Cannot register D-Bus object /org/freedesktop/portal/desktop:" << bus.lastError().message();
        return false;
    }

    qDebug() << "BitFM XDG Desktop Portal FileChooser service registered successfully.";
    return true;
}
