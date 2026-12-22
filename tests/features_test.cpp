// Background jobs, undo, archives, search, tree, groups, renaming and sessions, offscreen and in a
// throwaway HOME:
// (one group only: build/features_test -search)
//   cmake --build build --target features_test && build/features_test
#include <QApplication>
#include <QAbstractItemView>
#include <QClipboard>
#include <QHeaderView>
#include <QMimeData>
#include <QSettings>
#include <QTextEdit>
#include <QInputDialog>
#include <QLineEdit>
#include <QImageReader>
#include <QLabel>
#include <QMenu>
#include <QMessageBox>
#include <QProcess>
#include <QPushButton>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTableView>
#include <QTableWidget>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QToolTip>
#include <cstdio>
#include <dirent.h>
#include <fcntl.h>
#include <thread>
#include <unistd.h>
#include <sys/stat.h>
#include "AccessibleNames.h"
#include "ActionRegistry.h"
#include "AppLauncher.h"
#include "AppSettings.h"
#include "Archive.h"
#include "BatchRenameDialog.h"
#include "ConflictResolutionDialog.h"
#include "CustomActions.h"
#include "DeviceManager.h"
#include "DirectoryViewTab.h"
#include "FileInspectorWidget.h"
#include "FileOperations.h"
#include "FilePickerDialog.h"
#include "FileViewWidget.h"
#include "HeaderBar.h"
#include "GitStatusProvider.h"
#include "MainWindow.h"
#include "PaneWidget.h"
#include "QuickPreviewDialog.h"
#include "Sandbox.h"
#include "SearchBarWidget.h"
#include "TagManager.h"
#include "TerminalDrawerWidget.h"
#include "ThumbnailProvider.h"
#include "Translation.h"
#include "UndoManager.h"
#include "UserEnvironment.h"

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

static bool skipErrors = false;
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
        if (skipErrors) for (QAbstractButton *b : box->buttons()) if (b->text().remove('&').startsWith("Skip")) { b->click(); return; }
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

static bool sh(const QString &dir, const QString &script) {
    QProcess p;
    p.setWorkingDirectory(dir);
    p.start("sh", { "-ec", script });
    return p.waitForFinished(20000) && p.exitCode() == 0;
}

// Opens a named pipe's other end after a while, so that a reader stuck on it does not hang the test.
static qint64 msWithPipe(const QString &pipe, const std::function<void()> &use) {
    std::thread rescue([pipe]() { usleep(1500 * 1000); const int fd = open(qPrintable(pipe), O_RDWR | O_NONBLOCK); usleep(300 * 1000); if (fd >= 0) close(fd); });
    QElapsedTimer t;
    t.start();
    use();
    const qint64 ms = t.elapsed();
    rescue.join();
    return ms;
}

// What someone else's folder, file or archive can do just by being looked at.
static void security() {
    const QString d = home + "/sec", hit = d + "/HIT";
    put(d + "/evil", QString("#!/bin/sh\necho x >> '%1'\ncat\n").arg(hit).toUtf8());
    chmod(qPrintable(d + "/evil"), 0755);
    const QString make = "git init -q $R; cd $R; git config user.name t; git config user.email t@t; echo a > f; echo '* filter=x' > .gitattributes;"
                         "git add .; git commit -qm one; echo b > f; touch -d '1 hour ago' f;";
    const QString driver = QString("printf '[filter \"x\"]\\n clean = %1/evil\\n' ").arg(d);
    auto scan = [&](const QString &name) {
        const QString repo = d + "/" + name;
        GitStatusProvider::instance().requestGitStatus(repo);
        (void)QTest::qWaitFor([&] { return GitStatusProvider::instance().isGitRepository(repo) || there(hit); }, 1500);
        QTest::qWait(200);
        return !there(hit);
    };
    auto fresh = [&] { QFile::remove(hit); };
    CHECK(sh(d, "R=plain;" + make + "git mv .gitattributes 'a -> b'; echo n > 'new \"q\" é'"));
    CHECK(scan("plain") && GitStatusProvider::instance().isGitRepository(d + "/plain"));
    CHECK(GitStatusProvider::instance().getFileState(d + "/plain/f") == GitFileState::Modified);
    CHECK(GitStatusProvider::instance().getFileState(d + "/plain/a -> b") == GitFileState::Renamed);
    CHECK(GitStatusProvider::instance().getFileState(d + "/plain/new \"q\" é") == GitFileState::Untracked);
    CHECK(sh(d, "R=direct;" + make + driver + ">> .git/config") && scan("direct"));
    fresh(); CHECK(sh(d, "R=included;" + make + driver + "> .git/more; git config include.path more") && scan("included"));
    fresh(); CHECK(sh(d, "R=worktree;" + make + "git config extensions.worktreeConfig true;" + driver + "> .git/config.worktree") && scan("worktree"));
    fresh(); CHECK(sh(d, "R=outer;" + make + "(R=inner;" + make + "); git -c protocol.file.allow=always add inner 2>/dev/null; git commit -qm two;"
                         "cd inner; echo zz > f;" + driver + ">> .git/config") && scan("outer"));
    fresh();

    // A file name completed with Tab is a name, not a command.
    put(d + "/term/a;touch HIT;b c");
    TerminalDrawerWidget term;
    term.setDirectory(d + "/term");
    QLineEdit *line = term.findChild<QLineEdit*>();
    line->setText("ls a");
    QTest::keyClick(line, Qt::Key_Tab);
    CHECK(line->text() != "ls a");
    QTest::keyClick(line, Qt::Key_Return);
    QTest::qWait(500);
    CHECK(!there(d + "/term/HIT") && names(d + "/term").size() == 1);

    // Programs ask before they run.
    QFile::copy("/usr/bin/env", d + "/invoice");
    chmod(qPrintable(d + "/invoice"), 0755);
    lastBox.clear();
    CHECK(!AppLauncher::instance().openPath(d + "/invoice") && lastBox.contains("invoice"));

    // Names are text, never markup: markup in a label can load any file on the disk.
    const QString odd = d + "/<img src=\"&#47;dev&#47;null\"><b>x.txt";
    put(odd, "hello");
    FileInspectorWidget inspector;
    inspector.show();
    inspector.inspectItem(odd);
    QuickPreviewDialog preview;
    preview.previewFile(odd);
    preview.show();
    int shown = 0, rich = 0;
    for (QWidget *w : { static_cast<QWidget*>(&inspector), static_cast<QWidget*>(&preview) })
        for (QLabel *l : w->findChildren<QLabel*>()) if (l->text().contains("<b>x")) { ++shown; rich += l->textFormat() != Qt::PlainText; }
    CHECK(shown >= 3 && rich == 0);
    QToolTip::showText(QPoint(5, 5), odd, &inspector);
    rich = 1;
    for (QWidget *w : QApplication::topLevelWidgets()) if (w->inherits("QTipLabel")) rich = static_cast<QLabel*>(w)->textFormat() != Qt::PlainText;
    CHECK(rich == 0);
    QToolTip::hideText();

    // A pipe with a document's name never answers; the window must not wait for it.
    const QString pipe = d + "/notes.txt";
    mkfifo(qPrintable(pipe), 0600);
    CHECK(msWithPipe(pipe, [&] { inspector.inspectItem(pipe); }) < 1000);
    CHECK(msWithPipe(pipe, [&] { preview.previewFile(pipe); }) < 1000);
    put(d + "/pic.svg", QString("<svg xmlns='http://www.w3.org/2000/svg' xmlns:xlink='http://www.w3.org/1999/xlink' width='9' height='9'>"
                                "<image xlink:href='%1' width='9' height='9'/></svg>").arg(pipe).toUtf8());
    CHECK(msWithPipe(pipe, [&] { inspector.inspectItem(d + "/pic.svg"); preview.previewFile(d + "/pic.svg"); }) < 1000);

    // Archives cannot write outside the folder they are unpacked into.
    CHECK(sh(d, "mkdir in out; cd in; echo bad > ../escaped; ln -s ../.. up; tar -cPf ../a.tar ../escaped up;"
                "rm up; mkdir up; echo bad > up/escaped2; tar -rPf ../a.tar up/escaped2; rm ../escaped"));
    FileOperations().extractArchives({ d + "/a.tar" }, d + "/out", true, nullptr);
    settle();
    CHECK(!there(d + "/escaped") && !there(d + "/escaped2") && !there(home + "/escaped2") && !there(d + "/out/escaped2"));

    // A drawing that uses its parts ten times over, seven levels deep; an ordinary one still shows.
    QByteArray bomb = "<svg xmlns='http://www.w3.org/2000/svg' xmlns:xlink='http://www.w3.org/1999/xlink' width='9' height='9'><g id='a0'><rect width='1' height='1'/></g>";
    for (int i = 1; i <= 7; ++i) bomb += "<g id='a" + QByteArray::number(i) + "'>" + QByteArray("<use xlink:href='#a" + QByteArray::number(i - 1) + "'/>").repeated(10) + "</g>";
    put(d + "/bomb.svg", bomb + "</svg>");
    put(d + "/fine.svg", "<svg xmlns='http://www.w3.org/2000/svg' xmlns:xlink='http://www.w3.org/1999/xlink' width='9' height='9'><defs><linearGradient id='g'><stop offset='0' stop-color='red'/></linearGradient>"
                         "<g id='r'><rect width='9' height='9' fill='url(#g)'/></g></defs><use xlink:href='#r'/></svg>");
    auto safe = [&](const QString &name) { QImageReader r(d + "/" + name); return ThumbnailProvider::isSelfContained(r); };
    CHECK(!safe("bomb.svg") && !safe("pic.svg") && safe("fine.svg"));

    // Packing a folder keeps its links as links.
    put(d + "/private", "TOPSECRET"); put(d + "/pack/x"); QFile::link(d + "/private", d + "/pack/readme"); QFile::link("x", d + "/pack/near");
    for (const char *kind : { "zip", "7z", "tar.gz" }) {
        const QString to = d + "/p." + kind, dir = d + "/un-" + kind;
        QDir().mkpath(dir);
        FileOperations().compressFiles({ d + "/pack" }, to, QString(), nullptr); settle();
        FileOperations().extractArchives({ to }, dir, false, nullptr); settle();
        CHECK(there(to) && get(dir + "/pack/x") == "x" && QFileInfo(dir + "/pack/near").isSymLink());
        CHECK(!there(dir + "/pack/readme") || QFileInfo(dir + "/pack/readme").isSymLink());
    }
    mkfifo(qPrintable(d + "/pack/pipe"), 0600);
    FileOperations().compressFiles({ d + "/pack" }, d + "/pipe.7z", QString(), nullptr); settle();
    CHECK(!there(d + "/pipe.7z"));

    // The tools see the file they are given and nothing else.
    if (Sandbox::isAvailable()) {
        const auto [tool, args] = Sandbox::wrap("cat", { d + "/private" }, { d + "/fine.svg" });
        QProcess p; p.start(tool, args); p.waitForFinished(5000);
        CHECK(p.exitCode() != 0 && !p.readAllStandardOutput().contains("TOPSECRET"));
        QByteArray seen;
        CHECK(Sandbox::run("cat", { d + "/fine.svg" }, d + "/fine.svg", {}, 5000, &seen) && seen.contains("linearGradient"));
    } else printf("skip  no bubblewrap here\n");
    CHECK(sh(d, "ffmpeg -v error -f lavfi -i testsrc=d=2:s=64x64 -y clip.mp4") );
    QSignalSpy drawn(&ThumbnailProvider::instance(), &ThumbnailProvider::thumbnailReady);
    ThumbnailProvider::instance().requestThumbnail(d + "/clip.mp4", "video/mp4");
    CHECK(QTest::qWaitFor([&] { return drawn.size() == 1; }, 8000));

    CHECK(CustomAction::arguments("bash -lc \"echo %f\"", { "/t/x$(id)" }, "/t").value(2) == "echo %f");

    // "txt.exe" written backwards must not pass for a text file.
    put(d + "/bidi/a\u202Etxt.sh");
    DirectoryViewTab tab(d + "/bidi");
    (void)QTest::qWaitFor([&] { return tab.fileModel()->rowCount() == 1; }, 3000);
    CHECK(!tab.fileModel()->index(0, 0).data().toString().contains(QChar(0x202E)));
    CHECK(tab.fileModel()->index(0, 0).data(Qt::EditRole).toString().contains(QChar(0x202E)));
}

static void bugs() {
    FileOperations ops;
    JobResult result;
    const QString d = home + "/bugs", trash = UserEnvironment::userTrashPath();
    put(d + "/t1"); put(d + "/t2");
    ops.moveToTrash({ d + "/t1", d + "/t2" }, nullptr); settle();
    put(trash + "/info/orphan.trashinfo");
    ops.emptyTrash(nullptr, [&](const JobResult &r) { result = r; }); settle();
    CHECK(result.ok && names(trash + "/files").isEmpty() && names(trash + "/info").isEmpty());
    CHECK(!result.message.contains("failed"));

    // Names that are not UTF-8 are carried along, not lost: on another disk a move deletes the original.
    const QByteArray old = QFile::encodeName(d + "/old/caf") + "\xe9.txt";
    put(d + "/old/good.txt"); close(open(old.constData(), O_CREAT | O_WRONLY, 0600));
    auto count = [](const QString &dir) { int n = 0; if (DIR *o = opendir(qPrintable(dir))) { while (readdir(o)) ++n; closedir(o); } return n - 2; };
    ops.copyFiles({ d + "/old" }, d + "/r3", nullptr); settle(); QDir().mkpath(d + "/r3");
    ops.copyFiles({ d + "/old" }, d + "/r3", nullptr); settle();
    CHECK(count(d + "/r3/old") == 2);
    QTemporaryDir other("/dev/shm/bitfm-test-XXXXXX");
    ops.moveFiles({ d + "/old" }, other.path(), nullptr); settle();
    CHECK(count(other.path() + "/old") == 2 && !there(d + "/old"));

    CHECK(!ops.createNewFile(d, "../outside") && !ops.createNewFolder(d, "..") && !there(home + "/outside"));
    QFile::link(home + "/made-through-link", d + "/dangling");
    CHECK(!ops.createNewFile(d, "dangling") && !there(home + "/made-through-link"));

    // Tags stay with the file.
    put(d + "/tagged"); put(d + "/dir/deep");
    TagManager &tags = TagManager::instance();
    tags.setTag(d + "/tagged", "red"); tags.setTag(d + "/dir/deep", "blue");
    CHECK(ops.renameFile(d + "/tagged", "tagged2") && tags.getTag(d + "/tagged2") == "red" && tags.getTag(d + "/tagged").isEmpty());
    QDir().mkpath(d + "/to");
    ops.moveFiles({ d + "/dir" }, d + "/to", nullptr); settle();
    CHECK(tags.getTag(d + "/to/dir/deep") == "blue");
    UndoManager::instance().undo(nullptr, {}); settle();
    CHECK(tags.getTag(d + "/dir/deep") == "blue");

    // Batch renaming: dotfiles, dotted folders, bad patterns, and names equal in different folders.
    put(d + "/r/.bashrc"); QDir().mkpath(d + "/r/v1.2"); put(d + "/r/one.txt"); put(d + "/r2/one.txt");
    auto preview = [&](const QStringList &paths, int mode, const std::function<void(BatchRenameDialog &)> &fill) {
        BatchRenameDialog dlg(paths);
        dlg.findChild<QTabWidget*>()->setCurrentIndex(mode);
        fill(dlg);
        QStringList out;
        auto *table = dlg.findChild<QTableWidget*>();
        for (int i = 0; i < table->rowCount(); ++i) out << table->item(i, 1)->text();
        for (QPushButton *b : dlg.findChildren<QPushButton*>()) if (b->text() == "Rename Files") out << (b->isEnabled() ? "ready" : "blocked");
        return out;
    };
    auto type = [](const QString &first, const QString &second = QString()) { return [=](BatchRenameDialog &dlg) {
        const auto edits = dlg.findChild<QTabWidget*>()->currentWidget()->findChildren<QLineEdit*>();
        edits.at(0)->setText(first);
        if (!second.isNull()) edits.at(1)->setText(second); }; };
    CHECK(preview({ d + "/r/.bashrc", d + "/r/v1.2", d + "/r/one.txt" }, 1, type("", "-old")) == QStringList({ ".bashrc-old", "v1.2-old", "one-old.txt", "ready" }));
    CHECK(preview({ d + "/r/one.txt", d + "/r2/one.txt" }, 1, type("x")).last() == "ready");
    CHECK(preview({ d + "/r/one.txt" }, 0, type("one", "a/b")).last() == "blocked");
    CHECK(preview({ d + "/r/one.txt" }, 0, type("one.txt", "")).last() == "blocked");

    // Applications with commas in their entries, and options glued to the file.
    const QString apps = home + "/.local/share/applications";
    put(apps + "/bitfmtest.desktop", QString("[Desktop Entry]\nType=Application\nName=Cut, Copy\nExec=touch --reference=%1 --date=\"1,2\" %f\nMimeType=application/x-bitfmtest;\n").arg(d).toUtf8());
    AppLauncher::instance().loadApps();
    const DesktopApp app = AppLauncher::instance().getAppByDesktopFile("bitfmtest.desktop");
    bool listed = false;
    for (const DesktopApp &a : AppLauncher::instance().getAllApps()) listed |= a.desktopFile == "bitfmtest.desktop" && a.name == "Cut, Copy";
    CHECK(listed && app.exec.contains("--date=\"1,2\""));

    CHECK(DeviceManager::serverUri("sftp", "host", 22, "me@work", "/a b#c%41").toString(QUrl::FullyEncoded) == "sftp://me%40work@host:22/a%20b%23c%2541");
}

// What only shows with several panes, tabs, windows or programs at work.
static void together() {
    const QString d = home + "/together", trash = UserEnvironment::userTrashPath();
    FileOperations ops;

    // The last command runs on when another is typed; folders and spacing survive.
    {
        QDir().mkpath(d + "/term/in ner");
        TerminalDrawerWidget t; t.setDirectory(d + "/term"); t.show();
        auto *line = t.findChild<QLineEdit*>(); auto *console = t.findChild<QTextEdit*>();
        auto type = [&](const QString &cmd) { line->setText(cmd); QTest::keyClick(line, Qt::Key_Return); };
        type("sleep 0.6; echo 'a    b'"); type("echo second"); QTest::qWait(1000);
        const QString said = console->toPlainText().replace(QChar::Nbsp, ' ');
        CHECK(said.contains("a    b") && !said.contains("\nsecond"));
        type("cd 'in ner' && pwd"); QTest::qWait(400);
        CHECK(t.currentDirectory() == d + "/term/in ner" && console->toPlainText().contains(d + "/term/in ner"));
        type("cd .."); CHECK(t.currentDirectory() == d + "/term");
        type("sleep 30"); QTest::qWait(150); QTest::keyClick(line, Qt::Key_C, Qt::ControlModifier); QTest::qWait(300);
        type("echo third"); QTest::qWait(300);
        CHECK(console->toPlainText().contains("\nthird") && console->toPlainText().contains("echo 'a    b'\n"));
    }

    // Restoring: each item by its own record, never by that of a namesake.
    put(d + "/A/notes.txt", "A"); put(d + "/B/box/notes.txt", "B");
    ops.moveToTrash({ d + "/A/notes.txt", d + "/B/box" }, nullptr); settle();
    ops.restoreFromTrash({ trash + "/files/box/notes.txt" }, nullptr); settle();
    CHECK(there(trash + "/files/box/notes.txt") && there(trash + "/info/notes.txt.trashinfo") && !there(d + "/A/notes.txt"));
    ops.restoreFromTrash({ trash + "/files/notes.txt" }, nullptr); settle();
    CHECK(get(d + "/A/notes.txt") == "A");

    // A folder and what is in it, selected together.
    put(d + "/C/dir/in.txt"); QDir().mkpath(d + "/D");
    ops.copyFiles({ d + "/C/dir", d + "/C/dir/in.txt" }, d + "/D", nullptr); settle();
    CHECK(names(d + "/D") == QStringList("dir"));

    // Undo that cannot finish now can be tried again.
    put(d + "/E/from/x"); QDir().mkpath(d + "/E/to");
    ops.moveFiles({ d + "/E/from/x" }, d + "/E/to", nullptr); settle();
    chmod(qPrintable(d + "/E/from"), 0500);
    skipErrors = true; UndoManager::instance().undo(nullptr); settle(); skipErrors = false;
    chmod(qPrintable(d + "/E/from"), 0700);
    CHECK(there(d + "/E/to/x") && UndoManager::instance().canUndo());
    UndoManager::instance().undo(nullptr); settle();
    CHECK(there(d + "/E/from/x"));

    // Another window's tags are kept.
    TagManager &tags = TagManager::instance();
    tags.setTag(d + "/A/notes.txt", "red"); QSettings().sync();
    const QString conf = QSettings().fileName();
    put(d + "/other.txt"); put(d + "/third.txt");
    put(conf, get(conf).replace("A/notes.txt", "other.txt"));
    tags.setTag(d + "/third.txt", "blue");
    CHECK(tags.getTag(d + "/other.txt") == "red" && tags.getTag(d + "/third.txt") == "blue");

    // A file that grows, and one opened elsewhere, show up.
    {
        FileSystemModel m; put(d + "/grow/f", "1"); m.setDirectory(d + "/grow"); QTest::qWait(200);
        { QFile f(d + "/grow/f"); CHECK(f.open(QIODevice::Append)); f.write(QByteArray(4999, 'x')); }
        CHECK(QTest::qWaitFor([&] { return m.itemAt(0)->sizeBytes == 5000; }, 3000) && m.totalSizeBytes() == 5000);
        put(UserEnvironment::userRecentXbelPath(), ("<xbel version='1.0'><bookmark href='file://" + d + "/third.txt' visited='2026-01-01T00:00:00Z'/></xbel>").toUtf8());
        m.setDirectory("recent:");
        CHECK(m.findRowByPath(d + "/third.txt") >= 0);
    }

    // New search results wait until a name has been typed.
    {
        FileSystemModel m; m.setDirectory(d); m.setReloadsPaused(true);
        const int before = m.rowCount();
        m.searchRecursive("notes"); QTest::qWait(400);
        CHECK(m.rowCount() == before);
        m.setReloadsPaused(false);
        CHECK(m.findRowByPath(d + "/A/notes.txt") >= 0);
    }

    // A dialog closed with the name editor open.
    {
        auto *dlg = new FilePickerDialog(PickerMode::OpenFile, d + "/A", QString()); dlg->show(); QTest::qWait(200);
        auto *view = dlg->findChild<FileViewWidget*>(); for (QAbstractItemView *v : view->findChildren<QAbstractItemView*>()) if (v->isVisible()) { v->setCurrentIndex(v->model()->index(0, 0)); break; }
        view->onRenameAction();
        CHECK(view->findChild<QLineEdit*>("RenameEdit") != nullptr);
        delete dlg;
    }

    // Text about "/etc" is looked for, not gone to.
    {
        SearchBarWidget bar; QSignalSpy went(&bar, &SearchBarWidget::locationTyped), sought(&bar, &SearchBarWidget::searchChanged);
        SearchFilter inside; inside.contents = true;
        bar.restore("x", false, inside); bar.findChild<QLineEdit*>()->setText("/etc/passwd");
        CHECK(went.isEmpty() && sought.size() == 1);
    }

    put(d + "/v1/a.txt"); put(d + "/v2/a.txt");
    AppSettings::instance().setViewMode(int(ViewMode::DetailedList));
    AppSettings::instance().rememberFolderView(d + "/v2", { int(ViewMode::IconGrid), 1, Qt::DescendingOrder });
    MainWindow w; w.resize(1400, 800); w.show(); w.activateWindow(); QTest::qWait(100);
    PaneWidget *first = w.activePane();
    w.navigateActivePane(d + "/v1");
    DirectoryViewTab *a = first->currentTab(), *b = first->addNewTab(d + "/v2");
    CHECK(b->fileView()->viewMode() == ViewMode::IconGrid && b->fileModel()->sortColumn() == 1);
    CHECK(a->fileView()->viewMode() == ViewMode::DetailedList && a->fileModel()->sortColumn() == 0);
    first->nextTab();
    CHECK(first->currentTab() == a && AppSettings::instance().viewMode() == int(ViewMode::DetailedList) && b->fileView()->viewMode() == ViewMode::IconGrid);
    AppSettings::instance().setViewMode(int(ViewMode::Compact));
    CHECK(a->fileView()->viewMode() == ViewMode::Compact && b->fileView()->viewMode() == ViewMode::IconGrid);

    // Back at a tab that is searching, its search is there to see.
    a->openSearch(); first->headerBar()->searchBar()->findChild<QLineEdit*>()->setText("a.t"); QTest::qWait(300);
    first->nextTab(); CHECK(!first->headerBar()->isSearchShown());
    first->nextTab();
    CHECK(first->headerBar()->isSearchShown() && first->headerBar()->searchBar()->findChild<QLineEdit*>()->text() == "a.t");
    a->closeSearch();

    // Copies land beside their originals, also from a search.
    put(d + "/S/one/x1.txt"); put(d + "/S/two/x2.txt");
    a->navigateTo(d + "/S"); a->applySearch("x", false); QTest::qWait(600);
    a->fileView()->selectAll(); a->fileView()->onDuplicateAction(); settle();
    CHECK(names(d + "/S/one").size() == 2 && names(d + "/S/two").size() == 2);
    a->closeSearch();

    // What is cut is known without reading the clipboard for every cell.
    a->navigateTo(d + "/v1"); a->fileView()->selectAll(); a->fileView()->onCutAction();
    CHECK(a->fileView()->isPathCut(d + "/v1/a.txt"));
    QGuiApplication::clipboard()->setText("home"); QTest::qWait(20);
    CHECK(!a->fileView()->isPathCut(d + "/v1/a.txt") && a->fileView()->getClipboardPaths().isEmpty());

    // Nothing is pasted into, or renamed in, places that cannot hold it.
    put(d + "/clip.txt"); auto *mime = new QMimeData; mime->setUrls({ QUrl::fromLocalFile(d + "/clip.txt") }); QGuiApplication::clipboard()->setMimeData(mime);
    for (const QString &place : { QString("recent:"), trash + "/files" }) { a->navigateTo(place); QTest::qWait(50); a->fileView()->onPasteAction(); settle(); }
    CHECK(!there(UserEnvironment::realUserHome() + "/clip.txt") && !there(trash + "/files/clip.txt"));

    // The pane holding the file just clicked is the one shortcuts work on.
    ActionRegistry::instance().action("view.split")->trigger(); QTest::qWait(150);
    const auto panes = w.findChildren<PaneWidget*>();
    PaneWidget *second = panes[0] == first ? panes[1] : panes[0];
    for (PaneWidget *pane : { first, second, first }) {
        for (QAbstractItemView *v : pane->currentTab()->fileView()->findChildren<QAbstractItemView*>())
            if (v->isVisible()) { QTest::mouseClick(v->viewport(), Qt::LeftButton, {}, QPoint(20, 20)); break; }
        QTest::qWait(30);
        CHECK(second->isVisible() && w.activePane() == pane);
    }
    w.close();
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
    for (const char *v : { "DISPLAY", "WAYLAND_DISPLAY" }) qunsetenv(v);   // nor for anything started from here
    setvbuf(stdout, nullptr, _IONBF, 0);
    QApplication app(argc, argv);
    app.setOrganizationName("BitFMTest");
    app.setQuitOnLastWindowClosed(false);
    app.installEventFilter(new AccessibleNames(&app));
    QTimer dialogs;
    QObject::connect(&dialogs, &QTimer::timeout, answerDialogs);
    dialogs.start(20);

    const QHash<QString, void (*)()> all { { "jobs", jobs }, { "undo", undoRedo }, { "archives", archives }, { "search", search },
                                           { "list", listView }, { "drop", dropping }, { "actions", customActions }, { "security", security }, { "bugs", bugs }, { "together", together }, { "sessions", sessions }, { "languages", languages } };
    int ran = 0;
    for (const char *name : { "jobs", "undo", "archives", "search", "list", "drop", "actions", "security", "bugs", "together", "sessions", "languages" }) {
        if (argc > 1 && qstrcmp(argv[1] + 1, name) != 0) continue;
        printf("-- %s\n", name);
        all[name]();
        ++ran;
    }
    CHECK(ran > 0);      // a misspelt group is not a pass
    printf("%s, %d failure(s)\n", fails ? "FAILED" : "PASSED", fails);
    return fails != 0;
}
