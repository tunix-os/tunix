// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick
import Quickshell
import Quickshell.Wayland
import "Geometry.js" as Geometry

// A card occupies only its own rectangle between the Big Terminal and
// normal windows. The empty input region keeps the terminal usable.
PanelWindow {
    id: card
    required property var owner
    required property string modelData
    readonly property var spec: owner.cards.find(w => w.id === modelData) ?? ({})
    readonly property var box: Geometry.placeCard(spec, screen?.width ?? 0, screen?.height ?? 0)
    screen: owner.modelData
    anchors { top: true; left: true }
    exclusionMode: ExclusionMode.Ignore
    WlrLayershell.layer: WlrLayer.Bottom
    WlrLayershell.namespace: "tvvt-card-" + LayoutStore.newId()
    mask: Region {}
    margins.left: box.left
    margins.top: box.top
    implicitWidth: box.width
    implicitHeight: box.height
    color: "transparent"
    readonly property alias face: content
    CardFace {
        id: content
        anchors.fill: parent
        spec: card.spec
    }
}
