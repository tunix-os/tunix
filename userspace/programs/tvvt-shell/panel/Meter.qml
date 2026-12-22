// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick

Item {
    id: meter
    required property string symbol
    required property string label
    required property string reading
    required property real fraction
    implicitHeight: 36
    Icon {
        name: meter.symbol
        ink: Style.highlight
        x: -4
    }
    Label {
        x: 24
        height: 24
        text: meter.label
    }
    Label {
        anchors.right: parent.right
        height: 24
        font.pixelSize: 12
        text: meter.reading
        color: Style.muted
    }
    Rectangle {
        y: 28
        height: 4
        width: parent.width
        color: Style.line
        radius: 2
        Rectangle {
            height: parent.height
            width: parent.width * Math.min(1, Math.max(0, meter.fraction))
            color: Style.highlight
            radius: 2
        }
    }
}
