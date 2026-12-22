// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "media.hpp"
#include "desktop.hpp"

#include <QtCore/QTimer>
#include <QtDBus/QDBusMetaType>
#include <QtDBus/QDBusPendingReply>
#include <algorithm>

namespace tunix::shell {
namespace {
constexpr auto Bus = "org.freedesktop.UDisks2";
constexpr auto Root = "/org/freedesktop/UDisks2";
constexpr auto Manager = "/org/freedesktop/UDisks2/Manager";
constexpr auto Objects = "org.freedesktop.DBus.ObjectManager";
constexpr auto Agent = "org.tunix.Media1";
constexpr auto Block = "org.freedesktop.UDisks2.Block";
constexpr auto Filesystem = "org.freedesktop.UDisks2.Filesystem";
constexpr auto Channel = "tvvt-media";

using Interfaces = QMap<QString, QVariantMap>;
using Inventory = QMap<QDBusObjectPath, Interfaces>;

QString pathName(QByteArray bytes) {
    if (bytes.endsWith('\0'))
        bytes.chop(1);
    return QString::fromUtf8(bytes);
}

QVariantList removable(const Inventory& objects) {
    QVariantList rows;
    for (auto i = objects.begin(); i != objects.end(); ++i) {
        if (!i->contains(Filesystem))
            continue;
        const auto block = i->value(Block);
        if (block.value("HintSystem", true).toBool())
            continue;
        const auto points = i->value(Filesystem).value("MountPoints");
        const auto aliases = qdbus_cast<QList<QByteArray>>(points);
        rows.append(QVariantMap{{"path", i.key().path()},
                                {"name", pathName(block.value("Device").toByteArray())},
                                {"format", block.value("IdType")},
                                {"size", block.value("Size")},
                                {"writable", !block.value("ReadOnly", true).toBool()},
                                {"mount", pathName(aliases.value(0))}});
    }
    return rows;
}
}

Media::Media(Desktop& desktop) : desktop_(desktop), bus_(Channel) {
    qDBusRegisterMetaType<Interfaces>();
    qDBusRegisterMetaType<Inventory>();
    watcher_.setWatchMode(QDBusServiceWatcher::WatchForOwnerChange);
    watcher_.addWatchedService(Bus);
    connect(&watcher_, &QDBusServiceWatcher::serviceOwnerChanged, this,
            [this](const QString&, const QString&, const QString& now) { provider(now); });
    connectBus();
}

Media::~Media() {
    dropPrompt();
    QDBusConnection::disconnectFromBus(Channel);
}

void Media::connectBus() {
    bus_ = QDBusConnection::connectToBus(QDBusConnection::SystemBus, Channel);
    if (!bus_.isConnected()) {
        disconnected();
        return;
    }
    backoff_ = 250;
    bus_.connect({}, "/org/freedesktop/DBus/Local", "org.freedesktop.DBus.Local", "Disconnected",
                 this, SLOT(disconnected()));
    watcher_.setConnection(bus_);
    for (auto member : {"InterfacesAdded", "InterfacesRemoved"})
        bus_.connect(Bus, Root, Objects, member, this, SLOT(updated(QDBusMessage)));
    for (auto interface : {Filesystem, Block})
        bus_.connect(Bus, {}, "org.freedesktop.DBus.Properties", "PropertiesChanged",
                     QStringList{interface}, {}, this, SLOT(updated(QDBusMessage)));
    bus_.connect(Bus, Manager, Agent, "Confirm", this,
                 SLOT(confirm(qulonglong, qulonglong, QString, qulonglong, QDBusMessage)));
    bus_.connect(Bus, Manager, Agent, "Cancel", this, SLOT(cancel(qulonglong, QDBusMessage)));
    auto get = QDBusMessage::createMethodCall("org.freedesktop.DBus", "/org/freedesktop/DBus",
                                              "org.freedesktop.DBus", "GetNameOwner");
    get << QString(Bus);
    auto* pending = new QDBusPendingCallWatcher(bus_.asyncCall(get), this);
    connect(pending, &QDBusPendingCallWatcher::finished, this,
            [this, rev = revision_](auto* reply) {
                reply->deleteLater();
                QDBusPendingReply<QString> result = *reply;
                if (rev == revision_ && !result.isError())
                    provider(result.value());
            });
}

void Media::disconnected() {
    provider({});
    QDBusConnection::disconnectFromBus(Channel);
    // Only reconnect while the broker itself is down. A missing optional
    // service on a live bus is entirely signal-driven.
    QTimer::singleShot(backoff_, this, &Media::connectBus);
    backoff_ = std::min(30000, backoff_ * 2);
}

void Media::provider(const QString& name) {
    dropPrompt();
    ++revision_;
    owner_ = name;
    observing_ = dirty_ = ready_ = false;
    rows_.clear();
    emit desktop_.volumesChanged();
    if (owner_.isEmpty())
        return;
    auto call = QDBusMessage::createMethodCall(owner_, Manager, Agent, "Register");
    auto* pending = new QDBusPendingCallWatcher(bus_.asyncCall(call), this);
    connect(pending, &QDBusPendingCallWatcher::finished, this,
            [this, rev = revision_](auto* reply) {
                reply->deleteLater();
                if (rev != revision_ || reply->isError())
                    return;
                ready_ = true;
                snapshot();
            });
}

void Media::updated(const QDBusMessage& message) {
    if (!ready_ || message.service() != owner_)
        return;
    if (message.interface() == Objects && !qdbus_cast<QDBusObjectPath>(message.arguments().value(0))
                                               .path()
                                               .contains("/block_devices/"))
        return;
    // One query per burst of add/remove/property signals, never one per disk.
    if (dirty_)
        return;
    dirty_ = true;
    if (!observing_)
        QTimer::singleShot(0, this, &Media::snapshot);
}

void Media::snapshot() {
    if (!ready_ || observing_)
        return;
    dirty_ = false;
    observing_ = true;
    auto call = QDBusMessage::createMethodCall(owner_, Root, Objects, "GetManagedObjects");
    auto* pending = new QDBusPendingCallWatcher(bus_.asyncCall(call), this);
    connect(pending, &QDBusPendingCallWatcher::finished, this,
            [this, rev = revision_](auto* reply) {
                reply->deleteLater();
                if (rev != revision_)
                    return;
                observing_ = false;
                if (dirty_) {
                    snapshot();
                    return;
                }
                QDBusPendingReply<Inventory> result = *reply;
                auto next = result.isError() ? QVariantList{} : removable(result.value());
                if (next == rows_)
                    return;
                if (next.size() > rows_.size())
                    emit desktop_.mediaMessage("USB storage available in dashboard");
                else if (next.size() < rows_.size() && !result.isError())
                    emit desktop_.mediaMessage("USB storage disconnected");
                rows_ = std::move(next);
                emit desktop_.volumesChanged();
            });
}

void Media::request(const QString& path, const QString& operation) {
    if (!ready_ || (operation != "unmount" && operation != "ro" && operation != "rw"))
        return;
    for (const auto& row : rows_) {
        if (row.toMap().value("path").toString() != path)
            continue;
        bool remove = operation == "unmount";
        auto call =
            QDBusMessage::createMethodCall(owner_, path, Filesystem, remove ? "Unmount" : "Mount");
        QVariantMap options;
        if (!remove)
            options["options"] = operation;
        call << options;
        auto* pending = new QDBusPendingCallWatcher(bus_.asyncCall(call), this);
        connect(pending, &QDBusPendingCallWatcher::finished, this,
                [this, remove, rev = revision_](auto* reply) {
                    reply->deleteLater();
                    if (rev != revision_)
                        return;
                    if (reply->isError())
                        emit desktop_.mediaMessage("USB storage   " + reply->error().message());
                    else if (remove)
                        emit desktop_.mediaMessage("Volume unmounted");
                    else
                        emit desktop_.mediaMessage("Mounted   " +
                                                   reply->reply().arguments().value(0).toString());
                    snapshot();
                });
        return;
    }
}

void Media::confirm(qulonglong serial, qulonglong id, const QString& op, qulonglong attachment,
                    const QDBusMessage& message) {
    if (!ready_ || message.service() != owner_ || !serial || !id || serial_)
        return;
    if (!++cookie_)
        ++cookie_;
    serial_ = serial;
    desktop_.confirmMedia(cookie_, id, op, attachment);
}

void Media::dropPrompt() {
    if (serial_)
        desktop_.cancelMedia(cookie_);
    serial_ = 0;
}

void Media::cancel(qulonglong serial, const QDBusMessage& message) {
    if (message.service() == owner_ && serial == serial_)
        dropPrompt();
}

void Media::complete(quint32 cookie, int error) {
    if (cookie != cookie_ || !serial_)
        return;
    auto reply = QDBusMessage::createMethodCall(owner_, Manager, Agent, "Complete");
    reply << serial_ << quint32(error);
    serial_ = 0;
    bus_.asyncCall(reply);
}
}
