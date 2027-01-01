// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick

// Shared segmented control. Long labels and large system fonts wrap to
// another line instead of reducing the size of the clickable targets.
Flow {
    id: choices
    required property var items
    required property var current
    property var labels: items
    signal chosen(var value)
    width: parent.width
    spacing: 5
    Repeater {
        model: choices.items
        Button {
            required property var modelData
            required property int index
            label: String(choices.labels[index] ?? modelData)
            height: Math.max(30, Style.buttonHeight)
            padding: 8
            active: choices.current === modelData
            solid: active
            width: Math.min(implicitWidth, choices.width)
            onClicked: choices.chosen(modelData)
        }
    }
}
