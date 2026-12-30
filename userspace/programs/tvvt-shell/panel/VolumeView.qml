// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick
import Tunix.System

Column {
    id: volume
    spacing: 10
    Label {
        width: parent.width
        color: Style.highlight
        text: Sound.available ? Sound.device : "No playback device"
    }
    Row {
        visible: Sound.available
        width: parent.width
        spacing: 10
        Button {
            id: mute
            icon: Sound.muted ? "muted" : "speaker"
            description: Sound.muted ? "Unmute" : "Mute"
            active: Sound.muted
            onClicked: Sound.toggle()
        }
        Item {
            id: slider
            width: Math.max(1, volume.width - mute.width - value.width - 20)
            height: mute.height
            focus: true
            readonly property int percent: drag.pressed ? drag.preview : Sound.volume
            Accessible.role: Accessible.Slider
            Accessible.name: "Playback volume"
            Accessible.onIncreaseAction: Sound.step(5)
            Accessible.onDecreaseAction: Sound.step(-5)
            Keys.onLeftPressed: Sound.step(-5)
            Keys.onRightPressed: Sound.step(5)
            Keys.onPressed: event => {
                if (event.key === Qt.Key_Home || event.key === Qt.Key_End) {
                    Sound.setVolume(event.key === Qt.Key_End ? 100 : 0);
                    event.accepted = true;
                }
            }
            Rectangle {
                anchors.centerIn: parent
                width: Math.max(1, parent.width - 16)
                height: 6
                radius: 3
                color: Style.line
                Rectangle {
                    height: parent.height
                    width: parent.width * slider.percent / 100
                    radius: parent.radius
                    color: Sound.muted ? Style.muted : Style.highlight
                    Rectangle {
                        x: parent.width - 8
                        y: -5
                        width: 16; height: 16; radius: 8
                        color: parent.color
                    }
                }
            }
            MouseArea {
                id: drag
                property int preview: 0
                anchors.fill: parent
                preventStealing: true
                cursorShape: Qt.PointingHandCursor
                function adjust(px) {
                    preview = Math.round(100 * Math.max(0, Math.min(1, (px - 8) / Math.max(1, width - 16))));
                    Sound.setVolume(preview);
                }
                onPressed: mouse => { slider.forceActiveFocus(); adjust(mouse.x); }
                onPositionChanged: mouse => { if (pressed) adjust(mouse.x); }
                onWheel: wheel => Sound.step(wheel.angleDelta.y > 0 ? 5 : -5)
            }
        }
        Label {
            id: value
            width: 52 + 3 * Style.growth
            height: mute.height
            horizontalAlignment: Text.AlignRight
            text: slider.percent + "%"
        }
    }
}
