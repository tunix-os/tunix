// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QTimer>
#include <dbus/dbus.h>
#include <sys/socket.h>

int main(int argc, char** argv) {
    QCoreApplication application(argc, argv);
    auto session = QDBusConnection::sessionBus();
    if (!session.isConnected() || !QDBusConnection::systemBus().isConnected()) {
        qWarning() << session.lastError();
        return 1;
    }

    auto call = QDBusMessage::createMethodCall("org.tunix.BusProbe", "/org/tunix/BusProbe",
                                               "org.tunix.BusProbe", "Echo");
    call << QStringLiteral("from-qt");
    QDBusPendingCallWatcher watcher(session.asyncCall(call, 5000));
    QObject::connect(&watcher, &QDBusPendingCallWatcher::finished, &application,
                     [session](QDBusPendingCallWatcher* call) {
                         const QDBusPendingReply<QString> reply = *call;
                         if (!reply.isValid() || reply.value() != QStringLiteral("from-qt")) {
                             qWarning() << "QtDBus:" << reply.error();
                             QCoreApplication::exit(1);
                             return;
                         }
                         auto* native = static_cast<DBusConnection*>(session.internalPointer());
                         tunix_unix_stream_info info{};
                         socklen_t length = sizeof(info);
                         int fd;
                         if (!native || !dbus_connection_get_unix_fd(native, &fd) ||
                             getsockopt(fd, SOL_SOCKET, SO_TUNIX_STREAM_INFO, &info, &length) ||
                             !info.active || !info.sent || !info.received) {
                             QCoreApplication::exit(3);
                             return;
                         }
                         puts("dbus: QtDBus direct event-loop reply passed");
                         QCoreApplication::quit();
                     });
    QTimer::singleShot(8000, &application, [] { QCoreApplication::exit(2); });
    return application.exec();
}
