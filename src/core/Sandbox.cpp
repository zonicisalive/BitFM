#include "Sandbox.h"
#include <QFileInfo>
#include <QProcess>
#include <QStandardPaths>
#include <sys/resource.h>

static QStringList cell() {
    QStringList args { "--unshare-all", "--die-with-parent", "--new-session", "--clearenv",
                       "--setenv", "PATH", "/usr/local/bin:/usr/bin:/bin", "--setenv", "LC_ALL", "C.UTF-8", "--setenv", "XZ_OPT", "-T0",
                       "--ro-bind", "/usr", "/usr", "--proc", "/proc", "--dev", "/dev", "--tmpfs", "/tmp" };
    for (const char *dir : { "/bin", "/sbin", "/lib", "/lib64", "/nix/store", "/etc/ld.so.cache", "/etc/ld.so.conf", "/etc/ld.so.conf.d",
                             "/etc/alternatives", "/etc/fonts", "/var/cache/fontconfig" })
        args << "--ro-bind-try" << dir << dir;
    return args;
}

bool Sandbox::isAvailable() {
    // Installed is not enough: some systems forbid what it needs.
    static const bool works = []() {
        QProcess probe;
        probe.start("bwrap", cell() << "--" << "true");
        return probe.waitForFinished(3000) && probe.exitStatus() == QProcess::NormalExit && probe.exitCode() == 0;
    }();
    return works;
}

QPair<QString, QStringList> Sandbox::wrap(const QString &program, const QStringList &args,
                                          const QStringList &readable, const QStringList &writable) {
    const QString tool = QStandardPaths::findExecutable(program);
    if (tool.isEmpty() || !isAvailable()) return { program, args };
    QStringList all = cell();
    if (!tool.startsWith("/usr/")) all << "--ro-bind-try" << QFileInfo(tool).absolutePath() << QFileInfo(tool).absolutePath();
    for (const QString &path : readable) all << "--ro-bind" << path << path;
    for (const QString &path : writable) all << "--bind" << path << path;
    return { "bwrap", all << "--chdir" << "/" << "--" << tool << args };
}

bool Sandbox::run(const QString &program, const QStringList &args, const QString &file, const QString &outputDir,
                  int msecs, QByteArray *output) {
    const auto [tool, argv] = wrap(program, args, { file }, outputDir.isEmpty() ? QStringList() : QStringList{ outputDir });
    QProcess proc;
    proc.setChildProcessModifier([]() {
        const rlimit memory { 4ull << 30, 4ull << 30 }, written { 256ull << 20, 256ull << 20 };
        ::setrlimit(RLIMIT_AS, &memory);
        ::setrlimit(RLIMIT_FSIZE, &written);
    });
    proc.setStandardInputFile(QProcess::nullDevice());
    proc.start(tool, argv);
    if (!proc.waitForFinished(msecs)) return false;       // and it is killed on the way out
    if (output) *output = proc.readAllStandardOutput();
    return true;
}
