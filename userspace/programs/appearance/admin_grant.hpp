// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSocketNotifier>
#include <QTimer>
#include <tunix/system_settings.h>

/** A protected Settings page holds a conversation, never a privileged process.
 * The service decides who can unlock, what can change and when the grant ends.
 * One successful unlock permits one apply on the same live connection. */
class AdminGrant : public QWidget {
    Q_OBJECT

public:
    explicit AdminGrant(tunix_settings_scope scope);
    ~AdminGrant() override;

    /// Drop all state on leaving the page. A pending mutation cannot be undone.
    void retire();
    void read();
    /// Send a populated, zero-initialized payload. The caller retains no credential.
    void apply(tunix_settings_request& request);

signals:
    void editable(bool unlocked);
    void snapshot(const tunix_settings_reply& reply, bool applied);

private:
    const tunix_settings_scope scope_;
    int fd_ = -1;
    unsigned pending_ = 0;
    bool unlocked_ = false;
    bool reload_ = false;
    QSocketNotifier ready_{QSocketNotifier::Read};
    QTimer timeout_;
    QLabel message_;
    QPushButton action_{"&Unlock"}, cancel_{"Cancel"};
    QLineEdit password_;

    void activate();
    void issue(unsigned operation, tunix_settings_request& request);
    void receive();
    void finish(int error, bool uncertain = false);
    void lock();
};
