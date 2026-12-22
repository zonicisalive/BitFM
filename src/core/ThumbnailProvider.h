#pragma once

#include <QObject>
#include <QDateTime>
#include <QIcon>
#include <QImage>
#include <QThreadPool>
#include <QMutex>
#include <QCache>
#include <QSet>

class QImageReader;

class ThumbnailProvider : public QObject {
    Q_OBJECT

public:
    static ThumbnailProvider& instance();

    // Not one made before `modified`, the file's last change, when that is given.
    bool hasThumbnail(const QString &filePath, const QDateTime &modified = {}) const;
    QIcon getThumbnail(const QString &filePath) const;
    void requestThumbnail(const QString &filePath, const QString &mimeType);
    bool isRequested(const QString &filePath) const;
    void cancelAllRequests();
    void clearCache() { QMutexLocker locker(&m_mutex); m_memoryCache.clear(); }

    // False for a drawing that would load other files, which could be anything, or never end.
    static bool isSelfContained(QImageReader &reader);
    static bool isSupportedMime(const QString &mimeType);
    static QString getCanonicalUri(const QString &filePath);

signals:
    void thumbnailReady(const QString &filePath, const QIcon &icon);

private:
    explicit ThumbnailProvider(QObject *parent = nullptr);
    ~ThumbnailProvider() override = default;

    QString getThumbnailCachePath(const QString &filePath, int size = 128) const;

    mutable QMutex m_mutex;
    struct Entry { QIcon icon; QDateTime made; };
    mutable QCache<QString, Entry> m_memoryCache;
    QSet<QString> m_pendingRequests;
    QThreadPool m_threadPool; // last: destroyed (and drained) first, while the members above still exist
};
