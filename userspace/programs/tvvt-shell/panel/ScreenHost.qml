// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

import QtQuick
import Quickshell
import Quickshell.Wayland
import Tunix.System
import "Geometry.js" as Geometry

Scope {
    id: host
    required property var modelData
    required property var services
    readonly property string name: modelData?.name ?? ""
    readonly property var monitor: Desktop.monitors.find(m => m.name === name)
    readonly property var panels: LayoutStore.document.panels.filter(p => Widgets.applies(p, name))
    readonly property var bars: layers.instances
    Variants {
        id: layers
        model: host.panels.map(p => p.id)
        delegate: Bar { output: host.modelData; services: host.services }
    }

    readonly property var cards: (LayoutStore.document.desktop ?? []).filter(w => Widgets.applies(w, name))
    readonly property var cardWindows: windows.instances
    Variants {
        id: windows
        model: host.cards.map(card => card.id)
        delegate: DesktopCard { owner: host }
    }
    LazyLoader {
        active: !!LayoutStore.document.wallpaper
        Wallpaper { owner: host }
    }
    LazyLoader {
        active: LayoutStore.editing
        Editor { owner: host }
    }

    function dropTarget(data, x, y) {
        const w = modelData.width, h = modelData.height;
        if (data.panel) {
            const distance = [y, h - y, x, w - x];
            const nearest = distance.indexOf(Math.min(...distance));
            return {edge:["top", "bottom", "left", "right"][nearest], output:name};
        }
        for (const bar of bars) {
            const u = x - bar.actualX, v = y - bar.actualY;
            if (data.resize || u < 0 || v < 0 || u >= bar.width || v >= bar.height) continue;
            const ribbon = bar.ribbon;
            const pos = (bar.vertical ? v : u) + ribbon.offset;
            const target = Geometry.insertion(ribbon.boxes, bar.vertical, ribbon.extent, pos, data.id);
            return Object.assign(target, {panelId:bar.modelData, output:name});
        }
        if (!Widgets.info(data.type).desktop && !data.resize) return null;
        const snap = v => Studio.snapping ? 12 * Math.round(v / 12) : Math.round(v);
        let width = Math.min(w, data.width ?? 236), height = Math.min(h, data.height ?? 130);
        if (data.resize) {
            if (data.source !== name) return null;
            width = Math.min(w - data.left, Math.max(96, snap(x - data.left)));
            height = Math.min(h - data.top, Math.max(64, snap(y - data.top)));
        }
        const left = data.resize ? data.left : Math.min(w - width,
            Math.max(0, snap(x - (data.dx ?? width / 2))));
        const top = data.resize ? data.top : Math.min(h - height,
            Math.max(0, snap(y - (data.dy ?? height / 2))));
        return {zone:"desktop", output:name, width, height, left, top,
                x:left / Math.max(1, w - width), y:top / Math.max(1, h - height)};
    }

    // Removing, hiding or overflowing a widget must never suppress the
    // recording indicator or access to the native revocation control.
    LazyLoader {
        active: Sound.microphone
        PanelWindow {
            screen: host.modelData
            anchors { top: true; right: true }
            margins.top: 8
            margins.right: 8
            implicitWidth: stop.implicitWidth
            implicitHeight: stop.implicitHeight
            color: "transparent"
            exclusionMode: ExclusionMode.Normal
            WlrLayershell.layer: WlrLayer.Overlay
            WlrLayershell.namespace: "tvvt-recording"
            Button {
                id: stop
                icon: "microphone"
                label: "Stop microphone"
                glyph: Style.alert
                onClicked: Sound.revoke()
            }
        }
    }
}
