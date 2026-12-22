#include "ThumbnailProvider.h"
#include "Sandbox.h"
#include "UserEnvironment.h"
#include <functional>
#include <QRegularExpression>
#include <QCryptographicHash>
#include <QStandardPaths>
#include <QDir>
#include <QFileInfo>
#include <QImageReader>
#include <QPainter>
#include <QUrl>
#include <QRunnable>
#include <QDateTime>
#include <QTemporaryDir>
#include <QXmlStreamReader>

class ThumbnailWorker : public QRunnable {
public:
    ThumbnailWorker(const QString &filePath, const QString &cachePath, ThumbnailProvider *provider)
        : m_filePath(filePath), m_cachePath(cachePath), m_provider(provider)
    {
        setAutoDelete(true);
    }

    void run() override {
        if (!m_provider || !m_provider->isRequested(m_filePath)) return;

        QFileInfo sourceInfo(m_filePath);
        if (!sourceInfo.isFile() || !sourceInfo.isReadable()) return;

        QString path = m_filePath;

        // 1. Check existing disk cache first
        QFileInfo cacheInfo(m_cachePath);
        if (cacheInfo.exists() && cacheInfo.lastModified() >= sourceInfo.lastModified()) {
            QImage cachedImg(m_cachePath);
            if (!cachedImg.isNull()) {
                QMetaObject::invokeMethod(m_provider, [provider = m_provider, path, img = cachedImg]() {
                    emit provider->thumbnailReady(path, QIcon(QPixmap::fromImage(img))); // QPixmap must be created on the GUI thread
                }, Qt::QueuedConnection);
                return;
            }
        }

        // Also check Freedesktop shared thumbnail cache
        QString uri = ThumbnailProvider::getCanonicalUri(m_filePath);
        QByteArray hash = QCryptographicHash::hash(uri.toUtf8(), QCryptographicHash::Md5).toHex();
        QString xdgCacheDir = QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation);
        QString largeThumb = QString("%1/thumbnails/large/%2.png").arg(xdgCacheDir, QString::fromLatin1(hash));
        QString normalThumb = QString("%1/thumbnails/normal/%2.png").arg(xdgCacheDir, QString::fromLatin1(hash));

        for (const QString &sharedPath : { largeThumb, normalThumb }) {
            QFileInfo sInfo(sharedPath);
            if (sInfo.exists()) {
                QImage sImg(sharedPath);
                // Other programs note which version of the file they drew.
                const QString drawn = sImg.text("Thumb::MTime");
                const bool current = drawn.isEmpty() ? sInfo.lastModified() >= sourceInfo.lastModified()
                                                     : drawn.toLongLong() == sourceInfo.lastModified().toSecsSinceEpoch();
                if (!sImg.isNull() && current) {
                    QMetaObject::invokeMethod(m_provider, [provider = m_provider, path, img = sImg]() {
                        emit provider->thumbnailReady(path, QIcon(QPixmap::fromImage(img))); // QPixmap must be created on the GUI thread
                    }, Qt::QueuedConnection);
                    return;
                }
            }
        }

        if (!m_provider->isRequested(m_filePath)) return;

        QImage img;
        QString ext = sourceInfo.suffix().toLower();
        bool isVideo = (ext == "webm" || ext == "mp4" || ext == "mkv" || ext == "avi" || ext == "mov" || ext == "flv" || ext == "wmv" || ext == "m4v");
        bool isPdf = (ext == "pdf");

        QTemporaryDir tmpDir;
        if (isVideo) {
            QString tmpOut = tmpDir.filePath("thumb.png");
            if (!Sandbox::run("ffmpegthumbnailer", { "-i", m_filePath, "-o", tmpOut, "-s", "256", "-q", "8" }, m_filePath, tmpDir.path(), 3000)
                || !QFile::exists(tmpOut))
                Sandbox::run("ffmpeg", { "-protocol_whitelist", "file", "-ss", "00:00:01", "-i", m_filePath, "-vframes", "1", "-vf", "scale=256:-1", tmpOut, "-y" },
                             m_filePath, tmpDir.path(), 3000);
            img.load(tmpOut, "PNG");
        } else if (isPdf) {
            const QString tmpPrefix = tmpDir.filePath("pdf_thumb");
            Sandbox::run("pdftoppm", { "-png", "-scale-to", "512", "-f", "1", "-l", "1", "-singlefile", m_filePath, tmpPrefix },
                         m_filePath, tmpDir.path(), 4000);
            img.load(tmpPrefix + ".png", "PNG");
        } else {
            QImageReader reader(m_filePath);
            reader.setAutoTransform(true);
            reader.setAllocationLimit(64); // Max 64MB decode buffer per image

            // The reader goes by content, so a .png could wake any image plugin installed. Common formats
            // only, and nothing may be asked about a drawing before it is known to be safe.
            static const QSet<QByteArray> common { "png", "jpeg", "jpg", "webp", "gif", "svg", "bmp", "ico", "tiff", "tif", "tga" };
            const bool safe = common.contains(reader.format()) && ThumbnailProvider::isSelfContained(reader);
            const QSize origSize = safe ? reader.size() : QSize();
            if (origSize.isValid()) {
                QSize targetSize = origSize.scaled(128, 128, Qt::KeepAspectRatio);
                reader.setScaledSize(targetSize);
            }
            if (safe) img = reader.read();
        }

        if (img.isNull() || !m_provider->isRequested(m_filePath)) return;

        if (img.width() > 256 || img.height() > 256) {
            img = img.scaled(256, 256, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        }

        // Save to disk cache
        QDir cacheDir(QFileInfo(m_cachePath).dir());
        if (!cacheDir.exists()) {
            cacheDir.mkpath(".");
        }
        img.setText("Thumb::URI", uri);
        img.setText("Thumb::MTime", QString::number(sourceInfo.lastModified().toSecsSinceEpoch()));
        img.save(m_cachePath, "PNG");

        QMetaObject::invokeMethod(m_provider, [provider = m_provider, path, img = img]() {
            emit provider->thumbnailReady(path, QIcon(QPixmap::fromImage(img))); // QPixmap must be created on the GUI thread
        }, Qt::QueuedConnection);
    }

private:
    QString m_filePath;
    QString m_cachePath;
    ThumbnailProvider *m_provider;
};

// KB of thumbnails held for the folder on show. Must cover a large screen full of large ones,
// or they would push each other out and be loaded again without end.
static constexpr int kRoom = 64 * 1024;

ThumbnailProvider& ThumbnailProvider::instance() {
    static ThumbnailProvider provider;
    return provider;
}

ThumbnailProvider::ThumbnailProvider(QObject *parent)
    : QObject(parent)
{
    m_threadPool.setMaxThreadCount(2);
    m_memoryCache.setMaxCost(kRoom);

    connect(this, &ThumbnailProvider::thumbnailReady, this, [this](const QString &filePath, const QIcon &icon) {
        QMutexLocker locker(&m_mutex);
        const QSize size = icon.actualSize(QSize(1024, 1024));
        m_memoryCache.insert(filePath, new Entry{ icon, QDateTime::currentDateTime() }, qMax(1, size.width() * size.height() * 4 / 1024));
        m_pendingRequests.remove(filePath);
    }, Qt::DirectConnection);
}

bool ThumbnailProvider::hasThumbnail(const QString &filePath, const QDateTime &modified) const {
    QMutexLocker locker(&m_mutex);
    const Entry *entry = m_memoryCache.object(filePath);
    if (!entry || !modified.isValid() || entry->made >= modified || modified > QDateTime::currentDateTime()) return entry;
    m_memoryCache.remove(filePath);
    return false;
}

QIcon ThumbnailProvider::getThumbnail(const QString &filePath) const {
    QMutexLocker locker(&m_mutex);
    const Entry *entry = m_memoryCache.object(filePath);
    return entry ? entry->icon : QIcon();
}

bool ThumbnailProvider::isRequested(const QString &filePath) const {
    QMutexLocker locker(&m_mutex);
    return m_pendingRequests.contains(filePath);
}

void ThumbnailProvider::cancelAllRequests() {
    QMutexLocker locker(&m_mutex);
    m_pendingRequests.clear();
    // Another folder is opening: keep the latest few, for going back, and let the rest go.
    m_memoryCache.setMaxCost(kRoom / 8);
    m_memoryCache.setMaxCost(kRoom);
}

bool ThumbnailProvider::isSelfContained(QImageReader &reader) {
    if (!reader.format().startsWith("svg")) return true;
    QFile file(reader.fileName());
    if (!file.open(QIODevice::ReadOnly) || file.size() > 8 * 1024 * 1024) return false;
    if (file.peek(2) == "\x1f\x8b") return false;    // ponytail: compressed drawings get no preview, unpack them here if missed

    // A drawing can also use its own parts over and over, each of those using others, until a page of
    // text takes hours to draw. So count what would be drawn: every element with an id is a part,
    // and leads to the parts inside it and those it names.
    struct Part { qint64 elements = 0; QList<int> inside; QStringList named; qint64 cost = -1; bool open = false; };
    QList<Part> parts(1);
    QHash<QString, int> byId;
    QList<int> stack { 0 };             // the part each open element belongs to
    bool styled = false, tiled = false;
    static const QRegularExpression reference("url\\(\\s*['\"]?#([^)'\"]+)");
    QXmlStreamReader xml(&file);
    while (!xml.atEnd()) {
        const auto token = xml.readNext();
        if (token == QXmlStreamReader::ProcessingInstruction && xml.processingInstructionTarget() == u"xml-stylesheet") return false;
        if (token == QXmlStreamReader::Characters && xml.text().contains(u"@import")) return false;
        if (token == QXmlStreamReader::Characters && xml.text().contains(u"url(")) styled = true;
        if (token == QXmlStreamReader::EndElement && stack.size() > 1) stack.removeLast();
        if (token != QXmlStreamReader::StartElement) continue;
        if (stack.size() > 200) return false;
        const auto name = xml.name();
        if (name == u"pattern" || name == u"mask" || name == u"marker") tiled = true;
        int part = stack.last();
        const auto attributes = xml.attributes();
        for (const QXmlStreamAttribute &a : attributes) {
            if (a.name() != u"id") continue;
            parts[part].inside << int(parts.size());
            part = int(parts.size());
            parts << Part();
            byId.insert(a.value().toString(), part);
            break;
        }
        parts[part].elements++;
        for (const QXmlStreamAttribute &a : attributes) {
            const QString value = a.value().trimmed().toString();
            if (a.name() == u"href" && value.startsWith('#')) parts[part].named << value.mid(1);
            else if (a.name() == u"href" && name.compare(u"image", Qt::CaseInsensitive) == 0 && !value.startsWith("data:")) return false;
            for (auto it = reference.globalMatch(value); it.hasNext(); ) parts[part].named << it.next().captured(1);
        }
        stack << part;
    }
    if (styled && tiled) return false;       // which part a style sheet repeats is not worked out here
    constexpr qint64 kMost = 100000;
    std::function<qint64(int, int)> costOf = [&](int i, int depth) -> qint64 {
        if (parts[i].cost >= 0) return parts[i].cost;
        if (parts[i].open || depth > 200) return kMost;       // goes round in circles
        parts[i].open = true;
        qint64 sum = parts[i].elements;
        for (const int in : std::as_const(parts[i].inside)) sum += sum < kMost ? costOf(in, depth + 1) : 0;
        for (const QString &id : std::as_const(parts[i].named))
            if (const int at = byId.value(id, -1); at >= 0 && sum < kMost) sum += costOf(at, depth + 1);
        parts[i].open = false;
        return parts[i].cost = qMin(sum, kMost);
    };
    return costOf(0, 0) < kMost;
}

bool ThumbnailProvider::isSupportedMime(const QString &mimeType) {
    static const QSet<QString> supported = {
        "image/png", "image/jpeg", "image/jpg", "image/webp",
        "image/gif", "image/svg+xml", "image/bmp", "image/x-icon",
        "image/tiff", "image/x-tga",
        "video/mp4", "video/webm", "video/x-matroska", "video/quicktime",
        "video/x-msvideo", "video/ogg", "video/mpeg", "video/x-flv",
        "application/pdf"
    };
    return supported.contains(mimeType);
}

QString ThumbnailProvider::getCanonicalUri(const QString &filePath) {
    QFileInfo info(filePath);
    QString canonical = info.canonicalFilePath();
    if (canonical.isEmpty()) canonical = info.absoluteFilePath();
    return QUrl::fromLocalFile(canonical).toString();
}

QString ThumbnailProvider::getThumbnailCachePath(const QString &filePath, int size) const {
    QString uri = getCanonicalUri(filePath);
    QByteArray hash = QCryptographicHash::hash(uri.toUtf8(), QCryptographicHash::Md5).toHex();
    
    QString cacheDir = QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation);
    if (cacheDir.isEmpty()) {
        cacheDir = QDir::homePath() + "/.cache";
    }

    QString sizeFolder = (size > 128) ? "large" : "normal";
    return QString("%1/thumbnails/%2/%3.png").arg(cacheDir, sizeFolder, QString::fromLatin1(hash));
}

void ThumbnailProvider::requestThumbnail(const QString &filePath, const QString &mimeType) {
    if (!isSupportedMime(mimeType) || UserEnvironment::isElevated()) return;     // no decoding as root unasked

    QMutexLocker locker(&m_mutex);
    if (m_memoryCache.contains(filePath) || m_pendingRequests.contains(filePath)) {
        return;
    }

    m_pendingRequests.insert(filePath);
    QString cachePath = getThumbnailCachePath(filePath, 128);

    ThumbnailWorker *worker = new ThumbnailWorker(filePath, cachePath, this);
    m_threadPool.start(worker);
}
