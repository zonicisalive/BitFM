// Background jobs, undo, archives, search, tree, groups, renaming and sessions, offscreen and in a
// throwaway HOME:
// (one group only: build/features_test -search)
//   cmake --build build --target features_test && build/features_test
#include <QApplication>
#include <QAbstractItemView>
#include <QHeaderView>
#include <QInputDialog>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QProcess>
#include <QPushButton>
#include <QStandardPaths>
#include <QTableView>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <cstdio>
#include <sys/stat.h>
#include "AppSettings.h"
#include "Archive.h"
#include "ConflictResolutionDialog.h"
#include "CustomActions.h"
#include "DirectoryViewTab.h"
#include "FileOperations.h"
#include "MainWindow.h"
#include "PaneWidget.h"
#include "SearchBarWidget.h"
#include "Translation.h"
#include "UndoManager.h"

static int fails = 0;
#define CHECK(c) do { const bool ok_ = (c); printf("%s line %d: %s\n", ok_ ? "ok  " : "FAIL", __LINE__, #c); fails += !ok_; } while (0)

static QString home, answerWith = "skip", lastBox;
static QStringList passwords;      // handed out one by one

static void put(const QString &path, const QByteArray &data = "x") {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly) || f.write(data) != data.size()) qFatal("cannot write %s", qPrintable(path));
}
static QByteArray get(const QString &path) { QFile f(path); return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray("<none>"); }
static bool there(const QString &path) { return QFileInfo::exists(path) || QFileInfo(path).isSymLink(); }
static QStringList names(const QString &dir) { return QDir(dir).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden, QDir::Name); }
static void settle() { JobQueue::instance().waitUntilIdle(); QTest::qWait(60); }

static void answerDialogs() {
    QWidget *modal = QApplication::activeModalWidget();
    if (auto *conflict = qobject_cast<ConflictResolutionDialog*>(modal)) {
        for (QAbstractButton *b : conflict->findChildren<QAbstractButton*>())
            if (b->text().remove('&').startsWith(answerWith, Qt::CaseInsensitive)) { b->click(); return; }
        conflict->close();
    } else if (auto *input = qobject_cast<QInputDialog*>(modal)) {
        if (passwords.isEmpty()) { input->reject(); return; }
        input->setTextValue(passwords.takeFirst());
        input->accept();
    } else if (auto *box = qobject_cast<QMessageBox*>(modal)) {
        lastBox = box->text();
        if (auto *yes = box->button(QMessageBox::Yes)) yes->click(); else box->reject();
    }
}

static void jobs() {
    FileOperations ops;
    const QString a = home + "/jobs/a", b = home + "/jobs/b";
    QByteArray big(5 * 1024 * 1024, 'q');
    put(a + "/one.txt", "one"); put(a + "/tree/deep/big.bin", big); put(a + "/tree/.hidden", "h");
    QFile::link("one.txt", a + "/tree/link");
    chmod(qPrintable(a + "/one.txt"), 0751);
    QDir().mkpath(b);

    JobResult result;
    ops.copyFiles({ a + "/one.txt", a + "/tree" }, b, nullptr, [&](const JobResult &r) { result = r; });
    CHECK(JobQueue::instance().isBusy());                       // it returned before the work was done
    settle();
    CHECK(result.ok && result.created.size() == 2);
    CHECK(get(b + "/tree/deep/big.bin") == big && get(b + "/tree/.hidden") == "h");
    CHECK(QFileInfo(b + "/tree/link").isSymLink());
    struct stat st; stat(qPrintable(b + "/one.txt"), &st);
    CHECK((st.st_mode & 0777) == 0751);
    CHECK(names(b) == QStringList({ "one.txt", "tree" }));      // no temporary files left

    put(a + "/one.txt", "new");
    answerWith = "skip";      ops.copyFiles({ a + "/one.txt" }, b, nullptr); settle();
    CHECK(get(b + "/one.txt") == "one");
    answerWith = "overwrite"; ops.copyFiles({ a + "/one.txt" }, b, nullptr); settle();
    CHECK(get(b + "/one.txt") == "new");
    ops.copyFiles({ a + "/one.txt" }, a, nullptr); settle();    // a copy next to the original never asks
    CHECK(names(a).size() == 3);

    AppSettings::instance().setOption("transfers/verify", true);
    ops.copyFiles({ a + "/tree" }, b + "/v", nullptr); settle();
    QDir().mkpath(b + "/v");
    ops.copyFiles({ a + "/tree" }, b + "/v", nullptr, [&](const JobResult &r) { result = r; }); settle();
    CHECK(result.ok && get(b + "/v/tree/deep/big.bin") == big);
    AppSettings::instance().setOption("transfers/verify", false);

    ops.copyFiles({ a + "/tree" }, a + "/tree/deep", nullptr, [&](const JobResult &r) { result = r; }); settle();
    CHECK(!there(a + "/tree/deep/tree/deep/tree") && get(a + "/tree/deep/big.bin") == big);   // into itself

    // Pausing holds a job, cancelling leaves the original and no half copy.
    for (int i = 0; i < 300; ++i) put(QString("%1/many/%2").arg(a).arg(i), big.left(200000));
    ops.moveFiles({ a + "/many" }, b, nullptr, [&](const JobResult &r) { result = r; });
    JobQueue::instance().jobs().first()->setPaused(true);
    QTest::qWait(100);
    CHECK(JobQueue::instance().isBusy() && JobQueue::instance().jobs().first()->isPaused());
    JobQueue::instance().jobs().first()->setPaused(false);
    settle();
    CHECK(result.ok && !there(a + "/many") && names(b + "/many").size() == 300);

    ops.copyFiles({ b + "/many" }, a, nullptr, [&](const JobResult &r) { result = r; });
    JobQueue::instance().jobs().first()->cancel();
    settle();
    CHECK(result.canceled && names(b + "/many").size() == 300);
    for (const QString &n : names(a + "/many")) if (QFileInfo(a + "/many/" + n).size() != 200000) CHECK(false);

    // A move to another filesystem copies first and removes the original afterwards.
    QTemporaryDir other("/dev/shm/bitfm-test-XXXXXX");
    struct stat s1, s2;
    if (other.isValid() && stat(qPrintable(other.path()), &s1) == 0 && stat(qPrintable(b), &s2) == 0 && s1.st_dev != s2.st_dev) {
        ops.moveFiles({ b + "/tree" }, other.path(), nullptr, [&](const JobResult &r) { result = r; }); settle();
        CHECK(result.ok && !there(b + "/tree") && get(other.path() + "/tree/deep/big.bin") == big && QFileInfo(other.path() + "/tree/link").isSymLink());
        UndoManager::instance().undo(nullptr); settle();
        CHECK(get(b + "/tree/deep/big.bin") == big && !there(other.path() + "/tree"));
    } else printf("skip: no second filesystem\n");

    ops.deletePermanently({ b + "/many" }, nullptr); settle();
    CHECK(!there(b + "/many"));
}

static void undoRedo() {
    FileOperations ops;
    UndoManager &undo = UndoManager::instance();
    const QString a = home + "/undo/a", b = home + "/undo/b";
    put(a + "/f.txt", "f"); put(a + "/g.txt", "g"); QDir().mkpath(b);
    ops.moveFiles({ a + "/f.txt", a + "/g.txt" }, b, nullptr); settle();
    CHECK(there(b + "/f.txt") && undo.canUndo() && !undo.canRedo());
    undo.undo(nullptr); settle();
    CHECK(there(a + "/f.txt") && there(a + "/g.txt") && names(b).isEmpty() && undo.canRedo());
    undo.redo(nullptr); settle();
    CHECK(there(b + "/f.txt") && there(b + "/g.txt") && names(a).isEmpty());

    QString error;
    CHECK(ops.renameFile(b + "/f.txt", "h.txt", &error) && !undo.canRedo());
    undo.undo(nullptr); settle(); CHECK(there(b + "/f.txt"));
    undo.redo(nullptr); settle(); CHECK(there(b + "/h.txt"));

    ops.moveToTrash({ b + "/h.txt" }, nullptr); settle();
    CHECK(!there(b + "/h.txt") && there(FileOperations::trashPath() + "/files/h.txt"));
    undo.undo(nullptr); settle(); CHECK(get(b + "/h.txt") == "f" && names(FileOperations::trashPath() + "/files").isEmpty());
    undo.redo(nullptr); settle(); CHECK(!there(b + "/h.txt"));

    put(b + "/h.txt", "someone else");
    answerWith = "skip"; undo.undo(nullptr); settle();
    CHECK(get(b + "/h.txt") == "someone else");                  // undo never replaces what came later
    ops.emptyTrash(nullptr); settle();
    CHECK(names(FileOperations::trashPath() + "/files").isEmpty());
}

static void archives() {
    FileOperations ops;
    const QString d = home + "/arc";
    put(d + "/src/a.txt", "alpha"); put(d + "/src/sub/b.txt", "beta"); put(d + "/src/sp ace [x]*.txt", "odd");
    const bool sevenZip = !QStandardPaths::findExecutable("7z").isEmpty();
    JobResult result;
    auto keep = [&](const JobResult &r) { result = r; };
    for (const char *ext : { "zip", "7z", "tar.gz", "tar.xz" }) {
        const QString file = d + "/out." + ext, into = d + "/x-" + ext;
        QDir().mkpath(into);
        ops.compressFiles({ d + "/src" }, file, {}, nullptr, keep); settle();
        CHECK(result.ok && QFileInfo(file).size() > 0);
        ops.extractArchives({ file }, into, false, nullptr, keep); settle();
        CHECK(result.ok && get(into + "/src/sub/b.txt") == "beta" && names(into).size() == 1);

        CHECK(Archive::isBrowsable(file));
        DirectoryViewTab tab(d);
        tab.resize(700, 500); tab.show();
        emit tab.fileView()->openPathRequested(file);
        CHECK(QTest::qWaitFor([&] { return tab.fileModel()->rowCount() == 1; }, 5000));
        CHECK(tab.currentFolderName() == QString("out.") + ext && Archive::isPath(tab.currentPath()));
        tab.navigateTo(Archive::makePath(file, "src"));
        CHECK(tab.fileModel()->rowCount() == 3);
        QStringList real;
        tab.fileView()->withRealFiles({ Archive::makePath(file, "src/sp ace [x]*.txt"), Archive::makePath(file, "src/sub") }, [&](const QStringList &f) { real = f; });
        settle();
        CHECK(real.size() == 2 && get(real.value(0)) == "odd" && get(real.value(1) + "/b.txt") == "beta");
        tab.navigateUp(); CHECK(tab.currentPath() == Archive::makePath(file));
        tab.navigateUp(); CHECK(tab.currentPath() == d);
        CHECK(QTest::qWaitFor([&] { return tab.selectedPaths() == QStringList{ file }; }, 1000));
    }
    if (!sevenZip) { printf("skip: no 7z\n"); return; }

    for (const char *ext : { "zip", "7z" }) {
        const QString good = qstrcmp(ext, "zip") == 0 ? "p@ss w$rd" : "p@ss wörd";      // zip takes ASCII only
        const QString file = d + "/secret." + ext, into = d + "/s-" + ext;
        QDir().mkpath(into);
        ops.compressFiles({ d + "/src" }, file, good, nullptr, keep); settle();
        CHECK(result.ok && there(file));
        passwords = {};                                          // cancelled
        ops.extractArchives({ file }, into, false, nullptr, keep); settle();
        CHECK(!result.ok && names(into).isEmpty());
        passwords = { "wrong", good };                    // asked again after a wrong one
        ops.extractArchives({ file }, into, false, nullptr, keep); settle();
        CHECK(result.ok && get(into + "/src/a.txt") == "alpha" && passwords.isEmpty());

        DirectoryViewTab tab(d);
        tab.show();
        passwords = { "wrong", good };
        tab.navigateTo(Archive::makePath(file));
        CHECK(QTest::qWaitFor([&] { return tab.fileModel()->rowCount() == 1; }, 5000));
        if (passwords.size() == 2) passwords = { good };  // a zip lists without one
        QByteArray read;
        tab.fileView()->withRealFiles({ Archive::makePath(file, "src/a.txt") }, [&](const QStringList &f) { read = get(f.first()); }); settle();
        CHECK(read == "alpha");
        passwords = {};
        read.clear();
        tab.fileView()->withRealFiles({ Archive::makePath(file, "src/sub/b.txt") }, [&](const QStringList &f) { read = get(f.first()); }); settle();
        CHECK(read == "beta");                                   // remembered for the session
    }
    // Names that climb out of the target folder stay inside it.
    QProcess py;
    py.start("python3", { "-c", "import sys,zipfile; z=zipfile.ZipFile(sys.argv[1],'w'); z.writestr('../evil.txt','e'); z.writestr('ok.txt','o')", d + "/evil.zip" });
    if (py.waitForFinished() && there(d + "/evil.zip")) {
        QDir().mkpath(d + "/safe/in");
        ops.extractArchives({ d + "/evil.zip" }, d + "/safe/in", false, nullptr); settle();
        CHECK(!there(d + "/safe/evil.txt"));
    }
}

static void search() {
    const QString d = home + "/search";
    put(d + "/report.txt", "quarterly numbers"); put(d + "/deep/er/report-old.txt", "Needle in here"); put(d + "/deep/photo.png", "needle\0x");
    put(d + "/large.bin", QByteArray(2 * 1024 * 1024, 'z')); put(d + "/.secret/report.txt", "needle"); put(d + "/bin.dat", QByteArray("needle\0\0", 8));
    QFile::link(d, d + "/deep/loop");
    QFile old(d + "/deep/er/report-old.txt"); (void)old.open(QIODevice::ReadWrite);
    old.setFileTime(QDateTime::currentDateTime().addDays(-40), QFileDevice::FileModificationTime); old.close();

    FileSystemModel model;
    model.setDirectory(d);
    auto find = [&](const QString &text, bool rx = false, const SearchFilter &f = {}) {
        bool running = true;
        auto c = QObject::connect(&model, &FileSystemModel::searchRunningChanged, [&](bool on) { running = on; });
        model.searchRecursive(text, rx, f);
        const bool done = QTest::qWaitFor([&] { return !running; }, 1500);
        QObject::disconnect(c);
        QStringList out;
        for (int i = 0; i < model.rowCount(); ++i) out << model.itemAt(i)->name;
        out.sort();
        return done ? out : QStringList("still running") + out;
    };
    SearchFilter f;
    CHECK(find("report") == QStringList({ "report-old.txt", "report.txt" }));
    model.searchRecursive("report-");                            // narrowed from what is on screen, at once
    CHECK(model.rowCount() == 1 && model.itemAt(0)->name == "report-old.txt");
    CHECK(find("^rep.*old", true) == QStringList("report-old.txt"));
    f.contents = true;
    CHECK(find("needle", false, f) == QStringList("report-old.txt") || find("needle", false, f).size() == 2);
    CHECK(!find("needle", false, f).contains("bin.dat"));
    f = {}; f.minSize = 1024 * 1024;
    CHECK(find("", false, f) == QStringList("large.bin"));
    f = {}; f.days = 7;
    CHECK(find("report", false, f) == QStringList("report.txt"));
    f = {}; f.category = int(FileCategory::Folder);
    CHECK(find("er", false, f) == QStringList("er"));
    model.cancelSearch();
    CHECK(!model.isSearching() && model.rowCount() == 4);

    DirectoryViewTab tab(d);
    tab.show();
    tab.applySearch("report", false);
    CHECK(QTest::qWaitFor([&] { return tab.fileModel()->isSearching() && tab.fileModel()->rowCount() == 2; }, 2000));
    SearchFilter big; big.minSize = 1024 * 1024;
    tab.applySearch("", false, big);
    CHECK(QTest::qWaitFor([&] { return tab.fileModel()->rowCount() == 1; }, 2000));
    tab.applySearch("", false);
    CHECK(QTest::qWaitFor([&] { return tab.fileModel()->rowCount() == 4; }, 2000));
}

static void listView() {
    const QString d = home + "/list";
    put(d + "/b/inner/x.txt", QByteArray(3000, 'x')); put(d + "/b/y.txt", QByteArray(100, 'y')); put(d + "/a.txt"); put(d + "/c.png", "\x89PNG\r\n\x1a\n");
    AppSettings::instance().setSortColumn(0);
    DirectoryViewTab tab(d);
    tab.resize(900, 600);
    tab.fileView()->setViewMode(ViewMode::DetailedList);
    tab.show();
    tab.activateWindow();
    (void)QTest::qWaitForWindowActive(&tab);
    FileSystemModel *m = tab.fileModel();
    auto rows = [&] { QStringList out; for (int i = 0; i < m->rowCount(); ++i) out << m->itemAt(i)->name; return out; };
    auto *table = tab.fileView()->findChild<QTableView*>();

    CHECK(rows() == QStringList({ "b", "a.txt", "c.png" }));
    tab.fileView()->selectFile(d + "/b");
    table->setFocus();
    QTest::keyClick(table, Qt::Key_Right);
    CHECK(rows() == QStringList({ "b", "inner", "y.txt", "a.txt", "c.png" }));
    m->setExpanded(d + "/b/inner", true);
    CHECK(rows() == QStringList({ "b", "inner", "x.txt", "y.txt", "a.txt", "c.png" }));
    CHECK(m->itemAt(2)->depth == 2 && m->fileCount() == 2);
    m->refresh();
    CHECK(rows().size() == 6);                                   // still unfolded after a reload
    m->sort(FileSystemModel::ColName, Qt::DescendingOrder);
    CHECK(rows() == QStringList({ "b", "inner", "x.txt", "y.txt", "c.png", "a.txt" }));
    m->sort(FileSystemModel::ColName, Qt::AscendingOrder);
    put(d + "/b/new.txt");
    CHECK(QTest::qWaitFor([&] { return rows().contains("new.txt"); }, 3000));   // unfolded folders are watched too
    QTest::keyClick(table, Qt::Key_Left);
    CHECK(rows() == QStringList({ "b", "a.txt", "c.png" }));
    CHECK(QTest::qWaitFor([&] { return m->itemAt(0)->folderSize == 3101; }, 3000));

    AppSettings::instance().setGroupBy(int(GroupBy::Type));
    auto title = [&](int row) { return table->model()->index(row, 0).data(FileSystemModel::GroupTitleRole).toString(); };
    CHECK(title(0) == "Folders" && title(1) == "Documents" && title(2) == "Images");
    CHECK(table->rowHeight(0) > table->verticalHeader()->defaultSectionSize());
    AppSettings::instance().setGroupBy(int(GroupBy::Date));
    CHECK(title(0) == "Today" && title(1).isEmpty() && table->rowHeight(1) < table->rowHeight(0));
    AppSettings::instance().setGroupBy(0);
    CHECK(title(0).isEmpty() && table->rowHeight(0) == table->rowHeight(1));
    CHECK(table->model()->index(0, 0).data(Qt::AccessibleTextRole).toString().startsWith("b, Folder"));

    for (ViewMode mode : { ViewMode::DetailedList, ViewMode::IconGrid, ViewMode::Compact }) {
        tab.fileView()->setViewMode(mode);
        const QString from = QDir(d).entryInfoList({ "a*.txt" }).value(0).absoluteFilePath(), name = QString("a%1").arg(int(mode));
        tab.fileView()->selectFile(from);
        QTest::qWait(30);
        QTest::keyClick(tab.fileView(), Qt::Key_F2);
        tab.fileView()->onRenameAction();
        QTest::qWait(30);
        auto *edit = tab.fileView()->findChild<QLineEdit*>("RenameEdit");
        CHECK(edit && edit->selectedText() == QFileInfo(from).completeBaseName());
        if (!edit) continue;
        put(d + "/noise" + QString::number(int(mode)));          // a change in the folder must not close the editor
        QTest::qWait(700);
        CHECK(tab.fileView()->findChild<QLineEdit*>("RenameEdit") == edit);
        QTest::keyClicks(edit, name);
        QTest::keyClick(edit, Qt::Key_Return);
        QTest::qWait(150);
        CHECK(there(d + "/" + name + ".txt") && !there(from) && tab.currentPath() == d);
        CHECK(tab.selectedPaths() == QStringList(d + "/" + name + ".txt"));
    }
    // Escape leaves the name alone.
    const QString kept = QDir(d).entryInfoList({ "a*.txt" }).value(0).absoluteFilePath();
    tab.fileView()->selectFile(kept);
    tab.fileView()->onRenameAction();
    QTest::qWait(30);
    if (auto *edit = tab.fileView()->findChild<QLineEdit*>("RenameEdit")) { QTest::keyClicks(edit, "zzz"); QTest::keyClick(edit, Qt::Key_Escape); }
    QTest::qWait(80);
    CHECK(there(kept));
}

static void dropping() {
    const QString d = home + "/drop";
    put(d + "/from/a"); put(d + "/from/b"); put(d + "/from/c"); QDir().mkpath(d + "/to");
    DirectoryViewTab tab(d);
    tab.show();
    QString seen;
    QTimer click;
    QObject::connect(&click, &QTimer::timeout, [&] {
        auto *menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
        if (!menu) return;
        for (QAction *a : menu->actions()) if (a->text().startsWith(answerWith)) { seen = a->text(); menu->setActiveAction(a); QTest::keyClick(menu, Qt::Key_Return); return; }
        menu->close();
    });
    click.start(20);
    answerWith = "Copy"; tab.fileView()->handleDroppedFiles({ d + "/from/a" }, d + "/to", Qt::MoveAction); QTest::qWait(150); settle();
    CHECK(there(d + "/from/a") && there(d + "/to/a"));
    answerWith = "Move"; tab.fileView()->handleDroppedFiles({ d + "/from/b" }, d + "/to", Qt::CopyAction); QTest::qWait(150); settle();
    CHECK(!there(d + "/from/b") && there(d + "/to/b"));
    answerWith = "Link"; tab.fileView()->handleDroppedFiles({ d + "/from/c" }, d + "/to", Qt::CopyAction); QTest::qWait(150); settle();
    CHECK(QFileInfo(d + "/to/c").isSymLink());
    answerWith = "none"; QFile::remove(d + "/to/c");
    tab.fileView()->handleDroppedFiles({ d + "/from/c" }, d + "/to", Qt::CopyAction); QTest::qWait(150); settle();
    CHECK(!there(d + "/to/c"));
}

static void customActions() {
    put(home + "/list/c.png");
    const QStringList two { "/t/a b", "/t/c;rm" };
    CHECK(CustomAction::arguments("tool -x %f", two, "/t") == QStringList({ "tool", "-x", "/t/a b" }));
    CHECK(CustomAction::arguments("tool %F --end", two, "/t") == QStringList({ "tool", "/t/a b", "/t/c;rm", "--end" }));
    CHECK(CustomAction::arguments("tool", two, "/t") == QStringList({ "tool", "/t/a b", "/t/c;rm" }));
    CHECK(CustomAction::arguments("tool %n.mp3 100%% %d", two, "/t") == QStringList({ "tool", "a b.mp3", "100%", "/t" }));
    CHECK(CustomAction::arguments("sh -c \"echo %f\"", two, "/t").value(2) == "echo %f");   // a name never becomes code
    CustomAction::saveAll({ { "Mark", "touch %f.done", CustomAction::Files } });
    CHECK(CustomAction::all().size() == 1 && CustomAction::all().first().appliesTo({ home + "/list/c.png" }) && !CustomAction::all().first().appliesTo({ home }));
    CHECK(CustomAction::run(CustomAction::arguments("touch %f.done", { home + "/list/c.png" }, home), { home + "/list/c.png" }, home));
    CHECK(QTest::qWaitFor([&] { return there(home + "/list/c.png.done"); }, 3000));
}

static void sessions() {
    const QString a = home + "/list", b = home + "/search";
    put(a + "/x"); put(b + "/x"); put(home + "/undo/x");
    { MainWindow w; w.show(); w.navigateActivePane(a); w.activePane()->addNewTab(b); w.activePane()->addNewTab(home + "/undo"); QTest::qWait(30); w.close(); }
    QDir(home + "/undo").removeRecursively();
    { MainWindow w; w.show(); CHECK(w.activePane()->tabPaths() == QStringList({ a, b })); w.close(); }
    AppSettings::instance().setOption("session/restore", false);
    { MainWindow w; w.show(); CHECK(w.activePane()->tabPaths().size() == 1); }
    AppSettings::instance().setOption("session/restore", true);
}

static void languages() {
    CHECK(Translation::available().size() >= 3);
    AppSettings::instance().setLanguage("es_MX");
    Translation::install(*qApp);
    CHECK(QCoreApplication::translate("Anything", "Move to Trash") == "Mover a la papelera");
    CHECK(QCoreApplication::translate("FileJob", "Copied %n item(s)", nullptr, 1) == "1 elemento copiado");
    CHECK(QCoreApplication::translate("FileJob", "Copied %n item(s)", nullptr, 4) == "4 elementos copiados");
    CHECK(QCoreApplication::translate("FileJob", "not translated") == "not translated");
}

int main(int argc, char **argv) {
    QTemporaryDir tmp;
    home = QFileInfo(tmp.path()).canonicalFilePath();
    qputenv("HOME", home.toUtf8());
    for (const char *v : { "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME" }) qputenv(v, (home + "/." + v).toUtf8());
    qputenv("QT_QPA_PLATFORM", "offscreen");   // never the real screen or clipboard
    setvbuf(stdout, nullptr, _IONBF, 0);
    QApplication app(argc, argv);
    app.setOrganizationName("BitFMTest");
    app.setQuitOnLastWindowClosed(false);
    QTimer dialogs;
    QObject::connect(&dialogs, &QTimer::timeout, answerDialogs);
    dialogs.start(20);

    const QHash<QString, void (*)()> all { { "jobs", jobs }, { "undo", undoRedo }, { "archives", archives }, { "search", search },
                                           { "list", listView }, { "drop", dropping }, { "actions", customActions }, { "sessions", sessions }, { "languages", languages } };
    for (const char *name : { "jobs", "undo", "archives", "search", "list", "drop", "actions", "sessions", "languages" }) {
        if (argc > 1 && qstrcmp(argv[1] + 1, name) != 0) continue;
        printf("-- %s\n", name);
        all[name]();
    }
    printf("%s, %d failure(s)\n", fails ? "FAILED" : "PASSED", fails);
    return fails != 0;
}
