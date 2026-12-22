// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick
import QtQml.Models as Models
import Quickshell
import Quickshell.Services.Mpris
import Quickshell.Services.Notifications
import Quickshell.Services.SystemTray

// One session-bus owner per panel process. Output changes should never
// register a second service, reset notification lifetimes or restart a player.
Scope {
    id: bus
    readonly property var notifications: server.trackedNotifications.values
    readonly property var players: Mpris.players.values
    readonly property var tray: SystemTray.items.values
    property var latest: null

    NotificationServer {
        id: server
        actionsSupported: true
        bodySupported: true
        bodyMarkupSupported: false
        onNotification: n => { n.tracked = true; }
    }

    // No running timer or polling for persistent notifications. Upstream
    // updates replacements in place, including the actions and timeout.
    Models.Instantiator {
        model: server.trackedNotifications
        delegate: QtObject {
            id: item
            required property var modelData
            property Timer expiry: Timer {
                onTriggered: if (item.modelData) item.modelData.expire()
            }
            property Connections updates: Connections {
                target: item.modelData
                function onSummaryChanged() { item.present(); }
                function onBodyChanged() { item.present(); }
                function onExpireTimeoutChanged() { item.present(); }
                function onClosed() {
                    if (bus.latest === item.modelData) bus.latest = null;
                }
            }
            function present() {
                if (!modelData) return;
                bus.latest = modelData;
                banner.restart();
                expiry.stop();
                const timeout = modelData.expireTimeout;
                if (timeout === 0 || modelData.urgency === NotificationUrgency.Critical) return;
                expiry.interval = timeout < 0 ? 8000 : timeout;
                expiry.start();
            }
            Component.onCompleted: present()
        }
    }
    Timer {
        id: banner
        interval: 5000
        onTriggered: bus.latest = null
    }
}
