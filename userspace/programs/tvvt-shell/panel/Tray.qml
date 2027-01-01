// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick
import Quickshell.Services.SystemTray

// All entries also appear in the scrollable dashboard on small screens.
ListView {
    id: tray
    property var panel: tvvt.cell.panel
    property bool vertical: tvvt.vertical
    model: panel.services.tray
    orientation: vertical ? ListView.Vertical : ListView.Horizontal
    visible: width > 0
    boundsBehavior: Flickable.StopAtBounds
    clip: true

    delegate: Button {
        id: item
        required property var modelData
        width: height
        subtle: modelData.status !== Status.NeedsAttention
        description: modelData.tooltipTitle || modelData.title || modelData.id
        buttons: Qt.LeftButton | Qt.MiddleButton | Qt.RightButton
        label: glyphImage.status === Image.Ready ? "" : description.slice(0, 1).toUpperCase()
        padding: 3
        Image {
            id: glyphImage
            anchors.centerIn: parent
            sourceSize.width: Math.round(item.height * 0.66)
            sourceSize.height: Math.round(item.height * 0.66)
            // Quickshell provides themed icons and in-memory pixmaps. Do
            // not interpret an item's text as a file or network address.
            source: item.modelData.icon.startsWith("image://") ? item.modelData.icon : ""
            visible: status === Image.Ready
            fillMode: Image.PreserveAspectFit
        }
        onClicked: button => {
            if (button === Qt.MiddleButton) modelData.secondaryActivate();
            else if ((button === Qt.RightButton || modelData.onlyMenu) && modelData.hasMenu) {
                const at = item.mapToItem(tray.panel.contentItem,
                    tray.panel.edge === "left" ? width : 0, tray.panel.edge === "top" ? height : 0);
                modelData.display(tray.panel, at.x, at.y);
            } else if (button === Qt.LeftButton) modelData.activate();
        }
        onWheelStep: direction => modelData.scroll(-direction * 120, false)
    }
}
