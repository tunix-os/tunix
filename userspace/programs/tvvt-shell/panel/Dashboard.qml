// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick
import Quickshell
import Tunix.System

PopupWindow {
    id: flyout
    required property var panel
    signal dismiss()
    implicitWidth: Math.min(370, panel.width)
    implicitHeight: Math.min(body.implicitHeight + 36,
                             Math.max(1, (panel.screen?.height ?? 0) - panel.height - 12))
    visible: true
    grabFocus: true
    color: "transparent"
    anchor.window: panel
    anchor.rect.x: panel.width - 8
    anchor.rect.y: Style.bottom ? -5 : panel.height + 5
    anchor.gravity: Edges.Left | (Style.bottom ? Edges.Top : Edges.Bottom)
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
                        text: Style.time
                        font.pixelSize: 27
                        font.weight: Font.DemiBold
                        anchors.verticalCenter: parent.verticalCenter
                    }
                    Label {
                        x: clockLabel.width + 12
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

                Section {
                    visible: Sound.available
                    width: parent.width
                    text: Sound.device
                }
                Group {
                    visible: Sound.available
                    Choice {
                        label: "−"
                        description: "Reduce volume"
                        onClicked: Sound.step(-5)
                    }
                    Choice {
                        icon: Sound.muted ? "muted" : "speaker"
                        label: Sound.muted ? "Muted" : Sound.volume + "%"
                        description: "Toggle output mute"
                        active: !Sound.muted
                        onClicked: Sound.toggle()
                    }
                    Choice {
                        label: "+"
                        description: "Increase volume"
                        onClicked: Sound.step(5)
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
                Section { text: "SYSTEM" }
                Meter {
                    width: parent.width
                    symbol: "cpu"
                    label: "CPU"
                    fraction: Telemetry.cpuPercent / 100
                    reading: Telemetry.cpuPercent < 0 ? "Sampling" :
                             Telemetry.cpuCount + " threads   " + Telemetry.cpuPercent + "%"
                }
                Meter {
                    width: parent.width
                    symbol: "memory"
                    label: "Memory"
                    fraction: Telemetry.memoryBytes ? 1 - Telemetry.availableBytes / Telemetry.memoryBytes : 0
                    reading: Telemetry.memoryBytes ?
                             Style.bytes(Telemetry.availableBytes) + " available / " +
                             Style.bytes(Telemetry.memoryBytes) : "Unavailable"
                }
                Meter {
                    width: parent.width
                    symbol: "disk"
                    label: "Root"
                    fraction: Telemetry.rootBytes ? 1 - Telemetry.rootAvailableBytes / Telemetry.rootBytes : 0
                    reading: Telemetry.rootBytes ?
                             Style.bytes(Telemetry.rootAvailableBytes) + " free / " +
                             Style.bytes(Telemetry.rootBytes) : "Unavailable"
                }

                Section { text: "NETWORK" }
                Label {
                    visible: !Style.links.length || !!Telemetry.networkError
                    text: Telemetry.networkError ? "Network service unavailable" : "No active external link"
                    color: Style.muted
                }
                Repeater {
                    model: Style.links
                    Column {
                        id: link
                        required property var modelData
                        width: body.width
                        spacing: 3
                        Label {
                            width: parent.width
                            text: link.modelData.name + "    MTU " + link.modelData.mtu
                            color: Style.highlight
                        }
                        Repeater {
                            model: link.modelData.ipv4.concat(link.modelData.ipv6)
                            Label {
                                required property string modelData
                                width: link.width
                                font.family: Style.fixedFamily || "Fira Code"
                                font.pixelSize: Math.max(8, Math.min(32, Style.fixedPixels) - 2)
                                text: modelData
                            }
                        }
                    }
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
}
