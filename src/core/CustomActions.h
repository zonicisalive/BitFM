#pragma once

#include <QList>
#include <QString>
#include <QStringList>

// The user's own right-click commands (Preferences -> Actions) and scripts.
struct CustomAction {
    enum Target { Everything, Files, Folders };
    QString name;
    QString command;
    int target = Everything;

    static QList<CustomAction> all();
    static void saveAll(const QList<CustomAction> &actions);

    bool appliesTo(const QStringList &paths) const;

    // Turns the command into a program and its arguments. %f is the first item, %F every item,
    // %n the first item's name, %d the folder, %% a percent sign. Without any of them the items are
    // added at the end. No shell is involved, so a file called "; rm -rf ~" is only ever a name.
    static QStringList arguments(const QString &command, const QStringList &paths, const QString &folder);
    static bool run(const QStringList &argv, const QStringList &paths, const QString &folder);

    static QString scriptsFolder();
    static QStringList scripts();       // executable files in it
};
