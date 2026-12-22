#include "QuickPreviewDialog.h"
#include <QScreen>
#include <QGuiApplication>
#include <QShowEvent>
#include <QPointer>
#include <QTemporaryDir>
#include "ThemeManager.h"
#include "ThumbnailProvider.h"
#include "Sandbox.h"
#include "VfsTypes.h"
#include <QFileInfo>
#include <QMimeDatabase>
#include <QImageReader>
#include <QDesktopServices>
#include <QUrl>
#include <QDir>
#include <QFile>
#include <QProcess>
#include <QPainter>
#include <QPainterPath>
#include <QRegularExpression>
#include <QThreadPool>
#include "AppLauncher.h"
#include "MemoryTrim.h"
#include "Archive.h"
#include <QLocale>
#include <QTextDocument>
#include <QHash>

static QString highlightCodeSyntax(const QString &sourceCode) {
    QString escaped = sourceCode.toHtmlEscaped();
    QStringList lines = escaped.split('\n');
    QString result;
    result.reserve(escaped.size() * 2);
    result.append("<pre style='font-family: monospace, monospace; font-size: 13px; line-height: 1.5; margin: 0; color: BASEINK;'>");

    static const QRegularExpression stringRegex("(&quot;.*?&quot;|&#39;.*?&#39;|\".*?\"|'.*?')");
    static const QRegularExpression numberRegex("\\b(\\d+(\\.\\d+)?([eE][+-]?\\d+)?|0x[0-9a-fA-F]+)\\b");
    static const QRegularExpression keywordRegex("\\b(fn|def|func|function|class|struct|enum|interface|type|impl|trait|pub|private|public|protected|let|const|var|mut|val|auto|if|else|elif|for|while|loop|match|switch|case|break|continue|return|yield|import|from|export|use|include|package|namespace|typedef|using|template|typename|static|inline|virtual|override|final|async|await|try|catch|throw|finally|raise|except|with|as|in|is|not|and|or|nullptr|null|nil|None|true|false|True|False|self|this|super)\\b");
    static const QRegularExpression typeRegex("\\b(int|float|double|bool|char|void|size_t|uint|uint8_t|uint16_t|uint32_t|uint64_t|int8_t|int16_t|int32_t|int64_t|QString|QVector|QList|QMap|QSet|QByteArray|QObject|QWidget|String|str|list|dict|set|tuple|Option|Result|Vec|usize|isize|u8|u16|u32|u64|i8|i16|i32|i64|f32|f64)\\b");

    static const QRegularExpression token("(?<str>" + stringRegex.pattern() + ")|(?<key>" + keywordRegex.pattern() + ")|(?<type>" + typeRegex.pattern()
                                          + ")|(?<num>" + numberRegex.pattern() + ")");

    int lineNum = 1;
    for (QString line : lines) {
        QString trimmed = line.trimmed();
        if (trimmed.startsWith("//") || trimmed.startsWith("#") || trimmed.startsWith("--") || trimmed.startsWith(";")) {
            line = QString("<span style='color: #6c7086; font-style: italic;'>%1</span>").arg(line);
        } else {
            // One pass, so the numbers in a tag just inserted are not coloured in turn.
            QString out;
            qsizetype last = 0;
            for (auto it = token.globalMatch(line); it.hasNext();) {
                const auto m = it.next();
                const char *style = m.hasCaptured("str") ? "color: #a6e3a1;" : m.hasCaptured("key") ? "color: #cba6f7; font-weight: 600;"
                                  : m.hasCaptured("type") ? "color: #f9e2af;" : "color: #fab387;";
                out += QStringView(line).mid(last, m.capturedStart() - last);
                out += QString("<span style='%1'>%2</span>").arg(style, m.captured());
                last = m.capturedEnd();
            }
            line = out + line.mid(last);
        }
        result.append(QString("<span style='color: GUTTERINK;'>%1</span>&nbsp;&nbsp;&nbsp;%2\n")
            .arg(lineNum, 4, 10, QChar(' '))
            .arg(line));
        lineNum++;
    }
    result.append("</pre>");
    return ThemeManager::inkHtml(result).replace("BASEINK", ThemeManager::TEXT_PRIMARY).replace("GUTTERINK", ThemeManager::TEXT_MUTED);
}

static QPixmap drawPlayBadge(const QPixmap &src);

QuickPreviewDialog::QuickPreviewDialog(QWidget *parent)
    : QDialog(parent, Qt::Dialog | Qt::FramelessWindowHint)
{
    setAttribute(Qt::WA_TranslucentBackground);
    setupUi();
    fitToScreen();
}

// Most of the screen: a preview should read like the file, not a thumbnail of it. Sized before
// the first show (Wayland compositors take the initial size, not a later resize) and again on
// every show in case the window moved to another screen.
void QuickPreviewDialog::fitToScreen() {
    QScreen *scr = screen() ? screen() : QGuiApplication::primaryScreen();
    if (!scr) return;
    const QRect avail = scr->availableGeometry();
    const QSize want(avail.width() * 0.8, avail.height() * 0.85);
    setMinimumSize(want * 0.6);
    resize(want);
    move(avail.center() - QRect(QPoint(), want).center());
}

void QuickPreviewDialog::showEvent(QShowEvent *event) {
    fitToScreen();
    QDialog::showEvent(event);
}

// The dialog is kept for the next preview; the picture in it, tens of megabytes, is not.
void QuickPreviewDialog::hideEvent(QHideEvent *event) {
    QDialog::hideEvent(event);
    if (event->spontaneous()) return;      // minimised or on another workspace: it comes back as it was
    m_currentFilePath.clear();             // a page or frame still loading is no longer wanted
    m_source = QPixmap();
    m_imagePreview->clear();
    m_textPreview->clear();
    MemoryTrim::soon();
}

// Keep the source and refit it to whatever size the preview label has now.
void QuickPreviewDialog::setImage(const QPixmap &pix, bool playBadge) {
    m_source = pix;
    m_sourceBadge = playBadge;
    fitImage();
}

void QuickPreviewDialog::fitImage() {
    if (m_source.isNull()) return;
    const QSize area = m_imagePreview->contentsRect().size() - QSize(40, 40);
    if (area.width() < 64 || area.height() < 64) return;        // not laid out yet: its resize comes next
    const qreal dpr = devicePixelRatioF();
    QSize px = m_source.size();
    if (px.width() > area.width() * dpr || px.height() > area.height() * dpr) px = px.scaled(area * dpr, Qt::KeepAspectRatio);
    QPixmap pic = px == m_source.size() ? m_source : m_source.scaled(px, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    pic.setDevicePixelRatio(dpr);
    const QSizeF size = pic.deviceIndependentSize();
    const int pad = m_paper ? 10 : 0;
    QPixmap out(((size + QSizeF(2 * pad, 2 * pad)) * dpr).toSize());
    out.setDevicePixelRatio(dpr);
    out.fill(Qt::transparent);
    QPainter p(&out);
    p.setRenderHint(QPainter::Antialiasing);
    const QRectF r(QPointF(pad, pad), size);
    for (int i = pad; i > 0; --i) {             // a page lifted off the background
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(0, 0, 0, 7));
        p.drawRoundedRect(r.adjusted(-i, -i + 2, i, i), i, i);
    }
    if (m_checker && pic.hasAlphaChannel()) {   // so transparent parts read as transparent
        const QColor base = ThemeManager::toColor(ThemeManager::BG_BASE);
        const QColor alt = ThemeManager::isDark() ? base.lighter(140) : base.darker(108);
        p.fillRect(r, base);
        const int cell = 10;
        for (int y = 0; y * cell < size.height(); ++y)
            for (int x = (y % 2); x * cell < size.width(); x += 2)
                p.fillRect(r.intersected(QRectF(r.x() + x * cell, r.y() + y * cell, cell, cell)), alt);
    }
    p.drawPixmap(r.topLeft(), pic);
    if (m_paper) {
        p.setPen(QPen(ThemeManager::toColor(ThemeManager::BORDER), 1));
        p.setBrush(Qt::NoBrush);
        p.drawRect(r.adjusted(0.5, 0.5, -0.5, -0.5));
    }
    p.end();
    m_imagePreview->setPixmap(m_sourceBadge ? drawPlayBadge(out) : out);
}

bool QuickPreviewDialog::eventFilter(QObject *watched, QEvent *event) {
    if (watched == m_imagePreview && event->type() == QEvent::Resize) fitImage();
    return QDialog::eventFilter(watched, event);
}

static QPixmap iconArt(const QIcon &icon, int side, qreal dpr) {
    return icon.pixmap(QSize(side, side), dpr);
}

// A cover with rounded corners, cropped to a square.
static QPixmap coverArt(const QImage &img, int side, qreal dpr) {
    QPixmap out(QSize(side, side) * dpr);
    out.setDevicePixelRatio(dpr);
    out.fill(Qt::transparent);
    QPainter p(&out);
    p.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform);
    QPainterPath clip;
    clip.addRoundedRect(QRectF(0, 0, side, side), 14, 14);
    p.setClipPath(clip);
    const QImage fill = img.scaled(QSize(side, side) * dpr, Qt::KeepAspectRatioByExpanding, Qt::SmoothTransformation);
    p.drawImage(QRectF(0, 0, side, side), fill, QRectF((fill.width() - side * dpr) / 2, (fill.height() - side * dpr) / 2, side * dpr, side * dpr));
    return out;
}

static QString clockText(double secs) {
    const int t = int(secs);
    return t >= 3600 ? QString("%1:%2:%3").arg(t / 3600).arg(t / 60 % 60, 2, 10, QChar('0')).arg(t % 60, 2, 10, QChar('0'))
                     : QString("%1:%2").arg(t / 60).arg(t % 60, 2, 10, QChar('0'));
}

static QString homeShort(const QString &path) {
    const QString home = QDir::homePath();
    return path == home || path.startsWith(home + "/") ? "~" + path.mid(home.size()) : path;
}

// What stands in for things with no picture of their own: a large icon or cover, a title, a line or two.
void QuickPreviewDialog::setPlaceholder(const QPixmap &art, const QString &title, const QString &detail) {
    m_source = QPixmap();
    m_textPreview->hide();
    m_imagePreview->show();
    const qreal dpr = devicePixelRatioF();
    const QSizeF artSize = art.deviceIndependentSize();
    QFont titleFont = font();
    titleFont.setPointSizeF(font().pointSizeF() + 4);
    titleFont.setWeight(QFont::DemiBold);
    const QFont detailFont = font();
    const QFontMetrics tfm(titleFont), dfm(detailFont);
    const QStringList lines = detail.isEmpty() ? QStringList() : detail.split('\n');
    const int width = 560;
    const int height = int(artSize.height()) + 24 + tfm.height() + 8 + int(lines.size()) * (dfm.height() + 3);
    QPixmap out(QSize(width, height) * dpr);
    out.setDevicePixelRatio(dpr);
    out.fill(Qt::transparent);
    QPainter p(&out);
    p.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform | QPainter::TextAntialiasing);
    p.drawPixmap(QPointF((width - artSize.width()) / 2, 0), art);
    int y = int(artSize.height()) + 24;
    p.setFont(titleFont);
    p.setPen(ThemeManager::toColor(ThemeManager::TEXT_PRIMARY));
    p.drawText(QRect(0, y, width, tfm.height()), Qt::AlignCenter, tfm.elidedText(title, Qt::ElideMiddle, width));
    y += tfm.height() + 8;
    p.setFont(detailFont);
    p.setPen(ThemeManager::toColor(ThemeManager::TEXT_SECONDARY));
    for (const QString &line : lines) {
        p.drawText(QRect(0, y, width, dfm.height()), Qt::AlignCenter, dfm.elidedText(line, Qt::ElideRight, width));
        y += dfm.height() + 3;
    }
    p.end();
    m_imagePreview->setPixmap(out);
}

struct ListRow { QString name; bool dir = false; qint64 size = 0; QDateTime modified; };

// A folder's or an archive's contents as a table, with each kind's icon.
void QuickPreviewDialog::showListing(const QVector<ListRow> &rows, int hidden) {
    m_imagePreview->hide();
    m_textPreview->show();
    QTextDocument *doc = m_textPreview->document();
    doc->clear();
    const qreal dpr = devicePixelRatioF();
    QMimeDatabase db;
    QString html = QString("<div style=\"font-family: '%1'; font-size: %2px;\"><table width='100%' cellspacing='0' cellpadding='4'>")
                       .arg(font().family()).arg(ThemeManager::baseFontSize());
    for (const ListRow &row : rows) {
        const QString icon = row.dir ? "folder" : db.mimeTypeForFile(row.name, QMimeDatabase::MatchExtension).iconName();
        const QUrl key("icon:" + icon);
        if (doc->resource(QTextDocument::ImageResource, key).isNull())
            doc->addResource(QTextDocument::ImageResource, key,
                             QIcon::fromTheme(icon, QIcon::fromTheme(row.dir ? "folder" : "text-x-generic")).pixmap(QSize(18, 18), dpr).toImage());
        html += QString("<tr><td width='28'><img src='%1' width='18' height='18'></td><td style='color:%2'>%3</td>"
                        "<td align='right' style='color:%4'>%5</td><td align='right' width='170' style='color:%4'>%6</td></tr>")
                    .arg(key.toString(), ThemeManager::TEXT_PRIMARY, row.name.toHtmlEscaped(), ThemeManager::TEXT_MUTED,
                         row.dir ? QString() : FileItem::formatFileSize(row.size),
                         row.modified.isValid() ? QLocale().toString(row.modified, QLocale::ShortFormat) : QString());
    }
    if (hidden > 0)
        html += QString("<tr><td></td><td colspan='3' style='color:%1'>%2</td></tr>").arg(ThemeManager::TEXT_MUTED, tr("and %n more", "", hidden));
    m_textPreview->setHtml(html + "</table></div>");
}

void QuickPreviewDialog::resizeEvent(QResizeEvent *event) {
    QDialog::resizeEvent(event);    // the preview refits on its own resize
}

void QuickPreviewDialog::setupUi() {
    QVBoxLayout *rootLayout = new QVBoxLayout(this);
    rootLayout->setContentsMargins(10, 10, 10, 10);

    QWidget *card = new QWidget(this);
    card->setObjectName("PreviewCard");
    card->setStyleSheet(ThemeManager::css(QString(
        "#PreviewCard {"
        "  background-color: %1;"
        "  border: 1px solid %2;"
        "  border-radius: 12px;"
        "}"
    ).arg(ThemeManager::DIALOG_BG).arg(ThemeManager::BORDER)));

    QVBoxLayout *cardLayout = new QVBoxLayout(card);
    cardLayout->setContentsMargins(18, 14, 18, 14);
    cardLayout->setSpacing(10);

    // Header bar
    QHBoxLayout *headerLayout = new QHBoxLayout();
    headerLayout->setSpacing(8);

    QVBoxLayout *titleLayout = new QVBoxLayout();
    titleLayout->setSpacing(2);

    m_titleLabel = new QLabel(card);
    QFont tf = m_titleLabel->font();
    tf.setBold(true);
    tf.setPointSize(13);
    m_titleLabel->setFont(tf);
    m_titleLabel->setStyleSheet(ThemeManager::css(QString("color: %1; background: transparent;").arg(ThemeManager::TEXT_PRIMARY)));
    titleLayout->addWidget(m_titleLabel);

    m_subtitleLabel = new QLabel(card);
    m_subtitleLabel->setStyleSheet(ThemeManager::css(QString("color: %1; font-size: 11px; background: transparent;").arg(ThemeManager::TEXT_MUTED)));
    titleLayout->addWidget(m_subtitleLabel);

    headerLayout->addLayout(titleLayout, 1);

    m_openBtn = new QPushButton(ThemeManager::glyph("document-open"), tr("Open"), card);
    m_openBtn->setStyleSheet(ThemeManager::css(QString(
        "QPushButton {"
        "  background: %1;"
        "  color: %2;"
        "  border: 1px solid %3;"
        "  border-radius: 6px;"
        "  padding: 5px 14px;"
        "  font-weight: 500;"
        "}"
        "QPushButton:hover {"
        "  background: %4;"
        "}"
    ).arg(ThemeManager::BG_OVERLAY)
     .arg(ThemeManager::TEXT_PRIMARY)
     .arg(ThemeManager::BORDER)
     .arg(ThemeManager::BG_HOVER)));
    connect(m_openBtn, &QPushButton::clicked, this, [this]() {
        if (!m_currentFilePath.isEmpty()) {
            AppLauncher::instance().openPath(m_currentFilePath);
            accept();
        }
    });
    headerLayout->addWidget(m_openBtn);

    m_closeBtn = new QPushButton(card);
    m_closeBtn->setIcon(ThemeManager::glyph("window-close"));
    m_closeBtn->setIconSize(QSize(16, 16));
    m_closeBtn->setToolTip(tr("Close (Space)"));
    m_closeBtn->setFixedSize(28, 28);
    m_closeBtn->setCursor(Qt::PointingHandCursor);
    m_closeBtn->setStyleSheet(ThemeManager::css(QString(
        "QPushButton {"
        "  background: transparent;"
        "  color: %1;"
        "  border: none;"
        "  border-radius: 6px;"
        "  font-size: 13px;"
        "}"
        "QPushButton:hover {"
        "  background: %2;"
        "  color: %3;"
        "}"
    ).arg(ThemeManager::TEXT_SECONDARY, ThemeManager::ACCENT_SOFT, ThemeManager::TEXT_PRIMARY)));
    connect(m_closeBtn, &QPushButton::clicked, this, &QuickPreviewDialog::reject);
    headerLayout->addWidget(m_closeBtn);

    cardLayout->addLayout(headerLayout);

    // Body: Image/Video/PDF or Text
    m_imagePreview = new QLabel(card);
    m_imagePreview->setAlignment(Qt::AlignCenter);
    m_imagePreview->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    m_imagePreview->setStyleSheet(ThemeManager::css(QString(
        "QLabel {"
        "  background-color: %1;"
        "  border: 1px solid %2;"
        "  border-radius: 10px;"
        "}"
    ).arg(ThemeManager::BG_BASE).arg(ThemeManager::BORDER)));
    m_imagePreview->installEventFilter(this);
    cardLayout->addWidget(m_imagePreview, 1);

    m_textPreview = new QTextEdit(card);
    m_textPreview->setReadOnly(true);
    m_textPreview->setFontFamily("monospace");
    m_textPreview->setStyleSheet(ThemeManager::css(QString(
        "QTextEdit {"
        "  background-color: %1;"
        "  color: %2;"
        "  border: 1px solid %3;"
        "  border-radius: 10px;"
        "  padding: 14px 16px;"
        "  font-family: monospace;"
        "  font-size: 13px;"
        "}"
    ).arg(ThemeManager::BG_BASE)
     .arg(ThemeManager::TEXT_PRIMARY)
     .arg(ThemeManager::BORDER)));
    cardLayout->addWidget(m_textPreview, 1);

    // Footer info
    m_infoLabel = new QLabel(card);
    m_infoLabel->setStyleSheet(ThemeManager::css(QString("color: %1; font-size: 11px; background: transparent;").arg(ThemeManager::TEXT_MUTED)));
    m_infoLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);   // a long path must not widen the window
    m_infoLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    cardLayout->addWidget(m_infoLabel);

    rootLayout->addWidget(card);
}

void QuickPreviewDialog::previewFile(const QString &filePath) {
    m_currentFilePath = filePath;
    updatePreview();
}

static QPixmap drawPlayBadge(const QPixmap &src) {
    QPixmap result = src;
    QPainter p(&result);
    p.setRenderHint(QPainter::Antialiasing, true);

    const int cx = int(result.deviceIndependentSize().width() / 2);
    const int cy = int(result.deviceIndependentSize().height() / 2);
    int radius = 32;

    // Draw dark frosted circle
    p.setBrush(QColor(20, 20, 30, 190));
    p.setPen(QPen(QColor(255, 255, 255, 160), 2));
    p.drawEllipse(QPoint(cx, cy), radius, radius);

    // Draw play triangle
    QPainterPath triangle;
    triangle.moveTo(cx - 8, cy - 14);
    triangle.lineTo(cx + 14, cy);
    triangle.lineTo(cx - 8, cy + 14);
    triangle.closeSubpath();

    p.setBrush(Qt::white);
    p.setPen(Qt::NoPen);
    p.fillPath(triangle, Qt::white);

    return result;
}

void QuickPreviewDialog::updatePreview() {
    QFileInfo info(m_currentFilePath);
    if (!info.exists()) {
        reject();
        return;
    }

    m_source = QPixmap();
    m_sourceBadge = m_checker = m_paper = false;
    m_imagePreview->clear();
    m_titleLabel->setText(FileItem::displayName(info.fileName()));
    QMimeDatabase mimeDb;
    QMimeType mime = mimeDb.mimeTypeForFile(m_currentFilePath);
    QString mimeName = mime.comment().isEmpty() ? mime.name() : mime.comment();
    const QString modified = QLocale().toString(info.lastModified(), QLocale::ShortFormat);
    const QString where = homeShort(info.absoluteFilePath());
    const qreal dpr = devicePixelRatioF();

    m_subtitleLabel->setText(info.isDir() ? QString("%1 · %2").arg(mimeName, modified)
                                          : QString("%1 · %2 · %3").arg(mimeName, FileItem::formatFileSize(info.size()), modified));
    m_infoLabel->setText(info.isWritable() ? where : tr("%1 · read-only").arg(where));

    QString mimeType = mime.name().toLower();
    QString ext = info.suffix().toLower();
    bool isImage = mimeType.startsWith("image/");
    bool isVideo = mimeType.startsWith("video/") || (ext == "webm" || ext == "mp4" || ext == "mkv" || ext == "avi" || ext == "mov" || ext == "flv");
    bool isAudio = mimeType.startsWith("audio/") || (ext == "mp3" || ext == "flac" || ext == "ogg" || ext == "wav" || ext == "m4a");
    bool isPdf = (ext == "pdf");
    bool isText = mimeType.startsWith("text/") ||
                  mimeType == "application/json" ||
                  mimeType == "application/javascript" ||
                  mimeType == "application/xml" ||
                  mimeType == "application/x-yaml" ||
                  mimeType == "application/x-sh" ||
                  mimeType == "application/x-desktop" ||
                  mimeType == "application/x-lua" ||
                  mimeType == "application/x-python" ||
                  ext == "txt" || ext == "md" || ext == "json" || ext == "cpp" || ext == "h" || ext == "c" || ext == "py" || ext == "js" || ext == "ts" || ext == "rs" || ext == "go" || ext == "sh" || ext == "lua" || ext == "css" || ext == "html" || ext == "log" || ext == "conf" || ext == "ini" || ext == "yaml" || ext == "yml" || ext == "desktop";
    const bool isFile = info.isFile();                 // reading a pipe or a device may never end
    if (!isFile) isImage = isVideo = isAudio = isPdf = isText = false;
    const QIcon kindIcon = QIcon::fromTheme(mime.iconName(), QIcon::fromTheme(mime.genericIconName(), QIcon::fromTheme("application-octet-stream")));
    const QString filePath = m_currentFilePath;
    const qint64 fileSize = info.size();
    QPointer<QuickPreviewDialog> self(this);

    if (isVideo) {
        setPlaceholder(iconArt(QIcon::fromTheme("video-x-generic", kindIcon), 160, dpr), mimeName, tr("Loading preview…"));

        QThreadPool::globalInstance()->start([self, filePath, fileSize]() {
            QTemporaryDir tmpDir;
            QString tmpOut = tmpDir.filePath("frame.jpg");
            if (!Sandbox::run("ffmpegthumbnailer", { "-i", filePath, "-o", tmpOut, "-s", "1280", "-q", "8" }, filePath, tmpDir.path(), 3000)
                || !QFile::exists(tmpOut))
                Sandbox::run("ffmpeg", { "-protocol_whitelist", "file", "-ss", "00:00:01", "-i", filePath, "-vframes", "1", "-vf", "scale=1280:-1", tmpOut, "-y" },
                             filePath, tmpDir.path(), 3000);
            const QImage frame(tmpOut, "JPG");
            QByteArray facts;

            Sandbox::run("ffprobe", { "-v", "error", "-protocol_whitelist", "file", "-show_entries", "format=duration:stream=width,height,codec_name", "-of", "default=noprint_wrappers=1", filePath },
                         filePath, {}, 2000, &facts);
            int vidWidth = 0, vidHeight = 0;
            double durationSec = 0;
            QString codec;
            for (const QString &line : QString::fromUtf8(facts).split('\n')) {
                if (line.startsWith("width=") && !vidWidth) vidWidth = line.mid(6).toInt();
                else if (line.startsWith("height=") && !vidHeight) vidHeight = line.mid(7).toInt();
                else if (line.startsWith("duration=")) durationSec = line.mid(9).toDouble();
                else if (line.startsWith("codec_name=") && codec.isEmpty()) codec = line.mid(11).toUpper();
            }

            if (!self) return;
            QMetaObject::invokeMethod(self, [self, filePath, frame, vidWidth, vidHeight, durationSec, codec, fileSize]() {
                if (!self || self->m_currentFilePath != filePath) return;
                QStringList facts;
                if (vidWidth > 0) facts << QString("%1 × %2").arg(vidWidth).arg(vidHeight);
                if (durationSec > 0) facts << clockText(durationSec);
                if (!codec.isEmpty()) facts << codec;
                facts << FileItem::formatFileSize(fileSize);
                if (!frame.isNull()) self->setImage(QPixmap::fromImage(frame), true);
                else self->setPlaceholder(iconArt(QIcon::fromTheme("video-x-generic"), 160, self->devicePixelRatioF()), tr("No picture available"), facts.join(" · "));
                self->m_infoLabel->setText(facts.join(" · ") + " · " + homeShort(filePath));
            });
        });

    } else if (isPdf) {
        setPlaceholder(iconArt(QIcon::fromTheme("application-pdf", kindIcon), 160, dpr), mimeName, tr("Loading first page…"));
        m_paper = true;

        QThreadPool::globalInstance()->start([self, filePath]() {
            QTemporaryDir tmpDir;
            QString tmpPrefix = tmpDir.filePath("page");
            Sandbox::run("pdftoppm", { "-png", "-scale-to", "2048", "-f", "1", "-l", "1", "-singlefile", filePath, tmpPrefix },
                         filePath, tmpDir.path(), 4000);
            const QImage pdfImg(tmpPrefix + ".png", "PNG");
            QByteArray facts;
            Sandbox::run("pdfinfo", { filePath }, filePath, {}, 2000, &facts);
            int pages = 0;
            for (const QString &line : QString::fromUtf8(facts).split('\n'))
                if (line.startsWith("Pages:")) pages = line.mid(6).trimmed().toInt();
            if (!self) return;
            QMetaObject::invokeMethod(self, [self, filePath, pdfImg, pages]() {
                if (!self || self->m_currentFilePath != filePath) return;
                if (!pdfImg.isNull()) self->setImage(QPixmap::fromImage(pdfImg));
                else self->setPlaceholder(iconArt(QIcon::fromTheme("application-pdf"), 160, self->devicePixelRatioF()), tr("PDF document"), tr("No preview available"));
                if (pages > 0) self->m_infoLabel->setText(tr("%n page(s)", "", pages) + " · " + homeShort(filePath));
            });
        });

    } else if (isAudio) {
        setPlaceholder(iconArt(QIcon::fromTheme("audio-x-generic", kindIcon), 160, dpr), info.completeBaseName(), mimeName);

        QThreadPool::globalInstance()->start([self, filePath, dpr]() {
            QTemporaryDir tmpDir;
            const QString cover = tmpDir.filePath("cover.png");
            Sandbox::run("ffmpeg", { "-v", "error", "-protocol_whitelist", "file", "-i", filePath, "-an", "-frames:v", "1", cover, "-y" },
                         filePath, tmpDir.path(), 4000);
            const QImage art(cover, "PNG");
            QByteArray facts;
            Sandbox::run("ffprobe", { "-v", "error", "-protocol_whitelist", "file", "-show_entries", "format=duration,bit_rate:format_tags=title,artist,album",
                                      "-of", "default=noprint_wrappers=1", filePath }, filePath, {}, 3000, &facts);
            QHash<QString, QString> tag;
            for (const QString &line : QString::fromUtf8(facts).split('\n'))
                if (line.contains('=')) tag.insert(line.section('=', 0, 0).toLower().remove("tag:"), line.section('=', 1).trimmed());
            if (!self) return;
            QMetaObject::invokeMethod(self, [self, filePath, art, tag, dpr]() {
                if (!self || self->m_currentFilePath != filePath) return;
                QStringList detail, facts;
                const QString who = QStringList({ tag.value("artist"), tag.value("album") }).filter(QRegularExpression("\\S")).join(" — ");
                if (!who.isEmpty()) detail << who;
                if (tag.value("duration").toDouble() > 0) facts << clockText(tag.value("duration").toDouble());
                if (tag.value("bit_rate").toLongLong() > 0) facts << QString("%1 kbps").arg(tag.value("bit_rate").toLongLong() / 1000);
                if (!facts.isEmpty()) detail << facts.join(" · ");
                const QString title = tag.value("title").isEmpty() ? QFileInfo(filePath).completeBaseName() : tag.value("title");
                self->setPlaceholder(art.isNull() ? iconArt(QIcon::fromTheme("audio-x-generic"), 160, dpr) : coverArt(art, 280, dpr),
                                     title, detail.join('\n'));
            });
        });

    } else if (isImage) {
        QImageReader reader(m_currentFilePath);
        reader.setAutoTransform(true);
        const bool safe = ThumbnailProvider::isSelfContained(reader);      // asked before the size, which already reads a drawing
        const QSize originalSize = safe ? reader.size() : QSize();
        const QSize cap = screen() ? screen()->size() * 2 : QSize(3840, 2160);
        if (originalSize.isValid() && (originalSize.width() > cap.width() || originalSize.height() > cap.height())) {
            reader.setScaledSize(originalSize.scaled(cap, Qt::KeepAspectRatio));
        }
        const QImage img = safe ? reader.read() : QImage();

        if (!img.isNull()) {
            m_textPreview->hide();
            m_imagePreview->show();
            m_checker = true;
            setImage(QPixmap::fromImage(img));
            if (originalSize.isValid())
                m_infoLabel->setText(QString("%1 × %2 px · %3").arg(originalSize.width()).arg(originalSize.height()).arg(m_infoLabel->text()));
        } else {
            setPlaceholder(iconArt(kindIcon, 160, dpr), mimeName, tr("This image could not be read"));
        }
    } else if (isFile && Archive::isBrowsable(m_currentFilePath)) {
        setPlaceholder(iconArt(kindIcon, 160, dpr), mimeName, tr("Reading contents…"));

        QThreadPool::globalInstance()->start([self, filePath, dpr]() {
            const Archive::Listing listing = Archive::list(filePath, QString());
            if (!self) return;
            QMetaObject::invokeMethod(self, [self, filePath, listing, dpr]() {
                if (!self || self->m_currentFilePath != filePath) return;
                const QIcon icon = QIcon::fromTheme(QMimeDatabase().mimeTypeForFile(filePath).iconName(), QIcon::fromTheme("package-x-generic"));
                if (listing.needsPassword || listing.entries.isEmpty()) {
                    self->setPlaceholder(iconArt(listing.needsPassword ? QIcon::fromTheme("dialog-password", icon) : icon, 160, dpr),
                                         listing.needsPassword ? tr("Password protected") : tr("Empty archive"),
                                         listing.needsPassword ? tr("Open it to enter the password") : listing.error);
                    return;
                }
                QVector<ListRow> rows;
                int files = 0;
                qint64 bytes = 0;
                for (const Archive::Entry &e : listing.entries) {
                    if (!e.isDir) { ++files; bytes += e.size; }
                    if (rows.size() < 400) rows.append({ e.path, e.isDir, e.size, e.modified });
                }
                self->showListing(rows, int(listing.entries.size() - rows.size()));
                self->m_infoLabel->setText(tr("%n file(s)", "", files) + " · " + tr("%1 unpacked").arg(FileItem::formatFileSize(bytes))
                                           + " · " + homeShort(filePath));
            });
        });
    } else if (isText) {
        m_imagePreview->hide();
        m_textPreview->show();

        QFile file(m_currentFilePath);
        if (file.open(QIODevice::ReadOnly | QIODevice::Text)) {
            QByteArray content = file.read(64 * 1024);
            m_textPreview->setHtml(highlightCodeSyntax(QString::fromUtf8(content)));
            if (info.size() > content.size()) m_infoLabel->setText(tr("Showing the first 64 KB") + " · " + m_infoLabel->text());
        } else {
            setPlaceholder(iconArt(kindIcon, 160, dpr), mimeName, tr("This file could not be read"));
        }
    } else if (info.isDir()) {
        const QFileInfoList entries = QDir(m_currentFilePath).entryInfoList(QDir::AllEntries | QDir::NoDotAndDotDot,
                                                                            QDir::DirsFirst | QDir::Name | QDir::IgnoreCase);
        int folders = 0;
        qint64 bytes = 0;
        QVector<ListRow> rows;
        for (const QFileInfo &e : entries) {
            if (e.isDir()) ++folders;
            else bytes += e.size();
            if (rows.size() < 400) rows.append({ e.fileName(), e.isDir(), e.size(), e.lastModified() });
        }
        if (entries.isEmpty()) setPlaceholder(iconArt(QIcon::fromTheme("folder"), 160, dpr), tr("Empty folder"), modified);
        else showListing(rows, int(entries.size() - rows.size()));
        m_infoLabel->setText(tr("%n folder(s)", "", folders) + " · " + tr("%n file(s)", "", int(entries.size()) - folders)
                             + " · " + FileItem::formatFileSize(bytes) + " · " + where);
    } else {
        setPlaceholder(iconArt(kindIcon, 160, dpr), mimeName,
                       QString("%1 · %2").arg(FileItem::formatFileSize(info.size()), tr("press Enter to open it")));
    }
}

void QuickPreviewDialog::keyPressEvent(QKeyEvent *event) {
    if (event->key() == Qt::Key_Space || event->key() == Qt::Key_Escape) {
        accept();
    } else if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
        if (!m_currentFilePath.isEmpty()) {
            AppLauncher::instance().openPath(m_currentFilePath);
            accept();
        }
    } else {
        QDialog::keyPressEvent(event);
    }
}
