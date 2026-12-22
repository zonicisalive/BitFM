#pragma once

#include <QFile>
#include <QObject>
#include <QUrl>
#include <QString>
#include <QList>
#include <QTimer>
#include <QFileSystemWatcher>

struct StorageDevice {
    QString id;
    QString name;
    QString mountPath;
    QString deviceNode; // e.g. /dev/nvme0n1p2
    qint64 totalBytes = 0;
    qint64 freeBytes = 0;
    QString iconName;
    bool isMounted = false;
    bool isRemovable = false;
    bool isAndroid = false;
    bool isNetwork = false;

    bool operator==(const StorageDevice &o) const {
        return id == o.id && name == o.name && mountPath == o.mountPath &&
               deviceNode == o.deviceNode && totalBytes == o.totalBytes &&
               freeBytes == o.freeBytes && iconName == o.iconName &&
               isMounted == o.isMounted && isRemovable == o.isRemovable &&
               isAndroid == o.isAndroid && isNetwork == o.isNetwork;
    }
    bool operator!=(const StorageDevice &o) const { return !(*this == o); }
};

class QWidget;

class DeviceManager : public QObject {
    Q_OBJECT

public:
    static DeviceManager& instance();

    QList<StorageDevice> devices() const;
    QList<StorageDevice> networkMounts() const;
    static bool phoneSupportInstalled();   // the GVFS part that lets file managers see phones

    bool mountDevice(const QString &deviceNode, QString *outMountPath = nullptr, QString *error = nullptr, QWidget *parentWidget = nullptr);
    bool unmountDevice(const QString &mountPath, QString *error = nullptr);

    static QUrl serverUri(const QString &scheme, const QString &host, int port, const QString &user, const QString &path);
    bool connectRemoteServer(const QString &protocol, const QString &host, int port,
                             const QString &user, const QString &password, const QString &path,
                             QString *outMountPath = nullptr, QString *error = nullptr);

signals:
    void devicesChanged();

public slots:
    void refresh();

private:
    explicit DeviceManager(QObject *parent = nullptr);
    ~DeviceManager() override = default;

    void somethingChanged();

    QList<StorageDevice> m_devices;
    QList<StorageDevice> m_networkMounts;
    QTimer m_pollTimer;
    QFileSystemWatcher m_watcher;
    bool m_isScanning = false;
    bool m_scanAgain = false;
    QTimer m_settle[3];
    QFile m_mounts;
};
