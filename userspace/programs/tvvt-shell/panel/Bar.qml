// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick
import Quickshell
import Quickshell.Wayland
import Tunix.System
import "Geometry.js" as Geometry

PanelWindow {
    id: bar
    required property string modelData
    required property var output
    required property var services
    readonly property var config: LayoutStore.document.panels.find(p => p.id === modelData) ?? ({})
    readonly property string edge: config.edge ?? "top"
    readonly property bool vertical: edge === "left" || edge === "right"
    readonly property string policy: config.visibility ?? "always"
    readonly property int span: vertical ? height : width
    readonly property int lengthLimit: (vertical ? output?.height : output?.width) ?? 0
    readonly property int depthLimit: (vertical ? output?.width : output?.height) ?? 0
    readonly property var limits: Geometry.limits(config, lengthLimit, depthLimit)
    readonly property int thickness: Math.max(1, Math.min(depthLimit - limits.margin,
        Math.max(Style.buttonHeight, (config.height ?? 36) + 2 * Style.growth)))
    readonly property bool wide: span >= 920
    readonly property bool slim: span < 580
    // Late compositor reports can never be applied to a replacement layer.
    readonly property string tag: "tvvt-bar-" + LayoutStore.newId()
    readonly property string openPage: dashboard.active ? page : ""
    readonly property alias ribbon: strip
    property int actualX: 0
    property int actualY: 0
    property bool covered: false
    property bool revealed: false
    readonly property bool concealed: !LayoutStore.editing && !dashboard.active && !revealed
        && (policy === "auto" || (policy === "dodge" && covered))
    property string page: "session"
    property real origin: 0

    screen: output
    anchors {
        top: vertical || bar.edge === "top"
        bottom: vertical || bar.edge === "bottom"
        left: !vertical || bar.edge === "left"
        right: !vertical || bar.edge === "right"
    }
    margins {
        top: vertical ? limits.leading : edge === "top" ? limits.margin : 0
        bottom: vertical ? limits.trailing : edge === "bottom" ? limits.margin : 0
        left: !vertical ? limits.leading : edge === "left" ? limits.margin : 0
        right: !vertical ? limits.trailing : edge === "right" ? limits.margin : 0
    }
    implicitWidth: vertical ? thickness : 0
    implicitHeight: vertical ? 0 : thickness
    color: "transparent"
    exclusionMode: policy === "always" ? ExclusionMode.Auto : ExclusionMode.Normal
    WlrLayershell.layer: WlrLayer.Top
    WlrLayershell.namespace: tag
    WlrLayershell.keyboardFocus: dashboard.active ? WlrKeyboardFocus.OnDemand
                                                : WlrKeyboardFocus.None
    Connections {
        target: Desktop
        function onLayerPlacement(name, tag, x, y, w, h, covered) {
            if (tag !== bar.tag || name !== bar.output?.name) return;
            bar.actualX = x;
            bar.actualY = y;
            bar.covered = covered;
        }
    }
    Connections {
        target: LayoutStore
        function onStateChanged() { if (LayoutStore.editing) dashboard.active = false; }
    }

    // Report the actual scene graph, even after software recovery.
    readonly property string backend: {
        switch (contentItem.GraphicsInfo.api) {
        case GraphicsInfo.OpenGL: return "opengl";
        case GraphicsInfo.Software: return "software";
        default: return "unknown";
        }
    }
    onBackendChanged: {
        if (backend !== "unknown" && (Quickshell.env("TUNIX_PANEL_PROFILE") === "1"
                || Quickshell.env("TUNIX_DESKTOP_DEBUG") === "1"))
            console.log("TVVT scene graph=" + backend);
    }

    function toggle(kind = "session", source = null) {
        if (dashboard.active) dashboard.active = false;
        else {
            page = kind;
            if (source) {
                const p = source.mapToItem(contentItem, source.width / 2, source.height / 2);
                origin = vertical ? p.y : p.x;
            } else origin = span;
            if (kind === "network" || kind === "monitor") Telemetry.refresh();
            dashboard.active = true;
        }
    }

    // Keep the layer and its geometry stable. A hidden bar receives input
    // only on the reveal strip and never forces an application resize.
    mask: Region { item: hit }
    Item {
        id: hit
        width: bar.concealed && bar.vertical ? 2 : parent.width
        height: bar.concealed && !bar.vertical ? 2 : parent.height
        x: bar.edge === "right" ? parent.width - width : 0
        y: bar.edge === "bottom" ? parent.height - height : 0
        HoverHandler {
            onHoveredChanged: {
                if (hovered) {
                    hide.stop();
                    bar.revealed = true;
                } else hide.restart();
            }
        }
        Timer { id: hide; interval: 350; onTriggered: bar.revealed = false }
        Rectangle {
            visible: bar.concealed
            anchors.fill: parent
            color: Style.highlight
        }
    }
    Rectangle {
        id: surface
        anchors.fill: parent
        visible: !bar.concealed
        readonly property color fill: bar.config.color || Style.canvas
        color: Style.alpha(fill, bar.config.opacity ?? 1)
        border.color: bar.config.border || "transparent"
        border.width: bar.config.border ? 1 : 0
        radius: Math.min(bar.thickness / 2, bar.config.radius ?? (bar.config.floating ? Style.radius : 0))
        Rectangle {
            visible: Style.compact && !surface.radius && !surface.border.width
            x: bar.edge === "left" ? parent.width - width : 0
            y: bar.edge === "top" ? parent.height - height : 0
            width: bar.vertical ? 1 : parent.width
            height: bar.vertical ? parent.height : 1
            color: Style.highlight
        }
        MouseArea {
            anchors.fill: parent
            acceptedButtons: Qt.RightButton
            onClicked: Studio.open(bar.output.name, bar.modelData)
        }
        Ribbon {
            id: strip
            anchors.fill: parent
            panel: bar
        }
    }
    LazyLoader {
        id: dashboard
        Dashboard {
            panel: bar
            onDismiss: dashboard.active = false
        }
    }
}
