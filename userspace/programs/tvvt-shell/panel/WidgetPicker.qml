// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick

Column {
    id: picker
    required property var owner
    spacing: 10
    property bool desk: Studio.zone === "desktop"
    readonly property var available: Widgets.catalog.filter(entry => (!desk || entry.desktop)
        && (entry.title + " " + entry.type).toLowerCase().includes(Studio.search.trim().toLowerCase()))
    EditText {
        id: filter
        value: Studio.search
        hint: "Search widgets"
        onEdited: text => Studio.search = text
        onSubmitted: if (picker.available.length) Studio.add(picker.available[0].type)
        Component.onCompleted: Qt.callLater(focusInput)
    }
    Option {
        items: Studio.panel ? ["start", "center", "end", "desktop"] : ["desktop"]
        labels: Studio.panel ? ["Start", "Center", "End", "Desktop"] : ["Desktop"]
        current: Studio.zone
        onChosen: value => Studio.zone = value
    }
    Label {
        width: parent.width
        text: picker.available.length ? "Click to add or drag into place" : "No matching widgets"
        color: Style.muted
    }
    Repeater {
        model: picker.available
        Rectangle {
            id: row
            required property var modelData
            width: picker.width
            height: Math.max(42, Style.pixels + 26)
            color: pointer.containsMouse ? Style.hover : Style.raised
            radius: 8
            Icon {
                anchors { left: parent.left; leftMargin: 14; verticalCenter: parent.verticalCenter }
                name: row.modelData.icon
                ink: Style.highlight
                size: 20
            }
            Label {
                x: 47
                anchors.verticalCenter: parent.verticalCenter
                width: parent.width - 87 - (separate.visible ? separate.width + 6 : 0)
                text: row.modelData.title
                font.pixelSize: Style.pixels
            }
            Icon {
                anchors { right: parent.right; rightMargin: 14; verticalCenter: parent.verticalCenter }
                name: "add"
                ink: Style.muted
                size: 15
            }
            MouseArea {
                id: pointer
                anchors.fill: parent
                hoverEnabled: true
                preventStealing: true
                cursorShape: pressed ? Qt.ClosedHandCursor : Qt.OpenHandCursor
                onPressed: mouse => {
                    const p = mapToItem(null, mouse.x, mouse.y);
                    Studio.start(picker.owner, {palette:true, type:row.modelData.type}, p.x, p.y);
                }
                onPositionChanged: mouse => {
                    if (!pressed) return;
                    const p = mapToItem(null, mouse.x, mouse.y);
                    Studio.move(p.x, p.y);
                }
                onReleased: Studio.finish()
                onCanceled: Studio.drag = null
            }
            // Choose isolation before first execution. Ordinary click, Enter
            // and dragging still add the widget directly to the shell.
            Button {
                id: separate
                visible: row.modelData.kind === "qml"
                anchors { right: parent.right; rightMargin: 40; verticalCenter: parent.verticalCenter }
                label: "Run separately"
                description: "Add using the restricted helper"
                onClicked: Studio.add(row.modelData.type, false, true)
            }
        }
    }
}
