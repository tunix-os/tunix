// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <QtCore/QObject>
#include <QtCore/QVariant>
#include <QtDBus/QDBusConnection>
#include <QtDBus/QDBusMessage>
#include <QtDBus/QDBusServiceWatcher>

namespace tunix::shell {
class Desktop;

/// One system bus connection per panel, shared across displays. A provider
/// replacement drops pending confirmations and forces a new discovery cut.
class Media final : public QObject {
    Q_OBJECT
public:
    explicit Media(Desktop&);
    ~Media() override;

    QVariantList volumes() const {
        return rows_;
    }

    void request(const QString& path, const QString& operation);
    void complete(quint32 cookie, int error);

private slots:
    void disconnected();
    void updated(const QDBusMessage& message);
    void confirm(qulonglong serial, qulonglong id, const QString& operation, qulonglong attachment,
                 const QDBusMessage& message);
    void cancel(qulonglong serial, const QDBusMessage& message);

private:
    void connectBus();
    void provider(const QString& name);
    void snapshot();
    void dropPrompt();

    Desktop& desktop_;
    QDBusConnection bus_;
    QDBusServiceWatcher watcher_;
    QString owner_;
    QVariantList rows_;
    quint64 revision_ = 0, serial_ = 0;
    quint32 cookie_ = 0;
    bool observing_ = false, dirty_ = false, ready_ = false;
    int backoff_ = 250;
};
}
