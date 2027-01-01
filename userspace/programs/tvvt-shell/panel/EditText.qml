// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick

Rectangle {
    id: box
    property string value: ""
    property string hint: ""
    signal edited(string text)
    signal submitted(string text)
    function clear() { field.clear(); }
    function focusInput() { field.forceActiveFocus(); field.selectAll(); }
    width: parent.width
    height: Math.max(36, Style.pixels + 18)
    color: Style.raised
    border.color: field.activeFocus ? Style.highlight : Style.line
    radius: 7
    Label {
        anchors { fill: parent; leftMargin: 11; rightMargin: 11 }
        visible: !field.text
        text: box.hint
        color: Style.muted
    }
    TextInput {
        id: field
        anchors { fill: parent; leftMargin: 11; rightMargin: 11 }
        selectByMouse: true
        font.family: Style.launcherFamily
        font.pixelSize: Style.pixels
        verticalAlignment: TextInput.AlignVCenter
        color: Style.ink
        clip: true
        text: box.value
        onTextEdited: box.edited(text)
        onAccepted: box.submitted(text)
        Keys.onEscapePressed: { focus = false; }
    }
}
