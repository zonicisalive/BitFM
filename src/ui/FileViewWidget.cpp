#include "FileViewWidget.h"
#include "ActionRegistry.h"
#include <QCoreApplication>
#include <utility>
#include "ThemeManager.h"
#include "TagManager.h"
#include "GitStatusProvider.h"
#include "BatchRenameDialog.h"
#include "FilePropertiesDialog.h"
#include "AboutDialog.h"
#include "AppSettings.h"
#include "OpenWithDialog.h"
#include "AppLauncher.h"
#include "FilePickerDialog.h"
#include <QVBoxLayout>
#include <QHeaderView>
#include <QDesktopServices>
#include <QUrl>
#include <QFileInfo>
#include <QDir>
#include <QTextEdit>
#include <QInputDialog>
#include <QMessageBox>
#include <QProcess>
#include <QClipboard>
#include <QGuiApplication>
#include <QMimeData>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QPainter>
#include <QPainterPath>
#include <QMouseEvent>
#include <QShortcut>
#include <QBuffer>
#include <QImage>
#include "Archive.h"
#include "CustomActions.h"
#include "UserEnvironment.h"
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QLineEdit>
#include <QPushButton>
#include <QTemporaryDir>
#include <QTimer>
#include <QScrollBar>
#include <QScopeGuard>
#include <QRegularExpression>

// Type, size and date lines: the theme's own text colour, quieter than the name.
static QColor secondaryText(bool selected, qreal strength) {
    QColor c(selected ? ThemeManager::ON_SELECTION : ThemeManager::TEXT_SECONDARY);
    c.setAlphaF(strength);
    return c;
}

// Renaming happens in the item itself. Each view only has to say where its name is drawn.
class FileItemDelegate : public QStyledItemDelegate {
public:
    FileItemDelegate(FileViewWidget *fileView, QObject *parent) : QStyledItemDelegate(parent), m_fileView(fileView) {}

    QWidget *createEditor(QWidget *parent, const QStyleOptionViewItem &, const QModelIndex &index) const override {
        auto *edit = new QLineEdit(parent);
        edit->setObjectName("RenameEdit");
        edit->setAccessibleName(QObject::tr("New name"));
        edit->setStyleSheet(QString("QLineEdit { background: %1; color: %2; border: 1px solid %3; border-radius: 4px; padding: 0 4px; }")
            .arg(ThemeManager::BG_BASE, ThemeManager::TEXT_PRIMARY, ThemeManager::ACCENT));
        const QString name = index.data(Qt::EditRole).toString();
        edit->setText(name);
        // Typing replaces the name and keeps the extension.
        const int dot = index.data(FileSystemModel::IsDirectoryRole).toBool() ? -1 : name.lastIndexOf('.');
        QTimer::singleShot(0, edit, [edit, end = dot > 0 ? dot : int(name.size())]() { edit->setSelection(0, end); });   // after the view's selectAll()
        FileViewWidget *view = m_fileView;
        view->setRenaming(true);
        // When the whole window goes, the view may be half gone too by the time its editor is.
        QObject::connect(edit, &QObject::destroyed, view, [guard = static_cast<QObject*>(view)]() {
            if (auto *whole = qobject_cast<FileViewWidget*>(guard)) whole->setRenaming(false);
        });
        return edit;
    }
    void setEditorData(QWidget *, const QModelIndex &) const override {}   // filled once above: an update must not undo typing
    void setModelData(QWidget *editor, QAbstractItemModel *, const QModelIndex &index) const override {
        const QString path = index.data(FileSystemModel::PathRole).toString(), name = static_cast<QLineEdit*>(editor)->text();
        FileViewWidget *view = m_fileView;
        QTimer::singleShot(0, view, [view, path, name]() { view->commitRename(path, name); });   // once the editor is gone
    }
    void updateEditorGeometry(QWidget *editor, const QStyleOptionViewItem &option, const QModelIndex &index) const override {
        editor->setGeometry(editorRect(option, index, editor->sizeHint().height()));
    }

protected:
    virtual QRect editorRect(const QStyleOptionViewItem &option, const QModelIndex &index, int height) const = 0;
    FileViewWidget *m_fileView;
};

class FileRowDelegate : public FileItemDelegate {
public:
    explicit FileRowDelegate(QTableView *tableView, FileViewWidget *fileView, QObject *parent = nullptr)
        : FileItemDelegate(fileView, parent), m_tableView(tableView) {}

    static int titleHeight() { return ThemeManager::px(30); }
    static constexpr int kIndent = 18, kChevron = 16;

    // The row without the group title some rows carry on top.
    static QRect rowRect(QRect rect, const QModelIndex &index) {
        if (!index.siblingAtColumn(0).data(FileSystemModel::GroupTitleRole).toString().isEmpty()) rect.setTop(rect.top() + titleHeight());
        return rect;
    }
    static QRect chevronRect(const QRect &cell, const QModelIndex &index) {
        const QRect r = rowRect(cell, index);
        return QRect(r.left() + 8 + index.data(FileSystemModel::DepthRole).toInt() * kIndent, r.top(), kChevron, r.height());
    }

    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override {
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing, true);

        QString filePath = index.data(FileSystemModel::PathRole).toString();
        bool isCut = m_fileView && m_fileView->isPathCut(filePath);
        if (isCut) {
            painter->setOpacity(0.42);
        }

        bool isSelected = option.state & QStyle::State_Selected;
        bool isHovered = (index.row() == m_hoveredRow);

        const QRect rect = rowRect(option.rect, index);
        if (index.column() == 0 && rect.top() != option.rect.top()) {
            QFont f = painter->font();
            f.setBold(true);
            painter->setFont(f);
            painter->setPen(QColor(ThemeManager::ACCENT));
            painter->drawText(QRect(option.rect.left() + 14, option.rect.top(), option.rect.width() - 20, titleHeight() - 4),
                              Qt::AlignLeft | Qt::AlignBottom, index.data(FileSystemModel::GroupTitleRole).toString());
            painter->setFont(option.font);
        }

        // Background color determination
        QColor bgColor;
        if (isSelected) {
            bgColor = ThemeManager::toColor(ThemeManager::BG_SELECTION);
        } else if (isHovered) {
            bgColor = ThemeManager::toColor(ThemeManager::BG_HOVER);
        }

        if (bgColor.isValid()) {
            // Each cell draws its slice of one rounded bar: inner ends run past the cell and are clipped.
            const bool first = index.column() == 0, last = index.column() == index.model()->columnCount() - 1;
            QPainterPath path;
            path.addRoundedRect(rect.adjusted(first ? 6 : -20, 2, last ? -6 : 20, -2), ThemeManager::radius(), ThemeManager::radius());
            painter->save();
            painter->setClipRect(rect);
            painter->fillPath(path, bgColor);
            painter->restore();
        }

        // Paint column content with persistent fixed geometry
        if (index.column() == FileSystemModel::ColName) {
            // 1. Icon box follows the view's icon size (zoom), centred vertically
            const int iconPx = option.decorationSize.isValid() ? option.decorationSize.width() : 20;
            const QRect chevron = chevronRect(option.rect, index);
            if (index.data(FileSystemModel::ExpandableRole).toBool()) {
                QPen pen(QColor(ThemeManager::TEXT_SECONDARY), 1.6);
                pen.setCapStyle(Qt::RoundCap);
                painter->setPen(pen);
                const QPointF c = QRectF(chevron).center();
                if (index.data(FileSystemModel::ExpandedRole).toBool()) painter->drawPolyline(QPolygonF({ c + QPointF(-3.5, -1.5), c + QPointF(0, 2), c + QPointF(3.5, -1.5) }));
                else painter->drawPolyline(QPolygonF({ c + QPointF(-1.5, -3.5), c + QPointF(2, 0), c + QPointF(-1.5, 3.5) }));
            }
            QRect iconBox(chevron.right() + 3, rect.center().y() - iconPx / 2, iconPx, iconPx);
            QIcon icon = qvariant_cast<QIcon>(index.data(Qt::DecorationRole));
            if (!icon.isNull()) {
                icon.paint(painter, iconBox, Qt::AlignCenter);
            }

            // 2. The name
            QString text = index.data(Qt::DisplayRole).toString();
            int rightMargin = 14;

            QString filePath = index.data(FileSystemModel::PathRole).toString();
            QColor tagColor = TagManager::instance().getTagColor(filePath);
            GitFileState state = GitStatusProvider::instance().getFileState(filePath);

            if (tagColor.isValid()) rightMargin += 16;
            if (state != GitFileState::None) rightMargin += 20;

            int textLeft = iconBox.right() + 9;
            int textWidth = qMax(10, rect.right() - textLeft - rightMargin);
            QRect textRect(textLeft, rect.top(), textWidth, rect.height());

            painter->setPen(isSelected ? QColor(ThemeManager::ON_SELECTION) : QColor(ThemeManager::TEXT_PRIMARY));
            QString elided = painter->fontMetrics().elidedText(text, Qt::ElideMiddle, textWidth);
            painter->drawText(textRect, Qt::AlignLeft | Qt::AlignVCenter, elided);

            // 3. Color Tag Dot
            if (tagColor.isValid()) {
                painter->setBrush(tagColor);
                painter->setPen(Qt::NoPen);
                painter->drawEllipse(QPoint(rect.right() - 14, rect.center().y()), 4, 4);
            }

            // 4. Git Status Badge
            if (state != GitFileState::None) {
                QString badgeText;
                QColor badgeColor;
                if (state == GitFileState::Modified) {
                    badgeText = "M";
                    badgeColor = QColor(ThemeManager::ink("#f9e2af")); // yellow
                } else if (state == GitFileState::Untracked) {
                    badgeText = "?";
                    badgeColor = QColor(ThemeManager::ink("#a6e3a1")); // green
                } else if (state == GitFileState::Staged) {
                    badgeText = "A";
                    badgeColor = QColor(ThemeManager::ink("#89b4fa")); // blue
                }

                if (!badgeText.isEmpty()) {
                    int offset = tagColor.isValid() ? 28 : 14;
                    QRect badgeRect(rect.right() - offset - 10, rect.center().y() - 7, 14, 14);
                    painter->setBrush(ThemeManager::toColor(ThemeManager::BG_SURFACE));
                    painter->setPen(QPen(badgeColor, 1));
                    painter->drawRoundedRect(badgeRect, 4, 4);

                    painter->setPen(badgeColor);
                    QFont bf = painter->font();
                    bf.setBold(true);
                    bf.setPointSize(8);
                    painter->setFont(bf);
                    painter->drawText(badgeRect, Qt::AlignCenter, badgeText);
                }
            }
        } else {
            // Other columns: Size, Type, Date Modified, Permissions
            QString text = index.data(Qt::DisplayRole).toString();
            int align = index.data(Qt::TextAlignmentRole).toInt();
            if (align == 0) align = Qt::AlignLeft | Qt::AlignVCenter;

            QRect textRect = rect.adjusted(10, 0, -10, 0);
            painter->setPen(secondaryText(isSelected, 0.78));
            painter->drawText(textRect, align, text);
        }

        painter->restore();
    }

    void setHoveredRow(int row) {
        if (m_hoveredRow != row) {
            m_hoveredRow = row;
            m_tableView->viewport()->update();
        }
    }

    int hoveredRow() const { return m_hoveredRow; }

protected:
    QRect editorRect(const QStyleOptionViewItem &option, const QModelIndex &index, int height) const override {
        const QRect row = rowRect(option.rect, index);
        const int left = chevronRect(option.rect, index).right() + 3 + option.decorationSize.width() + 4;
        const int h = qMin(height, row.height() - 4);
        return QRect(left, row.center().y() - h / 2, qMax(80, row.right() - left - 6), h);
    }

private:
    QTableView *m_tableView;
    int m_hoveredRow = -1;
};

static QString formatRelativeDate(const QDateTime &dt) {
    if (!dt.isValid()) return QString();
    QDateTime now = QDateTime::currentDateTime();
    qint64 secs = dt.secsTo(now);
    if (secs < 0) return dt.toString("yyyy-MM-dd");
    if (secs < 60) return QObject::tr("Just now");
    if (secs < 3600) return QObject::tr("%1 mins ago").arg(secs / 60);

    QDate fileDate = dt.date();
    QDate today = now.date();
    if (fileDate == today) {
        return QObject::tr("Today, %1").arg(dt.toString("h:mm AP"));
    }
    if (fileDate == today.addDays(-1)) {
        return QObject::tr("Yesterday, %1").arg(dt.toString("h:mm AP"));
    }
    if (fileDate > today.addDays(-7)) {
        return QObject::tr("%1 days ago").arg(fileDate.daysTo(today));
    }
    if (fileDate > today.addDays(-30)) {
        int weeks = fileDate.daysTo(today) / 7;
        return weeks <= 1 ? QObject::tr("Last week") : QObject::tr("%1 weeks ago").arg(weeks);
    }
    if (fileDate > today.addDays(-365)) {
        int months = fileDate.daysTo(today) / 30;
        return months <= 1 ? QObject::tr("Last month") : QObject::tr("%1 months ago").arg(months);
    }
    int years = fileDate.daysTo(today) / 365;
    return years <= 1 ? QObject::tr("Last year") : QObject::tr("%1 years ago").arg(years);
}

class FileGridDelegate : public FileItemDelegate {
public:
    explicit FileGridDelegate(FileViewWidget *fileView, QObject *parent = nullptr)
        : FileItemDelegate(fileView, parent) {}

    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override {
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing, true);
        painter->setRenderHint(QPainter::TextAntialiasing, true);

        QString filePath = index.data(FileSystemModel::PathRole).toString();
        bool isCut = m_fileView && m_fileView->isPathCut(filePath);
        if (isCut) {
            painter->setOpacity(0.42);
        }

        bool isSelected = option.state & QStyle::State_Selected;
        bool isHovered  = option.state & QStyle::State_MouseOver;

        QRect cell = option.rect;
        QRect card = cell.adjusted(3, 3, -3, -3);   // 3px inset for the rounded card

        // Background hover/selection card
        if (isSelected || isHovered) {
            QColor bg = isSelected ? ThemeManager::toColor(ThemeManager::BG_SELECTION) : ThemeManager::toColor(ThemeManager::BG_HOVER);
            QPainterPath path;
            path.addRoundedRect(card, ThemeManager::radius(), ThemeManager::radius());
            painter->fillPath(path, bg);
            if (isSelected) {
                painter->strokePath(path, QPen(QColor(ThemeManager::ACCENT), 1.2));
            }
        }

        // Icon — centered horizontally, 6px from top of card
        QSize iconSize = option.decorationSize;
        if (!iconSize.isValid() || iconSize.width() < 24) iconSize = QSize(60, 60);

        QIcon icon = qvariant_cast<QIcon>(index.data(Qt::DecorationRole));
        int iconX = card.left() + (card.width() - iconSize.width()) / 2;
        int iconY = card.top() + 6;
        QRect iconRect(iconX, iconY, iconSize.width(), iconSize.height());
        if (!icon.isNull()) {
            icon.paint(painter, iconRect, Qt::AlignCenter);
        }

        // Symlink badge
        bool isSymlink = index.data(FileSystemModel::IsSymlinkRole).toBool();
        if (isSymlink) {
            QRect badgeRect(iconRect.right() - 12, iconRect.top() - 2, 14, 14);
            painter->setBrush(QColor(20, 20, 25, 210));
            painter->setPen(QPen(QColor(255,255,255,90), 1));
            painter->drawRoundedRect(badgeRect, 3, 3);
            painter->setPen(QColor("#ffffff"));
            QFont bf = painter->font(); bf.setBold(false); bf.setPointSize(8);
            painter->setFont(bf);
            painter->drawText(badgeRect, Qt::AlignCenter, "↗");
        }

        // Color tag dot
        QColor tagColor = TagManager::instance().getTagColor(filePath);
        if (tagColor.isValid()) {
            painter->setBrush(tagColor);
            painter->setPen(Qt::NoPen);
            painter->drawEllipse(QPoint(iconRect.left() + 4, iconRect.top() + 4), 4, 4);
        }

        // Text area below icon
        int textTop   = iconRect.bottom() + 5;
        int textLeft  = card.left() + 4;
        int textWidth = card.width() - 8;

        // Line 1: Filename
        QFont nameFont = painter->font();
        nameFont.setBold(false); nameFont.setPointSize(9);
        painter->setFont(nameFont);
        painter->setPen(isSelected ? QColor(ThemeManager::ON_SELECTION) : QColor(ThemeManager::TEXT_PRIMARY));
        QString name = index.data(Qt::DisplayRole).toString();
        int nameH = painter->fontMetrics().height();
        QRect nameRect(textLeft, textTop, textWidth, nameH);
        painter->drawText(nameRect, Qt::AlignHCenter | Qt::AlignTop,
                          painter->fontMetrics().elidedText(name, Qt::ElideMiddle, textWidth));

        // Line 2: Type
        int line2Top = nameRect.bottom() + 2;
        QFont subFont = painter->font(); subFont.setPointSize(8);
        painter->setFont(subFont);
        painter->setPen(secondaryText(isSelected, 0.78));
        bool isDir = index.data(FileSystemModel::IsDirectoryRole).toBool();
        QString typeStr = isSymlink ? (isDir ? QObject::tr("Link to Folder") : QObject::tr("Link to File"))
                        : (isDir ? QObject::tr("Folder")
                        : index.data(FileSystemModel::MimeCommentRole).toString());
        if (typeStr.isEmpty()) typeStr = QObject::tr("File");
        int subH = painter->fontMetrics().height();
        painter->drawText(QRect(textLeft, line2Top, textWidth, subH),
                          Qt::AlignHCenter | Qt::AlignTop,
                          painter->fontMetrics().elidedText(typeStr, Qt::ElideRight, textWidth));

        // Line 3: Date
        int line3Top = line2Top + subH + 1;
        QFont dateFont = painter->font(); dateFont.setPointSize(7);
        painter->setFont(dateFont);
        painter->setPen(secondaryText(isSelected, 0.62));
        QDateTime dt = index.data(FileSystemModel::LastModifiedRole).toDateTime();
        QString relDate = formatRelativeDate(dt);
        if (!relDate.isEmpty()) {
            int dateH = painter->fontMetrics().height();
            painter->drawText(QRect(textLeft, line3Top, textWidth, dateH),
                              Qt::AlignHCenter | Qt::AlignTop,
                              painter->fontMetrics().elidedText(relDate, Qt::ElideRight, textWidth));
        }

        painter->restore();
    }

    QSize sizeHint(const QStyleOptionViewItem &option, const QModelIndex &) const override {
        QSize iconSize = option.decorationSize;
        if (!iconSize.isValid() || iconSize.width() < 24) iconSize = QSize(60, 60);
        return QSize(iconSize.width() + ThemeManager::px(44), iconSize.height() + ThemeManager::px(70));
    }

protected:
    QRect editorRect(const QStyleOptionViewItem &option, const QModelIndex &, int height) const override {
        const int top = option.rect.top() + 9 + (option.decorationSize.width() < 24 ? 60 : option.decorationSize.height()) + 2;
        return QRect(option.rect.left() + 3, top, option.rect.width() - 6, qMin(height, 26));
    }
};

class FileCompactDelegate : public FileItemDelegate {
public:
    explicit FileCompactDelegate(FileViewWidget *fileView, QObject *parent = nullptr)
        : FileItemDelegate(fileView, parent) {}

    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override {
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing, true);
        painter->setRenderHint(QPainter::TextAntialiasing, true);

        QString filePath = index.data(FileSystemModel::PathRole).toString();
        bool isCut = m_fileView && m_fileView->isPathCut(filePath);
        if (isCut) {
            painter->setOpacity(0.42);
        }

        bool isSelected = option.state & QStyle::State_Selected;
        bool isHovered  = option.state & QStyle::State_MouseOver;

        QRect cell = option.rect;
        QRect card = cell.adjusted(2, 2, -2, -2);

        if (isSelected || isHovered) {
            QColor bg = isSelected ? ThemeManager::toColor(ThemeManager::BG_SELECTION) : ThemeManager::toColor(ThemeManager::BG_HOVER);
            QPainterPath path;
            path.addRoundedRect(card, ThemeManager::radius(), ThemeManager::radius());
            painter->fillPath(path, bg);
            if (isSelected) {
                painter->strokePath(path, QPen(QColor(ThemeManager::ACCENT), 1.0));
            }
        }

        // Scalable icon on left
        QSize iconSize = option.decorationSize;
        if (!iconSize.isValid() || iconSize.width() < 16) iconSize = QSize(22, 22);
        int iconW = iconSize.width();
        int iconH = iconSize.height();
        QRect iconRect(card.left() + 6, card.top() + (card.height() - iconH) / 2, iconW, iconH);
        QIcon icon = qvariant_cast<QIcon>(index.data(Qt::DecorationRole));
        if (!icon.isNull()) {
            icon.paint(painter, iconRect, Qt::AlignCenter);
        }

        // Symlink badge
        bool isSymlink = index.data(FileSystemModel::IsSymlinkRole).toBool();
        if (isSymlink) {
            int bSize = qBound(10, iconH / 2, 14);
            QRect badgeRect(iconRect.right() - bSize + 2, iconRect.top() - 1, bSize, bSize);
            painter->setBrush(QColor(20, 20, 25, 210));
            painter->setPen(QPen(QColor(255, 255, 255, 90), 1));
            painter->drawRoundedRect(badgeRect, 2, 2);
            painter->setPen(QColor("#ffffff"));
            QFont bf = painter->font(); bf.setBold(false); bf.setPointSize(qMax(6, bSize - 4));
            painter->setFont(bf);
            painter->drawText(badgeRect, Qt::AlignCenter, "↗");
        }

        // Color tag dot
        QColor tagColor = TagManager::instance().getTagColor(filePath);
        if (tagColor.isValid()) {
            painter->setBrush(tagColor);
            painter->setPen(Qt::NoPen);
            painter->drawEllipse(QPoint(iconRect.left() + 2, iconRect.top() + 2), 3, 3);
        }

        // Filename text on right of icon
        int textLeft = iconRect.right() + 8;
        int textWidth = card.right() - textLeft - 6;
        QRect textRect(textLeft, card.top(), textWidth, card.height());

        QFont nameFont = painter->font();
        nameFont.setBold(false);
        int ptSize = (iconH >= 36) ? 10 : ((iconH <= 18) ? 8 : 9);
        nameFont.setPointSize(ptSize);
        painter->setFont(nameFont);
        painter->setPen(isSelected ? QColor(ThemeManager::ON_SELECTION) : QColor(ThemeManager::TEXT_PRIMARY));

        QString name = index.data(Qt::DisplayRole).toString();
        painter->drawText(textRect, Qt::AlignLeft | Qt::AlignVCenter,
                          painter->fontMetrics().elidedText(name, Qt::ElideMiddle, textWidth));

        painter->restore();
    }

    QSize sizeHint(const QStyleOptionViewItem &option, const QModelIndex &) const override {
        int h = option.decorationSize.isValid() ? option.decorationSize.height() + ThemeManager::px(10) : ThemeManager::px(32);
        return QSize(220, h);
    }

protected:
    QRect editorRect(const QStyleOptionViewItem &option, const QModelIndex &, int height) const override {
        const int left = option.rect.left() + 8 + option.decorationSize.width() + 4, h = qMin(height, option.rect.height() - 4);
        return QRect(left, option.rect.center().y() - h / 2, option.rect.right() - left - 4, h);
    }
};

// A separate window, rather than a tab handed to the instance already running.
static void openInNewWindow(const QString &path) {
    QProcess::startDetached(QCoreApplication::applicationFilePath(), { "--new-window", path });
}

// Defined below; the context menu needs it before its definition.
static QString askName(QWidget *parent, const QString &title, const QString &label, const QString &value, bool *ok);

FileViewWidget::FileViewWidget(FileSystemModel *model, FileFilterProxyModel *proxyModel, QWidget *parent)
    : QWidget(parent), m_sourceModel(model), m_proxyModel(proxyModel)
{
    connect(QGuiApplication::clipboard(), &QClipboard::dataChanged, this, [this]() { m_cutKnown = false; updateViews(); });

    QVBoxLayout *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    m_stackedWidget = new QStackedWidget(this);
    setupTableView();
    setupListView();
    setupCompactView();

    auto updateStyles = [this]() {
        m_tableView->setStyleSheet(ThemeManager::css(QString(
            "QTableView {"
            "  background-color: %1;"
            "  border: none;"
            "  outline: 0;"
            "  padding: 0px;"
            "}"
            "QTableView::item {"
            "  height: %5px;"
            "  border: none;"
            "  padding: 0px;"
            "}"
            "QHeaderView::section {"
            "  background-color: %2;"
            "  color: %3;"
            "  border: none;"
            "  border-bottom: 1px solid %4;"
            "  padding: 6px 10px;"
            "  font-weight: 600;"
            "  font-size: 11px;"
            "}"
        ).arg("transparent", "transparent", ThemeManager::TEXT_MUTED, ThemeManager::BORDER).arg(ThemeManager::px(34))));

        m_listView->setStyleSheet(ThemeManager::css(QString(
            "QListView {"
            "  background-color: %1;"
            "  border: none;"
            "  outline: 0;"
            "  padding: 4px 6px;"
            "}"
            "QListView::item {"
            "  border-radius: 8px;"
            "  padding: 2px;"
            "  color: %2;"
            "}"
            "QListView::item:hover {"
            "  background-color: %3;"
            "}"
            "QListView::item:selected {"
            "  background-color: %4;"
            "  color: %5;"
            "}"
        ).arg("transparent", ThemeManager::TEXT_PRIMARY, ThemeManager::BG_HOVER, ThemeManager::BG_SELECTION, ThemeManager::ON_SELECTION)));

        m_compactView->setStyleSheet("QListView { background-color: transparent; }");    // the card's rounded corners show through

        m_tableView->viewport()->update();
        m_listView->viewport()->update();
    };

    updateStyles();
    connect(&ThemeManager::instance(), &ThemeManager::themeChanged, this, [this, updateStyles]() {
        updateStyles();
        applyZoom();
    });

    m_stackedWidget->addWidget(m_tableView);
    m_stackedWidget->addWidget(m_listView);
    layout->addWidget(m_stackedWidget);

    // Empty state overlay widget
    m_emptyStateWidget = new QWidget(this);
    m_emptyStateWidget->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    QVBoxLayout *emptyLayout = new QVBoxLayout(m_emptyStateWidget);
    emptyLayout->setAlignment(Qt::AlignCenter);
    emptyLayout->setSpacing(8);

    m_emptyStateIcon = new QLabel(m_emptyStateWidget);
    m_emptyStateIcon->setAlignment(Qt::AlignCenter);
    m_emptyStateIcon->setPixmap(QIcon::fromTheme("folder-open", QIcon::fromTheme("folder")).pixmap(48, 48));
    connect(&ThemeManager::instance(), &ThemeManager::iconThemeChanged, m_emptyStateIcon, [this]() {
        m_emptyStateIcon->setPixmap(QIcon::fromTheme("folder-open", QIcon::fromTheme("folder")).pixmap(48, 48));
    });

    m_emptyStateText = new QLabel(tr("This folder is empty"), m_emptyStateWidget);
    m_emptyStateText->setAlignment(Qt::AlignCenter);
    m_emptyStateText->setStyleSheet(ThemeManager::css("color: " + QString(ThemeManager::TEXT_MUTED) + "; font-size: 13px; font-weight: 500;"));

    emptyLayout->addWidget(m_emptyStateIcon);
    emptyLayout->addWidget(m_emptyStateText);
    m_emptyStateWidget->hide();

    connect(m_proxyModel, &QAbstractItemModel::rowsInserted, this, &FileViewWidget::updateEmptyState);
    connect(m_proxyModel, &QAbstractItemModel::rowsRemoved, this, &FileViewWidget::updateEmptyState);
    connect(m_proxyModel, &QAbstractItemModel::modelReset, this, &FileViewWidget::updateEmptyState);
    connect(m_proxyModel, &QAbstractItemModel::layoutChanged, this, &FileViewWidget::updateEmptyState);
    connect(m_sourceModel, &FileSystemModel::directoryLoaded, this, &FileViewWidget::updateEmptyState);
    connect(m_proxyModel, &QAbstractItemModel::modelAboutToBeReset, this, [this]() {
        if (QAbstractItemView *v = currentActiveView()) m_scrollBeforeReload = v->verticalScrollBar()->value();
    });
    connect(m_sourceModel, &FileSystemModel::directoryLoaded, this, &FileViewWidget::restoreAfterReload);
    connect(m_sourceModel, &FileSystemModel::directoryLoaded, this, [this](const QString &path) {
        if (m_selectAfterLoad.isEmpty()) return;
        // The watcher usually reloads once more right after a create or rename, which would wipe the
        // fresh selection, so stay armed for a moment and re-apply on every reload of that folder.
        if (m_selectArmed.hasExpired() || QFileInfo(m_selectAfterLoad.first()).absolutePath() != path) {
            m_selectAfterLoad.clear();
            return;
        }
        const QStringList paths = m_selectAfterLoad;
        QTimer::singleShot(0, this, [this, paths]() { selectFiles(paths); });   // after the reset unwinds
    });
    connect(m_sourceModel, &FileSystemModel::filesDropped, this, &FileViewWidget::handleDroppedFiles);

    // Spring-loaded folders: resting on a folder mid-drag opens it, as in Finder and Nautilus.
    m_springTimer.setSingleShot(true);
    m_springTimer.setInterval(900);
    connect(&m_springTimer, &QTimer::timeout, this, [this]() {
        if (!m_springPath.isEmpty()) emit openPathRequested(m_springPath);
    });

    connect(&TagManager::instance(), &TagManager::tagsChanged, this, [this]() {
        m_tableView->viewport()->update();
        m_listView->viewport()->update();
    });

    connect(&GitStatusProvider::instance(), &GitStatusProvider::statusUpdated, this, [this]() {
        m_tableView->viewport()->update();
        m_listView->viewport()->update();
    });

    m_tableView->setAccessibleName(tr("Files, list"));
    m_listView->setAccessibleName(tr("Files, icons"));
    m_compactView->setAccessibleName(tr("Files, compact list"));

    // The folder watcher does not cover search results, Recent and tags.
    connect(&JobQueue::instance(), &JobQueue::jobFinished, this, [this]() { if (isVisible()) m_sourceModel->refresh(); });

    connect(m_proxyModel, &QAbstractItemModel::modelReset, this, &FileViewWidget::updateGroupRows);
    connect(m_proxyModel, &QAbstractItemModel::layoutChanged, this, &FileViewWidget::updateGroupRows);
    connect(m_proxyModel, &QAbstractItemModel::rowsInserted, this, &FileViewWidget::updateGroupRows);
    connect(m_proxyModel, &QAbstractItemModel::rowsRemoved, this, &FileViewWidget::updateGroupRows);
    connect(&AppSettings::instance(), &AppSettings::optionChanged, this, [this](const QString &key) {
        if (key == "view/folderSizes") syncListFeatures();
    });
    syncListFeatures();

    m_currentGridSize = qBound(24, AppSettings::instance().zoomLevel(), 192);
    applyZoom();
    connect(&AppSettings::instance(), &AppSettings::zoomLevelChanged, this, [this](int level) {
        if (m_currentGridSize != level) {
            setGridIconSize(level);
        }
    });
}

bool FileViewWidget::hasClipboardFiles() const {
    const QMimeData *mime = QGuiApplication::clipboard()->mimeData();
    if (mime) {
        if (mime->hasUrls()) {
            for (const QUrl &u : mime->urls()) {
                if (u.isLocalFile()) return true;
            }
        }
        if (mime->hasFormat("x-special/nautilus-clipboard") ||
            mime->hasFormat("x-special/gnome-copied-files") ||
            mime->hasFormat("application/x-kde-cutselection")) {
            return true;
        }
        if (mime->hasText()) {
            QStringList lines = mime->text().split('\n', Qt::SkipEmptyParts);
            for (const QString &l : lines) {
                QString trimmed = l.trimmed();
                if (trimmed.startsWith("file://") || (trimmed.startsWith('/') && QFile::exists(trimmed))) return true;
            }
        }
    }
    return false;
}

QStringList FileViewWidget::getClipboardPaths(bool *outIsCut) const {
    QStringList paths;
    bool isCut = false;

    const QMimeData *mime = QGuiApplication::clipboard()->mimeData();
    if (mime) {
        if (mime->hasFormat("x-special/nautilus-clipboard")) {
            QByteArray data = mime->data("x-special/nautilus-clipboard");
            QString str = QString::fromUtf8(data);
            QStringList lines = str.split('\n', Qt::SkipEmptyParts);
            if (!lines.isEmpty()) {
                if (lines.first().trimmed().toLower() == "cut") isCut = true;
                for (int i = 1; i < lines.size(); ++i) {
                    QUrl u(lines[i].trimmed());
                    if (u.isLocalFile()) paths.append(u.toLocalFile());
                }
            }
        } else if (mime->hasFormat("x-special/gnome-copied-files")) {
            QByteArray data = mime->data("x-special/gnome-copied-files");
            QString str = QString::fromUtf8(data);
            QStringList lines = str.split('\n', Qt::SkipEmptyParts);
            if (!lines.isEmpty()) {
                if (lines.first().trimmed().toLower() == "cut") isCut = true;
                for (int i = 1; i < lines.size(); ++i) {
                    QUrl u(lines[i].trimmed());
                    if (u.isLocalFile()) paths.append(u.toLocalFile());
                }
            }
        } else if (mime->hasFormat("application/x-kde-cutselection")) {
            if (mime->data("application/x-kde-cutselection") == "1") isCut = true;
        }

        if (paths.isEmpty() && mime->hasUrls()) {
            for (const QUrl &u : mime->urls()) {
                if (u.isLocalFile()) paths.append(u.toLocalFile());
            }
        }

        if (paths.isEmpty() && mime->hasText()) {
            QStringList lines = mime->text().split('\n', Qt::SkipEmptyParts);
            for (const QString &line : lines) {
                QString trimmed = line.trimmed();
                if (trimmed.startsWith("file://")) {
                    QUrl u(trimmed);
                    if (u.isLocalFile()) paths.append(u.toLocalFile());
                } else if (trimmed.startsWith('/') && QFile::exists(trimmed)) {
                    paths.append(trimmed);
                }
            }
        }
    }

    if (outIsCut) *outIsCut = isCut;
    return paths;
}

bool FileViewWidget::isPathCut(const QString &path) const {
    if (path.isEmpty()) return false;
    if (!m_cutKnown) {            // asked for every cell painted, so the clipboard is read once
        m_cutKnown = true;
        bool isCut = false;
        const QStringList clip = getClipboardPaths(&isCut);
        m_cutPaths.clear();
        if (isCut) for (const QString &p : clip) m_cutPaths << QDir::cleanPath(p);
    }
    return !m_cutPaths.isEmpty() && m_cutPaths.contains(QDir::cleanPath(path));
}

void FileViewWidget::sortBy(int col, Qt::SortOrder order) {
    const QSignalBlocker quiet(m_tableView->horizontalHeader());     // it would write the column with the old order
    m_tableView->horizontalHeader()->setSortIndicator(col, order);
    m_proxyModel->sort(col, order);
    m_tableView->horizontalHeader()->viewport()->update();
}

void FileViewWidget::updateViews() {
    if (m_tableView && m_tableView->viewport()) m_tableView->viewport()->update();
    if (m_listView && m_listView->viewport()) m_listView->viewport()->update();
    if (m_compactView && m_compactView->viewport()) m_compactView->viewport()->update();
}

// Right-click the header to pick columns; Name always stays, since hiding it empties the view.
void FileViewWidget::showColumnMenu(const QPoint &pos) {
    QHeaderView *header = m_tableView->horizontalHeader();
    QMenu menu(this);
    menu.addAction(tr("Columns"))->setEnabled(false);
    menu.addSeparator();
    for (int col = 0; col < m_proxyModel->columnCount(); ++col) {
        QAction *act = menu.addAction(m_proxyModel->headerData(col, Qt::Horizontal).toString());
        act->setCheckable(true);
        act->setChecked(!header->isSectionHidden(col));
        act->setEnabled(col != FileSystemModel::ColName);
        connect(act, &QAction::toggled, this, [this, header, col](bool on) {
            header->setSectionHidden(col, !on);
            AppSettings::instance().setHeaderState(header->saveState());
            fitNameColumn();
        });
    }
    menu.addSeparator();
    connect(menu.addAction(tr("Reset Columns")), &QAction::triggered, this, [this, header]() {
        for (int col = 0; col < m_proxyModel->columnCount(); ++col) header->setSectionHidden(col, false);
        for (int visual = 0; visual < header->count(); ++visual) header->moveSection(header->visualIndex(visual), visual);
        AppSettings::instance().setHeaderState(header->saveState());
        fitNameColumn();
    });
    menu.exec(header->mapToGlobal(pos));
}

void FileViewWidget::setupTableView() {
    m_tableView = new QTableView(this);
    m_tableView->setModel(m_proxyModel);
    m_tableView->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_tableView->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_tableView->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_tableView->setSortingEnabled(true);
    m_tableView->setShowGrid(false);
    m_tableView->setAlternatingRowColors(false);
    m_tableView->verticalHeader()->hide();
    m_tableView->verticalHeader()->setDefaultSectionSize(ThemeManager::px(34));
    m_tableView->setContextMenuPolicy(Qt::CustomContextMenu);
    m_tableView->setMouseTracking(true);
    m_tableView->viewport()->setMouseTracking(true);
    m_tableView->setIconSize(QSize(20, 20));

    m_rowDelegate = new FileRowDelegate(m_tableView, this, this);
    m_tableView->setItemDelegate(m_rowDelegate);

    m_tableView->horizontalHeader()->setMinimumSectionSize(60);
    m_tableView->horizontalHeader()->setSectionResizeMode(FileSystemModel::ColName, QHeaderView::Interactive);
    m_tableView->horizontalHeader()->setSectionResizeMode(FileSystemModel::ColSize, QHeaderView::Interactive);
    m_tableView->horizontalHeader()->resizeSection(FileSystemModel::ColSize, 100);
    m_tableView->horizontalHeader()->setSectionResizeMode(FileSystemModel::ColType, QHeaderView::Interactive);
    m_tableView->horizontalHeader()->resizeSection(FileSystemModel::ColType, 160);
    m_tableView->horizontalHeader()->setSectionResizeMode(FileSystemModel::ColModified, QHeaderView::Interactive);
    m_tableView->horizontalHeader()->resizeSection(FileSystemModel::ColModified, 150);
    m_tableView->horizontalHeader()->setSectionResizeMode(FileSystemModel::ColPermissions, QHeaderView::Interactive);
    m_tableView->horizontalHeader()->resizeSection(FileSystemModel::ColPermissions, 100);
    m_tableView->horizontalHeader()->setStretchLastSection(false);
    m_tableView->horizontalHeader()->setSectionsMovable(true);
    m_tableView->horizontalHeader()->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_tableView->horizontalHeader(), &QHeaderView::customContextMenuRequested,
            this, &FileViewWidget::showColumnMenu);

    QByteArray savedHeaderState = AppSettings::instance().headerState();
    if (!savedHeaderState.isEmpty()) {
        m_tableView->horizontalHeader()->restoreState(savedHeaderState);
    }
    m_tableView->horizontalHeader()->setSectionResizeMode(FileSystemModel::ColName, QHeaderView::Interactive);
    connect(m_tableView->horizontalHeader(), &QHeaderView::sectionResized, this, [this](int logical, int, int) {
        if (logical != FileSystemModel::ColName) fitNameColumn();
    });

    // Apply saved sort column and order
    int sortCol = AppSettings::instance().sortColumn();
    Qt::SortOrder sortOrd = AppSettings::instance().sortOrder();
    m_tableView->sortByColumn(sortCol, sortOrd);
    m_proxyModel->sort(sortCol, sortOrd);

    const auto saveHeader = [this]() { AppSettings::instance().setHeaderState(m_tableView->horizontalHeader()->saveState()); };
    connect(m_tableView->horizontalHeader(), &QHeaderView::sectionResized, this, saveHeader);
    connect(m_tableView->horizontalHeader(), &QHeaderView::sectionMoved, this, saveHeader);
    connect(m_tableView->horizontalHeader(), &QHeaderView::sortIndicatorChanged, this, [this](int logicalIndex, Qt::SortOrder order) {
        if (!m_followsSettings) { m_proxyModel->sort(logicalIndex, order); return; }
        AppSettings::instance().setSortColumn(logicalIndex);
        AppSettings::instance().setSortOrder(order);
        AppSettings::instance().setHeaderState(m_tableView->horizontalHeader()->saveState());
        m_proxyModel->sort(logicalIndex, order);
    });

    connect(&AppSettings::instance(), &AppSettings::sortingChanged, this, [this](int col, Qt::SortOrder order) {
        if (m_followsSettings) sortBy(col, order);
    });

    connect(m_tableView, &QTableView::doubleClicked, this, &FileViewWidget::onItemDoubleClicked);
    connect(m_tableView->selectionModel(), &QItemSelectionModel::selectionChanged,
            this, &FileViewWidget::onSelectionChanged);
    connect(m_tableView, &QTableView::customContextMenuRequested,
            this, &FileViewWidget::onCustomContextMenuRequested);

    m_tableView->setDragEnabled(true);
    m_tableView->setAcceptDrops(true);
    m_tableView->setDropIndicatorShown(true);
    m_tableView->setDragDropMode(QAbstractItemView::DragDrop);

    m_tableView->installEventFilter(this);
    m_tableView->viewport()->installEventFilter(this);
}

void FileViewWidget::setupCompactView() {
    m_compactView = new QListView(this);
    m_compactView->setModel(m_proxyModel);
    m_compactView->setViewMode(QListView::IconMode);
    m_compactView->setFlow(QListView::LeftToRight);
    m_compactView->setResizeMode(QListView::Adjust);
    m_compactView->setWrapping(true);
    m_compactView->setUniformItemSizes(true);
    m_compactView->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_compactView->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_compactView->setMovement(QListView::Static);
    m_compactView->setSpacing(0);
    m_compactView->setWordWrap(false);

    m_compactView->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    m_compactView->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);

    m_compactView->setIconSize(QSize(22, 22));
    m_compactView->setContextMenuPolicy(Qt::CustomContextMenu);
    m_compactView->setItemDelegate(new FileCompactDelegate(this, m_compactView));

    m_compactView->setDragEnabled(true);
    m_compactView->setAcceptDrops(true);
    m_compactView->setDropIndicatorShown(true);
    m_compactView->setDragDropMode(QAbstractItemView::DragDrop);

    connect(m_compactView, &QListView::doubleClicked, this, &FileViewWidget::onItemDoubleClicked);
    connect(m_compactView->selectionModel(), &QItemSelectionModel::selectionChanged,
            this, &FileViewWidget::onSelectionChanged);
    connect(m_compactView, &QListView::customContextMenuRequested,
            this, &FileViewWidget::onCustomContextMenuRequested);

    m_compactView->installEventFilter(this);
    m_compactView->viewport()->installEventFilter(this);

    m_stackedWidget->addWidget(m_compactView);
}

void FileViewWidget::setupListView() {
    m_listView = new QListView(this);
    m_listView->setModel(m_proxyModel);
    m_listView->setViewMode(QListView::IconMode);
    m_listView->setFlow(QListView::LeftToRight);
    m_listView->setResizeMode(QListView::Adjust);
    m_listView->setWrapping(true);
    m_listView->setUniformItemSizes(true);
    m_listView->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_listView->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_listView->setMovement(QListView::Static);
    m_listView->setSpacing(0);
    m_listView->setWordWrap(true);

    m_listView->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    m_listView->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);

    m_listView->setIconSize(QSize(m_currentGridSize, m_currentGridSize));
    m_listView->setContextMenuPolicy(Qt::CustomContextMenu);
    m_listView->setItemDelegate(new FileGridDelegate(this, m_listView));

    m_listView->setDragEnabled(true);
    m_listView->setAcceptDrops(true);
    m_listView->setDropIndicatorShown(true);
    m_listView->setDragDropMode(QAbstractItemView::DragDrop);

    connect(m_listView, &QListView::doubleClicked, this, &FileViewWidget::onItemDoubleClicked);
    connect(m_listView->selectionModel(), &QItemSelectionModel::selectionChanged,
            this, &FileViewWidget::onSelectionChanged);
    connect(m_listView, &QListView::customContextMenuRequested,
            this, &FileViewWidget::onCustomContextMenuRequested);

    m_listView->installEventFilter(this);
    m_listView->viewport()->installEventFilter(this);

    m_stackedWidget->addWidget(m_listView);
}

void FileViewWidget::setViewMode(ViewMode mode) {
    const QStringList selected = mode == m_viewMode ? QStringList() : selectedPaths();   // each view has its own selection
    const auto carryOver = qScopeGuard([&]() { if (!selected.isEmpty()) selectFiles(selected); });
    m_viewMode = mode;
    if (mode == ViewMode::DetailedList) {
        m_stackedWidget->setCurrentWidget(m_tableView);
    } else if (mode == ViewMode::Compact) {
        m_stackedWidget->setCurrentWidget(m_compactView);
        updateGridGeometry();
    } else {
        m_stackedWidget->setCurrentWidget(m_listView);
        updateGridGeometry();
    }
    syncListFeatures();
}

// Unfolding, group titles and folder sizes need rows to show up in.
void FileViewWidget::syncListFeatures() {
    const bool list = m_viewMode == ViewMode::DetailedList;
    m_sourceModel->setTreeEnabled(list);
    m_sourceModel->setFolderSizesEnabled(list && AppSettings::instance().option("view/folderSizes", true));
}

// The first row of a group is taller, and the delegate draws the title in the extra space.
void FileViewWidget::updateGroupRows() {
    const bool groups = m_sourceModel->groupBy() != GroupBy::None;
    if (!groups && !m_hadGroups) return;
    m_hadGroups = groups;
    QHeaderView *rows = m_tableView->verticalHeader();
    for (int row = 0, n = qMin(rows->count(), m_proxyModel->rowCount()); row < n; ++row) {
        const bool first = groups && m_proxyModel->index(row, 0).data(FileSystemModel::GroupTitleRole).isValid();
        const int height = rows->defaultSectionSize() + (first ? FileRowDelegate::titleHeight() : 0);
        if (rows->sectionSize(row) != height) rows->resizeSection(row, height);
    }
}

// True when the click was on a folder's chevron, which folds or unfolds it.
bool FileViewWidget::toggleFolderAt(const QPoint &pos) {
    const QModelIndex idx = m_tableView->indexAt(pos);
    if (idx.column() != FileSystemModel::ColName || !idx.data(FileSystemModel::ExpandableRole).toBool()) return false;
    if (!FileRowDelegate::chevronRect(m_tableView->visualRect(idx), idx).adjusted(-4, 0, 2, 0).contains(pos)) return false;
    m_sourceModel->setExpanded(idx.data(FileSystemModel::PathRole).toString(), !idx.data(FileSystemModel::ExpandedRole).toBool());
    return true;
}

// Right unfolds, then steps inside; Left folds, then steps out.
bool FileViewWidget::unfoldKey(int key) {
    if (m_viewMode != ViewMode::DetailedList || m_sourceModel->isSearching()) return false;
    const QModelIndex idx = m_tableView->currentIndex().siblingAtColumn(0);
    const FileItem *item = m_sourceModel->itemForIndex(m_proxyModel->mapToSource(idx));
    if (!item) return false;
    const QString path = item->absolutePath, above = item->treeParent;
    auto go = [this](const QModelIndex &to) {
        if (!to.isValid()) return;
        m_tableView->selectionModel()->setCurrentIndex(to, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
        m_tableView->scrollTo(to);
    };
    if (key == Qt::Key_Right) {
        if (!item->isDirectory) return true;
        if (!item->isExpanded) m_sourceModel->setExpanded(path, true);
        else if (const QModelIndex below = idx.siblingAtRow(idx.row() + 1); below.data(FileSystemModel::DepthRole).toInt() > item->depth) go(below);
    } else {
        if (item->isExpanded) m_sourceModel->setExpanded(path, false);
        else if (!above.isEmpty()) go(m_proxyModel->mapFromSource(m_sourceModel->index(m_sourceModel->findRowByPath(above), 0)));
    }
    return true;
}

ViewMode FileViewWidget::viewMode() const { return m_viewMode; }

void FileViewWidget::setGridIconSize(int size) {
    int clamped = qBound(24, size, 192);
    if (clamped == m_currentGridSize) return;
    m_currentGridSize = clamped;
    applyZoom();
    if (AppSettings::instance().zoomLevel() != m_currentGridSize) {
        AppSettings::instance().setZoomLevel(m_currentGridSize);
    }
    emit zoomChanged(m_currentGridSize);
}

// One zoom level drives all three views: grid icon = zoom, compact icon = zoom/2, list icon = zoom*2/5.
void FileViewWidget::applyZoom() {
    m_listView->setIconSize(QSize(m_currentGridSize, m_currentGridSize));
    if (m_compactView) {
        int compactIcon = qBound(16, m_currentGridSize / 2, 72);
        m_compactView->setIconSize(QSize(compactIcon, compactIcon));
    }
    if (m_tableView) {
        int listIcon = qBound(16, m_currentGridSize * 2 / 5, 64);
        m_tableView->setIconSize(QSize(listIcon, listIcon));
        m_tableView->verticalHeader()->setDefaultSectionSize(qMax(ThemeManager::px(28), listIcon + ThemeManager::px(14)));
        updateGroupRows();
    }
    updateGridGeometry();
}

int FileViewWidget::gridIconSize() const {
    return m_currentGridSize;
}

void FileViewWidget::resizeEvent(QResizeEvent *event) {
    QWidget::resizeEvent(event);
    if (m_emptyStateWidget) {
        m_emptyStateWidget->setGeometry(rect());
    }
    fitNameColumn();
    updateGridGeometry();
}

// Name column takes the remaining width but never less than fits icon + a readable name;
// below that the table scrolls horizontally instead of rendering empty names.
void FileViewWidget::fitNameColumn() {
    QHeaderView *h = m_tableView->horizontalHeader();
    int others = 0;
    for (int c = 1; c < h->count(); ++c) if (!h->isSectionHidden(c)) others += h->sectionSize(c);
    int available = m_tableView->viewport()->width() - others;
    h->resizeSection(FileSystemModel::ColName, qMax(220, available));
}

void FileViewWidget::showEvent(QShowEvent *event) {
    QWidget::showEvent(event);
    if (m_emptyStateWidget) {
        m_emptyStateWidget->setGeometry(rect());
    }
    updateGridGeometry();
}

void FileViewWidget::updateEmptyState() {
    if (!m_emptyStateWidget) return;
    bool isEmpty = (m_proxyModel->rowCount() == 0);
    if (isEmpty) {
        if (m_proxyModel->searchPattern().isEmpty()) {
            const QString here = m_sourceModel->currentDirectory();
            QString archive;
            const bool reading = Archive::splitPath(here, &archive) && ArchiveCache::instance().state(archive) == ArchiveCache::Loading;
            m_emptyStateText->setText(reading ? tr("Reading the archive…") : m_sourceModel->isSearching() ? tr("No matching items found")
                                      : m_sourceModel->rowCount() == 0 ? (here == "recent:" ? tr("No recent files") : tr("This folder is empty"))
                                      : m_proxyModel->directoriesOnly() ? tr("No folders in here") : tr("No files of this type in here"));
        } else {
            m_emptyStateText->setText(tr("No matching items found"));
        }
        m_emptyStateWidget->setGeometry(rect());
        m_emptyStateWidget->show();
        m_emptyStateWidget->raise();
    } else {
        m_emptyStateWidget->hide();
    }
}

void FileViewWidget::updateGridGeometry() {
    if (m_inUpdateGrid) return;
    m_inUpdateGrid = true;

    if (m_listView) {
        int vw = m_listView->viewport() ? m_listView->viewport()->width() : 0;
        if (vw <= 30) {
            int sbW = (m_listView->verticalScrollBar() && m_listView->verticalScrollBar()->isVisible())
                          ? m_listView->verticalScrollBar()->width() : 0;
            vw = qMax(50, width() - sbW);
        }

        if (vw > 30) {
            int minColW = m_currentGridSize + 32;
            int usableW = qMax(50, vw - 24);
            int cols = qMax(1, usableW / minColW);
            int cellW = usableW / cols;
            int cellH = m_currentGridSize + 70;

            m_listView->setSpacing(0);
            m_listView->setGridSize(QSize(cellW, cellH));
        }
    }

    if (m_compactView) {
        int cvw = m_compactView->viewport() ? m_compactView->viewport()->width() : 0;
        if (cvw <= 30) {
            int sbW = (m_compactView->verticalScrollBar() && m_compactView->verticalScrollBar()->isVisible())
                          ? m_compactView->verticalScrollBar()->width() : 0;
            cvw = qMax(50, width() - sbW);
        }

        if (cvw > 30) {
            int compactIcon = qBound(16, m_currentGridSize / 2, 72);
            int compactRowH = compactIcon + ThemeManager::px(10);
            int minColW = compactIcon + 175;
            int usableW = qMax(50, cvw - 24);
            int cols = qMax(1, usableW / minColW);
            int cellW = usableW / cols;

            m_compactView->setSpacing(0);
            m_compactView->setGridSize(QSize(cellW, compactRowH));
        }
    }

    m_inUpdateGrid = false;
}

QStringList FileViewWidget::selectedPaths() const {
    QStringList paths;
    QAbstractItemView *view = nullptr;
    if (m_viewMode == ViewMode::DetailedList) view = m_tableView;
    else if (m_viewMode == ViewMode::Compact) view = m_compactView;
    else view = m_listView;

    if (!view || !view->selectionModel()) return paths;

    QModelIndexList selected = view->selectionModel()->selectedIndexes();
    QSet<int> seenRows;
    for (const QModelIndex &proxyIdx : selected) {
        if (!proxyIdx.isValid()) continue;
        if (seenRows.contains(proxyIdx.row())) continue;
        seenRows.insert(proxyIdx.row());

        QModelIndex srcIdx = m_proxyModel->mapToSource(proxyIdx);
        const FileItem *item = m_sourceModel->itemForIndex(srcIdx);
        if (item && !item->absolutePath.isEmpty()) {   // seenRows above already removes duplicates
            paths.append(item->absolutePath);
        }
    }
    return paths;
}

void FileViewWidget::setMultipleSelection(bool multiple) {
    for (QAbstractItemView *v : { static_cast<QAbstractItemView*>(m_tableView), static_cast<QAbstractItemView*>(m_compactView), static_cast<QAbstractItemView*>(m_listView) })
        v->setSelectionMode(multiple ? QAbstractItemView::ExtendedSelection : QAbstractItemView::SingleSelection);
}

void FileViewWidget::selectAll() {
    if (m_viewMode == ViewMode::DetailedList && m_tableView) m_tableView->selectAll();
    else if (m_viewMode == ViewMode::Compact && m_compactView) m_compactView->selectAll();
    else if (m_listView) m_listView->selectAll();
}

QAbstractItemView* FileViewWidget::currentActiveView() const {
    if (m_viewMode == ViewMode::DetailedList) return m_tableView;
    if (m_viewMode == ViewMode::Compact && m_compactView) return m_compactView;
    return m_listView;
}

void FileViewWidget::selectFile(const QString &filePath) {
    selectFiles(QStringList{ filePath });
}

void FileViewWidget::invertSelection() {
    QAbstractItemView *v = currentActiveView();
    if (!v || !v->selectionModel() || !m_proxyModel) return;
    const int lastCol = (m_viewMode == ViewMode::DetailedList) ? m_proxyModel->columnCount() - 1 : 0;
    QItemSelection inverted;
    for (int row = 0, rows = m_proxyModel->rowCount(); row < rows; ++row) {
        const QModelIndex idx = m_proxyModel->index(row, 0);
        if (!v->selectionModel()->isSelected(idx)) inverted.select(idx, m_proxyModel->index(row, lastCol));
    }
    v->selectionModel()->select(inverted, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
}

void FileViewWidget::selectAfterLoad(const QStringList &paths) {
    m_selectAfterLoad = paths;
    m_selectArmed.setRemainingTime(1500);
}

void FileViewWidget::selectFiles(const QStringList &filePaths) {
    if (filePaths.isEmpty()) return;

    QAbstractItemView *view = currentActiveView();
    if (!view || !view->selectionModel() || !m_proxyModel || !m_sourceModel) return;

    QItemSelection selection;
    QModelIndex firstFoundIndex;

    // By path only: search results and Recent can hold several files of the same name, and
    // selecting a namesake would put the wrong file in line for the next delete.
    QSet<QString> targetPaths;
    for (const QString &p : filePaths) {
        const QFileInfo fi(p);
        targetPaths.insert(QDir::cleanPath(p));
        const QString realDir = QFileInfo(fi.absolutePath()).canonicalFilePath();   // folder reached through a symlink
        if (!realDir.isEmpty()) targetPaths.insert(QDir(realDir).filePath(fi.fileName()));
    }

    int totalRows = m_proxyModel->rowCount();
    for (int row = 0; row < totalRows; ++row) {
        QModelIndex proxyIdx = m_proxyModel->index(row, 0);
        QModelIndex srcIdx = m_proxyModel->mapToSource(proxyIdx);
        const FileItem *item = m_sourceModel->itemForIndex(srcIdx);
        if (!item) continue;

        if (targetPaths.contains(QDir::cleanPath(item->absolutePath))) {
            QModelIndex rightIdx = (m_viewMode == ViewMode::DetailedList)
                ? m_proxyModel->index(row, m_proxyModel->columnCount() - 1)
                : proxyIdx;
            selection.select(proxyIdx, rightIdx);
            if (!firstFoundIndex.isValid()) {
                firstFoundIndex = proxyIdx;
            }
            if (view->selectionMode() == QAbstractItemView::SingleSelection) break;
        }
    }

    if (!selection.isEmpty() && firstFoundIndex.isValid()) {
        view->selectionModel()->select(selection, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
        view->selectionModel()->setCurrentIndex(firstFoundIndex, QItemSelectionModel::NoUpdate);   // the view's own setter would drop the rest
        view->scrollTo(firstFoundIndex, QAbstractItemView::PositionAtCenter);
        m_pendingSelectPaths.clear();
        emit fileSelectionChanged(selectedPaths());
    } else {
        m_pendingSelectPaths = filePaths;
    }
}

FileSystemModel* FileViewWidget::sourceModel() const { return m_sourceModel; }
FileFilterProxyModel* FileViewWidget::proxyModel() const { return m_proxyModel; }

void FileViewWidget::onItemDoubleClicked(const QModelIndex &proxyIndex) {
    if (!proxyIndex.isValid()) return;
    QModelIndex srcIndex = m_proxyModel->mapToSource(proxyIndex);
    const FileItem *item = m_sourceModel->itemForIndex(srcIndex);
    if (!item) return;

    QString targetPath = item->absolutePath;

    QTimer::singleShot(0, this, [this, targetPath]() {
        emit openPathRequested(targetPath);
    });
}

void FileViewWidget::onSelectionChanged(const QItemSelection &, const QItemSelection &) {
    if (m_restoring) return;
    m_lastSelection = selectedPaths();
    emit fileSelectionChanged(m_lastSelection);
}

// A reload resets the model, which silently drops the selection and scroll position. Any change in
// the folder (a download, say) triggers one, so put both back when the same folder comes in again.
void FileViewWidget::restoreAfterReload(const QString &path) {
    const bool sameFolder = path == m_loadedPath;
    m_loadedPath = path;
    const QStringList wanted = std::exchange(m_lastSelection, {});
    QAbstractItemView *view = currentActiveView();
    if (!sameFolder || !view || !view->selectionModel()) return;

    QItemSelection selection;
    QModelIndex first;
    for (const QString &p : wanted) {
        const int row = m_sourceModel->findRowByPath(p);
        const QModelIndex idx = row < 0 ? QModelIndex() : m_proxyModel->mapFromSource(m_sourceModel->index(row, 0));
        if (!idx.isValid()) continue;
        selection.select(idx, idx);
        if (!first.isValid()) first = idx;
    }
    if (first.isValid()) {
        m_restoring = true;
        view->selectionModel()->setCurrentIndex(first, QItemSelectionModel::NoUpdate);
        view->selectionModel()->select(selection, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
        m_restoring = false;
        m_lastSelection = selectedPaths();
    }
    QTimer::singleShot(0, view, [view, y = m_scrollBeforeReload]() { view->verticalScrollBar()->setValue(y); });   // after layout
    if (m_lastSelection.size() != wanted.size()) emit fileSelectionChanged(m_lastSelection);
}

// Enter, or Open on several items: files go to their applications together, folders to tabs.
void FileViewWidget::openSelected() {
    const QStringList selected = selectedPaths();
    if (selected.isEmpty()) return;
    if (selected.size() == 1 || m_pickerMode || Archive::isPath(selected.first()) || FileOperations::isTrashPath(m_sourceModel->currentDirectory())) {
        emit openPathRequested(selected.first());
        return;
    }
    if (selected.size() > 10 && QMessageBox::question(this, tr("Open Items"),
            tr("Open all %n items?", "", selected.size())) != QMessageBox::Yes) return;
    QStringList files;
    for (const QString &p : selected) {
        if (FileSystemModel::isVirtualPath(p) || QFileInfo(p).isDir()) emit openInNewTabRequested(p);
        else files << p;
    }
    if (!files.isEmpty()) AppLauncher::instance().openPaths(files);
}

void FileViewWidget::focusFirst() {
    QAbstractItemView *view = currentActiveView();
    const QModelIndex idx = m_proxyModel->index(0, 0);
    if (!view || !idx.isValid()) return;
    view->selectionModel()->setCurrentIndex(idx, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
    view->scrollTo(idx);
    view->setFocus();
}

void FileViewWidget::onSelectPatternAction() {
    bool ok = false;
    const QString pattern = QInputDialog::getText(this, tr("Select Items Matching"), tr("Pattern (for example *.jpg):"),
                                                  QLineEdit::Normal, "*", &ok).trimmed();
    QAbstractItemView *view = currentActiveView();
    if (!ok || pattern.isEmpty() || !view) return;
    const QRegularExpression rx(QRegularExpression::wildcardToRegularExpression(pattern), QRegularExpression::CaseInsensitiveOption);
    QItemSelection selection;
    int count = 0;
    for (int row = 0, rows = m_proxyModel->rowCount(); row < rows; ++row) {
        const QModelIndex idx = m_proxyModel->index(row, 0);
        if (rx.match(idx.data().toString()).hasMatch()) { selection.select(idx, idx); ++count; }
    }
    view->selectionModel()->select(selection, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
    emit statusMessageRequested(tr("Selected %n item(s)", "", count));
}

void FileViewWidget::onCustomContextMenuRequested(const QPoint &pos) {
    QAbstractItemView *view = nullptr;
    if (m_viewMode == ViewMode::DetailedList) view = m_tableView;
    else if (m_viewMode == ViewMode::Compact) view = m_compactView;
    else view = m_listView;

    if (!view) return;

    QModelIndex index = view->indexAt(pos);
    if (index.isValid() && view->selectionModel()) {
        if (!view->selectionModel()->isSelected(index)) {
            view->selectionModel()->select(index, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
            view->setCurrentIndex(index);
        }
    }

    QStringList selected = selectedPaths();
    QMenu menu(this);

    bool inTrash = FileOperations::isTrashPath(m_sourceModel->currentDirectory());
    if (inTrash) {
        if (!selected.isEmpty()) {
            auto *restoreAct = menu.addAction(ThemeManager::glyph("edit-undo", "document-revert"),
                selected.size() == 1 ? tr("Restore from Trash") : tr("Restore (%1 items)").arg(selected.size()));
            QFont boldFont = restoreAct->font();
            boldFont.setBold(true);
            restoreAct->setFont(boldFont);
            connect(restoreAct, &QAction::triggered, this, [this, selected]() {
                m_fileOps.restoreFromTrash(selected, this);
            });

            auto *delAct = menu.addAction(ThemeManager::glyph("edit-delete", "process-stop"),
                selected.size() == 1 ? tr("Delete Permanently (Shift+Del)") : tr("Delete Permanently (%1 items)").arg(selected.size()));
            connect(delAct, &QAction::triggered, this, &FileViewWidget::onDeletePermanentlyAction);

            menu.addSeparator();
            auto *selAllAct = menu.addAction(ThemeManager::glyph("edit-select-all"), tr("Select All (Ctrl+A)"));
            connect(selAllAct, &QAction::triggered, this, &FileViewWidget::selectAll);
        } else {
            auto *emptyAct = menu.addAction(ThemeManager::glyph("user-trash"), tr("Empty Trash"));
            connect(emptyAct, &QAction::triggered, this, [this]() {
                m_fileOps.emptyTrash(this);
            });

            auto *refreshAct = menu.addAction(ThemeManager::glyph("view-refresh"), tr("Refresh (F5)"));
            connect(refreshAct, &QAction::triggered, this, [this]() { m_sourceModel->refresh(); });
        }

        menu.exec(view->viewport()->mapToGlobal(pos));
        return;
    }

    if (Archive::isPath(m_sourceModel->currentDirectory())) {
        showArchiveMenu(menu, index.isValid() ? selected : QStringList());
        menu.exec(view->viewport()->mapToGlobal(pos));
        return;
    }

    if (index.isValid() && !selected.isEmpty()) {
        if (selected.size() == 1) {
            QFileInfo info(selected.first());
            if (info.isDir()) {
                auto *openAct = menu.addAction(ThemeManager::glyph("folder-open"), tr("Open Folder"));
                QFont boldFont = openAct->font();
                boldFont.setBold(true);
                openAct->setFont(boldFont);
                connect(openAct, &QAction::triggered, this, [this, path = selected.first()]() {
                    emit openPathRequested(path);
                });

                auto *newTabAct = menu.addAction(ThemeManager::glyph("tab-new"), tr("Open in New Tab"));
                newTabAct->setVisible(!m_pickerMode);
                connect(newTabAct, &QAction::triggered, this, [this, path = selected.first()]() {
                    emit openInNewTabRequested(path);
                });
                auto *newWinAct = menu.addAction(ThemeManager::glyph("window-new"), tr("Open in New Window"));
                connect(newWinAct, &QAction::triggered, this, [path = selected.first()]() {
                    openInNewWindow(path);
                });

                // "Open With..." Submenu for directory
                QMenu *openWithMenu = menu.addMenu(ThemeManager::glyph("system-run", "application-x-executable"), tr("Open With"));
                QList<DesktopApp> recApps = AppLauncher::instance().getRecommendedApps(selected.first(), 8);
                for (int i = 0; i < recApps.size(); ++i) {
                    const DesktopApp &app = recApps[i];
                    auto *act = openWithMenu->addAction(app.icon(), app.name);
                    connect(act, &QAction::triggered, this, [app, selected]() {
                        AppLauncher::instance().launchApp(app, selected);
                    });
                }
                if (!recApps.isEmpty()) {
                    openWithMenu->addSeparator();
                }
                auto *otherAppAct = openWithMenu->addAction(ThemeManager::glyph("applications-other", "preferences-desktop-default-applications"), tr("Other Application…"));
                connect(otherAppAct, &QAction::triggered, this, [this, selected]() {
                    OpenWithDialog dlg(selected, this);
                    dlg.exec();
                });
            } else {
                DesktopApp defApp = AppLauncher::instance().getDefaultApp(selected.first());
                QString openLabel = defApp.name.isEmpty() || m_pickerMode || Archive::isBrowsable(selected.first()) ? tr("Open") : tr("Open with %1").arg(defApp.name);
                QIcon openIcon = defApp.name.isEmpty() ? QIcon::fromTheme("document-open") : defApp.icon();

                auto *openAct = menu.addAction(openIcon, openLabel);
                QFont boldFont = openAct->font();
                boldFont.setBold(true);
                openAct->setFont(boldFont);
                connect(openAct, &QAction::triggered, this, &FileViewWidget::openSelected);

                // "Open With..." Submenu
                QMenu *openWithMenu = menu.addMenu(ThemeManager::glyph("system-run", "application-x-executable"), tr("Open With"));
                QList<DesktopApp> recApps = AppLauncher::instance().getRecommendedApps(selected.first(), 8);
                for (int i = 0; i < recApps.size(); ++i) {
                    const DesktopApp &app = recApps[i];
                    bool isDefault = (!defApp.desktopFile.isEmpty() && app.desktopFile == defApp.desktopFile) || (i == 0 && defApp.desktopFile.isEmpty());
                    QString label = isDefault ? tr("%1 (Default)").arg(app.name) : app.name;
                    auto *act = openWithMenu->addAction(app.icon(), label);
                    connect(act, &QAction::triggered, this, [app, selected]() {
                        AppLauncher::instance().launchApp(app, selected);
                    });
                }
                if (!recApps.isEmpty()) {
                    openWithMenu->addSeparator();
                }
                auto *otherAppAct = openWithMenu->addAction(ThemeManager::glyph("applications-other", "preferences-desktop-default-applications"), tr("Other Application…"));
                connect(otherAppAct, &QAction::triggered, this, [this, selected]() {
                    OpenWithDialog dlg(selected, this);
                    dlg.exec();
                });
            }
        } else {
            // Multiple files selected
            auto *openAct = menu.addAction(ThemeManager::glyph("document-open"), tr("Open (%1 Items)").arg(selected.size()));
            connect(openAct, &QAction::triggered, this, &FileViewWidget::openSelected);

            auto *openWithAct = menu.addAction(ThemeManager::glyph("system-run", "application-x-executable"), tr("Open With…"));
            connect(openWithAct, &QAction::triggered, this, [this, selected]() {
                OpenWithDialog dlg(selected, this);
                dlg.exec();
            });
        }

        menu.addSeparator();
        auto *cutAct  = menu.addAction(ThemeManager::glyph("edit-cut"),   tr("Cut (Ctrl+X)"));
        auto *copyAct = menu.addAction(ThemeManager::glyph("edit-copy"),  tr("Copy (Ctrl+C)"));
        auto *copyPathAct = menu.addAction(ThemeManager::glyph("edit-copy"), tr("Copy Path (Ctrl+Shift+C)"));
        connect(copyPathAct, &QAction::triggered, this, &FileViewWidget::onCopyPathAction);
        auto *copyUriAct = menu.addAction(ThemeManager::glyph("edit-copy"), tr("Copy as URI"));
        connect(copyUriAct, &QAction::triggered, this, &FileViewWidget::onCopyUriAction);
        connect(cutAct,  &QAction::triggered, this, &FileViewWidget::onCutAction);
        connect(copyAct, &QAction::triggered, this, &FileViewWidget::onCopyAction);

        if (hasClipboardFiles()) {
            bool isCut = false;
            QStringList clipPaths = getClipboardPaths(&isCut);
            auto *pasteAct = menu.addAction(ThemeManager::glyph("edit-paste"),
                selected.size() == 1 && QFileInfo(selected.first()).isDir()
                    ? tr("Paste %1 items into \"%2\" (Ctrl+V)").arg(clipPaths.size()).arg(QFileInfo(selected.first()).fileName())
                    : (isCut ? tr("Paste / Move (%1 items) (Ctrl+V)").arg(clipPaths.size())
                             : tr("Paste (%1 items) (Ctrl+V)").arg(clipPaths.size())));
            connect(pasteAct, &QAction::triggered, this, &FileViewWidget::onPasteAction);
        }

        if (selected.size() == 1) {
            auto *renameAct = menu.addAction(ThemeManager::glyph("edit-rename"), tr("Rename… (F2)"));
            connect(renameAct, &QAction::triggered, this, &FileViewWidget::onRenameAction);
            auto *linkAct = menu.addAction(ThemeManager::glyph("emblem-symbolic-link", "insert-link"), tr("Create Link"));
            connect(linkAct, &QAction::triggered, this, &FileViewWidget::onCreateLinkAction);
            auto *dupAct = menu.addAction(ThemeManager::glyph("edit-copy"), tr("Duplicate (Ctrl+Shift+D)"));
            connect(dupAct, &QAction::triggered, this, &FileViewWidget::onDuplicateAction);
        } else {
            auto *batchRenameAct = menu.addAction(ThemeManager::glyph("edit-rename"), tr("Batch Rename (%1 items)… (F2)").arg(selected.size()));
            connect(batchRenameAct, &QAction::triggered, this, &FileViewWidget::onBatchRenameAction);
        }

        menu.addSeparator();

        // Color Tags Submenu
        QMenu *tagsMenu = menu.addMenu(ThemeManager::glyph("emblem-favorite"), tr("Tags"));
        for (const TagInfo &t : TagManager::availableTags()) {
            QPixmap pix(12, 12);
            pix.fill(Qt::transparent);
            QPainter p(&pix);
            p.setRenderHint(QPainter::Antialiasing, true);
            p.setBrush(t.color);
            p.setPen(Qt::NoPen);
            p.drawEllipse(1, 1, 10, 10);

            QAction *act = tagsMenu->addAction(QIcon(pix), t.displayName);
            connect(act, &QAction::triggered, this, [this, selected, tagName = t.name]() {
                for (const QString &p : selected) {
                    TagManager::instance().setTag(p, tagName);
                }
            });
        }
        tagsMenu->addSeparator();
        QAction *clearTagAct = tagsMenu->addAction(tr("Clear Tag"));
        connect(clearTagAct, &QAction::triggered, this, [this, selected]() {
            for (const QString &p : selected) {
                TagManager::instance().removeTag(p);
            }
        });

        // Archive Operations
        bool hasArchive = false;
        for (const QString &p : selected) {
            if (Archive::isArchive(p) && QFileInfo(p).isFile()) {
                hasArchive = true;
                break;
            }
        }
        if (hasArchive) {
            menu.addSeparator();
            auto *extractHereAct = menu.addAction(ThemeManager::glyph("archive-extract"), tr("Extract Here"));
            auto *extractSubAct  = menu.addAction(ThemeManager::glyph("archive-extract"), tr("Extract to Folder"));
            connect(extractHereAct, &QAction::triggered, this, &FileViewWidget::onExtractHereAction);
            connect(extractSubAct,  &QAction::triggered, this, &FileViewWidget::onExtractToFolderAction);
            connect(menu.addAction(ThemeManager::glyph("archive-extract"), tr("Extract To…")), &QAction::triggered, this, &FileViewWidget::onExtractToAction);
        }

        // Compress Operations
        QMenu *compressMenu = menu.addMenu(ThemeManager::glyph("archive-insert"), tr("Compress"));
        for (const char *format : { "zip", "7z", "tar.xz", "tar.gz" })
            connect(compressMenu->addAction(tr("Compress to .%1").arg(format)), &QAction::triggered, this,
                    [this, format]() { compressSelected(QString::fromLatin1(format)); });
        compressMenu->addSeparator();
        connect(compressMenu->addAction(ThemeManager::glyph("dialog-password"), tr("Name, Format and Password…")), &QAction::triggered,
                this, &FileViewWidget::onCreateArchiveAction);

        addCustomActions(menu, selected);

        // Git Actions if inside repo
        if (GitStatusProvider::instance().isGitRepository(m_sourceModel->currentDirectory())) {
            menu.addSeparator();
            QMenu *gitMenu = menu.addMenu(ThemeManager::glyph("vcs-git", "applications-development"), tr("Git"));
            auto *diffAct = gitMenu->addAction(tr("Git Diff"));
            auto *logAct  = gitMenu->addAction(tr("Git Log"));
            connect(diffAct, &QAction::triggered, this, &FileViewWidget::onGitDiffAction);
            connect(logAct,  &QAction::triggered, this, &FileViewWidget::onGitLogAction);
        }

        menu.addSeparator();
        if (FileOperations::canTrash(selected.first()))     // elsewhere Delete is the only kind there is
            connect(menu.addAction(ThemeManager::glyph("user-trash"), tr("Move to Trash")), &QAction::triggered, this, &FileViewWidget::onTrashAction);
        auto *deleteAct = menu.addAction(ThemeManager::glyph("edit-delete"),tr("Delete Permanently"));
        connect(deleteAct, &QAction::triggered, this, &FileViewWidget::onDeletePermanentlyAction);

        if (selected.size() == 1) {
            menu.addSeparator();
            auto *rootAct = menu.addAction(ThemeManager::glyph("dialog-password", "system-run"), tr("Open as Root / Administrator"));
            connect(rootAct, &QAction::triggered, this, [selected]() {
                FileOperations::relaunchAsRoot(selected.first());
            });

            auto *propsAct = menu.addAction(ThemeManager::glyph("dialog-information"), tr("Properties"));
            connect(propsAct, &QAction::triggered, this, &FileViewWidget::onPropertiesAction);
        }

    } else {
        auto *newFolderAct = menu.addAction(ThemeManager::glyph("folder-new"), tr("Create Folder…"));
        connect(newFolderAct, &QAction::triggered, this, &FileViewWidget::onNewFolderAction);

        QMenu *docMenu = menu.addMenu(ThemeManager::glyph("document-new"), tr("Create Document"));
        auto *emptyDocAct = docMenu->addAction(tr("Empty Document"));
        auto *mdDocAct    = docMenu->addAction(tr("Markdown Document (.md)"));
        auto *pyDocAct    = docMenu->addAction(tr("Python Script (.py)"));
        auto *shDocAct    = docMenu->addAction(tr("Shell Script (.sh)"));

        auto createDoc = [this](const QString &defaultName) {
            bool ok;
            QString name = askName(this, tr("New Document"), tr("File Name:"), defaultName, &ok);
            if (ok && !name.trimmed().isEmpty()) {
                QString err;
                if (!m_fileOps.createNewFile(m_sourceModel->currentDirectory(), name.trimmed(), &err))
                    QMessageBox::warning(this, tr("Error"), err.isEmpty() ? tr("Failed to create file.") : err);
                else {
                    selectAfterLoad({ QDir(m_sourceModel->currentDirectory()).filePath(name.trimmed()) });
                    m_sourceModel->refresh();
                }
            }
        };

        connect(emptyDocAct, &QAction::triggered, this, [createDoc]() { createDoc("Untitled Document.txt"); });
        connect(mdDocAct,    &QAction::triggered, this, [createDoc]() { createDoc("README.md"); });
        connect(pyDocAct,    &QAction::triggered, this, [createDoc]() { createDoc("main.py"); });
        connect(shDocAct,    &QAction::triggered, this, [createDoc]() { createDoc("script.sh"); });

        // The user's own templates, from the XDG Templates folder (which equals home when disabled).
        const QString templates = UserEnvironment::userPlacePath(QStandardPaths::TemplatesLocation, "Templates");
        if (!templates.isEmpty() && QDir::cleanPath(templates) != QDir::cleanPath(UserEnvironment::realUserHome())) {
            const QFileInfoList files = QDir(templates).entryInfoList(QDir::Files, QDir::Name);
            if (!files.isEmpty()) docMenu->addSeparator();
            for (const QFileInfo &tpl : files) {
                connect(docMenu->addAction(tpl.completeBaseName()), &QAction::triggered, this, [this, tpl]() {
                    bool ok = false;
                    const QString name = askName(this, tr("New Document"), tr("File Name:"), tpl.fileName(), &ok).trimmed();
                    if (!ok || name.isEmpty()) return;
                    const QString dest = QDir(m_sourceModel->currentDirectory()).filePath(name);
                    if (name.contains('/') || !QFile::copy(tpl.absoluteFilePath(), dest)) {   // copy() never overwrites
                        QMessageBox::warning(this, tr("Error"), QFileInfo::exists(dest)
                            ? tr("A file named '%1' already exists.").arg(name) : tr("Failed to create file."));
                        return;
                    }
                    selectAfterLoad({ dest });
                    m_sourceModel->refresh();
                });
            }
        }

        if (hasClipboardFiles()) {
            bool isCut = false;
            QStringList clipPaths = getClipboardPaths(&isCut);
            auto *pasteAct = menu.addAction(ThemeManager::glyph("edit-paste"),
                isCut ? tr("Paste / Move (%1 items) (Ctrl+V)").arg(clipPaths.size())
                      : tr("Paste (%1 items) (Ctrl+V)").arg(clipPaths.size()));
            connect(pasteAct, &QAction::triggered, this, &FileViewWidget::onPasteAction);
            auto *pasteLinkAct = menu.addAction(ThemeManager::glyph("emblem-symbolic-link", "insert-link"),
                                                tr("Paste as Link"));
            connect(pasteLinkAct, &QAction::triggered, this, &FileViewWidget::onPasteAsLinkAction);
        }

        menu.addSeparator();
        auto *termAct = menu.addAction(ThemeManager::glyph("utilities-terminal"), tr("Open Terminal Here"));
        connect(termAct, &QAction::triggered, this, &FileViewWidget::onOpenInTerminalAction);

        auto *openRootAct = menu.addAction(ThemeManager::glyph("dialog-password", "system-run"), tr("Open Folder as Root…"));
        connect(openRootAct, &QAction::triggered, this, [this]() {
            FileOperations::relaunchAsRoot(m_sourceModel->currentDirectory());
        });

        addCustomActions(menu, {});

        // Arrange Items submenu
        menu.addSeparator();
        QMenu *sortMenu = menu.addMenu(ThemeManager::glyph("view-sort-ascending"), tr("Arrange Items"));
        auto *sortNameAct = sortMenu->addAction(tr("By Name"));
        auto *sortSizeAct = sortMenu->addAction(tr("By Size"));
        auto *sortTypeAct = sortMenu->addAction(tr("By Type"));
        auto *sortDateAct = sortMenu->addAction(tr("By Modification Date"));

        connect(sortNameAct, &QAction::triggered, this, [this]() {
            m_tableView->sortByColumn(FileSystemModel::ColName, Qt::AscendingOrder);
        });
        connect(sortSizeAct, &QAction::triggered, this, [this]() {
            m_tableView->sortByColumn(FileSystemModel::ColSize, Qt::DescendingOrder);
        });
        connect(sortTypeAct, &QAction::triggered, this, [this]() {
            m_tableView->sortByColumn(FileSystemModel::ColType, Qt::AscendingOrder);
        });
        connect(sortDateAct, &QAction::triggered, this, [this]() {
            m_tableView->sortByColumn(FileSystemModel::ColModified, Qt::DescendingOrder);
        });

        sortMenu->addSeparator();
        const GroupBy grouping = m_sourceModel->groupBy();
        for (const auto &[label, mode] : { std::pair { tr("No Groups"), GroupBy::None }, { tr("Group by Type"), GroupBy::Type }, { tr("Group by Date"), GroupBy::Date } }) {
            QAction *act = sortMenu->addAction(label);
            act->setCheckable(true);
            act->setChecked(grouping == mode);
            connect(act, &QAction::triggered, this, [mode]() { AppSettings::instance().setGroupBy(static_cast<int>(mode)); });
        }

        // Zoom Controls
        menu.addSeparator();
        auto *zoomInAct = menu.addAction(ThemeManager::glyph("zoom-in"), tr("Zoom In"));
        auto *zoomOutAct = menu.addAction(ThemeManager::glyph("zoom-out"), tr("Zoom Out"));
        auto *zoomNormalAct = menu.addAction(ThemeManager::glyph("zoom-original"), tr("Normal Size"));

        connect(zoomInAct, &QAction::triggered, this, [this]() {
            setGridIconSize(m_currentGridSize + zoomStep(m_currentGridSize));
        });
        connect(zoomOutAct, &QAction::triggered, this, [this]() {
            setGridIconSize(m_currentGridSize - zoomStep(m_currentGridSize));
        });
        connect(zoomNormalAct, &QAction::triggered, this, [this]() {
            setGridIconSize(kDefaultZoom);
        });

        // Properties & Refresh
        menu.addSeparator();
        auto *propsAct = menu.addAction(ThemeManager::glyph("dialog-information"), tr("Properties…"));
        connect(propsAct, &QAction::triggered, this, [this]() {
            FilePropertiesDialog dlg(m_sourceModel->currentDirectory(), this);
            dlg.exec();
        });

        auto *refreshAct = menu.addAction(ThemeManager::glyph("view-refresh"), tr("Refresh"));
        connect(refreshAct, &QAction::triggered, m_sourceModel, &FileSystemModel::refresh);

        menu.addSeparator();
        auto *aboutAct = menu.addAction(ThemeManager::glyph("help-about", "dialog-information"), tr("About BitFM…"));
        connect(aboutAct, &QAction::triggered, this, [this]() {
            AboutDialog dlg(this);
            dlg.exec();
        });
    }

    menu.exec(view->viewport()->mapToGlobal(pos));
}

void FileViewWidget::contextMenuEvent(QContextMenuEvent *event) {
    QAbstractItemView *view = currentActiveView();
    onCustomContextMenuRequested(view ? view->viewport()->mapFrom(this, event->pos()) : event->pos());
}

// Name prompt that preselects the base name, so typing replaces it and keeps the extension.
static QString askName(QWidget *parent, const QString &title, const QString &label, const QString &value, bool *ok) {
    QInputDialog dlg(parent);
    dlg.setWindowTitle(title);
    dlg.setInputMode(QInputDialog::TextInput);
    dlg.setLabelText(label);
    dlg.setTextValue(value);
    if (auto *edit = dlg.findChild<QLineEdit*>()) {
        const int dot = value.lastIndexOf('.');
        const int end = dot > 0 ? dot : value.size();
        QTimer::singleShot(0, edit, [edit, end]() { edit->setSelection(0, end); });   // after the dialog's own selectAll()
    }
    *ok = dlg.exec() == QDialog::Accepted;
    return dlg.textValue();
}

void FileViewWidget::onNewFolderAction() {
    if (refuseToWrite()) return;
    bool ok;
    QString name = askName(this, tr("New Folder"), tr("Folder Name:"), tr("New Folder"), &ok);
    if (ok && !name.trimmed().isEmpty()) {
        QString err;
        if (!m_fileOps.createNewFolder(m_sourceModel->currentDirectory(), name.trimmed(), &err))
            QMessageBox::warning(this, tr("Error"), err.isEmpty() ? tr("Failed to create folder.") : err);
        else {
            selectAfterLoad({ QDir(m_sourceModel->currentDirectory()).filePath(name.trimmed()) });
            m_sourceModel->refresh();
        }
    }
}

void FileViewWidget::onNewFileAction() {
    if (refuseToWrite()) return;
    bool ok;
    QString name = askName(this, tr("New File"), tr("File Name:"), "new_document.txt", &ok);
    if (ok && !name.trimmed().isEmpty()) {
        QString err;
        if (!m_fileOps.createNewFile(m_sourceModel->currentDirectory(), name.trimmed(), &err))
            QMessageBox::warning(this, tr("Error"), err.isEmpty() ? tr("Failed to create file.") : err);
        else {
            selectAfterLoad({ QDir(m_sourceModel->currentDirectory()).filePath(name.trimmed()) });
            m_sourceModel->refresh();
        }
    }
}

// "Make Link" in Nautilus, "Paste as link" in Dolphin: a symlink beside the original.
void FileViewWidget::onCreateLinkAction() {
    if (refuseToWrite()) return;
    const QStringList selected = selectedPaths();
    const QString dir = m_sourceModel->currentDirectory();
    if (selected.isEmpty() || !dir.startsWith('/')) return;
    const QStringList made = m_fileOps.createSymlinks(selected, dir, window() ? window() : this);
    if (made.isEmpty()) return;
    selectAfterLoad(made);
    m_sourceModel->refresh();
    emit statusMessageRequested(tr("Created %n link(s)", "", made.size()));
}

void FileViewWidget::onPasteAsLinkAction() {
    if (refuseToWrite()) return;
    const QStringList sources = getClipboardPaths();
    const QString dir = m_sourceModel->currentDirectory();
    if (sources.isEmpty() || !dir.startsWith('/')) return;
    const QStringList made = m_fileOps.createSymlinks(sources, dir, window() ? window() : this);
    if (made.isEmpty()) return;
    selectAfterLoad(made);
    m_sourceModel->refresh();
    emit statusMessageRequested(tr("Linked %n item(s) here", "", made.size()));
}

// The path as text, one per line, which is what every other file manager's Copy Path gives.
void FileViewWidget::onCopyPathAction() {
    const QStringList selected = selectedPaths();
    if (selected.isEmpty()) return;
    QGuiApplication::clipboard()->setText(selected.join('\n'));
    emit statusMessageRequested(tr("Copied %n path(s)", "", selected.size()));
}

void FileViewWidget::onCopyUriAction() {
    const QStringList selected = selectedPaths();
    if (selected.isEmpty()) return;
    QStringList uris;
    for (const QString &p : selected) uris << QUrl::fromLocalFile(p).toString(QUrl::FullyEncoded);
    QGuiApplication::clipboard()->setText(uris.join('\n'));
    emit statusMessageRequested(tr("Copied %n URI(s)", "", uris.size()));
}

static QMap<QString, QStringList> byFolder(const QStringList &paths) {
    QMap<QString, QStringList> out;
    for (const QString &p : paths) out[QFileInfo(p).absolutePath()] << p;
    return out;
}

// Copying into the same folder already yields "name (copy).ext", so duplication is just that.
void FileViewWidget::onDuplicateAction() {
    if (refuseToWrite()) return;
    const QStringList selected = selectedPaths();
    if (selected.isEmpty()) return;
    const auto folders = byFolder(selected);                          // beside each original, also in search results
    for (auto it = folders.cbegin(); it != folders.cend(); ++it)
        m_fileOps.copyFiles(it.value(), it.key(), this, [this](const JobResult &r) { selectAfterLoad(r.created); });
}

// What "Archives are read-only" means in practice: say so instead of failing halfway.
bool FileViewWidget::refuseInArchive() {
    if (!Archive::isPath(m_sourceModel->currentDirectory())) return false;
    emit statusMessageRequested(tr("Archives cannot be changed here. Extract the files first."));
    return true;
}

// What lies in the Trash is found again by its name there, so nothing in it is renamed or added.
bool FileViewWidget::refuseToWrite() {
    if (refuseInArchive()) return true;
    if (!FileOperations::isTrashPath(m_sourceModel->currentDirectory())) return false;
    emit statusMessageRequested(tr("Items in the Trash cannot be changed. Restore them first."));
    return true;
}

void FileViewWidget::setRenaming(bool on) {
    m_renaming += on ? 1 : -1;
    m_sourceModel->setReloadsPaused(m_renaming > 0);
}

bool FileViewWidget::commitRename(const QString &path, const QString &newName) {
    const QFileInfo info(path);
    const QString name = newName.trimmed();
    if (name.isEmpty() || name == info.fileName() || newName == info.fileName()) return true;
    QString err;
    if (!m_fileOps.renameFile(path, name, &err)) {
        QMessageBox::warning(this, tr("Error"), err.isEmpty() ? tr("Failed to rename.") : err);
        return false;
    }
    selectAfterLoad({ info.dir().filePath(name) });
    m_sourceModel->refresh();
    return true;
}

void FileViewWidget::onRenameAction() {
    if (m_renaming) return;
    if (refuseToWrite()) return;
    const QStringList selected = selectedPaths();
    if (selected.isEmpty()) return;
    if (selected.size() > 1) {
        onBatchRenameAction();
        return;
    }
    QAbstractItemView *view = currentActiveView();
    const QModelIndex idx = m_proxyModel->mapFromSource(m_sourceModel->index(m_sourceModel->findRowByPath(selected.first()), 0));
    if (!view || !idx.isValid() || !(idx.flags() & Qt::ItemIsEditable)) return;
    view->scrollTo(idx);
    view->setFocus();
    view->setCurrentIndex(idx);
    view->edit(idx);
}

void FileViewWidget::onBatchRenameAction() {
    if (refuseToWrite()) return;
    QStringList selected = selectedPaths();
    if (selected.isEmpty()) return;

    BatchRenameDialog dlg(selected, this);
    connect(&dlg, &BatchRenameDialog::filesRenamed, m_sourceModel, &FileSystemModel::refresh);
    dlg.exec();
}

void FileViewWidget::compressSelected(const QString &format) {
    const QStringList selected = selectedPaths();
    const QDir dir(m_sourceModel->currentDirectory());
    if (selected.isEmpty() || !dir.path().startsWith('/')) return;   // virtual locations cannot hold the archive

    const QFileInfo first(selected.first());
    QString base = first.isDir() ? first.fileName() : first.completeBaseName();
    if (selected.size() > 1) base = dir.dirName();
    if (base.isEmpty()) base = selected.size() > 1 ? QString("Archive") : first.fileName();   // ".bashrc" has no base name

    QString dest = dir.filePath(base + "." + format);
    for (int n = 1; QFile::exists(dest); ++n) dest = dir.filePath(QString("%1 (%2).%3").arg(base).arg(n).arg(format));
    m_fileOps.compressFiles(selected, dest, QString(), this, [this](const JobResult &r) { selectAfterLoad(r.created); });
}

// Name, format and, for the formats that have it, a password.
void FileViewWidget::onCreateArchiveAction() {
    const QStringList selected = selectedPaths();
    const QDir dir(m_sourceModel->currentDirectory());
    if (selected.isEmpty() || !dir.path().startsWith('/')) return;

    QDialog dlg(window());
    dlg.setWindowTitle(tr("Create Archive"));
    auto *form = new QFormLayout(&dlg);
    const QFileInfo first(selected.first());
    auto *name = new QLineEdit(selected.size() > 1 ? dir.dirName() : first.isDir() ? first.fileName() : first.completeBaseName(), &dlg);
    auto *format = new QComboBox(&dlg);
    for (const char *f : { "zip", "7z", "tar.gz", "tar.xz", "tar.zst" }) format->addItem(QString(".") + f);
    auto *password = new QLineEdit(&dlg), *again = new QLineEdit(&dlg);
    for (QLineEdit *e : { password, again }) e->setEchoMode(QLineEdit::Password);
    password->setPlaceholderText(tr("None"));
    auto *note = new QLabel(&dlg);
    note->setWordWrap(true);
    form->addRow(tr("Name:"), name);
    form->addRow(tr("Format:"), format);
    form->addRow(tr("Password:"), password);
    form->addRow(tr("Repeat password:"), again);
    form->addRow(note);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    form->addRow(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);

    const bool has7z = !QStandardPaths::findExecutable("7z").isEmpty();
    auto check = [=]() {
        const bool canLock = has7z && !format->currentText().startsWith(".tar");
        password->setEnabled(canLock);
        again->setEnabled(canLock);
        const QString typed = password->text();
        const bool oddZip = canLock && format->currentText() == ".zip"           // 7z refuses them
            && !std::all_of(typed.cbegin(), typed.cend(), [](QChar c) { return c.unicode() >= 32 && c.unicode() < 127; });
        const bool differ = canLock && password->text() != again->text();
        note->setText(differ ? tr("The passwords do not match.")
                     : !has7z ? tr("Install 7zip (the 7z command) to set a password.")
                     : oddZip ? tr("Passwords for .zip archives can only use plain English letters, digits and symbols. Choose .7z for others.")
                     : !canLock ? tr("Only .zip and .7z archives can have a password.")
                     : password->text().isEmpty() ? QString()
                     : format->currentText() == ".7z" ? tr("Contents and file names are encrypted.") : tr("Contents are encrypted; file names stay visible."));
        buttons->button(QDialogButtonBox::Ok)->setEnabled(!differ && !oddZip && !name->text().trimmed().isEmpty() && !name->text().contains('/'));
    };
    for (QLineEdit *e : { name, password, again }) connect(e, &QLineEdit::textChanged, &dlg, check);
    connect(format, &QComboBox::currentIndexChanged, &dlg, check);
    check();
    name->selectAll();
    if (dlg.exec() != QDialog::Accepted) return;

    const QString file = name->text().trimmed() + format->currentText();
    QString dest = dir.filePath(file);
    if (QFileInfo::exists(dest)) dest = TransferJob::uniqueName(dir.path(), file, false);
    m_fileOps.compressFiles(selected, dest, password->isEnabled() ? password->text() : QString(), this,
                            [this](const JobResult &r) { selectAfterLoad(r.created); });
}

static QStringList archivesIn(const QStringList &paths) {
    QStringList out;
    for (const QString &p : paths) if (Archive::isArchive(p) && QFileInfo(p).isFile()) out << p;
    return out;
}

void FileViewWidget::onExtractHereAction() {
    const QStringList archives = archivesIn(selectedPaths());
    const auto folders = byFolder(archives);
    for (auto it = folders.cbegin(); it != folders.cend(); ++it)
        m_fileOps.extractArchives(it.value(), it.key(), false, this, [this](const JobResult &r) { selectAfterLoad(r.created); });
}

void FileViewWidget::onExtractToFolderAction() {
    const QStringList archives = archivesIn(selectedPaths());
    const auto folders = byFolder(archives);
    for (auto it = folders.cbegin(); it != folders.cend(); ++it)
        m_fileOps.extractArchives(it.value(), it.key(), true, this, [this](const JobResult &r) { selectAfterLoad(r.created); });
}

void FileViewWidget::onExtractToAction() {
    const QStringList archives = archivesIn(selectedPaths());
    if (archives.isEmpty()) return;
    FilePickerDialog dlg(PickerMode::ChooseFolder, QFileInfo(archives.first()).absolutePath(), QString(), window());
    if (dlg.exec() == QDialog::Accepted) m_fileOps.extractArchives(archives, dlg.selectedPath(), false, this);
}

// ── Inside an archive ─────────────────────────────────────────────────────────

static FileJob* extractionOf(const QStringList &archivePaths, const QString &destDir) {
    QString file;
    QStringList inner;
    for (const QString &p : archivePaths) {
        QString i;
        if (Archive::splitPath(p, &file, &i)) inner << i;
    }
    if (inner.isEmpty()) return nullptr;
    const ArchiveCache &cache = ArchiveCache::instance();
    if (inner.contains(QString())) return ArchiveJob::extract({ file }, destDir, false);      // all of it
    return ArchiveJob::extractEntries(file, cache.password(file), cache.rawNames(file, inner), inner, destDir);
}

// What an encrypted zip was opened with is kept for this session, so it is asked for once.
static void rememberPassword(const QString &archivePath, const JobResult &r) {
    QString file;
    if (!r.password.isEmpty() && Archive::splitPath(archivePath, &file)) ArchiveCache::instance().rememberPassword(file, r.password);
}

void FileViewWidget::withRealFiles(const QStringList &archivePaths, const std::function<void(const QStringList &)> &use) {
    static QTemporaryDir session(QDir::tempPath() + "/bitfm-XXXXXX");      // private, and removed when BitFM quits
    static int count = 0;
    const QString dest = session.filePath(QString::number(++count));
    if (!session.isValid() || !QDir().mkpath(dest)) {
        emit statusMessageRequested(tr("Cannot create a temporary folder"));
        return;
    }
    if (FileJob *job = extractionOf(archivePaths, dest))
        FileOperations::start(job, this, [use, first = archivePaths.first()](const JobResult &r) {
            rememberPassword(first, r);
            if (r.ok && !r.created.isEmpty()) use(r.created);
        });
}

void FileViewWidget::showArchiveMenu(QMenu &menu, const QStringList &selected) {
    const QString here = m_sourceModel->currentDirectory();
    QString file;
    if (!Archive::splitPath(here, &file)) return;
    if (selected.size() == 1) {
        QAction *open = menu.addAction(ThemeManager::glyph("document-open"), tr("Open"));
        QFont bold = open->font();
        bold.setBold(true);
        open->setFont(bold);
        connect(open, &QAction::triggered, this, &FileViewWidget::openSelected);
        menu.addSeparator();
    }
    const QStringList what = selected.isEmpty() ? QStringList{ here } : selected;
    auto extractTo = [this, what](const QString &dir) {
        if (FileJob *job = extractionOf(what, dir))
            FileOperations::start(job, this, [this, first = what.first()](const JobResult &r) {
                rememberPassword(first, r);
                emit statusMessageRequested(r.message);
            });
    };
    const QString folder = QFileInfo(file).absolutePath();
    connect(menu.addAction(ThemeManager::glyph("archive-extract"), tr("Extract to \"%1\"").arg(QFileInfo(folder).fileName())), &QAction::triggered,
            this, [extractTo, folder]() { extractTo(folder); });
    connect(menu.addAction(ThemeManager::glyph("archive-extract"), tr("Extract To…")), &QAction::triggered, this, [this, extractTo, folder]() {
        FilePickerDialog dlg(PickerMode::ChooseFolder, folder, QString(), window());
        if (dlg.exec() == QDialog::Accepted) extractTo(dlg.selectedPath());
    });
    menu.addSeparator();
    if (!selected.isEmpty()) connect(menu.addAction(ThemeManager::glyph("edit-copy"), tr("Copy (Ctrl+C)")), &QAction::triggered, this, &FileViewWidget::onCopyAction);
    connect(menu.addAction(ThemeManager::glyph("edit-select-all"), tr("Select All (Ctrl+A)")), &QAction::triggered, this, &FileViewWidget::selectAll);
}

// The user's own commands, and the scripts in BitFM's scripts folder.
void FileViewWidget::addCustomActions(QMenu &menu, const QStringList &selected) {
    const QString folder = m_sourceModel->currentDirectory();
    if (m_pickerMode || !folder.startsWith('/')) return;
    const QStringList on = selected.isEmpty() ? QStringList{ folder } : selected;
    auto start = [this, on, folder](const QString &name, const QStringList &argv) {
        if (CustomAction::run(argv, on, folder)) emit statusMessageRequested(tr("Started \"%1\"").arg(name));
        else QMessageBox::warning(this, tr("Action Failed"), tr("Could not start \"%1\". Check its command in Preferences → Actions.").arg(name));
    };
    bool separated = false;
    auto separate = [&]() { if (!std::exchange(separated, true)) menu.addSeparator(); };
    for (const CustomAction &a : CustomAction::all()) {
        if (a.name.isEmpty() || a.command.isEmpty() || !a.appliesTo(on)) continue;
        separate();
        connect(menu.addAction(ThemeManager::glyph("system-run"), QString(a.name).replace('&', "&&")), &QAction::triggered, this,
                [start, a, on, folder]() { start(a.name, CustomAction::arguments(a.command, on, folder)); });
    }
    const QStringList scripts = CustomAction::scripts();
    if (scripts.isEmpty()) return;
    separate();
    QMenu *sub = menu.addMenu(ThemeManager::glyph("text-x-script"), tr("Scripts"));
    for (const QString &script : scripts) {
        const QString name = QFileInfo(script).completeBaseName();
        connect(sub->addAction(QString(name).replace('&', "&&")), &QAction::triggered, this, [start, name, script, on]() { start(name, QStringList{ script } + on); });
    }
}

static void showOutput(QWidget *parent, const QString &title, const QByteArray &text) {
    QDialog dlg(parent);
    dlg.setWindowTitle(title);
    dlg.resize(650, 450);
    auto *layout = new QVBoxLayout(&dlg);
    auto *view = new QTextEdit(&dlg);
    view->setReadOnly(true);
    view->setFontFamily("monospace");
    view->setPlainText(QString::fromUtf8(text));       // file contents: never markup
    layout->addWidget(view);
    dlg.exec();
}

void FileViewWidget::onGitDiffAction() {
    const QString dir = m_sourceModel->currentDirectory();
    const QStringList selected = selectedPaths();
    const QFileInfo target(selected.isEmpty() ? dir : selected.first());
    // git knows only the real folder, but a link is a file of its own
    const QString path = selected.isEmpty() ? target.canonicalFilePath() : QFileInfo(target.absolutePath()).canonicalFilePath() + "/" + target.fileName();
    QByteArray diff;
    if (!GitStatusProvider::run(GitStatusProvider::instance().getRepoRoot(dir),
                                { "diff", "--no-ext-diff", "--no-textconv", "--submodule=short", "--ignore-submodules=dirty", "--", path }, 2000, &diff))
        QMessageBox::warning(this, tr("Git Diff"), tr("Git could not read this repository."));
    else if (diff.isEmpty())
        QMessageBox::information(this, tr("Git Diff"), tr("No local modifications detected in '%1'.").arg(target.fileName()));
    else showOutput(this, tr("Git Diff — %1").arg(target.fileName()), diff);
}

void FileViewWidget::onGitLogAction() {
    QByteArray log;
    if (GitStatusProvider::run(GitStatusProvider::instance().getRepoRoot(m_sourceModel->currentDirectory()),
                               { "log", "--no-show-signature", "--oneline", "-n", "20" }, 2000, &log))
        showOutput(this, tr("Git Log (Recent 20 commits)"), log);
    else QMessageBox::warning(this, tr("Git Log"), tr("Git could not read this repository."));
}

void FileViewWidget::onTrashAction() {
    if (refuseInArchive()) return;
    QStringList selected = selectedPaths();
    if (selected.isEmpty()) return;

    if (FileOperations::isTrashPath(m_sourceModel->currentDirectory())) {
        onDeletePermanentlyAction();
        return;
    }
    m_fileOps.moveToTrash(selected, this);
}

void FileViewWidget::onDeletePermanentlyAction() {
    if (refuseInArchive()) return;
    QStringList selected = selectedPaths();
    if (selected.isEmpty()) return;
    if (!FileOperations::confirmDelete(this, selected, FileOperations::storageOf(selected.first()))) return;
    m_fileOps.deletePermanently(selected, this);
}

static QMimeData* createClipboardMimeData(const QStringList &paths, bool isCut) {
    QMimeData *mime = new QMimeData();
    QList<QUrl> urls;
    QString nautilusData = isCut ? "cut\n" : "copy\n";

    for (const QString &p : paths) {
        QUrl u = QUrl::fromLocalFile(p);
        urls.append(u);
        nautilusData += u.toString(QUrl::FullyEncoded) + "\n";
    }

    mime->setUrls(urls);
    mime->setData("x-special/nautilus-clipboard", nautilusData.toUtf8());
    mime->setData("x-special/gnome-copied-files", nautilusData.toUtf8());
    mime->setData("application/x-kde-cutselection", isCut ? QByteArray("1") : QByteArray("0"));
    mime->setText(paths.join("\n"));

    return mime;
}

void FileViewWidget::onCopyAction() {
    QStringList selected = selectedPaths();
    if (selected.isEmpty()) return;

    if (Archive::isPath(selected.first())) {          // other programs need real files
        withRealFiles(selected, [this](const QStringList &files) {
            QGuiApplication::clipboard()->setMimeData(createClipboardMimeData(files, false), QClipboard::Clipboard);
            emit statusMessageRequested(tr("Copied %1 item(s) to clipboard").arg(files.size()));
        });
        return;
    }

    m_clipboardPaths = selected;
    m_isCutOperation = false;

    QGuiApplication::clipboard()->setMimeData(createClipboardMimeData(selected, false), QClipboard::Clipboard);
    updateViews();

    emit statusMessageRequested(tr("Copied %1 item(s) to clipboard").arg(selected.size()));
}

void FileViewWidget::onCutAction() {
    if (refuseInArchive()) return;
    QStringList selected = selectedPaths();
    if (selected.isEmpty()) return;

    m_clipboardPaths = selected;
    m_isCutOperation = true;

    QGuiApplication::clipboard()->setMimeData(createClipboardMimeData(selected, true), QClipboard::Clipboard);
    updateViews();

    emit statusMessageRequested(tr("Cut %1 item(s)").arg(selected.size()));
}

void FileViewWidget::onPasteAction() {
    if (refuseToWrite()) return;
    if (m_pickerMode) {      // a path copied as text is where to go, not something to copy here
        const QMimeData *mime = QGuiApplication::clipboard()->mimeData();
        const QString text = mime && !mime->hasUrls() && !mime->hasFormat("x-special/gnome-copied-files")
                             && !mime->hasFormat("x-special/nautilus-clipboard") ? mime->text().trimmed() : QString();
        if (UserEnvironment::looksLikePath(text) && !text.contains('\n')) {
            emit locationPasted(text);
            return;
        }
    }
    bool isCut = false;
    QStringList srcPaths = getClipboardPaths(&isCut);
    if (srcPaths.isEmpty()) {
        emit statusMessageRequested(tr("Clipboard is empty"));
        return;
    }

    QString destDir = m_sourceModel->currentDirectory();
    const bool inFolder = destDir.startsWith('/') && QFileInfo(destDir).isDir();

    // With a single folder selected, paste lands inside it, the way Dolphin does.
    const QStringList selection = selectedPaths();
    if (selection.size() == 1 && QFileInfo(selection.first()).isDir() && !srcPaths.contains(selection.first())) {
        destDir = selection.first();
    } else if (!inFolder) {
        emit statusMessageRequested(tr("Open a folder first, then paste there."));
        return;
    }

    auto done = [this, destDir, srcPaths, isCut](const JobResult &r) {
        if (destDir == m_sourceModel->currentDirectory()) selectAfterLoad(r.created);
        bool stillCut = false;
        if (!isCut || !r.ok || getClipboardPaths(&stillCut) != srcPaths || !stillCut) return;   // something else was copied meanwhile
        QGuiApplication::clipboard()->clear();
        m_clipboardPaths.clear();
        m_isCutOperation = false;
        updateViews();
    };
    if (isCut) m_fileOps.moveFiles(srcPaths, destDir, this, done);
    else m_fileOps.copyFiles(srcPaths, destDir, this, done);
}

void FileViewWidget::onOpenInTerminalAction() {
    QString dir = m_sourceModel->currentDirectory();
    if (!dir.startsWith('/')) dir = UserEnvironment::realUserHome();
    QStringList terms = { "foot", "kitty", "ghostty", "wezterm", "ptyxis", "alacritty", "gnome-terminal", "konsole", "xfce4-terminal", "xterm" };
    if (const QString preferred = qEnvironmentVariable("TERMINAL"); !preferred.isEmpty()) terms.prepend(preferred);
    for (const QString &t : terms) {
        if (QProcess::startDetached(t, {}, dir)) return;
    }
    emit statusMessageRequested(tr("No terminal application found"));
}

void FileViewWidget::onPropertiesAction() {
    QStringList selected = selectedPaths();
    if (selected.isEmpty()) return;

    FilePropertiesDialog dlg(selected.first(), this);
    dlg.exec();
}

void FileViewWidget::dragEnterEvent(QDragEnterEvent *event) {
    if (event->mimeData()->hasUrls()) event->acceptProposedAction();
}

void FileViewWidget::dragMoveEvent(QDragMoveEvent *event) {
    if (event->mimeData()->hasUrls()) event->acceptProposedAction();
}

void FileViewWidget::dropEvent(QDropEvent *event) {
    if (!event->mimeData()->hasUrls()) return;
    QStringList sourcePaths;
    for (const QUrl &url : event->mimeData()->urls()) {
        if (url.isLocalFile()) sourcePaths.append(url.toLocalFile());
    }
    if (sourcePaths.isEmpty()) return;
    event->acceptProposedAction();
    handleDroppedFiles(sourcePaths, m_sourceModel->currentDirectory(), event->dropAction());
}

void FileViewWidget::handleDroppedFiles(const QStringList &sourcePaths, const QString &destDir, Qt::DropAction action) {
    if (sourcePaths.isEmpty() || !destDir.startsWith('/')) return;

    // Dropping items back into the folder they already live in is a no-op, not a duplicate.
    bool allSameDir = true;
    for (const QString &p : sourcePaths) {
        if (QDir::cleanPath(QFileInfo(p).absolutePath()) != QDir::cleanPath(destDir)) { allSameDir = false; break; }
    }
    if (allSameDir) return;

    const QPoint at = m_dropPos.isNull() ? QCursor::pos() : std::exchange(m_dropPos, QPoint());
    const Qt::KeyboardModifiers keys = std::exchange(m_dropModifiers, Qt::NoModifier) | QGuiApplication::keyboardModifiers();
    const bool shift = keys & Qt::ShiftModifier, ctrl = keys & Qt::ControlModifier;

    // Run after the drop event fully unwinds: a menu inside it would hold up the program dragged from.
    QTimer::singleShot(0, this, [this, sourcePaths, destDir, action, at, shift, ctrl]() {
        Qt::DropAction wanted = shift && ctrl ? Qt::LinkAction : shift ? Qt::MoveAction : ctrl ? Qt::CopyAction : action;
        if (!shift && !ctrl && AppSettings::instance().option("drop/ask", true)) {
            QMenu menu(this);
            QAction *move = menu.addAction(ThemeManager::glyph("go-jump"), tr("Move Here") + "\tShift");
            QAction *copy = menu.addAction(ThemeManager::glyph("edit-copy"), tr("Copy Here") + "\tCtrl");
            QAction *link = menu.addAction(ThemeManager::glyph("insert-link", "emblem-symbolic-link"), tr("Link Here") + "\tCtrl+Shift");
            menu.addSeparator();
            menu.addAction(ThemeManager::glyph("dialog-cancel"), tr("Cancel"));
            QAction *chosen = menu.exec(at);
            if (chosen == move) wanted = Qt::MoveAction;
            else if (chosen == copy) wanted = Qt::CopyAction;
            else if (chosen == link) wanted = Qt::LinkAction;
            else return;
        }
        if (wanted == Qt::LinkAction) {
            if (!m_fileOps.createSymlinks(sourcePaths, destDir, window()).isEmpty()) m_sourceModel->refresh();
        } else if (wanted == Qt::MoveAction) {
            m_fileOps.moveFiles(sourcePaths, destDir, this);
        } else {
            m_fileOps.copyFiles(sourcePaths, destDir, this);
        }
    });
}

// The folder under a viewport position, or empty when that is not a folder row.
// Restarts the dwell timer when the hovered folder changes; an empty folder cancels it.
void FileViewWidget::setSpringTarget(const QString &folder) {
    if (folder == m_springPath) return;
    m_springPath = folder;
    if (folder.isEmpty()) m_springTimer.stop();
    else m_springTimer.start();
}

QString FileViewWidget::folderAtViewportPos(QObject *viewport, const QPoint &pos) const {
    QAbstractItemView *v = currentActiveView();
    if (!v || viewport != v->viewport()) return {};
    const QModelIndex idx = v->indexAt(pos);
    if (!idx.isValid()) return {};
    const FileItem *item = m_sourceModel->itemForIndex(m_proxyModel->mapToSource(idx));
    return (item && item->isDirectory) ? item->absolutePath : QString();
}

bool FileViewWidget::eventFilter(QObject *watched, QEvent *event) {
    if (watched == m_tableView || watched == m_tableView->viewport() ||
        watched == m_listView || watched == m_listView->viewport() ||
        watched == m_compactView || (m_compactView && watched == m_compactView->viewport()) ||
        watched == this || watched == m_stackedWidget)
    {
        switch (event->type()) {
        case QEvent::DragMove:
            setSpringTarget(folderAtViewportPos(watched, static_cast<QDragMoveEvent*>(event)->position().toPoint()));
            break;
        case QEvent::Drop:
            m_dropModifiers = static_cast<QDropEvent*>(event)->modifiers();
            m_dropPos = static_cast<QWidget*>(watched)->mapToGlobal(static_cast<QDropEvent*>(event)->position().toPoint());
            [[fallthrough]];
        case QEvent::DragLeave:
            setSpringTarget(QString());
            break;
        default: break;
        }

        // The mouse's side buttons walk the history, like a browser.
        if (event->type() == QEvent::MouseButtonPress) {
            const Qt::MouseButton b = static_cast<QMouseEvent*>(event)->button();
            if (b == Qt::BackButton)    { emit backRequested();    return true; }
            if (b == Qt::ForwardButton) { emit forwardRequested(); return true; }
            if (b == Qt::LeftButton && watched == m_tableView->viewport() && toggleFolderAt(static_cast<QMouseEvent*>(event)->pos())) return true;
        }
        // Middle-click a folder opens it in a new tab, as in every tabbed file manager.
        if (event->type() == QEvent::MouseButtonRelease && static_cast<QMouseEvent*>(event)->button() == Qt::MiddleButton) {
            QAbstractItemView *v = currentActiveView();
            if (v && watched == v->viewport()) {
                const QModelIndex idx = v->indexAt(static_cast<QMouseEvent*>(event)->pos());
                if (const FileItem *item = idx.isValid() ? m_sourceModel->itemForIndex(m_proxyModel->mapToSource(idx)) : nullptr) {
                    if (item->isDirectory) { emit openInNewTabRequested(item->absolutePath); return true; }
                }
            }
        }
        if (event->type() == QEvent::MouseButtonDblClick && watched == m_tableView->viewport()
            && toggleFolderAt(static_cast<QMouseEvent*>(event)->pos())) return true;       // two quick clicks, not an open
        if (event->type() == QEvent::Wheel) {
            QWheelEvent *we = static_cast<QWheelEvent*>(event);
            if (we->modifiers() & Qt::ControlModifier) {
                int delta = we->angleDelta().y();
                int mag = zoomStep(m_currentGridSize);
                int step = (delta > 0) ? mag : -mag;
                int newSize = qBound(24, m_currentGridSize + step, 192);
                if (newSize != m_currentGridSize) {
                    setGridIconSize(newSize);
                }
                return true;
            }
        } else if (event->type() == QEvent::KeyPress) {
            if (handleKey(static_cast<QKeyEvent*>(event))) return true;
        }
    }

    if (watched == m_tableView->viewport()) {
        if (event->type() == QEvent::MouseMove) {
            QMouseEvent *me = static_cast<QMouseEvent*>(event);
            QModelIndex idx = m_tableView->indexAt(me->pos());
            if (m_rowDelegate) m_rowDelegate->setHoveredRow(idx.isValid() ? idx.row() : -1);
        } else if (event->type() == QEvent::Leave) {
            if (m_rowDelegate) m_rowDelegate->setHoveredRow(-1);
        }
    } else if (watched == m_listView->viewport() || (m_compactView && watched == m_compactView->viewport())) {
        if (event->type() == QEvent::Resize) {
            updateGridGeometry();
        }
    }
    return QWidget::eventFilter(watched, event);
}

void FileViewWidget::keyPressEvent(QKeyEvent *event) {
    if (handleKey(event)) event->accept();
    else QWidget::keyPressEvent(event);
}

bool FileViewWidget::handleKey(QKeyEvent *ke) {
    if (m_renaming) return true;   // Enter reaches the view after the name editor is done with it
    bool isCtrl = (ke->modifiers() & Qt::ControlModifier);
    // In the main window these keys belong to the actions, where the user can change them. One that
    // still arrives here has been given up, and must not do its old work.
    if (!m_pickerMode && ActionRegistry::instance().action("file.copy")) {
        for (const auto key : { QKeySequence::Copy, QKeySequence::Cut, QKeySequence::Paste, QKeySequence::SelectAll }) if (ke->matches(key)) return true;
        if (ke->key() == Qt::Key_Delete || ke->key() == Qt::Key_F2) return true;
    }
    if (ke->matches(QKeySequence::Copy) || (isCtrl && ke->key() == Qt::Key_C)) {
        onCopyAction();
        return true;
    } else if (ke->matches(QKeySequence::Cut) || (isCtrl && ke->key() == Qt::Key_X)) {
        onCutAction();
        return true;
    } else if (ke->matches(QKeySequence::Paste) || (isCtrl && ke->key() == Qt::Key_V)) {
        onPasteAction();
        return true;
    } else if (ke->matches(QKeySequence::SelectAll) || (isCtrl && ke->key() == Qt::Key_A)) {
        selectAll();
        return true;
    } else if (ke->key() == Qt::Key_Delete) {
        if (ke->modifiers() & Qt::ShiftModifier) onDeletePermanentlyAction();
        else onTrashAction();
        return true;
    } else if (ke->key() == Qt::Key_F2) {
        if (ke->modifiers() & Qt::ShiftModifier) onBatchRenameAction();
        else onRenameAction();
        return true;
    } else if (ke->key() == Qt::Key_Return || ke->key() == Qt::Key_Enter) {
        openSelected();
        return true;
    } else if (!m_pickerMode && ke->key() == Qt::Key_Space) {
        emit previewRequested();
        return true;
    } else if (ke->key() == Qt::Key_Escape) {
        QAbstractItemView *v = currentActiveView();
        if (!v || !v->selectionModel() || !v->selectionModel()->hasSelection()) return false;   // nothing to clear: let a dialog close
        v->clearSelection();
        return true;
    } else if (ke->key() == Qt::Key_Backspace) {
        if (const QString up = FileSystemModel::parentOf(m_sourceModel->currentDirectory()); !up.isEmpty()) emit openPathRequested(up);
        return true;
    } else if ((ke->key() == Qt::Key_Right || ke->key() == Qt::Key_Left) && !(ke->modifiers() & ~Qt::KeypadModifier)) {
        return unfoldKey(ke->key());
    } else if (!m_pickerMode && !isCtrl && !(ke->modifiers() & Qt::AltModifier)) {
        if (ke->key() == Qt::Key_J) {
            QAbstractItemView *v = currentActiveView();
            if (v && v->model()) {
                QModelIndex cur = v->currentIndex();
                int nextRow = cur.isValid() ? qMin(cur.row() + 1, v->model()->rowCount() - 1) : 0;
                QModelIndex nextIdx = v->model()->index(nextRow, 0);
                if (nextIdx.isValid()) {
                    v->setCurrentIndex(nextIdx);
                    v->selectionModel()->select(nextIdx, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
                    v->scrollTo(nextIdx);
                }
            }
            return true;
        } else if (ke->key() == Qt::Key_K) {
            QAbstractItemView *v = currentActiveView();
            if (v && v->model()) {
                QModelIndex cur = v->currentIndex();
                int prevRow = cur.isValid() ? qMax(0, cur.row() - 1) : 0;
                QModelIndex prevIdx = v->model()->index(prevRow, 0);
                if (prevIdx.isValid()) {
                    v->setCurrentIndex(prevIdx);
                    v->selectionModel()->select(prevIdx, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
                    v->scrollTo(prevIdx);
                }
            }
            return true;
        } else if (ke->key() == Qt::Key_H) {
            if (const QString up = FileSystemModel::parentOf(m_sourceModel->currentDirectory()); !up.isEmpty()) emit openPathRequested(up);
            return true;
        } else if (ke->key() == Qt::Key_L) {
            QStringList selected = selectedPaths();
            if (!selected.isEmpty()) {
                emit openPathRequested(selected.first());
            }
            return true;
        } else if (ke->key() == Qt::Key_Slash) {
            emit searchRequested();
            return true;
        } else if (ke->key() == Qt::Key_G) {
            QAbstractItemView *v = currentActiveView();
            if (v && v->model() && v->model()->rowCount() > 0) {
                int targetRow = (ke->modifiers() & Qt::ShiftModifier) ? (v->model()->rowCount() - 1) : 0;
                QModelIndex idx = v->model()->index(targetRow, 0);
                if (idx.isValid()) {
                    v->setCurrentIndex(idx);
                    v->selectionModel()->select(idx, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
                    v->scrollTo(idx);
                }
            }
            return true;
        } else if (ke->key() == Qt::Key_Period) {
            AppSettings::instance().setShowHiddenFiles(!m_sourceModel->showHidden());
            return true;
        }
    }
    return false;
}
