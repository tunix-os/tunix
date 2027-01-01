// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick

Item {
    id: field
    required property string title
    required property int low
    required property int high
    required property int value
    property string suffix: " px"
    property string gesture: ""
    signal adjust(int number, string token)
    width: parent.width
    height: Math.max(45, caption.height + 26)
    Accessible.role: Accessible.Slider
    Accessible.name: title
    Accessible.description: display.text

    Label { id: caption; text: field.title }
    Label {
        id: display
        anchors.right: parent.right
        text: field.value + field.suffix
        color: Style.highlight
    }
    Rectangle {
        id: track
        anchors { left: parent.left; right: parent.right; bottom: parent.bottom; margins: 8 }
        height: 5
        color: Style.line
        radius: 3
        Rectangle {
            height: parent.height
            width: Math.round(parent.width * Math.min(1, Math.max(0,
                (field.value - field.low) / Math.max(1, field.high - field.low))))
            color: Style.accent
            radius: 3
            Rectangle {
                anchors.verticalCenter: parent.verticalCenter
                x: parent.width - width / 2
                width: active.pressed ? 16 : 13
                height: width
                radius: width / 2
                color: Style.highlight
            }
        }
        MouseArea {
            id: active
            anchors { fill: parent; margins: -8 }
            preventStealing: true
            cursorShape: Qt.SizeHorCursor
            function pick(pos) {
                const ratio = Math.max(0, Math.min(1, (pos - 8) / Math.max(1, track.width)));
                field.adjust(Math.round(field.low + ratio * (field.high - field.low)), field.gesture);
            }
            onPressed: mouse => { field.gesture = LayoutStore.newId(); pick(mouse.x); }
            onPositionChanged: mouse => { if (pressed) pick(mouse.x); }
        }
    }
}
