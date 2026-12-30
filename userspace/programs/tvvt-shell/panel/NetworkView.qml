// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick
import Tunix.System

Column {
    id: network
    spacing: 10
    Label {
        width: parent.width
        color: Style.muted
        text: Telemetry.networkError ? "Network service unavailable"
              : Style.connected ? "Connected via " + Style.connected.name : "No active external address"
    }
    Repeater {
        model: Telemetry.interfaces
        Rectangle {
            id: card
            required property var modelData
            width: network.width
            height: details.implicitHeight + 24
            color: Style.raised
            radius: Style.radius
            Column {
                id: details
                x: 12; y: 12
                width: parent.width - 24
                spacing: 7
                Label {
                    width: parent.width
                    color: card.modelData.up ? Style.highlight : Style.muted
                    text: card.modelData.name + "   ·   " + (card.modelData.loopback ? "Loopback" :
                          card.modelData.up ? "Up" : "Down") + "   ·   MTU " + card.modelData.mtu
                }
                Label {
                    visible: !card.modelData.loopback
                    text: "MAC   " + card.modelData.mac
                    color: Style.muted
                    width: parent.width
                }
                Repeater {
                    model: card.modelData.ipv4.concat(card.modelData.ipv6)
                    Label {
                        required property string modelData
                        width: details.width
                        font.family: Style.fixedFamily || "Fira Code"
                        font.pixelSize: 13
                        text: (modelData.includes(":") ? "IPv6  " : "IPv4  ") + modelData
                        wrapMode: Text.WrapAnywhere
                        maximumLineCount: 3
                    }
                }
                Label {
                    width: parent.width
                    color: Style.muted
                    text: "Frames    ↓ " + card.modelData.rxFrames + "    ↑ " + card.modelData.txFrames
                }
            }
        }
    }
    Button { width: parent.width; label: "Refresh"; onClicked: Telemetry.refresh() }
}
