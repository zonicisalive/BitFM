#include "BreadcrumbBar.h"
#include "Archive.h"
#include "ThemeManager.h"
#include "GitStatusProvider.h"
#include "UserEnvironment.h"
#include "TagManager.h"
#include <QDir>
#include <QFileInfo>
#include <QMouseEvent>
#include <QKeyEvent>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QDrag>
#include <QMimeData>
#include <QUrl>
#include <QMenu>
#include <QGuiApplication>
#include <QClipboard>
#include <QProcess>
#include <QAbstractItemView>
#include <QApplication>
#include <QClipboard>
#include <QStyle>

// Completes "~/Doc" as well as absolute paths.
class PathCompleter : public QCompleter {
public:
    using QCompleter::QCompleter;
    QStringList splitPath(const QString &path) const override {
        if (!path.startsWith("~/")) return QCompleter::splitPath(path);
        return QCompleter::splitPath(UserEnvironment::realUserHome() + path.mid(1));
    }
};

BreadcrumbBar::BreadcrumbBar(QWidget *parent)
    : QWidget(parent)
{
    setAcceptDrops(true);
    QHBoxLayout *mainLayout = new QHBoxLayout(this);
    mainLayout->setContentsMargins(0, 0, 0, 0);

    m_stackedWidget = new QStackedWidget(this);

    // Page 1: crumbs
    m_breadcrumbContainer = new QWidget(this);
    m_breadcrumbContainer->setObjectName("BreadcrumbContainer");
    m_breadcrumbContainer->setAttribute(Qt::WA_StyledBackground);
    m_breadcrumbLayout = new QHBoxLayout(m_breadcrumbContainer);
    m_breadcrumbLayout->setContentsMargins(12, 0, 8, 0);
    m_breadcrumbLayout->setSpacing(0);
    m_placeIcon = new QLabel(m_breadcrumbContainer);
    m_placeIcon->setObjectName("PlaceIcon");

    // Page 2: editor in the same capsule
    m_editContainer = new QWidget(this);
    m_editContainer->setObjectName("EditContainer");
    m_editContainer->setAttribute(Qt::WA_StyledBackground);
    auto *editLayout = new QHBoxLayout(m_editContainer);
    editLayout->setContentsMargins(12, 0, 8, 0);
    editLayout->setSpacing(6);
    m_editIcon = new QLabel(m_editContainer);
    m_editIcon->setObjectName("EditIcon");

    m_pathEdit = new QLineEdit(m_editContainer);
    m_pathEdit->setObjectName("PathEdit");
    m_pathEdit->setPlaceholderText(tr("Type a path and press Enter"));
    m_pathEdit->setFrame(false);

    // Completing path components as they are typed is standard in every location bar.
    m_completerModel = new QFileSystemModel(this);
    m_completerModel->setFilter(QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden);
    m_completerModel->setRootPath(QDir::rootPath());
    auto *completer = new PathCompleter(m_completerModel, this);
    completer->setCompletionMode(QCompleter::PopupCompletion);
    completer->setCaseSensitivity(Qt::CaseInsensitive);
    m_pathEdit->setCompleter(completer);
    editLayout->addWidget(m_editIcon);
    editLayout->addWidget(m_pathEdit, 1);

    m_stackedWidget->addWidget(m_breadcrumbContainer);
    m_stackedWidget->addWidget(m_editContainer);
    mainLayout->addWidget(m_stackedWidget, 0, Qt::AlignVCenter);

    m_relayout.setSingleShot(true);
    m_relayout.setInterval(60);
    connect(&m_relayout, &QTimer::timeout, this, &BreadcrumbBar::rebuildBreadcrumbs);

    applyStyles();
    connect(&ThemeManager::instance(), &ThemeManager::themeChanged, this, &BreadcrumbBar::applyStyles);

    connect(m_pathEdit, &QLineEdit::returnPressed, this, &BreadcrumbBar::onPathEntered);
    connect(m_pathEdit, &QLineEdit::textChanged, this, &BreadcrumbBar::onTextChanged);
    connect(m_pathEdit, &QLineEdit::textEdited, this, [this](const QString &text) {
        if (isPastedLocation(text)) QTimer::singleShot(0, this, &BreadcrumbBar::onPathEntered);   // after the completer has had its turn
    });
    m_pathEdit->installEventFilter(this);

    connect(&GitStatusProvider::instance(), &GitStatusProvider::branchUpdated, this, [this](const QString &dir, const QString &, bool) {
        if (dir == m_currentPath) rebuildBreadcrumbs();
    });
}

void BreadcrumbBar::applyStyles() {
    const int h = qMax(ThemeManager::px(30), fontMetrics().height() + 12);
    m_stackedWidget->setFixedHeight(h);   // capsule centred in the taller header row
    const QString r = QString::number(h / 2);   // pill, same as the search capsule
    const QString sheet = QString(
        "#BreadcrumbContainer, #EditContainer { background-color: %1; border: 1px solid %2; border-radius: %8px /*fixed*/; }"
        "#EditContainer { border-color: %5; }"
        "#EditContainer[error='true'] { border-color: %7; }"
        "#PathEdit, #PathEdit:focus { background: transparent; border: none; padding: 0; font-size: 13px; color: %3; selection-background-color: %5; selection-color: %10; }"
        "#PlaceIcon, #EditIcon { background: transparent; padding-right: 4px; }"
        "QToolButton[crumb='true'] { background: transparent; border: 1px solid transparent; border-radius: 6px;"
        "  padding: 4px 7px; font-size: 12.5px; color: %4; }"
        "QToolButton[crumb='true'][last='true'] { color: %3; font-weight: 600; }"
        "QToolButton[crumb='true']:hover { background-color: %6; color: %3; }"
        "QToolButton[crumb='true'][dropTarget='true'] { background-color: %6; border-color: %5; color: %3; }"
        "QToolButton[crumb='true']::menu-indicator { image: none; width: 0; }"
        "QLabel[sep='true'] { color: %9; font-size: 11px; padding: 0 1px; background: transparent; }"
        "QLabel[gitBadge='true'] { background-color: %6; color: %5; border-radius: 8px /*fixed*/; padding: 0 7px; font-size: 10.5px; font-weight: 600; margin-left: 4px; }"
        "QToolButton[more='true'] { background: transparent; border: none; border-radius: 6px; padding: 0 4px; color: %9; font-size: 14px; font-weight: bold; }"
        "QToolButton[more='true']:hover { background-color: %6; color: %3; }"
        "QToolButton[more='true']::menu-indicator { image: none; width: 0; }"
    ).arg(ThemeManager::BG_BASE, ThemeManager::BORDER, ThemeManager::TEXT_PRIMARY, ThemeManager::TEXT_SECONDARY,
          ThemeManager::ACCENT, ThemeManager::ACCENT_SOFT, ThemeManager::DANGER, r, ThemeManager::TEXT_MUTED)
     .arg(ThemeManager::ON_ACCENT);   // opaque: BG_BASE may be rgba
    setStyleSheet(ThemeManager::css(sheet));
    m_editIcon->setPixmap(ThemeManager::tintedIcon("document-edit", "edit-rename", QColor(ThemeManager::ACCENT)));   // same accent glyph as the search bar
    rebuildBreadcrumbs();
}

void BreadcrumbBar::applyEditStyle() {
    m_editContainer->setProperty("error", m_hasError);
    m_editContainer->style()->unpolish(m_editContainer);
    m_editContainer->style()->polish(m_editContainer);
}

void BreadcrumbBar::setErrorStyle(bool isError) {
    m_hasError = isError;
    applyEditStyle();
}

void BreadcrumbBar::setPath(const QString &path) {
    QString clean = QDir::cleanPath(path);
    if (clean.isEmpty()) clean = "/";
    m_currentPath = clean;
    m_pathEdit->setText(m_currentPath);
    if (clean.startsWith('/')) GitStatusProvider::instance().requestGitStatus(m_currentPath);
    rebuildBreadcrumbs();
    activateBreadcrumbMode();
}

QString BreadcrumbBar::currentPath() const { return m_currentPath; }

void BreadcrumbBar::activateEditMode() {
    m_pathEdit->setText(m_currentPath);
    m_pathEdit->selectAll();
    m_stackedWidget->setCurrentWidget(m_editContainer);
    m_pathEdit->setFocus();
}

bool BreadcrumbBar::isPastedLocation(const QString &text) {
    if (!UserEnvironment::looksLikePath(text)) return false;
    const QClipboard *clipboard = QGuiApplication::clipboard();
    const QString t = text.trimmed();
    if (t != clipboard->text().trimmed() && (!clipboard->supportsSelection() || t != clipboard->text(QClipboard::Selection).trimmed())) return false;
    return QFileInfo::exists(UserEnvironment::resolveTypedPath(t, "/"));
}

void BreadcrumbBar::editPath(const QString &text) {
    activateEditMode();
    m_pathEdit->setText(text);
    if (isPastedLocation(text)) { onPathEntered(); return; }
    m_pathEdit->deselect();
    m_pathEdit->end(false);
    if (QCompleter *c = m_pathEdit->completer()) { c->setCompletionPrefix(text); c->complete(); }
}

void BreadcrumbBar::activateBreadcrumbMode() {
    setErrorStyle(false);
    if (QCompleter *c = m_pathEdit->completer()) c->popup()->hide();
    m_stackedWidget->setCurrentWidget(m_breadcrumbContainer);
}

void BreadcrumbBar::mousePressEvent(QMouseEvent *event) {
    if (event->button() == Qt::LeftButton && m_stackedWidget->currentWidget() == m_breadcrumbContainer) activateEditMode();
    QWidget::mousePressEvent(event);
}

void BreadcrumbBar::resizeEvent(QResizeEvent *event) {
    QWidget::resizeEvent(event);
    m_relayout.start();
}

void BreadcrumbBar::navigate(const QString &path) {
    if (path.isEmpty() || (path.startsWith('/') && !QDir(path).exists())) return;
    m_currentPath = path;
    if (path.startsWith('/')) GitStatusProvider::instance().requestGitStatus(m_currentPath);
    rebuildBreadcrumbs();
    emit pathChanged(m_currentPath);
}

void BreadcrumbBar::onPathEntered() {
    QString targetPath = m_pathEdit->text().trimmed();
    if (targetPath.isEmpty()) return;

    if (targetPath == m_currentPath || (Archive::isPath(targetPath) && Archive::splitPath(targetPath, nullptr))) {
        activateBreadcrumbMode();
        if (targetPath != m_currentPath) navigate(targetPath);
        return;
    }

    // Virtual places (recent:, tags:) are not a base for relative paths.
    const QString base = m_currentPath.startsWith('/') ? m_currentPath : UserEnvironment::realUserHome();
    const QString candidate = UserEnvironment::resolveTypedPath(targetPath, base);
    QFileInfo info(candidate);

    if (!info.exists()) {
        setErrorStyle(true);
        m_pathEdit->selectAll();
        emit pathNavigationError(targetPath, tr("The path '%1' does not exist.").arg(targetPath));
        return;
    }
    if (!info.isReadable()) {
        setErrorStyle(true);
        m_pathEdit->selectAll();
        emit pathNavigationError(candidate, tr("Permission Denied: You do not have permission to read '%1'.").arg(info.fileName()));
        return;
    }
    setErrorStyle(false);
    m_currentPath = info.isDir() ? candidate : info.absolutePath();
    GitStatusProvider::instance().requestGitStatus(m_currentPath);
    rebuildBreadcrumbs();
    activateBreadcrumbMode();
    emit pathChanged(info.isDir() ? m_currentPath : candidate);
}

QList<BreadcrumbBar::Crumb> BreadcrumbBar::crumbsFor(const QString &p) const {
    QList<Crumb> out;
    if (p == "recent:" || p == "recent://") return { { tr("Recent"), "recent:" } };
    if (p == "tags:" || p == "tags://" || p == "tag:" || p == "tag://") return { { tr("Tags"), "tags:" } };
    if (p.startsWith("tag:")) {
        const QString tagName = p.mid(4);
        const TagInfo t = TagManager::tagByName(tagName);
        return { { tr("Tags"), "tags:" }, { t.displayName.isEmpty() ? tagName : t.displayName, p } };
    }
    QString archive, inner;
    if (Archive::splitPath(p, &archive, &inner)) {          // the folders down to the archive, then those in it
        out = crumbsFor(QFileInfo(archive).absolutePath());
        out << Crumb{ QFileInfo(archive).fileName(), Archive::makePath(archive) };
        QString at;
        for (const QString &part : inner.split('/', Qt::SkipEmptyParts)) {
            at += (at.isEmpty() ? "" : "/") + part;
            out << Crumb{ part, Archive::makePath(archive, at) };
        }
        return out;
    }
    const QString home = UserEnvironment::realUserHome();
    QString rest = p;
    if (p == home || p.startsWith(home + "/")) {
        out << Crumb{ tr("Home"), home };
        rest = p.mid(home.length());
    } else {
        out << Crumb{ "/", "/" };
    }
    QString accum = out.first().path == "/" ? QString() : out.first().path;
    for (const QString &part : rest.split('/', Qt::SkipEmptyParts)) {
        accum += "/" + part;
        out << Crumb{ part, accum };
    }
    return out;
}

QToolButton* BreadcrumbBar::makeCrumb(const Crumb &c, bool last) {
    auto *btn = new QToolButton(m_breadcrumbContainer);
    btn->setText(c.label);
    btn->setProperty("crumb", true);
    btn->setProperty("last", last);
    btn->setProperty("fullPath", c.path);
    btn->setToolTip(c.path);
    btn->setCursor(Qt::PointingHandCursor);
    btn->setAcceptDrops(false);   // drops route through the bar so every crumb can be a target
    btn->installEventFilter(this);
    connect(btn, &QToolButton::clicked, this, [this, btn]() { navigate(btn->property("fullPath").toString()); });
    return btn;
}

void BreadcrumbBar::rebuildBreadcrumbs() {
    QLayoutItem *item;
    while ((item = m_breadcrumbLayout->takeAt(0)) != nullptr) {
        if (item->widget() != m_placeIcon) delete item->widget();
        delete item;
    }
    m_dropTarget = nullptr;
    if (m_currentPath.isEmpty()) return;

    const QList<Crumb> crumbs = crumbsFor(m_currentPath);
    const QString first = crumbs.first().path;
    const QString iconName = first == "recent:" ? "document-open-recent" : first == "tags:" ? "tag"
                           : first == "/" ? "drive-harddisk" : "user-home";
    m_placeIcon->setPixmap(ThemeManager::tintedIcon(iconName, "folder", QColor(ThemeManager::TEXT_SECONDARY)));
    m_breadcrumbLayout->addWidget(m_placeIcon);

    // Trailing widgets first so their width is known when deciding how many crumbs fit.
    QWidget *gitBadge = nullptr;
    if (m_currentPath.startsWith('/') && GitStatusProvider::instance().isGitRepository(m_currentPath)) {
        const QString branch = GitStatusProvider::instance().getBranch(m_currentPath);
        if (!branch.isEmpty()) {
            auto *b = new QLabel(branch, m_breadcrumbContainer);
            b->setProperty("gitBadge", true);
            b->setFixedHeight(16);   // slim pill well inside the 30px capsule
            b->setAlignment(Qt::AlignCenter);
            b->setToolTip(tr("Git branch %1 (repository at %2)").arg(branch, GitStatusProvider::instance().getRepoRoot(m_currentPath)));
            gitBadge = b;
        }
    }
    auto *menuBtn = new QToolButton(m_breadcrumbContainer);
    menuBtn->setIcon(ThemeManager::glyph("view-more", "open-menu"));
    menuBtn->setIconSize(QSize(14, 14));
    menuBtn->setProperty("more", true);
    menuBtn->setToolTip(tr("Location options"));
    menuBtn->setFixedSize(22, 22);
    menuBtn->setCursor(Qt::PointingHandCursor);
    menuBtn->setPopupMode(QToolButton::InstantPopup);
    QMenu *pMenu = new QMenu(menuBtn);
    connect(pMenu->addAction(ThemeManager::glyph("document-edit"), tr("Edit Location") + "\tCtrl+L"), &QAction::triggered, this, &BreadcrumbBar::activateEditMode);
    connect(pMenu->addAction(ThemeManager::glyph("edit-copy"), tr("Copy Path")), &QAction::triggered, this, [this]() { QGuiApplication::clipboard()->setText(m_currentPath); });
    connect(pMenu->addAction(ThemeManager::glyph("utilities-terminal"), tr("Open Terminal Here")), &QAction::triggered, this, [this]() {
        for (const char *t : { "foot", "kitty", "ptyxis", "alacritty", "gnome-terminal", "konsole", "xterm" })
            if (QProcess::startDetached(t, {}, m_currentPath)) return;
    });
    menuBtn->setMenu(pMenu);

    // Fold leading crumbs into a "…" menu until the rest fits; the git badge goes before the
    // last crumb does, and only then may the last crumb elide.
    QList<QToolButton*> buttons;
    for (int i = 0; i < crumbs.size(); ++i) {
        buttons << makeCrumb(crumbs[i], i == crumbs.size() - 1);
        buttons.last()->ensurePolished();   // sizeHint must see the stylesheet font (the last crumb is bold)
    }
    const int sepW = fontMetrics().horizontalAdvance("›") + 4;
    const int moreW = fontMetrics().horizontalAdvance("…") + 12 + sepW;
    const int fixedW = m_breadcrumbLayout->contentsMargins().left() + m_breadcrumbLayout->contentsMargins().right()
                     + m_placeIcon->sizeHint().width() + menuBtn->width() + 8;
    int firstShown = 0;
    auto fold = [&](int avail) {
        int used = 0;
        firstShown = crumbs.size() - 1;
        for (int i = crumbs.size() - 1; i >= 0; --i) {
            const int w = buttons[i]->sizeHint().width() + (i > 0 ? sepW : 0);
            const int reserve = i > 0 ? moreW : 0;   // "…" needed if anything stays folded
            if (used + w + reserve > avail && i < crumbs.size() - 1) break;
            used += w;
            firstShown = i;
        }
        return used + (firstShown > 0 ? moreW : 0) <= avail;
    };
    const int badgeW = gitBadge ? gitBadge->sizeHint().width() + 4 : 0;
    if (!fold(m_breadcrumbContainer->width() - fixedW - badgeW) && gitBadge) {
        delete gitBadge;
        gitBadge = nullptr;
        fold(m_breadcrumbContainer->width() - fixedW);
    }

    if (firstShown > 0) {
        auto *more = new QToolButton(m_breadcrumbContainer);
        more->setText("…");
        more->setProperty("more", true);
        more->setToolTip(tr("Hidden folders"));
        more->setPopupMode(QToolButton::InstantPopup);
        QMenu *hidden = new QMenu(more);
        for (int i = 0; i < firstShown; ++i) {
            const QString path = crumbs[i].path;
            connect(hidden->addAction(ThemeManager::glyph(i == 0 ? iconName : "folder"), crumbs[i].label), &QAction::triggered, this, [this, path]() { navigate(path); });
        }
        more->setMenu(hidden);
        m_breadcrumbLayout->addWidget(more);
        for (int i = 0; i < firstShown; ++i) delete buttons[i];
    }
    for (int i = firstShown; i < crumbs.size(); ++i) {
        if (i > firstShown || firstShown > 0) {
            auto *sep = new QLabel("›", m_breadcrumbContainer);
            sep->setProperty("sep", true);
            m_breadcrumbLayout->addWidget(sep);
        }
        m_breadcrumbLayout->addWidget(buttons[i]);
    }
    m_breadcrumbLayout->addStretch(1);
    if (gitBadge) m_breadcrumbLayout->addWidget(gitBadge);
    m_breadcrumbLayout->addWidget(menuBtn);
}

QToolButton* BreadcrumbBar::crumbAt(const QPoint &pos) const {
    QWidget *w = m_breadcrumbContainer->childAt(m_breadcrumbContainer->mapFrom(this, pos));
    auto *btn = qobject_cast<QToolButton*>(w);
    return (btn && btn->property("crumb").toBool()) ? btn : nullptr;
}

void BreadcrumbBar::setDropTarget(QToolButton *btn) {
    if (m_dropTarget == btn) return;
    for (QToolButton *b : { m_dropTarget, btn }) {
        if (!b) continue;
        b->setProperty("dropTarget", b == btn);
        b->style()->unpolish(b);
        b->style()->polish(b);
    }
    m_dropTarget = btn;
}

void BreadcrumbBar::dragEnterEvent(QDragEnterEvent *event) {
    if (event->mimeData()->hasUrls() && m_stackedWidget->currentWidget() == m_breadcrumbContainer) event->acceptProposedAction();
}

void BreadcrumbBar::dragMoveEvent(QDragMoveEvent *event) {
    QToolButton *btn = crumbAt(event->position().toPoint());
    if (btn && !btn->property("fullPath").toString().startsWith('/')) btn = nullptr;
    setDropTarget(btn);
    if (btn) event->acceptProposedAction(); else event->ignore();
}

void BreadcrumbBar::dragLeaveEvent(QDragLeaveEvent *) { setDropTarget(nullptr); }

void BreadcrumbBar::dropEvent(QDropEvent *event) {
    QToolButton *btn = m_dropTarget;
    setDropTarget(nullptr);
    if (!btn || !event->mimeData()->hasUrls()) return;
    QStringList paths;
    for (const QUrl &u : event->mimeData()->urls()) if (u.isLocalFile()) paths << u.toLocalFile();
    if (paths.isEmpty()) return;
    event->acceptProposedAction();
    emit filesDropped(paths, btn->property("fullPath").toString(), event->dropAction());
}

void BreadcrumbBar::showCrumbMenu(QToolButton *btn, const QPoint &globalPos) {
    const QString path = btn->property("fullPath").toString();
    QMenu menu(this);
    connect(menu.addAction(ThemeManager::glyph("tab-new"), tr("Open in New Tab")), &QAction::triggered, this, [this, path]() { emit openInNewTabRequested(path); });
    connect(menu.addAction(ThemeManager::glyph("edit-copy"), tr("Copy Path")), &QAction::triggered, this, [path]() { QGuiApplication::clipboard()->setText(path); });
    if (path.startsWith('/')) {
        connect(menu.addAction(ThemeManager::glyph("utilities-terminal"), tr("Open Terminal Here")), &QAction::triggered, this, [path]() {
            for (const char *t : { "foot", "kitty", "ptyxis", "alacritty", "gnome-terminal", "konsole", "xterm" })
                if (QProcess::startDetached(t, {}, path)) return;
        });
    }
    menu.exec(globalPos);
}

void BreadcrumbBar::onTextChanged(const QString &) {
    if (m_hasError) setErrorStyle(false);
}

bool BreadcrumbBar::eventFilter(QObject *watched, QEvent *event) {
    if (watched == m_pathEdit) {
        if (event->type() == QEvent::KeyPress && static_cast<QKeyEvent*>(event)->key() == Qt::Key_Escape) {
            activateBreadcrumbMode();
            return true;
        }
        // The completion popup taking focus is not the user leaving the editor. Wayland compositors
        // report it as the whole window losing focus, just like switching windows for a moment.
        if (event->type() == QEvent::FocusOut) {
            const Qt::FocusReason reason = static_cast<QFocusEvent*>(event)->reason();
            if (reason != Qt::PopupFocusReason && reason != Qt::ActiveWindowFocusReason) activateBreadcrumbMode();
        }
        return QWidget::eventFilter(watched, event);
    }
    auto *btn = qobject_cast<QToolButton*>(watched);
    const bool mouse = event->type() == QEvent::MouseButtonPress || event->type() == QEvent::MouseMove || event->type() == QEvent::MouseButtonRelease;
    if (mouse && btn && btn->property("crumb").toBool()) {
        auto *me = static_cast<QMouseEvent*>(event);
        switch (event->type()) {
        case QEvent::MouseButtonPress:
            if (me->button() == Qt::LeftButton) { m_dragStart = me->pos(); m_dragCrumb = btn; }
            else if (me->button() == Qt::RightButton) { showCrumbMenu(btn, me->globalPosition().toPoint()); return true; }
            break;
        case QEvent::MouseMove:
            if (m_dragCrumb == btn && (me->buttons() & Qt::LeftButton)
                && (me->pos() - m_dragStart).manhattanLength() >= QApplication::startDragDistance()
                && btn->property("fullPath").toString().startsWith('/')) {
                auto *drag = new QDrag(btn);
                auto *mime = new QMimeData();
                mime->setUrls({ QUrl::fromLocalFile(btn->property("fullPath").toString()) });
                mime->setText(btn->property("fullPath").toString());
                drag->setMimeData(mime);
                drag->setPixmap(QIcon::fromTheme("folder").pixmap(32, 32));
                btn->setDown(false);
                m_dragCrumb = nullptr;
                drag->exec(Qt::CopyAction | Qt::LinkAction, Qt::CopyAction);
                return true;
            }
            break;
        case QEvent::MouseButtonRelease:
            m_dragCrumb = nullptr;
            break;
        default: break;
        }
    }
    return QWidget::eventFilter(watched, event);
}

QSize BreadcrumbBar::sizeHint() const { return QSize(300, qMax(ThemeManager::px(38), fontMetrics().height() + 20)); }
QSize BreadcrumbBar::minimumSizeHint() const { return QSize(80, qMax(ThemeManager::px(28), fontMetrics().height() + 12)); }
