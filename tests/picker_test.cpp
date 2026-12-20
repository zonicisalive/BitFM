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

static int fails = 0;
#define CHECK(c) do { const bool ok_ = (c); printf("%s line %d: %s\n", ok_ ? "ok  " : "FAIL", __LINE__, #c); fails += !ok_; } while (0)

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

int main(int argc, char **argv) {
    QTemporaryDir tmp;
    const QString home = QFileInfo(tmp.path()).canonicalFilePath();
    qputenv("HOME", home.toUtf8());
    for (const char *v : { "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME" }) qputenv(v, (home + "/." + v).toUtf8());
    qputenv("QT_QPA_PLATFORM", "offscreen");   // never the real screen or clipboard
    setvbuf(stdout, nullptr, _IONBF, 0);
    QApplication app(argc, argv);
    app.setOrganizationName("BitFMTest");

    // Answer every modal message box, remembering what it said.
    QTimer answer;
    QObject::connect(&answer, &QTimer::timeout, [] {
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

    printf("%s, %d failure(s)\n", fails ? "FAILED" : "PASSED", fails);
    return fails ? 1 : 0;
}
