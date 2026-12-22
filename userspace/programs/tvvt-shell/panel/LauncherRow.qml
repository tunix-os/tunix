// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick
import Quickshell

Rectangle {
    id: row
    required property int index
    required property bool current
    required property string title
    required property string markup
    required property string subtitle
    required property string iconName
    required property string provider
    required property string secondary
    required property bool pinned
    required property bool pinnable
    signal pick(bool alternate)
    signal point()
    signal pin()

    Accessible.role: Accessible.ListItem
    Accessible.name: title
    Accessible.description: subtitle
    Accessible.onPressAction: pick(false)
    radius: Math.max(7, Style.radius)
    color: current ? Style.pressed : hit.containsMouse ? Style.hover : "transparent"

    Rectangle {
        x: 1
        anchors.verticalCenter: parent.verticalCenter
        width: 3
        height: parent.height - 22
        radius: 1
        visible: row.current
        color: Style.highlight
    }
    Image {
        id: icon
        anchors.verticalCenter: parent.verticalCenter
        x: 16
        width: 34
        height: 34
        sourceSize: Qt.size(width, height)
        fillMode: Image.PreserveAspectFit
        source: {
            // Only application metadata may name a local icon by path.
            // Windows supply a theme name, never an arbitrary image URL.
            if (row.provider === "Application" && row.iconName.startsWith("/"))
                return "file://" + encodeURI(row.iconName);
            const name = /^[\w.+-]+$/.test(row.iconName) ? row.iconName : "";
            return Quickshell.iconPath(name || "application-x-executable", "application-x-executable");
        }
    }
    Column {
        anchors { verticalCenter: parent.verticalCenter; left: icon.right; leftMargin: 14;
                  right: category.left; rightMargin: 8 }
        spacing: 2
        Label {
            width: parent.width
            // The native matcher escapes all text before inserting spans.
            textFormat: Text.StyledText
            text: row.markup
            font.family: Style.launcherFamily
            font.pixelSize: Style.pixels + 2
            font.weight: Font.DemiBold
        }
        Label {
            visible: !!text
            width: parent.width
            text: row.subtitle
            color: Style.muted
            font.family: Style.launcherFamily
            font.pixelSize: Style.pixels - 1
        }
    }
    Label {
        id: category
        anchors { right: parent.right; rightMargin: 40; verticalCenter: parent.verticalCenter }
        text: parent.width < 420 ? "" : row.provider
        color: row.current ? Style.highlight : Style.muted
        font.pixelSize: 12
    }
    MouseArea {
        id: hit
        anchors.fill: parent
        acceptedButtons: Qt.LeftButton | Qt.RightButton
        hoverEnabled: true
        cursorShape: Qt.PointingHandCursor
        onPositionChanged: mouse => { if (containsMouse) row.point(); }
        onClicked: event => {
            if (event.button === Qt.LeftButton || row.secondary)
                row.pick(event.button === Qt.RightButton || !!(event.modifiers & Qt.ShiftModifier));
        }
    }
    Button {
        anchors { right: parent.right; rightMargin: 8; verticalCenter: parent.verticalCenter }
        visible: row.pinnable && (row.pinned || row.current || hovered || hit.containsMouse)
        width: 28
        height: 28
        padding: 0
        icon: "pin"
        description: row.pinned ? "Unpin" : "Pin"
        subtle: true
        glyph: row.pinned ? Style.highlight : Style.muted
        onClicked: row.pin()
    }
}
