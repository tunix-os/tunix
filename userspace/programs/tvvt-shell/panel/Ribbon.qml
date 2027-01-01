// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick
import "Geometry.js" as Geometry

Flickable {
    id: ribbon
    required property var panel
    readonly property var zones: panel.config.zones ?? ({})
    readonly property bool vertical: panel.vertical
    readonly property int gap: Math.min(panel.span, panel.config.gap ?? Style.gap)
    readonly property int unit: Style.buttonHeight
    readonly property real offset: vertical ? contentY : contentX
    property var ordered: []
    property var boxes: []
    property int extent: 0
    boundsBehavior: Flickable.StopAtBounds
    interactive: extent > panel.span
    clip: interactive
    contentWidth: vertical ? width : extent
    contentHeight: vertical ? extent : height
    flickableDirection: vertical ? Flickable.VerticalFlick : Flickable.HorizontalFlick

    Component {
        id: factory
        WidgetSlot {
            onPreferredChanged: ribbon.schedule()
            onPresentChanged: ribbon.schedule()
            onStretchyChanged: ribbon.schedule()
        }
    }

    function sync() {
        const old = new Map();
        for (const cell of ordered) old.set(cell.spec.id, cell);
        const next = [];
        for (const zone of ["start", "center", "end"]) {
            for (const spec of zones[zone] ?? []) {
                let cell = old.get(spec.id);
                if (cell) {
                    old.delete(spec.id);
                    cell.zone = zone;
                    if (JSON.stringify(cell.spec) !== JSON.stringify(spec)) cell.spec = spec;
                } else {
                    cell = factory.createObject(contentItem, {panel, spec, zone});
                }
                if (cell) next.push(cell);
            }
        }
        for (const cell of old.values()) {
            cell.visible = false;
            cell.destroy();
        }
        ordered = next;
        arrange();
    }

    function arrange() {
        const inset = Math.min(Math.floor(panel.span / 4), Style.compact ? 6 : 10);
        const plan = Geometry.arrange(ordered, panel.span, inset, gap);
        const next = [];
        extent = plan.extent;
        for (const box of plan.boxes) {
            const w = box.cell;
            w.width = vertical ? unit : box.length;
            w.height = vertical ? box.length : unit;
            w.x = vertical ? Math.floor((width - unit) / 2) : box.pos;
            w.y = vertical ? box.pos : Math.floor((height - unit) / 2);
            next.push({id: w.spec.id, zone: w.zone, x:w.x, y:w.y, width:w.width, height:w.height});
        }
        boxes = next;
        if (vertical) contentX = 0;
        else contentY = 0;
        returnToBounds();
    }

    function scroll(step) {
        const next = Math.max(0, Math.min(extent - panel.span, offset + step));
        if (vertical) contentY = next;
        else contentX = next;
    }

    // Coalesce the implicit-size and visibility signals from a single
    // model change. A clock tick of unchanged width does no layout work.
    function schedule() { Qt.callLater(arrange); }
    onZonesChanged: Qt.callLater(sync)
    onWidthChanged: schedule()
    onHeightChanged: schedule()
    onVerticalChanged: schedule()
    onUnitChanged: schedule()
    onGapChanged: schedule()
    Component.onCompleted: sync()

    WheelHandler {
        enabled: ribbon.interactive && !ribbon.vertical
        onWheel: event => ribbon.scroll(-event.angleDelta.y / 2)
    }
}
