// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick

Rectangle {
    id: button
    property string icon: ""
    property string label: ""
    property string description: label
    property bool solid: false
    property bool active: false
    property bool subtle: false
    property color ink: solid ? Style.contrast : active ? Style.highlight : Style.ink
    property color glyph: ink
    property int iconSize: 16
    property int padding: Style.padding
    property int buttons: Qt.LeftButton
    property int align: Qt.AlignHCenter
    signal clicked(int button)
    signal wheelStep(int direction)
    readonly property bool hovered: mouse.containsMouse

    Accessible.role: Accessible.Button
    Accessible.name: description
    Accessible.onPressAction: clicked(Qt.LeftButton)
    // Text.elide rounds to a pixel. Keep fractional glyph advances from
    // dropping the last few digits in an otherwise unconstrained clock.
    implicitWidth: Math.max(height, Math.ceil(caption.implicitWidth) + (label ? 1 : 0)
                            + glyphBox.width + row.spacing + 2 * padding)
    implicitHeight: Style.buttonHeight
    radius: Style.radius
    color: solid ? (hovered ? Qt.lighter(Style.accent, 1.1) : Style.accent)
                 : mouse.pressed ? Style.pressed : hovered ? Style.hover
                 : active ? Style.pressed : subtle ? "transparent" : Style.raised

    Row {
        id: row
        anchors.verticalCenter: parent.verticalCenter
        x: button.align === Qt.AlignLeft ? button.padding : Math.round((parent.width - width) / 2)
        spacing: button.icon && button.label ? 6 : 0
        Item {
            id: glyphBox
            visible: !!button.icon
            width: visible ? button.iconSize : 0
            height: button.height
            Icon {
                anchors.centerIn: parent
                name: button.icon
                ink: button.glyph
                size: button.iconSize
            }
        }
        Label {
            id: caption
            visible: !!button.label
            width: Math.min(Math.ceil(implicitWidth) + 1, Math.max(0, button.width - 2 * button.padding
                                                   - glyphBox.width - row.spacing))
            height: button.height
            text: button.label
            color: button.ink
            font.weight: button.active || button.solid ? Font.DemiBold : Font.Medium
        }
    }

    MouseArea {
        id: mouse
        anchors.fill: parent
        acceptedButtons: button.buttons
        hoverEnabled: true
        cursorShape: Qt.PointingHandCursor
        onClicked: event => button.clicked(event.button)
        onWheel: event => {
            if (event.angleDelta.y) button.wheelStep(event.angleDelta.y > 0 ? -1 : 1);
            event.accepted = false;
        }
    }
}
