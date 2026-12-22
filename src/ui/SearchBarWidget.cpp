#include "SearchBarWidget.h"
#include "ThemeManager.h"
#include "UserEnvironment.h"
#include <QHBoxLayout>
#include <QActionGroup>
#include <QIcon>
#include <QMenu>
#include <QKeyEvent>
#include <QStyle>

// Search capsule: quiet at rest, accent-outlined while typing, live match pill, ".*" regex chip.
// One ✕ does both jobs: clears the text while there is any, closes the bar when empty.
SearchBarWidget::SearchBarWidget(QWidget *parent)
    : QWidget(parent)
{
    QHBoxLayout *layout = new QHBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    setObjectName("SearchBarWidget");
    m_frame = new QWidget(this);
    m_frame->setObjectName("SearchFrame");
    m_frame->setAttribute(Qt::WA_StyledBackground);
    layout->addWidget(m_frame, 0, Qt::AlignVCenter);
    QHBoxLayout *row = new QHBoxLayout(m_frame);
    row->setContentsMargins(12, 2, 8, 2);
    row->setSpacing(8);

    m_iconLabel = new QLabel(m_frame);
    m_iconLabel->setObjectName("SearchIcon");
    row->addWidget(m_iconLabel);

    m_lineEdit = new QLineEdit(m_frame);
    m_lineEdit->setObjectName("SearchEdit");
    m_lineEdit->setPlaceholderText(tr("Filter by name"));
    m_lineEdit->setFrame(false);
    row->addWidget(m_lineEdit, 1);

    m_matchCountLabel = new QLabel(m_frame);
    m_matchCountLabel->setObjectName("SearchCount");
    m_matchCountLabel->hide();
    row->addWidget(m_matchCountLabel);

    m_regexBtn = new QToolButton(m_frame);
    m_regexBtn->setObjectName("SearchChip");
    m_regexBtn->setText(".*");
    m_regexBtn->setToolTip(tr("Match as a regular expression"));
    m_regexBtn->setCheckable(true);
    m_regexBtn->setCursor(Qt::PointingHandCursor);
    m_regexBtn->setFocusPolicy(Qt::NoFocus);
    row->addWidget(m_regexBtn);

    m_filterBtn = new QToolButton(m_frame);
    m_filterBtn->setObjectName("SearchFilter");
    m_filterBtn->setToolTip(tr("Search options: contents, type, date and size"));
    m_filterBtn->setAccessibleName(m_filterBtn->toolTip());
    m_filterBtn->setCheckable(true);
    m_filterBtn->setCursor(Qt::PointingHandCursor);
    m_filterBtn->setFocusPolicy(Qt::NoFocus);
    m_filterMenu = new QMenu(this);
    buildFilterMenu();
    // A menu set on the button would add an arrow and take over its checked look.
    connect(m_filterBtn, &QToolButton::clicked, this, [this]() {
        m_filterBtn->setChecked(m_filter.isActive());
        m_filterMenu->popup(m_filterBtn->mapToGlobal(QPoint(0, m_filterBtn->height() + 4)));
    });
    row->addWidget(m_filterBtn);

    m_closeBtn = new QToolButton(m_frame);
    m_closeBtn->setObjectName("SearchClose");
    m_closeBtn->setCursor(Qt::PointingHandCursor);
    m_closeBtn->setFocusPolicy(Qt::NoFocus);
    row->addWidget(m_closeBtn);

    auto updateStyles = [this]() {
        const int h = qMax(ThemeManager::px(30), fontMetrics().height() + 12);
        m_frame->setFixedHeight(h);
        setStyleSheet(ThemeManager::css(QString(
            "#SearchFrame { background-color: %1; border: 1px solid %2; border-radius: %7px /*fixed*/; }"
            "#SearchFrame[active='true'] { border-color: %5; background-color: %8; }"
            "#SearchIcon { background: transparent; }"
            "#SearchEdit, #SearchEdit:focus { background: transparent; border: none; padding: 0; font-size: 13px; color: %3; selection-background-color: %5; selection-color: %9; }"
            "#SearchCount { background-color: %6; color: %5; border-radius: 8px; padding: 2px 8px; font-size: 11px; font-weight: 600; }"
            "#SearchCount[empty='true'] { background-color: transparent; color: %4; padding: 2px 2px; font-weight: 500; }"
            "#SearchChip { background: transparent; border: none; border-radius: 6px; padding: 2px 6px; font-family: monospace; font-size: 13px; font-weight: 600; color: %4; }"
            "#SearchChip:hover { background-color: %6; color: %3; }"
            "#SearchChip:checked { background-color: %6; color: %5; }"
            "#SearchClose { background: transparent; border: none; border-radius: 6px; padding: 2px; }"
            "#SearchClose:hover { background-color: %6; }"
            "#SearchFilter { background: transparent; border: none; border-radius: 6px; padding: 3px; }"
            "#SearchFilter:hover { background-color: %6; }"
            "#SearchFilter:checked { background-color: %6; }"
        ).arg(ThemeManager::BG_BASE, ThemeManager::BORDER, ThemeManager::TEXT_PRIMARY, ThemeManager::TEXT_SECONDARY,
              ThemeManager::ACCENT, ThemeManager::ACCENT_SOFT, QString::number(h / 2), ThemeManager::BG_SURFACE,
              ThemeManager::ON_ACCENT)));
        m_closeBtn->setIcon(ThemeManager::glyph("window-close", "dialog-close"));
        m_closeBtn->setIconSize(QSize(14, 14));
        m_filterBtn->setIcon(ThemeManager::glyph("view-filter", "filter"));
        m_filterBtn->setIconSize(QSize(14, 14));
        refreshLook();
    };
    updateStyles();
    connect(&ThemeManager::instance(), &ThemeManager::themeChanged, this, updateStyles);

    connect(m_lineEdit, &QLineEdit::textChanged, this, &SearchBarWidget::onTextChanged);
    connect(m_lineEdit, &QLineEdit::returnPressed, this, [this]() { emit searchSubmitted(m_lineEdit->text().trimmed()); });
    connect(m_regexBtn, &QToolButton::toggled, this, &SearchBarWidget::onRegexToggled);
    connect(m_closeBtn, &QToolButton::clicked, this, &SearchBarWidget::onCloseClicked);
    m_lineEdit->installEventFilter(this);
}

void SearchBarWidget::buildFilterMenu() {
    m_filterMenu->clear();
    auto addTitle = [this](const QString &title) {     // a styled menu leaves out the text of addSection()
        if (!m_filterMenu->isEmpty()) m_filterMenu->addSeparator();
        m_filterMenu->addAction(title)->setEnabled(false);
    };
    auto group = [this, addTitle](const QString &title, const QList<QPair<QString, std::function<void()>>> &choices, int current) {
        addTitle(title);
        auto *exclusive = new QActionGroup(m_filterMenu);
        for (int i = 0; i < choices.size(); ++i) {
            QAction *a = m_filterMenu->addAction(choices[i].first);
            a->setCheckable(true);
            a->setChecked(i == current);
            exclusive->addAction(a);
            connect(a, &QAction::triggered, this, [this, pick = choices[i].second]() { pick(); filterChanged(); });
        }
    };
    group(tr("Look in"), { { tr("File Names"), [this]() { m_filter.contents = false; } },
                           { tr("Text Inside Files"), [this]() { m_filter.contents = true; } } }, m_filter.contents);

    auto sub = [this](const QString &title, const QList<QPair<QString, std::function<void()>>> &choices, int current) {
        QMenu *menu = m_filterMenu->addMenu(current > 0 ? QString("%1: %2").arg(title, choices[current].first) : title);
        auto *exclusive = new QActionGroup(menu);
        for (int i = 0; i < choices.size(); ++i) {
            QAction *a = menu->addAction(choices[i].first);
            a->setCheckable(true);
            a->setChecked(i == current);
            exclusive->addAction(a);
            connect(a, &QAction::triggered, this, [this, pick = choices[i].second]() { pick(); filterChanged(); });
        }
    };
    addTitle(tr("Only"));

    QList<QPair<QString, std::function<void()>>> types { { tr("Any Type"), [this]() { m_filter.category = -1; } } };
    int at = 0;
    for (const auto &[label, category] : { std::pair { tr("Folders"), FileCategory::Folder }, { tr("Documents"), FileCategory::Document },
             { tr("Images"), FileCategory::Image }, { tr("Audio"), FileCategory::Audio }, { tr("Videos"), FileCategory::Video },
             { tr("Archives"), FileCategory::Archive }, { tr("Code"), FileCategory::Code }, { tr("Programs"), FileCategory::Program } }) {
        if (m_filter.category == int(category)) at = types.size();
        types.append({ label, [this, c = int(category)]() { m_filter.category = c; } });
    }
    sub(tr("Type"), types, at);

    QList<QPair<QString, std::function<void()>>> dates;
    at = 0;
    for (const auto &[label, days] : { std::pair { tr("Any Time"), 0 }, { tr("Today"), 1 }, { tr("Last 7 Days"), 7 }, { tr("Last 30 Days"), 30 }, { tr("Last 365 Days"), 365 } }) {
        if (m_filter.days == days) at = dates.size();
        dates.append({ label, [this, d = days]() { m_filter.days = d; } });
    }
    sub(tr("Modified"), dates, at);

    constexpr qint64 MB = 1024 * 1024;
    QList<QPair<QString, std::function<void()>>> sizes;
    at = 0;
    struct Range { QString label; qint64 min, max; };
    for (const Range &range : { Range { tr("Any Size"), 0, 0 }, { tr("Under 1 MB"), 0, MB }, { tr("1 to 100 MB"), MB, 100 * MB },
                                { tr("Over 100 MB"), 100 * MB, 0 }, { tr("Over 1 GB"), 1024 * MB, 0 } }) {
        if (m_filter.minSize == range.min && m_filter.maxSize == range.max) at = sizes.size();
        sizes.append({ range.label, [this, range]() { m_filter.minSize = range.min; m_filter.maxSize = range.max; } });
    }
    sub(tr("Size"), sizes, at);

    if (!m_filter.isActive()) return;
    m_filterMenu->addSeparator();
    connect(m_filterMenu->addAction(tr("Clear Options")), &QAction::triggered, this, [this]() { m_filter = {}; filterChanged(); });
}

void SearchBarWidget::filterChanged() {
    m_filterBtn->setChecked(m_filter.isActive());
    m_lineEdit->setPlaceholderText(m_filter.contents ? tr("Text to look for inside files") : tr("Filter by name"));
    QMetaObject::invokeMethod(this, &SearchBarWidget::buildFilterMenu, Qt::QueuedConnection);   // not while one of its actions is running
    m_lineEdit->setFocus();
    refreshLook();
    emit searchChanged(m_lineEdit->text(), m_regexBtn->isChecked());
}

void SearchBarWidget::clearFilter() {
    if (!m_filter.isActive()) return;
    m_filter = {};
    m_filterBtn->setChecked(false);
    m_lineEdit->setPlaceholderText(tr("Filter by name"));
    QMetaObject::invokeMethod(this, &SearchBarWidget::buildFilterMenu, Qt::QueuedConnection);
}

void SearchBarWidget::setBusy(bool busy) {
    m_busy = busy;
    if (!isActive()) return;
    if (busy && m_countText.isEmpty()) m_matchCountLabel->setText(tr("Searching…"));
    else m_matchCountLabel->setText(m_countText + (busy ? "…" : ""));
    m_matchCountLabel->setVisible(busy || !m_countText.isEmpty());
}

// Focus ring, icon tint and the ✕ meaning all follow the current state.
void SearchBarWidget::refreshLook() {
    const bool focused = m_lineEdit->hasFocus();
    const bool hasText = !m_lineEdit->text().isEmpty();
    m_frame->setProperty("active", focused);
    m_frame->style()->unpolish(m_frame);
    m_frame->style()->polish(m_frame);
    m_iconLabel->setPixmap(ThemeManager::tintedIcon("edit-find", "system-search", QColor(focused || hasText ? ThemeManager::ACCENT : ThemeManager::TEXT_MUTED)));
    m_closeBtn->setToolTip(hasText ? tr("Clear") : tr("Close search (Esc)"));
}

void SearchBarWidget::activate() {
    show();
    m_lineEdit->setFocus();
    m_lineEdit->selectAll();
    refreshLook();
}

void SearchBarWidget::deactivate() {
    clearFilter();
    m_busy = false;
    m_countText.clear();
    m_lineEdit->clear();
    m_matchCountLabel->hide();
    refreshLook();
}

void SearchBarWidget::restore(const QString &text, bool isRegex, const SearchFilter &filter) {
    const QSignalBlocker quietText(m_lineEdit), quietButton(m_regexBtn);
    m_lineEdit->setText(text);
    m_regexBtn->setChecked(isRegex);
    m_filter = filter;
    m_filterBtn->setChecked(filter.isActive());
    m_lineEdit->setPlaceholderText(filter.contents ? tr("Text to look for inside files") : tr("Filter by name"));
    buildFilterMenu();
    m_countText.clear();
    m_matchCountLabel->hide();
    refreshLook();
}

bool SearchBarWidget::isActive() const {
    return isVisible() && (!m_lineEdit->text().isEmpty() || m_filter.narrows());
}

void SearchBarWidget::updateMatchCount(int matchCount, int totalCount) {
    if (m_lineEdit->text().isEmpty() && !m_filter.narrows()) { m_countText.clear(); m_matchCountLabel->hide(); return; }
    QString text;
    if (matchCount == 0) text = m_busy ? tr("Searching") : tr("No matches");
    else if (matchCount == totalCount) text = matchCount == 1 ? tr("1 match") : tr("%1 matches").arg(matchCount);   // deep search: hits only
    else text = QString("%1 / %2").arg(matchCount).arg(totalCount);
    m_countText = text;
    m_matchCountLabel->setText(text + (m_busy ? "…" : ""));
    m_matchCountLabel->setToolTip(tr("%1 of %2 items match").arg(matchCount).arg(totalCount));
    m_matchCountLabel->setProperty("empty", matchCount == 0);
    m_matchCountLabel->style()->unpolish(m_matchCountLabel);
    m_matchCountLabel->style()->polish(m_matchCountLabel);
    m_matchCountLabel->show();
}

void SearchBarWidget::onTextChanged(const QString &text) {
    // "/", "~", "./" or a pasted file:// URL is a location, not a name to filter by:
    // hand it to the location editor instead of reporting "No matches".
    if (!m_filter.contents && UserEnvironment::looksLikePath(text)) {
        const QString location = text.trimmed();
        deactivate();
        emit searchClosed();
        emit locationTyped(location);
        return;
    }
    if (text.isEmpty()) m_matchCountLabel->hide();
    refreshLook();
    emit searchChanged(text, m_regexBtn->isChecked());
}

void SearchBarWidget::onRegexToggled(bool checked) {
    emit searchChanged(m_lineEdit->text(), checked);
}

void SearchBarWidget::onCloseClicked() {
    if (!m_lineEdit->text().isEmpty()) { m_lineEdit->clear(); m_lineEdit->setFocus(); return; }
    deactivate();
    emit searchClosed();
}

bool SearchBarWidget::eventFilter(QObject *watched, QEvent *event) {
    if (watched == m_lineEdit) {
        if (event->type() == QEvent::KeyPress && static_cast<QKeyEvent*>(event)->key() == Qt::Key_Escape) {
            deactivate();
            emit searchClosed();
            return true;
        }
        if (event->type() == QEvent::FocusIn || event->type() == QEvent::FocusOut) refreshLook();
    }
    return QWidget::eventFilter(watched, event);
}

QSize SearchBarWidget::sizeHint() const { return QSize(300, qMax(ThemeManager::px(38), fontMetrics().height() + 20)); }
QSize SearchBarWidget::minimumSizeHint() const { return QSize(80, qMax(ThemeManager::px(28), fontMetrics().height() + 12)); }
