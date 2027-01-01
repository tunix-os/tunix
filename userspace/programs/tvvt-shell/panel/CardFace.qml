// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick
import Tunix.System

Rectangle {
    id: face
    required property var spec
    property bool preview: false
    readonly property string kind: spec.type ?? "note"
    readonly property var info: Widgets.info(kind)
    readonly property var options: spec.settings ?? ({})
    readonly property color tint: options.color || Style.highlight
    readonly property real fraction: {
        switch (kind) {
        case "cpu": return Telemetry.cpuPercent / 100;
        case "memory": return Telemetry.memoryBytes ? 1 - Telemetry.availableBytes / Telemetry.memoryBytes : -1;
        case "disk": return Telemetry.rootBytes ? 1 - Telemetry.rootAvailableBytes / Telemetry.rootBytes : -1;
        default: return -1;
        }
    }
    readonly property int pad: Math.min(18, width / 8, height / 7)
    radius: Math.max(9, Style.radius)
    color: Style.alpha(Style.canvas, 0.96)
    border.color: Style.line
    clip: true
    Row {
        id: heading
        x: face.pad
        y: face.pad
        spacing: 8
        Icon { name: face.info.icon; ink: face.tint; size: 16 }
        Label {
            width: Math.max(0, face.width - face.pad * 2 - 24)
            text: face.options.label || face.info.title
            color: Style.muted
            font.weight: Font.Medium
        }
    }
    property var editor: null
    CardReading {
        anchors.fill: custom
        ownerCard: face
        visible: !custom.active || !custom.item?.ready
    }
    Loader {
        id: custom
        active: !face.preview && (!!face.editor || (!WidgetCatalog.recovery && (!!face.options.qml || face.info.kind === "qml")))
        x: face.pad
        y: heading.y + heading.height + 4
        width: face.width - face.pad * 2
        height: Math.max(0, foot.y - y - 4)
        sourceComponent: LiveWidget { owner: face; desktop: true }
    }
    Item {
        id: foot
        x: face.pad
        width: parent.width - 2 * x
        y: parent.height - height - face.pad
        height: date.visible ? date.implicitHeight : meter.visible ? 6 : 0
        Label {
            id: date
            visible: face.kind === "clock" && (face.options.showDate ?? true)
            width: parent.width
            text: face.options.offset === undefined ? Style.calendar.date
                : Widgets.time({offset:face.options.offset, format:"ddd, d MMM yyyy"})
            color: face.tint
        }
        Rectangle {
            id: meter
            visible: face.fraction >= 0 && (face.options.graph ?? true)
            anchors.fill: parent
            radius: 3
            color: Style.raised
            Rectangle {
                width: parent.width * Math.max(0, Math.min(1, face.fraction))
                height: parent.height
                radius: 3
                color: face.tint
            }
        }
    }
}
