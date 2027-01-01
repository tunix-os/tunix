// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick
import "Layout.js" as Draft

// This overlay only exists while editing. Its hit boxes come from the
// compositor's final placement and the ribbon's actual scrolled content.
Item {
    id: guide
    required property var bar
    required property var owner
    required property var stage
    readonly property bool vertical: bar.vertical
    readonly property var ribbon: bar.ribbon
    readonly property var dest: Studio.drag?.output === owner.name ? Studio.drag.target : null
    readonly property bool selected: Studio.output === owner.name && Studio.panel?.id === bar.modelData
    x: bar.actualX
    y: bar.actualY
    width: bar.width
    height: bar.height

    Rectangle {
        anchors.fill: parent
        color: "transparent"
        border.width: 2
        border.color: guide.selected ? Style.accent : Style.alpha(Style.ink, 0.6)
    }

    Item {
        anchors.fill: parent
        clip: true
        Repeater {
            model: guide.ribbon.boxes
            Rectangle {
                required property var modelData
                readonly property bool selected: guide.selected && modelData.id === Studio.selected
                x: modelData.x - (guide.vertical ? 0 : guide.ribbon.offset)
                y: modelData.y - (guide.vertical ? guide.ribbon.offset : 0)
                width: modelData.width
                height: modelData.height
                radius: 5
                color: Style.alpha(Style.accent, selected ? 0.36 : 0.08)
                border.color: selected ? Style.highlight : Style.alpha(Style.ink, 0.45)
                border.width: selected ? 2 : 1
            }
        }
        Rectangle {
            visible: guide.dest?.panelId === guide.bar.modelData
            readonly property real line: (guide.dest?.line ?? 0) - guide.ribbon.offset - 2
            x: guide.vertical ? 0 : line
            y: guide.vertical ? line : 0
            width: guide.vertical ? parent.width : 4
            height: guide.vertical ? 4 : parent.height
            color: Style.highlight
        }
    }

    MouseArea {
        anchors.fill: parent
        acceptedButtons: Qt.LeftButton | Qt.RightButton
        cursorShape: pressed ? Qt.ClosedHandCursor : Qt.OpenHandCursor
        function point(mouse) { return mapToItem(guide.stage, mouse.x, mouse.y); }
        onWheel: e => guide.ribbon.scroll(-e.angleDelta.y / 2)
        onPressed: mouse => {
            const pos = point(mouse);
            const u = mouse.x + (guide.vertical ? 0 : guide.ribbon.offset);
            const v = mouse.y + (guide.vertical ? guide.ribbon.offset : 0);
            const hit = guide.ribbon.boxes.find(box =>
                u >= box.x && u < box.x + box.width && v >= box.y && v < box.y + box.height);
            const entry = Draft.find(LayoutStore.document, hit?.id);
            if (mouse.button === Qt.RightButton) {
                if (entry) {
                    Studio.inspect(guide.owner.name, guide.bar.modelData, hit.id, "widget");
                    Studio.coding = true;
                }
                return;
            }
            Studio.start(guide.owner, {panel:!hit, panelId:guide.bar.modelData, id:hit?.id,
                                        type:entry?.item.type}, pos.x, pos.y);
        }
        onPositionChanged: mouse => {
            if (!pressed) return;
            const pos = point(mouse);
            Studio.move(pos.x, pos.y);
        }
        onReleased: Studio.finish()
        onCanceled: Studio.drag = null
    }
    // Make a small, unambiguous whole-panel handle available even on a
    // densely packed edge. Moving it to another edge leaves widgets intact.
    Rectangle {
        width: guide.vertical ? 18 : 54
        height: guide.vertical ? 54 : 18
        x: guide.vertical ? (bar.edge === "right" ? -width : guide.width) : (guide.width - width) / 2
        y: !guide.vertical ? (bar.edge === "bottom" ? -height : guide.height) : (guide.height - height) / 2
        color: guide.selected ? Style.accent : Style.raised
        radius: 5
        Icon {
            anchors.centerIn: parent
            name: "move"
            ink: guide.selected ? Style.contrast : Style.ink
            size: 14
        }
        MouseArea {
            anchors.fill: parent
            cursorShape: Qt.SizeAllCursor
            onPressed: mouse => {
                const p = mapToItem(guide.stage, mouse.x, mouse.y);
                Studio.start(guide.owner, {panel:true, panelId:guide.bar.modelData}, p.x, p.y);
            }
            onPositionChanged: mouse => {
                if (!pressed) return;
                const p = mapToItem(guide.stage, mouse.x, mouse.y);
                Studio.move(p.x, p.y);
            }
            onReleased: Studio.finish()
            onCanceled: Studio.drag = null
        }
    }
}
