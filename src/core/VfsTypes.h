#pragma once

#include <QString>
#include <QDateTime>
#include <QIcon>
#include <QMimeType>
#include <QVector>

enum class FileType {
    Directory,
    RegularFile,
    Symlink,
    BlockDevice,
    CharacterDevice,
    Socket,
    Fifo,
    Unknown
};

struct FileItem {
    QString name;
    QString absolutePath;
    qint64 sizeBytes = 0;
    QString formattedSize;
    QDateTime lastModified;
    FileType type = FileType::Unknown;
    QString mimeTypeName;
    QString mimeComment;
    QIcon icon;
    bool isDirectory = false;
    bool isSymlink = false;
    bool isHidden = false;
    bool isExecutable = false;
    bool isReadable = true;
    bool isWritable = true;
    QString symlinkTarget;
    QString permissionsString;
    qint64 folderSize = -1;      // everything inside, once counted
    int group = 0;               // rank of its group, when the view groups items
    int depth = 0;               // levels below the folder shown, for unfolded folders
    QString treeParent;          // the unfolded folder it is listed under, empty at the top
    bool isExpanded = false;

    qint64 effectiveSize() const { return isDirectory ? qMax<qint64>(0, folderSize) : sizeBytes; }

    // The name as it is shown. A right-to-left override makes "cod.exe" read as "exe.doc".
    static QString displayName(QString name) {
        for (QChar &c : name) if (c == QChar(0x202D) || c == QChar(0x202E)) c = QChar(0xFFFD);
        return name;
    }

    static QString formatFileSize(qint64 bytes) {
        if (bytes < 0) return "--";
        if (bytes < 1024) return QString("%1 B").arg(bytes);
        double kb = bytes / 1024.0;
        if (kb < 1024) return QString("%1 KB").arg(kb, 0, 'f', 1);
        double mb = kb / 1024.0;
        if (mb < 1024) return QString("%1 MB").arg(mb, 0, 'f', 1);
        double gb = mb / 1024.0;
        if (gb < 1024) return QString("%1 GB").arg(gb, 0, 'f', 2);
        double tb = gb / 1024.0;
        return QString("%1 TB").arg(tb, 0, 'f', 2);
    }
};

enum class FileCategory { Folder, Document, Image, Audio, Video, Archive, Code, Program, Other };

inline FileCategory categoryOf(const QString &mime, bool isDirectory) {
    if (isDirectory) return FileCategory::Folder;
    if (mime.startsWith("image/")) return FileCategory::Image;
    if (mime.startsWith("audio/")) return FileCategory::Audio;
    if (mime.startsWith("video/")) return FileCategory::Video;
    for (const char *s : { "zip", "compressed", "x-tar", "x-7z", "x-rar", "vnd.rar", "gzip", "x-xz", "x-bzip", "zstd", "x-cd-image", "iso9660" })
        if (mime.contains(QLatin1String(s))) return FileCategory::Archive;
    for (const char *s : { "pdf", "officedocument", "opendocument", "msword", "ms-excel", "ms-powerpoint", "epub", "rtf" })
        if (mime.contains(QLatin1String(s))) return FileCategory::Document;
    if (mime == "text/plain" || mime == "text/markdown") return FileCategory::Document;
    if (mime == "application/x-executable" || mime == "application/x-pie-executable" || mime == "application/x-sharedlib"
        || mime == "application/vnd.appimage" || mime == "application/x-desktop") return FileCategory::Program;
    if (mime.startsWith("text/") || mime == "application/json" || mime == "application/xml" || mime == "application/x-shellscript"
        || mime == "application/javascript" || mime == "application/toml" || mime == "application/yaml") return FileCategory::Code;
    return FileCategory::Other;
}

enum class GroupBy { None, Type, Date };

// What a search looks for besides the name.
struct SearchFilter {
    bool contents = false;       // look inside text files instead of at names
    int category = -1;           // a FileCategory, or -1 for any
    int days = 0;                // changed within this many days; 0 for any time
    qint64 minSize = 0;
    qint64 maxSize = 0;          // 0 for no limit

    bool narrows() const { return category >= 0 || days > 0 || minSize > 0 || maxSize > 0; }
    bool isActive() const { return contents || narrows(); }
    bool operator==(const SearchFilter &) const = default;
};

enum class ViewMode {
    DetailedList,
    IconGrid,
    Compact
};
