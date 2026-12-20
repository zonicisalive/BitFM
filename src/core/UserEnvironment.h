#pragma once

#include <QString>
#include <QDir>
#include <QFileInfo>
#include <QStandardPaths>
#include <QUrl>
#include <unistd.h>
#include <pwd.h>

namespace UserEnvironment {
    inline bool isElevated() {
        return (geteuid() == 0 || qgetenv("USER") == "root");
    }

    inline QString realUserName() {
        if (!isElevated()) {
            QString u = QString::fromUtf8(qgetenv("USER"));
            if (!u.isEmpty()) return u;
            struct passwd *pw = getpwuid(getuid());
            if (pw && pw->pw_name) return QString::fromUtf8(pw->pw_name);
            return "user";
        }
        QString sudoUser = QString::fromUtf8(qgetenv("SUDO_USER"));
        if (!sudoUser.isEmpty() && sudoUser != "root") return sudoUser;

        QString pkUid = QString::fromUtf8(qgetenv("PKEXEC_UID"));
        if (!pkUid.isEmpty()) {
            struct passwd *pw = getpwuid(pkUid.toUInt());
            if (pw && pw->pw_name) return QString::fromUtf8(pw->pw_name);
        }

        struct passwd *pw1000 = getpwuid(1000);
        if (pw1000 && pw1000->pw_name) return QString::fromUtf8(pw1000->pw_name);

        QDir homeDir("/home");
        for (const QString &u : homeDir.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            if (u != "root" && QDir("/home/" + u).exists()) return u;
        }

        return "root";
    }

    inline QString realUserHome() {
        if (!isElevated()) {
            return QDir::homePath();
        }

        QString sudoUser = QString::fromUtf8(qgetenv("SUDO_USER"));
        if (!sudoUser.isEmpty() && sudoUser != "root") {
            struct passwd *pw = getpwnam(sudoUser.toUtf8().constData());
            if (pw && pw->pw_dir && QDir(pw->pw_dir).exists()) return QString::fromUtf8(pw->pw_dir);
            if (QDir("/home/" + sudoUser).exists()) return "/home/" + sudoUser;
        }

        QString pkUid = QString::fromUtf8(qgetenv("PKEXEC_UID"));
        if (!pkUid.isEmpty()) {
            struct passwd *pw = getpwuid(pkUid.toUInt());
            if (pw && pw->pw_dir && QDir(pw->pw_dir).exists()) return QString::fromUtf8(pw->pw_dir);
        }

        struct passwd *pw1000 = getpwuid(1000);
        if (pw1000 && pw1000->pw_dir && QDir(pw1000->pw_dir).exists()) return QString::fromUtf8(pw1000->pw_dir);

        QDir homeDir("/home");
        for (const QString &u : homeDir.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            if (u != "root" && QDir("/home/" + u).exists()) return "/home/" + u;
        }

        return QDir::homePath();
    }

    inline QString userPlacePath(QStandardPaths::StandardLocation loc, const QString &subfolderName) {
        if (!isElevated()) {
            return QStandardPaths::writableLocation(loc);
        }

        QString base = realUserHome();
        QString target = base + "/" + subfolderName;
        if (QDir(target).exists()) return target;

        QString stdLoc = QStandardPaths::writableLocation(loc);
        if (QDir(stdLoc).exists() && !stdLoc.startsWith("/root/")) return stdLoc;

        return target;
    }

    // Terminals and "Copy as path" put quotes around a path; they are not part of it.
    inline QString unquoted(const QString &text) {
        const QString t = text.trimmed();
        if (t.size() < 3 || t.front() != t.back() || (t.front() != '"' && t.front() != '\'')) return t;
        const QString inner = t.mid(1, t.size() - 2);
        return inner.startsWith('/') || inner.startsWith('~') || inner.startsWith("file://") ? inner : t;
    }

    // Text typed into a location or search field that is meant as a place, not a name:
    // absolute, home-relative, explicitly relative, or a file:// URL. A lone "." does not count,
    // or a search for ".bashrc" would be taken over at its first character.
    inline bool looksLikePath(const QString &text) {
        const QString t = unquoted(text);
        return t.startsWith('/') || t.startsWith('~') || t.startsWith("file://")
            || t.startsWith("./") || t.startsWith("../");
    }

    // Resolves typed text to a clean absolute path: file:// URLs, "~", "~/x", "~user/x", and
    // paths relative to baseDir. Existence is left to the caller.
    inline QString resolveTypedPath(const QString &text, const QString &baseDir) {
        QString p = unquoted(text);
        if (p.isEmpty()) return QString();
        if (p.startsWith("file://")) p = QUrl(p).toLocalFile();
        if (p.startsWith('~')) {
            const int slash = p.indexOf('/');
            const QString user = p.mid(1, slash < 0 ? -1 : slash - 1);
            QString home = realUserHome();
            if (!user.isEmpty()) {
                struct passwd *pw = getpwnam(user.toUtf8().constData());
                if (!pw || !pw->pw_dir) return QDir::cleanPath(QDir(baseDir).absoluteFilePath(p));   // a file that merely starts with "~"
                home = QString::fromUtf8(pw->pw_dir);
            }
            p = slash < 0 ? home : home + p.mid(slash);
        } else if (!p.startsWith('/')) {
            p = QDir(baseDir).absoluteFilePath(p);
        }
        if (p.contains('\\') && !QFileInfo::exists(p)) {       // "my\ file", as a shell writes it
            QString plain;
            for (int i = 0; i < p.size(); ++i) {
                if (p[i] == '\\' && i + 1 < p.size()) ++i;
                plain += p[i];
            }
            if (QFileInfo::exists(plain)) p = plain;
        }
        return QDir::cleanPath(p);
    }

    // The folder itself, or the closest parent that still exists.
    inline QString nearestExistingDir(const QString &path) {
        QString p = QDir::cleanPath(path);
        while (p != "/" && !QFileInfo(p).isDir()) p = QFileInfo(p).absolutePath();
        return p;
    }

    inline QString userTrashPath() {
        return realUserHome() + "/.local/share/Trash";
    }

    inline QString userRecentXbelPath() {
        return realUserHome() + "/.local/share/recently-used.xbel";
    }
}
