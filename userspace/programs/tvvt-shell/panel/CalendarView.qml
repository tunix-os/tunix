// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick
import Tunix.System

Column {
    id: month
    spacing: 8
    // Use the same civil date as the panel clock, including after zone changes.
    // UTC arithmetic keeps the grid independent of local DST transitions.
    property int offset: 0
    readonly property var first: new Date(Date.UTC(Style.calendar.year, Style.calendar.month - 1 + offset, 1))
    readonly property int start: (first.getUTCDay() + 6) % 7
    readonly property int length: new Date(Date.UTC(first.getUTCFullYear(), first.getUTCMonth() + 1, 0)).getUTCDate()
    Row {
        width: parent.width
        Button { id: prev; label: "‹"; description: "Previous month"; onClicked: month.offset-- }
        Label {
            width: parent.width - prev.width - next.width
            height: prev.height
            horizontalAlignment: Text.AlignHCenter
            color: Style.highlight
            text: Qt.locale().monthName(month.first.getUTCMonth()) + " " + month.first.getUTCFullYear()
        }
        Button { id: next; label: "›"; description: "Next month"; onClicked: month.offset++ }
    }
    Grid {
        columns: 7
        width: parent.width
        Repeater {
            model: 49
            Rectangle {
                required property int index
                readonly property int day: index - 6 - month.start
                readonly property bool today: index >= 7 && month.offset === 0 && day === Style.calendar.today
                width: Math.floor(month.width / 7)
                height: 32 + Style.growth
                radius: Style.radius
                color: today ? Style.accent : "transparent"
                Label {
                    anchors.centerIn: parent
                    color: parent.today ? Style.contrast : parent.index < 7 ? Style.muted : Style.ink
                    text: parent.index < 7 ? ["Mo","Tu","We","Th","Fr","Sa","Su"][parent.index]
                          : parent.day > 0 && parent.day <= month.length ? String(parent.day) : ""
                }
            }
        }
    }
    Button {
        width: parent.width
        label: "Today   ·   " + Style.calendar.date
        onClicked: month.offset = 0
    }
}
