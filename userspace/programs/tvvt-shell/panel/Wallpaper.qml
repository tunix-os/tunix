// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick
import Quickshell
import Quickshell.Wayland

PanelWindow {
    id: wall
    required property var owner
    readonly property var config: LayoutStore.document.wallpaper ?? ({})
    screen: owner.modelData
    anchors { top: true; bottom: true; left: true; right: true }
    exclusionMode: ExclusionMode.Ignore
    WlrLayershell.layer: WlrLayer.Background
    WlrLayershell.namespace: "tvvt-wallpaper"
    mask: Region {}
    color: config.color || "#0b101b"
    Image {
        anchors.fill: parent
        asynchronous: true
        retainWhileLoading: true
        source: wall.config.path ? LayoutStore.localImage(wall.config.path) : ""
        sourceSize: Qt.size(wall.width, wall.height)
        fillMode: wall.config.fit === "fit" ? Image.PreserveAspectFit
                : wall.config.fit === "stretch" ? Image.Stretch : Image.PreserveAspectCrop
        onStatusChanged: if (status === Image.Error) Style.message("Unable to open wallpaper")
    }
}
