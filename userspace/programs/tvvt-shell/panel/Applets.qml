// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick

// Create the detailed controls only while the dashboard is visible. Remote
// labels are plain text. Button actions target the live object they describe,
// never the native panel command dispatcher.
Column {
    id: applets
    required property var panel
    readonly property var services: panel.services
    visible: services.notifications.length || services.players.length || services.tray.length
    spacing: 8

    component Card: Rectangle {
        width: applets.width
        color: Style.raised
        radius: Style.radius
    }

    Repeater {
        model: applets.services.notifications
        Card {
            id: note
            required property var modelData
            height: textStack.implicitHeight + 20
            Column {
                id: textStack
                anchors { left: parent.left; right: parent.right; top: parent.top; margins: 10 }
                spacing: 5
                Label {
                    width: Math.max(0, parent.width - closeButton.width)
                    text: note.modelData.appName || "Notification"
                    color: Style.highlight
                    font.pixelSize: 12
                }
                Label {
                    width: Math.max(0, parent.width - closeButton.width)
                    font.weight: Font.DemiBold
                    text: note.modelData.summary
                }
                Label {
                    width: parent.width
                    visible: !!text
                    wrapMode: Text.Wrap
                    maximumLineCount: 6
                    color: Style.muted
                    text: note.modelData.body
                }
                Flow {
                    width: parent.width
                    spacing: 5
                    visible: note.modelData.actions.length > 0
                    Repeater {
                        model: note.modelData.actions
                        Button {
                            required property var modelData
                            label: modelData.text || "Open"
                            width: Math.min(parent.width, implicitWidth)
                            active: modelData.identifier === "default"
                            onClicked: modelData.invoke()
                        }
                    }
                }
            }
            Button {
                id: closeButton
                anchors { right: parent.right; top: parent.top; margins: 6 }
                icon: "close"
                subtle: true
                description: "Dismiss notification"
                onClicked: note.modelData.dismiss()
            }
        }
    }

    Repeater {
        model: applets.services.players
        Card {
            id: player
            required property var modelData
            height: transport.height + 54
            Label {
                x: 10
                y: 8
                width: parent.width - 20
                color: Style.highlight
                text: player.modelData.identity
            }
            Label {
                x: 10
                y: 29
                width: parent.width - 20
                text: [player.modelData.trackTitle, player.modelData.trackArtist].filter(Boolean).join("  ·  ")
            }
            Row {
                id: transport
                anchors { horizontalCenter: parent.horizontalCenter; bottom: parent.bottom; bottomMargin: 6 }
                spacing: 8
                Button {
                    icon: "previous"
                    description: "Previous track"
                    enabled: player.modelData.canGoPrevious
                    opacity: enabled ? 1 : 0.4
                    onClicked: player.modelData.previous()
                }
                Button {
                    icon: player.modelData.isPlaying ? "pause" : "play"
                    description: player.modelData.isPlaying ? "Pause" : "Play"
                    active: true
                    enabled: player.modelData.canTogglePlaying
                    opacity: enabled ? 1 : 0.4
                    onClicked: player.modelData.togglePlaying()
                }
                Button {
                    icon: "next"
                    description: "Next track"
                    enabled: player.modelData.canGoNext
                    opacity: enabled ? 1 : 0.4
                    onClicked: player.modelData.next()
                }
            }
        }
    }

    Tray {
        panel: applets.panel
        vertical: false
        height: Style.buttonHeight
        width: Math.min(applets.width, count * height)
    }
}
