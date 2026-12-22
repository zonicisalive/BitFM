#pragma once

#include <QObject>
#include <QDBusAbstractAdaptor>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QVariantMap>
#include <functional>

class PortalFileChooserAdaptor : public QDBusAbstractAdaptor {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.impl.portal.FileChooser")
    // xdg-desktop-portal reads this to decide which options it may send.
    Q_PROPERTY(uint version READ version CONSTANT)

public:
    explicit PortalFileChooserAdaptor(QObject *parent);
    uint version() const { return 3; }

public slots:
    // Each answers later, when its own dialog closes, so applications never wait for one another.
    uint OpenFile(const QDBusObjectPath &handle, const QString &app_id, const QString &parentWindow,
                  const QString &title, const QVariantMap &options, const QDBusMessage &message, QVariantMap &results);
    uint SaveFile(const QDBusObjectPath &handle, const QString &app_id, const QString &parentWindow,
                  const QString &title, const QVariantMap &options, const QDBusMessage &message, QVariantMap &results);
    uint SaveFiles(const QDBusObjectPath &handle, const QString &app_id, const QString &parentWindow,
                   const QString &title, const QVariantMap &options, const QDBusMessage &message, QVariantMap &results);

private:
    // Fills in the results once accepted; false means there is nothing to return after all.
    using Answer = std::function<bool(QVariantMap &results)>;
    void ask(class FilePickerDialog *dlg, const QDBusObjectPath &handle, const QString &parentWindow, const QString &title,
             const QVariantMap &options, const QDBusMessage &message, const Answer &answer);
};

// org.freedesktop.impl.portal.Request: lets xdg-desktop-portal close our dialog when the caller goes away
class PortalRequestAdaptor : public QDBusAbstractAdaptor {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.impl.portal.Request")
public:
    explicit PortalRequestAdaptor(QObject *parent) : QDBusAbstractAdaptor(parent) {}
public slots:
    void Close() { emit closeRequested(); }
signals:
    void closeRequested();
};

class PortalBackend : public QObject {
    Q_OBJECT

public:
    explicit PortalBackend(QObject *parent = nullptr);
    bool registerService();

private:
    PortalFileChooserAdaptor *m_adaptor;
};
