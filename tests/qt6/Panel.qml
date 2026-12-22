// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick
import QtQuick.Controls

Rectangle {
    id: panel
    width: 420
    height: 180
    property bool selected: false
    function twice(number: int): int { return number * 2 }
    readonly property int answer: twice(21)
    color: selected ? "#117766" : "#3355aa"

    Button {
        anchors.centerIn: parent
        text: "Tunix  ·  " + panel.answer
        onClicked: panel.selected = !panel.selected
    }

    Text {
        anchors.horizontalCenter: parent.horizontalCenter
        y: 8
        color: "white"
        text: "Atlas"
        font.pixelSize: 18
    }
}
