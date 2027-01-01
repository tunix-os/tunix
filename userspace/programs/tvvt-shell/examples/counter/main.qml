// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick

// This example works both inside Quickshell and in a separate helper.
// The parent controls our size and owns the layout and input routing.
Rectangle {
    id: counter
    property int count: 0
    color: count ? "#fa864b" : "#5846bb"
    radius: 6
    Text {
        anchors.centerIn: parent
        textFormat: Text.PlainText
        font.family: tvvt.family
        font.pixelSize: tvvt.pixels
        color: "white"
        text: (tvvt.vertical || !tvvt.options.show ? "" : tvvt.options.caption + "  ") + counter.count
    }
    MouseArea {
        anchors.fill: parent
        onClicked: counter.count += tvvt.options.action === "Add" ? tvvt.options.step : -tvvt.options.step
    }
}
