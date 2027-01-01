// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick
import Quickshell
import Tunix.System

PopupWindow {
    id: flyout
    required property var panel
    signal dismiss()
    implicitWidth: Math.max(1, Math.min(370, (panel.screen?.width ?? 370)
                                               - (panel.vertical ? panel.width : 0)))
    implicitHeight: Math.min(body.implicitHeight + 36,
                             Math.max(1, (panel.screen?.height ?? 0) - (panel.vertical ? 0 : panel.height) - 12))
    visible: true
    grabFocus: true
    color: "transparent"
    anchor.window: panel
    // Gravity points into the output. The compositor constrains the popup
    // against the full monitor when its panel is shorter than the menu.
    anchor.rect.x: panel.vertical ? (panel.edge === "left" ? panel.width + 5 : -5)
        : Math.min(panel.width - 1, Math.max(implicitWidth,
            Math.min(panel.width - 8, Math.round(panel.origin + implicitWidth / 2))))
    anchor.rect.y: !panel.vertical ? (panel.edge === "bottom" ? -5 : panel.height + 5)
        : Math.max(0, Math.min(panel.height - implicitHeight, Math.round(panel.origin - implicitHeight / 2)))
    anchor.gravity: (panel.edge === "left" ? Edges.Right : Edges.Left)
        | (panel.edge === "bottom" ? Edges.Top : Edges.Bottom)
    onVisibleChanged: if (!visible) dismiss()
    function act(verb, argument = "") {
        // Hiding synchronously queues the xdg_popup teardown on the same
        // Wayland connection as the action. Waiting for LazyLoader to delete
        // the window would leave the grab active when tvvt-wc checks it.
        visible = false;
        Style.action(verb, argument);
    }

    component Section: Label {
        font.pixelSize: 11
        font.weight: Font.DemiBold
        font.letterSpacing: 1.4
        color: Style.muted
        topPadding: 6
    }
    component Group: Row {
        spacing: 6
        width: parent.width
    }
    component Choice: Button {
        width: (parent.width - parent.spacing * 2) / 3
        padding: 5
        height: 34
    }

    Rectangle {
        anchors.fill: parent
        radius: Style.compact ? 5 : 18
        color: Style.canvas
        border.color: Style.line
        Flickable {
            anchors.fill: parent
            anchors.margins: 18
            clip: true
            contentHeight: body.implicitHeight
            boundsBehavior: Flickable.StopAtBounds
            flickableDirection: Flickable.VerticalFlick
            focus: true
            Keys.onEscapePressed: flyout.dismiss()
            Column {
                id: body
                width: parent.width
                spacing: 9
                Item {
                    height: 38
                    width: parent.width
                    Label {
                        id: clockLabel
                        text: ({"monitor": "System monitor", "network": "Network", "audio": "Sound"})[panel.page] || Style.time
                        font.pixelSize: panel.page === "session" ? 27 : 21
                        font.weight: Font.DemiBold
                        anchors.verticalCenter: parent.verticalCenter
                    }
                    Label {
                        x: clockLabel.width + 12
                        visible: panel.page === "session" || panel.page === "calendar"
                        text: Style.calendar.date
                        color: Style.muted
                        width: Math.max(0, parent.width - x - 46)
                        anchors.verticalCenter: parent.verticalCenter
                    }
                    Button {
                        icon: "close"
                        description: "Dismiss"
                        anchors { right: parent.right; verticalCenter: parent.verticalCenter }
                        onClicked: flyout.dismiss()
                    }
                }
                Loader {
                    width: parent.width
                    sourceComponent: {
                        switch (panel.page) {
                        case "calendar": return calendarView;
                        case "monitor": return monitorView;
                        case "network": return networkView;
                        case "audio": return audioView;
                        default: return sessionView;
                        }
                    }
                }
            }
        }
    }
    Component { id: calendarView; CalendarView {} }
    Component { id: monitorView; Monitor {} }
    Component { id: networkView; NetworkView {} }
    Component { id: audioView; VolumeView {} }
    Component {
        id: sessionView
        Column {
            spacing: 9
            Group {
                Choice {
                    icon: "search"
                    label: "Search"
                    onClicked: flyout.act("launcher", flyout.panel.screen.name)
                }
                Choice {
                    icon: "terminal"
                    label: "Terminal"
                    onClicked: flyout.act("terminal")
                }
                Choice {
                    icon: "work"
                    label: "Tile"
                    description: "Toggle stacking and binary tiling"
                    onClicked: flyout.act("layout", "toggle")
                }
            }

            Button {
                width: parent.width
                visible: Sound.microphone
                icon: "microphone"
                glyph: Style.alert
                label: "Stop microphone access"
                onClicked: Sound.revoke()
            }
            Repeater {
                model: Desktop.volumes
                Rectangle {
                    id: drive
                    required property var modelData
                    width: parent.width
                    height: volume.implicitHeight + 20
                    radius: Style.radius
                    color: Style.raised
                    function request(operation) {
                        flyout.visible = false;
                        Desktop.requestVolume(modelData.path, operation);
                    }
                    Column {
                        id: volume
                        width: parent.width - 20
                        x: 10
                        y: 10
                        spacing: 6
                        Label {
                            width: parent.width
                            color: Style.highlight
                            text: "USB    " + drive.modelData.name + "    " + drive.modelData.format
                                  + "    " + Style.bytes(drive.modelData.size)
                        }
                        Label {
                            width: parent.width
                            visible: !!text
                            text: drive.modelData.mount
                            color: Style.muted
                        }
                        Row {
                            width: parent.width
                            spacing: 8
                            Button {
                                label: drive.modelData.mount ? "Unmount" : "Mount read-only"
                                active: true
                                onClicked: drive.request(drive.modelData.mount ? "unmount" : "ro")
                            }
                            Button {
                                label: "Read/write"
                                visible: !drive.modelData.mount && drive.modelData.writable
                                onClicked: drive.request("rw")
                            }
                        }
                    }
                }
            }

            Applets {
                width: parent.width
                panel: flyout.panel
            }
            Section { text: "DESKTOP" }
            Group {
                Button {
                    width: (parent.width - 6) / 2
                    icon: "palette"
                    label: "TVVT Settings"
                    onClicked: {
                        Quickshell.execDetached(["/usr/bin/tvvt-settings"]);
                        flyout.dismiss();
                    }
                }
                Button {
                    width: (parent.width - 6) / 2
                    icon: "sharing"
                    label: "Sharing"
                    onClicked: flyout.act("sharing")
                }
            }

            Row {
                visible: !panel.wide
                spacing: 5
                Repeater {
                    model: ["monitor", "network", "audio", "calendar"]
                    Button {
                        required property int index
                        required property string modelData
                        icon: ["cpu", "network", "speaker", "time"][index]
                        description: modelData
                        onClicked: flyout.panel.page = modelData
                    }
                }
            }
            Button {
                width: parent.width
                icon: "edit"
                label: "Edit panels and widgets"
                onClicked: {
                    const output = flyout.panel.output.name;
                    const id = flyout.panel.modelData;
                    flyout.visible = false;
                    Studio.open(output, id);
                }
            }
            Section { text: "LOCK SCREEN" }
            Group {
                Button {
                    width: (parent.width - 6) / 2
                    height: 36
                    icon: "lock"
                    label: "Lock"
                    solid: true
                    onClicked: flyout.act("lock")
                }
                Button {
                    id: logout
                    property bool confirm: false
                    width: (parent.width - 6) / 2
                    height: 36
                    icon: "logout"
                    label: confirm ? "Confirm logout" : "Log out"
                    ink: Style.alert
                    onClicked: {
                        if (confirm) flyout.act("logout");
                        else confirm = true;
                    }
                }
            }
        }
    }
}
