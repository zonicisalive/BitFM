#include "DeviceManager.h"
#include <QUrl>
#include <QTemporaryFile>
#include "UnlockDeviceDialog.h"
#include "UserEnvironment.h"
#include <QEventLoop>
#include <QGuiApplication>
#include <QTimer>
#include <QProcess>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QStorageInfo>
#include <QDir>
#include <QFileInfo>
#include <QThreadPool>
#include <QApplication>
#include <QSocketNotifier>
#include <QWidget>
#include <unistd.h>

DeviceManager& DeviceManager::instance() {
    static DeviceManager inst;
    return inst;
}

DeviceManager::DeviceManager(QObject *parent)
    : QObject(parent)
{
    // Plugging in a drive adds a node to /dev, a phone one under /dev/bus/usb, and mounting changes
    // the mount table, so there is no need to keep asking. Labels and phone volumes turn up a
    // little after the node does: look again shortly afterwards.
    for (int i = 0; i < 3; ++i) {
        m_settle[i].setSingleShot(true);
        m_settle[i].setInterval(i == 0 ? 300 : i == 1 ? 2000 : 6000);
        connect(&m_settle[i], &QTimer::timeout, this, &DeviceManager::refresh);
    }
    QStringList watched = { "/dev", "/media", "/run/media/" + UserEnvironment::realUserName(), QString("/run/user/%1/gvfs").arg(getuid()), "/dev/bus/usb" };
    for (const QString &bus : QDir("/dev/bus/usb").entryList(QDir::Dirs | QDir::NoDotAndDotDot)) watched << "/dev/bus/usb/" + bus;
    for (const QString &dir : std::as_const(watched)) if (QDir(dir).exists()) m_watcher.addPath(dir);
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, &DeviceManager::somethingChanged);

    m_mounts.setFileName("/proc/self/mounts");
    if (m_mounts.open(QIODevice::ReadOnly | QIODevice::Unbuffered)) {
        auto *notifier = new QSocketNotifier(m_mounts.handle(), QSocketNotifier::Exception, this);   // the kernel flags every change
        connect(notifier, &QSocketNotifier::activated, this, &DeviceManager::somethingChanged);
    }

    // Free space, and phones opened by other programs, announce nothing: look now and then, but
    // only while someone is using the window.
    m_pollTimer.setInterval(20000);
    connect(&m_pollTimer, &QTimer::timeout, this, &DeviceManager::refresh);
    auto follow = [this](Qt::ApplicationState state) {
        if (state != Qt::ApplicationActive) { m_pollTimer.stop(); return; }
        if (!m_pollTimer.isActive()) { m_pollTimer.start(); refresh(); }
    };
    connect(qApp, &QGuiApplication::applicationStateChanged, this, follow);
    if (QGuiApplication::applicationState() == Qt::ApplicationActive) m_pollTimer.start();
    refresh();
}

void DeviceManager::somethingChanged() {
    // With no window there is nobody to show it to; the next one looks for itself.
    for (const QWidget *w : QApplication::topLevelWidgets())
        if (w->isVisible()) { for (QTimer &t : m_settle) t.start(); return; }
}

QList<StorageDevice> DeviceManager::devices() const {
    return m_devices;
}

QList<StorageDevice> DeviceManager::networkMounts() const {
    return m_networkMounts;
}

void DeviceManager::refresh() {
    if (m_isScanning) { m_scanAgain = true; return; }
    m_isScanning = true;

    uid_t uid = getuid();

    QThreadPool::globalInstance()->start([this, uid]() {
        QList<StorageDevice> newDevices;
        QList<StorageDevice> newNetwork;

        // 1. Scan GVFS Mounts (Android MTP, SFTP, SMB, WebDAV, Cameras)
        QString gvfsDir = QString("/run/user/%1/gvfs").arg(uid);
        if (QDir(gvfsDir).exists()) {
            QDir dir(gvfsDir);
            QFileInfoList entries = dir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot);
            for (const QFileInfo &e : entries) {
                QString name = e.fileName();
                QString fullPath = e.absoluteFilePath();

                StorageDevice dev;
                dev.id = fullPath;
                dev.mountPath = fullPath;
                dev.isMounted = true;

                QStorageInfo st(fullPath);
                if (st.isValid()) {
                    dev.totalBytes = st.bytesTotal();
                    dev.freeBytes = st.bytesAvailable();
                }

                if (name.startsWith("mtp:host=")) {
                    dev.name = tr("Android Device");
                    dev.iconName = "smartphone";
                    dev.isAndroid = true;
                    dev.isRemovable = true;
                    newDevices.append(dev);
                } else if (name.startsWith("sftp:host=")) {
                    QString hostInfo = name.mid(10);
                    dev.name = QString("SFTP: %1").arg(hostInfo.section(',', 0, 0));
                    dev.iconName = "network-server";
                    dev.isNetwork = true;
                    newNetwork.append(dev);
                } else if (name.startsWith("smb-share:") || name.startsWith("smb:")) {
                    dev.name = QString("SMB: %1").arg(name.section('=', 1, 1));
                    dev.iconName = "network-workgroup";
                    dev.isNetwork = true;
                    newNetwork.append(dev);
                } else if (name.startsWith("gphoto2:host=")) {
                    dev.name = tr("Camera (PTP)");
                    dev.iconName = "camera-photo";
                    dev.isAndroid = true;
                    dev.isRemovable = true;
                    newDevices.append(dev);
                } else if (name.startsWith("afc:host=")) {
                    dev.name = tr("iPhone or iPad");
                    dev.iconName = "smartphone";
                    dev.isAndroid = true;
                    dev.isRemovable = true;
                    newDevices.append(dev);
                } else if (name.startsWith("dav") || name.startsWith("ftp")) {
                    dev.name = QString("%1: %2").arg(name.startsWith("dav") ? "WebDAV" : "FTP", name.section("host=", 1).section(',', 0, 0));
                    dev.iconName = "network-server";
                    dev.isNetwork = true;
                    newNetwork.append(dev);
                }
            }
        }

        // 1b. Phones and cameras that are plugged in but not open yet, the way other file managers
        // list them: from the GVFS volume monitors, or straight from the USB bus when the support
        // for phones is not installed, so the sidebar can say what is missing.
        const bool mtpSupport = phoneSupportInstalled();
        QStringList shown;    // gvfs names and activation roots already listed
        for (const StorageDevice &d : newDevices) if (d.isAndroid) shown << d.mountPath.section('/', -1);
        if (mtpSupport) {
            QProcess gio;
            gio.start("gio", { "mount", "-li" });
            if (gio.waitForFinished(1500)) {
                QString name;
                for (const QString &raw : QString::fromUtf8(gio.readAllStandardOutput()).split('\n')) {
                    const QString line = raw.trimmed();
                    if (line.startsWith("Volume(")) name = line.section(": ", 1);
                    if (!line.startsWith("activation_root=")) continue;
                    const QString uri = line.mid(16);
                    const QString scheme = uri.section(':', 0, 0);
                    if (scheme != "mtp" && scheme != "gphoto2" && scheme != "afc") continue;
                    const QString host = QUrl::fromPercentEncoding(uri.section("://", 1).section('/', 0, 0).toUtf8());
                    const QString gvfsName = scheme + ":host=" + host;
                    bool mounted = false;
                    for (StorageDevice &d : newDevices)
                        if (d.isAndroid && d.mountPath.section('/', -1) == gvfsName) { d.name = name; mounted = true; }   // its real name
                    shown << gvfsName << host;
                    if (mounted) continue;
                    StorageDevice dev;
                    dev.id = dev.deviceNode = uri;
                    dev.name = name.isEmpty() ? tr("Phone") : name;
                    dev.iconName = scheme == "gphoto2" ? "camera-photo" : "smartphone";
                    dev.isAndroid = dev.isRemovable = true;
                    newDevices.append(dev);
                }
            }
        }
        for (const QFileInfo &usb : QDir("/sys/bus/usb/devices").entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            auto read = [](const QString &file) { QFile f(file); return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()).trimmed() : QString(); };
            const QString dir = usb.absoluteFilePath();
            if (!QFile::exists(dir + "/idVendor")) continue;
            bool phone = false;
            for (const QFileInfo &iface : QDir(dir).entryInfoList({ usb.fileName() + ":*" }, QDir::Dirs))
                phone |= read(iface.absoluteFilePath() + "/bInterfaceClass") == "06" || read(iface.absoluteFilePath() + "/interface").contains("MTP");
            if (!phone) continue;
            const QString serial = read(dir + "/serial");
            bool listed = false;
            for (const QString &s : shown) listed |= serial.isEmpty() ? true : s.contains(serial);
            if (listed) continue;
            StorageDevice dev;
            dev.name = QString("%1 %2").arg(read(dir + "/manufacturer"), read(dir + "/product")).simplified();
            if (dev.name.isEmpty()) dev.name = tr("Phone");
            dev.id = dev.deviceNode = "phone-unsupported:" + usb.fileName();
            dev.iconName = "smartphone";
            dev.isAndroid = dev.isRemovable = true;
            newDevices.append(dev);
        }

        // 2. Scan block devices using lsblk
        QProcess lsblkProc;
        lsblkProc.start("lsblk", { "-J", "-o", "NAME,SIZE,TYPE,MOUNTPOINT,LABEL,RM,MODEL,FSTYPE,PARTTYPE,PARTLABEL,HOTPLUG,TRAN" });
        if (lsblkProc.waitForFinished(1500) && lsblkProc.exitCode() == 0) {
            QJsonDocument doc = QJsonDocument::fromJson(lsblkProc.readAllStandardOutput());
            QJsonObject root = doc.object();
            QJsonArray blockdevices = root["blockdevices"].toArray();

            auto parseDevice = [&](const QJsonObject &obj, const QString &parentModel, auto &self) -> void {
                QString type = obj["type"].toString();
                if (type == "loop") return; // Skip snap loops

                QString name = obj["name"].toString();
                QString model = obj["model"].toString();
                if (model.isEmpty()) model = parentModel;
                QString label = obj["label"].toString();
                QString mountpoint = obj["mountpoint"].toString();
                // Many USB disks say they are not removable, though they can be pulled out like any stick.
                const bool isRemovable = mountpoint != "/" && (obj["rm"].toBool() || obj["hotplug"].toBool() || obj["tran"].toString() == "usb");
                QString size = obj["size"].toString();
                QString fstype = obj["fstype"].toString().toLower();
                QString partType = obj["parttype"].toString().toLower();
                QString partLabel = obj["partlabel"].toString().toLower();

                bool hasChildren = obj.contains("children") && !obj["children"].toArray().isEmpty();

                bool isSystemPart = (partType == "c12a7328-f81f-11d2-ba4b-00a0c93ec93b" || // EFI System Partition
                                     partType == "de94bba4-06d1-4d40-a16a-bfd50179d6ac" || // Windows Recovery
                                     partType == "e3c9e316-0b5c-4db8-817d-f92df00215ae" || // Microsoft Reserved
                                     partType == "4f68bce3-e8cd-4db1-96e7-fbcaf984b709" || // Linux Swap
                                     partType == "21686148-6449-6e6f-744e-656564454649" || // BIOS Boot
                                     partLabel.contains("microsoft reserved") ||
                                     partLabel.contains("recovery") ||
                                     partLabel.contains("efi system") ||
                                     partLabel.contains("bios boot") ||
                                     mountpoint == "[SWAP]" ||
                                     fstype == "swap" ||
                                     mountpoint.startsWith("/boot"));

                if (isSystemPart) {
                    // Skip system / boot / recovery / swap partitions
                } else if (type == "part" || type == "lvm" || type == "crypt" || type.startsWith("raid") ||
                           (type == "disk" && !hasChildren && !fstype.isEmpty())) {
                    // Containers (LUKS/LVM/RAID members) show up through their unlocked/child volume instead
                    if (hasChildren && (fstype == "crypto_luks" || fstype == "lvm2_member" || fstype == "linux_raid_member")) {
                        // fallthrough to children below
                    } else
                    if (!fstype.isEmpty() || !mountpoint.isEmpty() || !label.isEmpty()) {
                        StorageDevice dev;
                        dev.deviceNode = "/dev/" + name;
                        dev.id = dev.deviceNode;
                        dev.mountPath = mountpoint;
                        dev.isMounted = !mountpoint.isEmpty();
                        dev.isRemovable = isRemovable;

                        if (mountpoint == "/") {
                            dev.name = tr("File System");
                            dev.iconName = "drive-harddisk-root";
                        } else if (!label.isEmpty()) {
                            dev.name = label;
                            dev.iconName = isRemovable ? "drive-removable-media-usb" : "drive-harddisk";
                        } else if (!size.isEmpty()) {
                            dev.name = QString("%1 Volume").arg(size);
                            dev.iconName = isRemovable ? "drive-removable-media-usb" : "drive-harddisk";
                        } else if (!model.isEmpty()) {
                            dev.name = QString("%1 (%2)").arg(model, size);
                            dev.iconName = isRemovable ? "drive-removable-media-usb" : "drive-harddisk";
                        } else {
                            dev.name = QString("%1 (%2)").arg(name, size);
                            dev.iconName = isRemovable ? "drive-removable-media-usb" : "drive-harddisk";
                        }

                        if (dev.isMounted) {
                            QStorageInfo st(dev.mountPath);
                            if (st.isValid()) {
                                dev.totalBytes = st.bytesTotal();
                                dev.freeBytes = st.bytesAvailable();
                            }
                        }

                        newDevices.append(dev);
                    }
                }

                QJsonArray children = obj["children"].toArray();
                for (const QJsonValue &childVal : children) {
                    self(childVal.toObject(), model, self);
                }
            };

            for (const QJsonValue &val : blockdevices) {
                parseDevice(val.toObject(), QString(), parseDevice);
            }
        }

        QMetaObject::invokeMethod(this, [this, newDevices = std::move(newDevices), newNetwork = std::move(newNetwork)]() mutable {
            m_isScanning = false;
            bool changed = (m_devices != newDevices || m_networkMounts != newNetwork);
            if (changed) {
                m_devices = std::move(newDevices);
                m_networkMounts = std::move(newNetwork);
                emit devicesChanged();
            }
            if (std::exchange(m_scanAgain, false)) refresh();
        });
    });
}

bool DeviceManager::phoneSupportInstalled() {
    for (const char *dir : { "/usr/lib", "/usr/libexec", "/usr/lib/gvfs", "/usr/libexec/gvfs" })
        if (QFile::exists(QString(dir) + "/gvfs-mtp-volume-monitor")) return true;
    return false;
}

// Waits without freezing: the window goes on drawing, but takes no clicks until the tool is done.
static bool runTool(const QString &program, const QStringList &args, int msecs, QByteArray *output, QByteArray *error) {
    QProcess proc;
    QEventLoop loop;
    QObject::connect(&proc, &QProcess::finished, &loop, &QEventLoop::quit);
    QObject::connect(&proc, &QProcess::errorOccurred, &loop, &QEventLoop::quit);
    QTimer::singleShot(msecs, &loop, &QEventLoop::quit);
    QGuiApplication::setOverrideCursor(Qt::WaitCursor);
    proc.start(program, args);
    if (proc.state() != QProcess::NotRunning) loop.exec(QEventLoop::ExcludeUserInputEvents);
    QGuiApplication::restoreOverrideCursor();
    if (proc.state() != QProcess::NotRunning) {
        if (error) *error = DeviceManager::tr("It is taking too long. It may still be busy, so do not unplug it yet.").toUtf8();
        return false;
    }
    if (output) *output = proc.readAllStandardOutput();
    if (error) *error = proc.readAllStandardError();
    return proc.error() == QProcess::UnknownError && proc.exitStatus() == QProcess::NormalExit && proc.exitCode() == 0;
}

bool DeviceManager::mountDevice(const QString &deviceNode, QString *outMountPath, QString *error, QWidget *parentWidget) {
    if (deviceNode.isEmpty()) return false;

    if (deviceNode.startsWith("phone-unsupported:")) {
        if (error) *error = tr("This phone is connected, but phone support is not installed.\n\n"
                               "Install the gvfs-mtp package (on Arch: sudo pacman -S gvfs-mtp), then unplug the phone "
                               "and plug it back in.");
        return false;
    }
    // Phones and cameras open through GVFS and appear under /run/user/<uid>/gvfs.
    if (deviceNode.contains("://")) {
        QProcess gio;
        gio.start("gio", { "mount", deviceNode });
        gio.closeWriteChannel();
        if (!gio.waitForFinished(20000) || gio.exitCode() != 0) {
            const QString why = QString::fromUtf8(gio.readAllStandardError()).trimmed();
            if (error) *error = tr("The phone could not be opened. Unlock it and choose \"File transfer\" in the USB notification, then try again.")
                              + (why.isEmpty() ? QString() : "\n\n" + why);
            return false;
        }
        const QString host = QUrl::fromPercentEncoding(deviceNode.section("://", 1).section('/', 0, 0).toUtf8());
        const QString path = QString("/run/user/%1/gvfs/%2:host=%3").arg(getuid()).arg(deviceNode.section(':', 0, 0), host);
        if (outMountPath) *outMountPath = path;
        refresh();
        return QFileInfo::exists(path);
    }

    // 1. First attempt: standard udisksctl mount (non-interactive)
    QByteArray mountOutput, mountError;
    if (runTool("udisksctl", { "mount", "-b", deviceNode, "--no-user-interaction" }, 30000, &mountOutput, &mountError)) {
        QString out = QString::fromUtf8(mountOutput).trimmed();
        if (out.contains(" at ")) {
            QString path = out.section(" at ", 1).trimmed();        // the label may hold " at " too
            if (path.endsWith('.') && !QFileInfo::exists(path)) path.chop(1);
            if (outMountPath) *outMountPath = path;
        }
        refresh();
        return true;
    }

    const QString err = QString::fromUtf8(mountError).trimmed();
    // The message can hold the drive's label, which must not be able to ask for the password.
    const QString said = QString(err).remove(QRegularExpression("(/run)?/media/.*?(?=: |' |`|$)"));

    // 2. Check if device is encrypted (LUKS / BitLocker) or requires privileges
    bool isEncrypted = said.contains("encrypted", Qt::CaseInsensitive)
                    || said.contains("unlock", Qt::CaseInsensitive)
                    || said.contains("crypto", Qt::CaseInsensitive)
                    || said.contains("locked", Qt::CaseInsensitive);

    bool needsAuth = isEncrypted
                  || said.contains("NotAuthorized", Qt::CaseInsensitive)
                  || said.contains("not authorized", Qt::CaseInsensitive)
                  || said.contains("permission", Qt::CaseInsensitive)
                  || said.contains("polkit", Qt::CaseInsensitive);
    if (!needsAuth) {
        if (error) *error = err.isEmpty() ? tr("Failed to mount %1.").arg(deviceNode) : err;
        return false;
    }

    // Find device display name
    QString devName;
    for (const StorageDevice &d : m_devices) {
        if (d.deviceNode == deviceNode) {
            devName = d.name;
            break;
        }
    }
    if (devName.isEmpty()) devName = QFileInfo(deviceNode).fileName();

    // Prompt user for password or passphrase
    UnlockDeviceDialog dlg(deviceNode, devName, isEncrypted, parentWidget);

    while (true) {
        if (dlg.exec() != QDialog::Accepted) {
            if (error) *error = tr("Operation cancelled by user.");
            return false;
        }

        QString pass = dlg.password();
        if (pass.isEmpty()) {
            dlg.setError(isEncrypted ? tr("Passphrase cannot be empty.") : tr("Password cannot be empty."));
            continue;
        }

        dlg.setBusy(true);

        if (isEncrypted) {
            // Unlock with udisksctl unlock
            QTemporaryFile keyFile(QDir(qEnvironmentVariable("XDG_RUNTIME_DIR", QDir::tempPath())).filePath("bitfm-key-XXXXXX"));
            if (!keyFile.open()) {
                dlg.setError(tr("Cannot create temporary key file."));
                continue;
            }
            keyFile.setPermissions(QFile::ReadOwner | QFile::WriteOwner);
            keyFile.write(pass.toUtf8());
            keyFile.flush();

            QProcess unlockProc;
            unlockProc.start("udisksctl", { "unlock", "-b", deviceNode, "--key-file", keyFile.fileName(), "--no-user-interaction" });
            bool unlocked = unlockProc.waitForFinished(15000) && unlockProc.exitCode() == 0;
            keyFile.remove();

            if (!unlocked) {
                QString uerr = QString::fromUtf8(unlockProc.readAllStandardError()).trimmed();
                dlg.setError(uerr.contains("Incorrect", Qt::CaseInsensitive) || uerr.contains("passphrase", Qt::CaseInsensitive)
                             ? tr("Incorrect passphrase. Please try again.")
                             : (uerr.isEmpty() ? tr("Unlock failed.") : uerr));
                continue;
            }

            QString unlockOut = QString::fromUtf8(unlockProc.readAllStandardOutput()).trimmed();
            // Expected format: "Unlocked /dev/sdX as /dev/dm-Z."
            QString clearDevice;
            if (unlockOut.contains(" as ")) {
                clearDevice = unlockOut.section(" as ", 1, 1).trimmed();
                if (clearDevice.endsWith('.')) clearDevice.chop(1);
            }

            if (clearDevice.isEmpty()) {
                clearDevice = deviceNode;
            }

            // Mount the unlocked cleartext device
            QProcess mountProc;
            mountProc.start("udisksctl", { "mount", "-b", clearDevice });
            if (mountProc.waitForFinished(5000) && mountProc.exitCode() == 0) {
                QString out = QString::fromUtf8(mountProc.readAllStandardOutput()).trimmed();
                if (out.contains(" at ")) {
                    QString path = out.section(" at ", 1).trimmed();        // the label may hold " at " too
                    if (path.endsWith('.') && !QFileInfo::exists(path)) path.chop(1);
                    if (outMountPath) *outMountPath = path;
                }
                refresh();
                return true;
            } else {
                dlg.setError(tr("Device unlocked, but mounting failed."));
                continue;
            }
        } else {
            // Privileged mount via sudo -S
            QString userName = UserEnvironment::realUserName();
            if (userName.isEmpty()) userName = qgetenv("USER");
            if (userName.isEmpty()) userName = "user";

            QString cleanLabel = QFileInfo(deviceNode).fileName();
            QString targetDir = QString("/media/%1/%2").arg(userName, cleanLabel);

            // A device node is always /dev/<name>; anything else is not ours to mount.
            static const QRegularExpression kDeviceNode("^/dev/[A-Za-z0-9._/-]+$");
            if (!kDeviceNode.match(deviceNode).hasMatch()) {
                if (error) *error = tr("Refusing to mount '%1': not a device node.").arg(deviceNode);
                return false;
            }

            QProcess sudoProc;
            sudoProc.start("sudo", { "-S", "--", "sh", "-c",
                                     "mkdir -p -- \"$1\" && mount -o user,rw -- \"$2\" \"$1\"",
                                     "sh", targetDir, deviceNode });
            sudoProc.write(pass.toUtf8() + "\n");
            sudoProc.closeWriteChannel();

            if (sudoProc.waitForFinished(6000) && sudoProc.exitCode() == 0) {
                if (outMountPath) *outMountPath = targetDir;
                refresh();
                return true;
            } else {
                QString sudoErr = QString::fromUtf8(sudoProc.readAllStandardError()).trimmed();
                if (sudoErr.contains("incorrect password", Qt::CaseInsensitive) || sudoErr.contains("try again", Qt::CaseInsensitive)) {
                    dlg.setError(tr("Incorrect password. Please try again."));
                } else {
                    dlg.setError(sudoErr.isEmpty() ? tr("Authentication failed.") : sudoErr);
                }
                continue;
            }
        }
    }

    return false;
}

bool DeviceManager::unmountDevice(const QString &mountPath, QString *error) {
    if (mountPath.isEmpty()) return false;

    // What was copied to a slow stick is written out first, which can take minutes.
    constexpr int kPatience = 300000;
    QByteArray err;
    bool ok = false;
    if (!mountPath.contains("/gvfs/")) {
        QString node;
        for (const StorageDevice &d : m_devices) {
            if (d.mountPath == mountPath || d.deviceNode == mountPath) { node = d.deviceNode; break; }
        }
        if (node.isEmpty()) node = mountPath.startsWith("/dev/") ? mountPath : QStorageInfo(mountPath).device();
        ok = runTool("udisksctl", { "unmount", "-b", node, "--no-user-interaction" }, kPatience, nullptr, &err);
    }
    if (!ok && err.isEmpty()) ok = runTool("gio", { "mount", "-u", mountPath }, kPatience, nullptr, &err);
    if (!ok) {
        const QString why = QString::fromUtf8(err).trimmed();
        if (error) *error = why.isEmpty() ? tr("Failed to unmount device") : why;
        return false;
    }

    refresh();
    return true;
}

QUrl DeviceManager::serverUri(const QString &scheme, const QString &host, int port, const QString &user, const QString &path) {
    QUrl url;
    url.setScheme(scheme);
    url.setHost(host);
    url.setPort(port);
    if (!user.isEmpty()) url.setUserName(user, QUrl::DecodedMode);
    url.setPath(path.startsWith('/') ? path : "/" + path, QUrl::DecodedMode);
    return url;
}

bool DeviceManager::connectRemoteServer(const QString &protocol, const QString &host, int port,
                                       const QString &user, const QString &password, const QString &path,
                                       QString *outMountPath, QString *error)
{
    if (host.isEmpty()) {
        if (error) *error = tr("Host address cannot be empty.");
        return false;
    }

    QString scheme = protocol.toLower();
    if (scheme == "sftp" || scheme == "ssh") scheme = "sftp";
    else if (scheme == "ftp") scheme = "ftp";
    else if (scheme == "smb" || scheme == "windows share") scheme = "smb";
    else if (scheme == "webdav") scheme = "dav";

    const QUrl uri = serverUri(scheme, host, port, user, path);
    if (!uri.isValid()) {
        if (error) *error = tr("'%1' is not a valid server address.").arg(host);
        return false;
    }

    QProcess proc;
    proc.start("gio", { "mount", uri.toString(QUrl::FullyEncoded) });
    if (!password.isEmpty()) {
        // gio prompts in sequence (anonymous? / user / domain / password); answer every one it may ask
        QByteArray answers;
        if (scheme == "smb") answers += "n\n";
        if (user.isEmpty()) answers += "\n";
        if (scheme == "smb") answers += "WORKGROUP\n";
        answers += password.toUtf8() + "\n";
        proc.write(answers);
    }
    proc.closeWriteChannel();

    if (!proc.waitForFinished(20000) || proc.exitCode() != 0) {
        QString err = QString::fromUtf8(proc.readAllStandardError()).trimmed();
        if (error) *error = err.isEmpty() ? tr("Connection failed. Check host, credentials, and port.") : err;
        return false;
    }

    refresh();

    // refresh() runs asynchronously; resolve the gvfs mount dir directly
    if (outMountPath) {
        QString gvfsRoot = QString("/run/user/%1/gvfs").arg(getuid());
        for (const QString &entry : QDir(gvfsRoot).entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            if (entry.contains("host=" + host, Qt::CaseInsensitive) || entry.contains("server=" + host, Qt::CaseInsensitive)) {
                *outMountPath = gvfsRoot + "/" + entry;
                break;
            }
        }
    }

    return true;
}
