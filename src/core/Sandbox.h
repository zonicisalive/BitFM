#pragma once

#include <QByteArray>
#include <QPair>
#include <QStringList>

// Decoders and unpackers read files from anywhere, and some of them run as soon as a folder opens.
// A flaw in one would hand the user's account to whoever made the file. So where bubblewrap is
// installed they run shut in: no network, no home folder, nothing to see but the paths given.
namespace Sandbox {
    bool isAvailable();

    // The command to start in place of this one. Without bubblewrap it is the same command.
    QPair<QString, QStringList> wrap(const QString &program, const QStringList &args,
                                     const QStringList &readable, const QStringList &writable = {});

    // Runs a media tool on one file, with limits on memory and time. False if it did not finish.
    bool run(const QString &program, const QStringList &args, const QString &file, const QString &outputDir,
             int msecs, QByteArray *output = nullptr);
}
