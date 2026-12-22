// Drives the file dialog and the file view the way a user would, offscreen and in a throwaway HOME:
//   cmake --build build --target picker_test && build/picker_test
#include <QApplication>
#include <QAbstractItemView>
#include <QClipboard>
#include <QLineEdit>
#include <QMessageBox>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <cstdio>
#include "DirectoryViewTab.h"
#include "FilePickerDialog.h"
#include "QuickSwitcherDialog.h"
#include "UserEnvironment.h"
#include <QListWidget>
#include <QComboBox>
#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusMetaType>
#include <QDBusPendingCall>
#include <QDBusPendingReply>
#include <QCheckBox>
#include <QProcess>
#include <QSettings>
#include <QTreeWidget>
#include "FileFilterProxyModel.h"
#include "PortalBackend.h"
#include "SidebarWidget.h"
#include "ThemeManager.h"

static int fails = 0;
#define CHECK(c) do { const bool ok_ = (c); printf("%s line %d: %s\n", ok_ ? "ok  " : "FAIL", __LINE__, #c); fails += !ok_; } while (0)

static bool answering = true;
static QString dismissed;   // text of the message box that popped up, if any

static QWidget *window = nullptr;

// The offscreen platform deactivates the window when a completion popup closes, so ask the window.
static QWidget *focused() {
    if (!window->isActiveWindow()) { window->activateWindow(); (void)QTest::qWaitForWindowActive(window); }
    return window->focusWidget();
}
static void type(const QString &text) {
    for (QChar c : text) QTest::keyClicks(focused(), QString(c));
}
static void enter() {
    QTest::keyClick(focused(), Qt::Key_Return);
    QTest::qWait(60);
}
static void touch(const QString &path) { QFile f(path); if (f.open(QIODevice::WriteOnly)) f.write("x"); }

struct Picker {
    FilePickerDialog dlg;
    explicit Picker(PickerMode mode, const QString &path, const QString &name = {}) : dlg(mode, path, name) {
        window = &dlg;
        dlg.show();
        dlg.activateWindow();
        (void)QTest::qWaitForWindowActive(&dlg);
    }
    QString dir() { return dlg.findChild<FileSystemModel*>()->currentDirectory(); }
    FileViewWidget *view() { return dlg.findChild<FileViewWidget*>(); }
    QLineEdit *edit(const char *n) { return dlg.findChild<QLineEdit*>(n); }
    QLineEdit *name() { return edit("FileNameEdit"); }
    void ctrl(Qt::Key k) { QTest::keyClick(&dlg, k, Qt::ControlModifier); QTest::qWait(20); }
    void accept() { QMetaObject::invokeMethod(&dlg, "onActionAccept"); }
    void setName(const QString &t) { name()->setFocus(); name()->selectAll(); type(t); }
};

// What an application sends: (us), (sa(us)), (ss), (ssa(ss)s).
struct TPattern { uint type; QString value; };
struct TFilter { QString name; QList<TPattern> patterns; };
struct TPair { QString a, b; };
struct TChoice { QString id, label; QList<TPair> options; QString initial; };
Q_DECLARE_METATYPE(TPattern) Q_DECLARE_METATYPE(TFilter) Q_DECLARE_METATYPE(TPair) Q_DECLARE_METATYPE(TChoice)
static QDBusArgument &operator<<(QDBusArgument &x, const TPattern &p) { x.beginStructure(); x << p.type << p.value; x.endStructure(); return x; }
static const QDBusArgument &operator>>(const QDBusArgument &x, TPattern &p) { x.beginStructure(); x >> p.type >> p.value; x.endStructure(); return x; }
static QDBusArgument &operator<<(QDBusArgument &x, const TFilter &p) { x.beginStructure(); x << p.name << p.patterns; x.endStructure(); return x; }
static const QDBusArgument &operator>>(const QDBusArgument &x, TFilter &p) { x.beginStructure(); x >> p.name >> p.patterns; x.endStructure(); return x; }
static QDBusArgument &operator<<(QDBusArgument &x, const TPair &p) { x.beginStructure(); x << p.a << p.b; x.endStructure(); return x; }
static const QDBusArgument &operator>>(const QDBusArgument &x, TPair &p) { x.beginStructure(); x >> p.a >> p.b; x.endStructure(); return x; }
static QDBusArgument &operator<<(QDBusArgument &x, const TChoice &p) { x.beginStructure(); x << p.id << p.label << p.options << p.initial; x.endStructure(); return x; }
static const QDBusArgument &operator>>(const QDBusArgument &x, TChoice &p) { x.beginStructure(); x >> p.id >> p.label >> p.options >> p.initial; x.endStructure(); return x; }

static FilePickerDialog *portalDialog(const QString &title) {
    for (int i = 0; i < 100; ++i) {
        for (QWidget *w : QApplication::topLevelWidgets())
            if (auto *d = qobject_cast<FilePickerDialog*>(w); d && d->isVisible() && d->windowTitle().startsWith(title)) return d;
        QTest::qWait(20);
    }
    return nullptr;
}

// The service applications really talk to, over a bus of its own that can start nothing.
static void portalTests(const QString &docs) {
    qDBusRegisterMetaType<TPattern>(); qDBusRegisterMetaType<QList<TPattern>>(); qDBusRegisterMetaType<TFilter>(); qDBusRegisterMetaType<QList<TFilter>>();
    qDBusRegisterMetaType<TPair>(); qDBusRegisterMetaType<QList<TPair>>(); qDBusRegisterMetaType<TChoice>(); qDBusRegisterMetaType<QList<TChoice>>();
    qDBusRegisterMetaType<QList<QByteArray>>();
    PortalBackend backend;
    CHECK(backend.registerService());
    QDBusConnection app = QDBusConnection::connectToBus(qEnvironmentVariable("DBUS_SESSION_BUS_ADDRESS"), "app");
    auto message = [&](const QString &object, const QString &iface, const QString &method) {
        return QDBusMessage::createMethodCall("org.freedesktop.impl.portal.desktop.bitfm", object, "org.freedesktop.impl.portal." + iface, method);
    };
    const QString requests = "/org/freedesktop/portal/desktop/request/t/";
    auto call = [&](const QString &method, const QString &title, QVariantMap options) {
        if (!options.contains("current_folder")) options["current_folder"] = QFile::encodeName(docs) + '\0';
        QDBusMessage m = message("/org/freedesktop/portal/desktop", "FileChooser", method);
        m << QVariant::fromValue(QDBusObjectPath(requests + title)) << "app" << "" << title << options;
        return QDBusPendingReply<uint, QVariantMap>(app.asyncCall(m, 60000));
    };
    auto close = [&](const QString &title) { app.asyncCall(message(requests + title, "Request", "Close")); };
    auto finished = [](const QDBusPendingCall &c) { return QTest::qWaitFor([&] { return c.isFinished(); }, 3000); };
    auto acceptIt = [](FilePickerDialog *d) { QMetaObject::invokeMethod(d, "onActionAccept"); };

    {   // two applications at once: neither waits for the other
        auto one = call("OpenFile", "one", {});
        CHECK(portalDialog("one"));
        auto two = call("OpenFile", "two", {});
        FilePickerDialog *second = portalDialog("two");
        CHECK(second && portalDialog("one") && !second->isModal());
        close("one");
        CHECK(finished(one) && one.argumentAt<0>() == 1);
        CHECK(!two.isFinished() && second->isVisible());
        second->findChild<FileViewWidget*>()->selectFile(docs + "/a.txt");
        acceptIt(second);
        CHECK(finished(two) && two.argumentAt<0>() == 0);
        CHECK(two.argumentAt<1>().value("uris").toStringList() == QStringList{ QUrl::fromLocalFile(docs + "/a.txt").toString() });
        CHECK(two.argumentAt<1>().value("writable").toBool());
    }
    {   // filters: exact names, types with their descendants; the one in use goes back, and so do the choices
        touch(docs + "/Makefile"); touch(docs + "/old.Makefile"); touch(docs + "/code.cpp"); touch(docs + "/pic.png");
        const QList<TFilter> filters = { { "Build", { { 0, "Makefile" } } }, { "Text", { { 1, "text/plain" } } }, { "Any", { { 1, "*/*" } } } };
        const QList<TChoice> choices = { { "enc", "Encoding", { { "u8", "UTF-8" }, { "l1", "Latin 1" } }, "l1" }, { "ro", "Read only", {}, "false" } };
        auto c = call("OpenFile", "filters", { { "filters", QVariant::fromValue(filters) }, { "current_filter", QVariant::fromValue(filters[1]) },
                                               { "choices", QVariant::fromValue(choices) }, { "multiple", true }, { "accept_label", "_Save & __go" } });
        FilePickerDialog *d = portalDialog("filters");
        CHECK(d);
        if (!d) return;
        auto shown = [&] {
            QStringList names;
            auto *proxy = d->findChild<FileFilterProxyModel*>();
            for (int i = 0; i < proxy->rowCount(); ++i) names << proxy->index(i, 0).data().toString();
            return names;
        };
        CHECK(shown().contains("code.cpp") && shown().contains("a.txt") && !shown().contains("pic.png"));
        auto *combo = d->findChild<QComboBox*>();
        combo->setCurrentIndex(2);
        CHECK(shown().contains("pic.png") && shown().contains("Makefile"));
        combo->setCurrentIndex(0);
        CHECK(shown().contains("Makefile") && !shown().contains("old.Makefile") && !shown().contains("a.txt"));
        bool labelled = false;
        for (auto *b : d->findChildren<QPushButton*>()) labelled |= b->text() == "Save && _go";
        CHECK(labelled);
        d->findChild<QCheckBox*>()->setChecked(true);
        d->findChild<FileViewWidget*>()->selectFile(docs + "/Makefile");
        acceptIt(d);
        CHECK(finished(c) && c.argumentAt<0>() == 0);
        CHECK(qdbus_cast<TFilter>(c.argumentAt<1>().value("current_filter").value<QDBusArgument>()).name == "Build");
        const auto answers = qdbus_cast<QList<TPair>>(c.argumentAt<1>().value("choices").value<QDBusArgument>());
        CHECK(answers.size() == 2 && answers[0].a == "enc" && answers[0].b == "l1" && answers[1].a == "ro" && answers[1].b == "true");
        for (const char *f : { "/Makefile", "/old.Makefile", "/code.cpp", "/pic.png" }) QFile::remove(docs + f);
    }
    {   // options of the wrong type are ignored
        auto c = call("OpenFile", "bad", { { "filters", 5 }, { "choices", "x" }, { "current_filter", QVariant::fromValue(QList<TPair>{ { "a", "b" } }) } });
        CHECK(portalDialog("bad"));
        close("bad");
        CHECK(finished(c) && c.argumentAt<0>() == 1);
    }
    {   // the document's own name is offered again
        auto c = call("SaveFile", "again", { { "current_file", QByteArray(QFile::encodeName(docs + "/b.txt") + '\0') } });
        FilePickerDialog *d = portalDialog("again");
        CHECK(d && d->findChild<QLineEdit*>("FileNameEdit")->text() == "b.txt");
        // closed from outside while it is asking about replacing the file
        answering = false;
        QTimer::singleShot(300, [&] { close("again"); });
        if (d) acceptIt(d);
        answering = true;
        CHECK(finished(c) && c.argumentAt<0>() == 1);
        QTest::qWait(200);
        CHECK(!QApplication::activeModalWidget());
    }
    {   // several files: nothing already there is overwritten, and each name keeps its place
        touch(docs + "/x.tar.gz");
        auto c = call("SaveFiles", "many", { { "files", QVariant::fromValue(QList<QByteArray>{ QByteArray("x.tar.gz\0", 9), QByteArray("..\0", 3), QByteArray("new.txt\0", 8), QByteArray("new.txt\0", 8) }) } });
        FilePickerDialog *d = portalDialog("many");
        CHECK(d);
        if (d) acceptIt(d);
        CHECK(finished(c) && c.argumentAt<0>() == 0);
        QStringList names;
        for (const QString &u : c.argumentAt<1>().value("uris").toStringList()) names << QUrl(u).fileName();
        CHECK((names == QStringList{ "x (1).tar.gz", "Untitled", "new.txt", "new (1).txt" }));
        QFile::remove(docs + "/x.tar.gz");
    }
    {   // a theme and settings changed in the main window reach the service, which never restarts
        QSettings file(QSettings().fileName(), QSettings::IniFormat);
        const QString now = ThemeManager::instance().currentThemeName();
        const QString other = ThemeManager::getThemeColors(now.contains("Dracula") ? AppTheme::PureLight : AppTheme::DraculaGothic).name;
        QFile conf(QSettings().fileName());
        QSettings().sync();
        CHECK(conf.open(QIODevice::ReadOnly));
        QByteArray text = conf.readAll();
        conf.close();
        text.replace("theme=" + now.toUtf8(), "theme=" + other.toUtf8());
        QTest::qWait(30);
        QProcess sh;                          // another process, so nothing here can have cached it
        sh.start("tee", { conf.fileName() });
        sh.write(text);
        sh.closeWriteChannel();
        sh.waitForFinished();
        auto c = call("OpenFile", "theme", {});
        CHECK(portalDialog("theme") && ThemeManager::instance().currentThemeName() == other);
        close("theme");
        CHECK(finished(c));
    }
    QTest::qWait(200);
    int left = 0;
    for (QWidget *w : QApplication::topLevelWidgets()) left += qobject_cast<FilePickerDialog*>(w) != nullptr;
    CHECK(left == 0);
}

int main(int argc, char **argv) {
    QTemporaryDir tmp;
    const QString home = QFileInfo(tmp.path()).canonicalFilePath();
    qputenv("HOME", home.toUtf8());
    for (const char *v : { "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME" }) qputenv(v, (home + "/." + v).toUtf8());
    qputenv("QT_QPA_PLATFORM", "offscreen");   // never the real screen or clipboard
    // A session bus with no service files, so nothing on the real desktop can be reached or started.
    QProcess bus;
    {
        QFile conf(home + "/bus.conf");
        if (conf.open(QIODevice::WriteOnly))
            conf.write("<busconfig><type>session</type><listen>unix:tmpdir=" + home.toUtf8() + "</listen><auth>EXTERNAL</auth><policy context=\"default\">"
                       "<allow send_destination=\"*\" eavesdrop=\"true\"/><allow eavesdrop=\"true\"/><allow own=\"*\"/></policy></busconfig>");
    }
    bus.start("dbus-daemon", { "--config-file=" + home + "/bus.conf", "--nofork", "--print-address" });
    const bool haveBus = bus.waitForStarted(3000) && bus.waitForReadyRead(3000);
    qputenv("DBUS_SESSION_BUS_ADDRESS", haveBus ? bus.readLine().trimmed() : QByteArray("disabled:"));
    setvbuf(stdout, nullptr, _IONBF, 0);
    QApplication app(argc, argv);
    app.setOrganizationName("BitFMTest");

    // Answer every modal message box, remembering what it said.
    QTimer answer;
    QObject::connect(&answer, &QTimer::timeout, [] {
        if (!answering) return;
        if (auto *box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) { dismissed = box->text(); box->reject(); }
    });
    answer.start(20);

    QDir(home).mkpath("docs/sub");
    QDir(home).mkpath("docs/other");
    for (const char *f : { "docs/a.txt", "docs/b.txt", "docs/my file.txt", "docs/sub/deep.txt", "docs/sub/a.txt", "docs/.hidden" }) touch(home + "/" + f);
    const QString docs = home + "/docs";

    using namespace UserEnvironment;
    CHECK(resolveTypedPath("~", "/x") == home);
    CHECK(resolveTypedPath("~/docs/", "/x") == docs);
    CHECK(resolveTypedPath("~root/a", "/x") == "/root/a");
    CHECK(resolveTypedPath("~$draft.docx", "/x") == "/x/~$draft.docx");
    CHECK(resolveTypedPath("file:///a%20b", "/x") == "/a b");
    CHECK(resolveTypedPath("../b", "/x/y") == "/x/b");
    CHECK(looksLikePath("/usr") && !looksLikePath("a.txt") && !looksLikePath(".bashrc"));

    {   // a location typed in the search bar opens, without also pressing the Open button
        Picker p(PickerMode::OpenFile, home);
        p.ctrl(Qt::Key_F);
        type(docs);
        CHECK(p.edit("PathEdit")->isVisible() && p.edit("PathEdit")->text() == docs);
        enter();
        CHECK(p.dir() == docs);
        CHECK(dismissed.isEmpty());
        CHECK(p.dlg.isVisible());

        p.ctrl(Qt::Key_F);
        type("~/docs/sub");
        enter();
        CHECK(p.dir() == docs + "/sub");

        p.ctrl(Qt::Key_F);   // a file: its folder opens with the file ready to accept
        p.edit("SearchEdit")->setText("file://" + docs + "/a.txt");
        enter();
        CHECK(p.dir() == docs && p.name()->text() == "a.txt");
        CHECK(p.view()->selectedPaths() == QStringList{ docs + "/a.txt" });

        p.ctrl(Qt::Key_F);   // relative
        type("sub/deep.txt");
        enter();
        CHECK(p.dir() == docs + "/sub" && p.name()->text() == "deep.txt");

        p.ctrl(Qt::Key_L);   // a wrong path stays in the editor and raises no dialog
        p.edit("PathEdit")->selectAll();
        type("/no/such");
        enter();
        CHECK(p.dir() == docs + "/sub" && dismissed.isEmpty());

        p.dlg.navigateTo(docs);
        p.ctrl(Qt::Key_F);   // a plain name still searches, below this folder too
        type("deep");
        QTest::qWait(500);
        CHECK(p.edit("SearchEdit")->isVisible() && dismissed.isEmpty());
        enter();
        CHECK(p.dir() == docs + "/sub");
        p.accept();
        CHECK(p.dlg.selectedPath() == docs + "/sub/deep.txt");
    }
    {   // a pasted location opens by itself, whichever field has the focus and however it was copied
        Picker p(PickerMode::OpenFile, home);
        auto paste = [&](const QString &text) {
            QApplication::clipboard()->setText(text);
            QTest::keyClick(focused(), Qt::Key_V, Qt::ControlModifier);
            QTest::qWait(60);
        };
        auto escaped = QString(docs + "/my file.txt").replace(' ', "\\ ");
        for (int field = 0; field < 4; ++field) {
            auto go = [&](const QString &text) {
                p.dlg.navigateTo(home);
                if (field == 0) p.ctrl(Qt::Key_F);
                else if (field == 1) p.ctrl(Qt::Key_L);
                else if (field == 2) p.name()->setFocus();
                else p.view()->focusView();
                paste(text);
            };
            go(docs);
            CHECK(p.dir() == docs && !p.edit("PathEdit")->isVisible() && !p.edit("SearchEdit")->isVisible());
            enter();                                  // pressed out of habit: no warning, nothing opened
            CHECK(p.dlg.isVisible() && p.dir() == docs && dismissed.isEmpty());
            go("'" + docs + "/sub'\n");
            CHECK(p.dir() == docs + "/sub");
            go("file://" + docs + "/sub");
            CHECK(p.dir() == docs + "/sub");
            go("\"" + docs + "/a.txt\"");
            CHECK(p.dir() == docs && p.name()->text() == "a.txt");
            go(escaped);
            CHECK(p.dir() == docs && p.name()->text() == "my file.txt");
        }
        CHECK(!QFileInfo::exists(home + "/sub") && !QFileInfo::exists(home + "/a.txt"));   // nothing was copied
        // The compositor takes the focus away for the completion popup: the editor has to stay.
        p.ctrl(Qt::Key_L);
        QFocusEvent away(QEvent::FocusOut, Qt::ActiveWindowFocusReason);
        QApplication::sendEvent(p.edit("PathEdit"), &away);
        CHECK(p.edit("PathEdit")->isVisible());
        p.dlg.navigateTo(home);
        p.setName(docs);                              // typed, then Enter: once
        enter();
        CHECK(p.dir() == docs && dismissed.isEmpty() && p.dlg.isVisible());
        p.setName("a.txt");
        enter();
        CHECK(p.dlg.selectedPath() == docs + "/a.txt");
    }
    {   // a search hit is returned from where it was found
        Picker p(PickerMode::OpenFile, docs);
        p.ctrl(Qt::Key_F);
        type("a.txt");
        QTest::qWait(500);
        p.view()->selectFile(docs + "/sub/a.txt");
        CHECK(p.view()->selectedPaths() == QStringList{ docs + "/sub/a.txt" });   // not its namesake
        p.accept();
        CHECK(p.dlg.selectedPath() == docs + "/sub/a.txt");
    }
    {   // several files
        Picker p(PickerMode::OpenFile, docs);
        p.dlg.setMultipleSelection(true);
        p.setName("\"a.txt\" \"my file.txt\"");
        p.accept();
        CHECK((p.dlg.selectedPaths() == QStringList{ docs + "/a.txt", docs + "/my file.txt" }));
    }
    {
        Picker p(PickerMode::OpenFile, docs);
        p.view()->selectFile(docs + "/a.txt");
        p.setName("nope.txt");   // typed text wins over the selection
        p.accept();
        CHECK(p.dlg.isVisible() && dismissed.contains("nope.txt"));
        dismissed.clear();
        p.name()->clear();
        p.view()->selectFile(docs + "/sub");
        p.accept();
        CHECK(p.dir() == docs + "/sub");
    }
    {   // folder mode: typed beats selected, and a typo is never the current folder
        Picker p(PickerMode::ChooseFolder, docs);
        p.view()->selectFile(docs + "/sub");
        p.setName("typo");
        p.accept();
        CHECK(p.dlg.isVisible() && dismissed.contains("typo"));
        dismissed.clear();
        p.setName("~/docs/other");
        p.accept();
        CHECK(p.dlg.selectedPath() == docs + "/other");
    }
    {
        Picker p(PickerMode::ChooseFolder, docs);
        p.accept();
        CHECK(p.dlg.selectedPath() == docs);
    }
    {   // saving
        Picker p(PickerMode::SaveFile, docs, "new.txt");
        CHECK(p.name()->selectedText() == "new");
        p.setName("missing/new.txt");
        p.accept();
        CHECK(p.dlg.isVisible() && dismissed.contains("missing"));
        dismissed.clear();
        p.setName("a.txt");
        p.accept();   // the overwrite question gets answered No
        CHECK(p.dlg.isVisible() && dismissed.contains("a.txt"));
        dismissed.clear();
        p.dlg.navigateTo("recent:");
        CHECK(p.dir() == "recent:");
        p.setName("new.txt");
        p.accept();
        CHECK(p.dlg.isVisible() && !dismissed.isEmpty());
        dismissed.clear();
        p.dlg.navigateTo(docs + "/sub");
        p.accept();
        CHECK(p.dlg.selectedPath() == docs + "/sub/new.txt");
    }
    {   // next dialog reopens there; a vanished folder falls back to what is left
        Picker p(PickerMode::OpenFile, QString());
        CHECK(p.dir() == docs + "/sub");
        QDir(home).mkpath("docs/gone/x");
        p.dlg.navigateTo(docs + "/gone/x");
        QDir(docs + "/gone").removeRecursively();
        QTest::qWait(400);
        CHECK(p.dir() == docs);
        QTest::keyClick(p.view()->findChild<QAbstractItemView*>(), Qt::Key_Escape);
        p.view()->focusFirst();
        QTest::keyClick(focused(), Qt::Key_Escape);   // clears the selection
        CHECK(p.dlg.isVisible() || p.dlg.result() == QDialog::Rejected);
    }
    {   // one file asked for, one file selectable; several when allowed
        Picker p(PickerMode::OpenFile, docs);
        p.view()->selectAll();
        CHECK(p.view()->selectedPaths().size() <= 1);
        p.view()->selectFiles({ docs + "/a.txt", docs + "/b.txt" });
        CHECK(p.view()->selectedPaths().size() == 1);
        p.dlg.setMultipleSelection(true);
        p.view()->selectFiles({ docs + "/a.txt", docs + "/b.txt" });
        CHECK(p.view()->selectedPaths().size() == 2);
        p.dlg.navigateTo("recent:");
        for (QAction *a : p.dlg.findChildren<QAction*>())
            if (a->text().startsWith("New Folder")) CHECK(!a->isEnabled());
    }
    {   // the folder that would be returned is named from the start, and Enter returns it
        Picker p(PickerMode::ChooseFolder, docs);
        CHECK(p.name()->text() == "docs");
        enter();
        CHECK(p.dlg.selectedPath() == docs);
    }
    {   // the whole extension survives typing a new name
        Picker p(PickerMode::SaveFile, docs, "data.tar.gz");
        CHECK(p.name()->selectedText() == "data");
    }
    {   // the sidebar keeps its highlight when devices or tags rebuild it
        Picker p(PickerMode::OpenFile, home);
        auto *side = p.dlg.findChild<SidebarWidget*>();
        auto *tree = side->findChild<QTreeWidget*>();
        CHECK(tree->currentItem());
        QMetaObject::invokeMethod(side, "populateAll");
        CHECK(tree->currentItem() && tree->currentItem()->data(0, Qt::UserRole).toString() == home);
    }
    if (haveBus) portalTests(docs);
    else printf("ok   (portal skipped: no dbus-daemon)\n");
    {   // the main view keeps its selection when something else in the folder changes
        DirectoryViewTab tab(docs);
        tab.show();
        tab.fileView()->selectFiles({ docs + "/a.txt", docs + "/b.txt" });
        touch(docs + "/c.txt");
        QTest::qWait(400);
        CHECK(tab.fileModel()->findRowByPath(docs + "/c.txt") >= 0);
        CHECK(tab.selectedPaths().size() == 2);
        tab.fileView()->setViewMode(tab.fileView()->viewMode() == ViewMode::Compact ? ViewMode::IconGrid : ViewMode::Compact);
        CHECK(tab.selectedPaths().size() == 2);
        tab.fileView()->onCopyAction();
        bool cut = true;
        CHECK(tab.fileView()->getClipboardPaths(&cut).size() == 2 && !cut);
        tab.navigateTo(home);
        tab.navigateTo(docs + "/sub");
        CHECK(tab.selectedPaths().isEmpty());

        tab.applySearch("deep", false);   // reload during a search drops deleted hits
        QTest::qWait(500);
        CHECK(tab.fileModel()->rowCount() == 1);
        QFile::remove(docs + "/sub/deep.txt");
        tab.refresh();
        QTest::qWait(300);
        CHECK(tab.fileModel()->rowCount() == 0);
    }
    {
        QuickSwitcherDialog sw(home);
        sw.findChild<QLineEdit*>()->setText("~/docs/a");
        auto *list = sw.findChild<QListWidget*>();
        CHECK(list->count() == 1 && list->item(0)->data(Qt::UserRole).toString() == docs + "/a.txt");
    }

    bus.kill();
    bus.waitForFinished();
    printf("%s, %d failure(s)\n", fails ? "FAILED" : "PASSED", fails);
    return fails ? 1 : 0;
}
