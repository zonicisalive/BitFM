#include "CustomActions.h"
#include "UserEnvironment.h"
#include <QDir>
#include <QFileInfo>
#include <QProcess>
#include <QRegularExpression>
#include <QSettings>

QList<CustomAction> CustomAction::all() {
    QList<CustomAction> out;
    QSettings settings;
    const int n = settings.beginReadArray("customActions");
    for (int i = 0; i < n; ++i) {
        settings.setArrayIndex(i);
        out << CustomAction { settings.value("name").toString(), settings.value("command").toString(), settings.value("target").toInt() };
    }
    return out;
}

void CustomAction::saveAll(const QList<CustomAction> &actions) {
    QSettings settings;
    settings.remove("customActions");
    settings.beginWriteArray("customActions", actions.size());
    for (int i = 0; i < actions.size(); ++i) {
        settings.setArrayIndex(i);
        settings.setValue("name", actions[i].name);
        settings.setValue("command", actions[i].command);
        settings.setValue("target", actions[i].target);
    }
}

bool CustomAction::appliesTo(const QStringList &paths) const {
    if (target == Everything) return true;
    for (const QString &p : paths) if (QFileInfo(p).isDir() != (target == Folders)) return false;
    return true;
}

QStringList CustomAction::arguments(const QString &command, const QStringList &paths, const QString &folder) {
    QStringList out;
    bool placed = false;
    bool script = false;                      // this word is the program text of "sh -c" and the like
    const QStringList words = QProcess::splitCommand(command);
    for (const QString &word : words) {
        if (script) { out << word; script = false; continue; }   // names must never become code: use "$1" in there
        static const QRegularExpression flag("^-[A-Za-z]*c$"), shell("(^|/)(ba|z|da|k|fi|a|c|tc)?sh$");
        script = !out.isEmpty() && (word == "-c" || (flag.match(word).hasMatch() && shell.match(out.first()).hasMatch()));
        if (word == "%F") { out << paths; placed = true; continue; }
        QString arg;
        for (int i = 0; i < word.size(); ++i) {
            if (word[i] != '%' || i + 1 == word.size()) { arg += word[i]; continue; }
            const QChar c = word[++i];
            placed |= c == 'f' || c == 'F' || c == 'n' || c == 'd';
            if (c == 'f' || c == 'F') arg += paths.value(0, folder);
            else if (c == 'n') arg += QFileInfo(paths.value(0, folder)).fileName();
            else if (c == 'd') arg += folder;
            else if (c == '%') arg += '%';
            else { arg += '%'; arg += c; }
        }
        out << arg;
    }
    if (!out.isEmpty() && !placed) out << paths;
    return out;
}

bool CustomAction::run(const QStringList &argv, const QStringList &paths, const QString &folder) {
    if (argv.isEmpty()) return false;
    QProcess proc;
    proc.setProgram(argv.first());
    proc.setArguments(argv.mid(1));
    proc.setWorkingDirectory(folder);
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    // One path a line, unless a name holds a line break and could pass for two. The arguments have them all.
    if (paths.filter("\n").isEmpty()) env.insert("BITFM_SELECTED_FILE_PATHS", paths.join('\n'));
    else env.remove("BITFM_SELECTED_FILE_PATHS");
    env.insert("BITFM_CURRENT_DIR", folder);
    proc.setProcessEnvironment(env);
    return proc.startDetached();
}

QString CustomAction::scriptsFolder() {
    return QDir::cleanPath(QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + "/bitfm/scripts");
}

QStringList CustomAction::scripts() {
    QStringList out;
    for (const QFileInfo &fi : QDir(scriptsFolder()).entryInfoList(QDir::Files | QDir::Executable, QDir::Name)) out << fi.absoluteFilePath();
    return out;
}
