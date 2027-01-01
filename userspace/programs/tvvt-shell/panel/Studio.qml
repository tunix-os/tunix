// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

pragma Singleton
import QtQuick
import Tunix.System
import "Layout.js" as Draft

// One transaction spans every output. Selection and hover state are local
// to the editor. No window pointer or temporary output slot goes to disk.
QtObject {
    id: studio
    property var shell
    property bool coding: false
    property string output: ""
    property string panelId: ""
    property string selected: ""
    property string pane: ""
    property string zone: "end"
    property string search: ""
    property string feedback: ""
    readonly property var document: LayoutStore.document
    readonly property var host: shell?.hosts.find(h => h.name === output)
    readonly property var panels: document.panels.filter(p => Widgets.applies(p, output))
    readonly property var panel: panels.find(p => p.id === panelId) ?? panels[0] ?? null
    readonly property var selection: Draft.find(document, selected)
    readonly property var widget: selection?.item ?? null
    readonly property bool onDesk: selection?.zone === "desktop"
    readonly property bool snapping: document.snap ?? true
    readonly property var names: shell?.outputs.map(s => s.name) ?? []

    function open(name, id = "") {
        if (!name) return;
        coding = false;
        LayoutStore.begin();
        zone = "end";
        search = "";
        feedback = "";
        inspect(name, id, "", "panel");
    }

    function inspect(name, id, key, view) {
        output = name;
        panelId = id;
        selected = key;
        pane = view;
        if (selection) zone = selection.zone;
        else if (pane === "desktop") zone = "desktop";
        else if (zone === "desktop" && panel) zone = "end";
    }

    function show(name, view) {
        if (name !== output) inspect(name, "", "", view);
        else pane = view === pane ? "" : view;
        if (pane === "desktop" || !panel) zone = "desktop";
        else if (pane === "panel" && zone === "desktop") zone = "end";
    }

    function cancel() {
        drag = null;
        coding = false;
        LayoutStore.cancel();
    }
    function done() {
        drag = null;
        coding = false;
        LayoutStore.apply();
    }
    function toggle(name) {
        if (!name || LayoutStore.editing) cancel();
        else open(name);
    }
    function change(fn, gesture = "") {
        const next = Draft.copy(document);
        fn(next);
        feedback = "";
        return LayoutStore.preview(next, gesture);
    }

    function update(kind, key, value, gesture = "") {
        change(d => {
            let record;
            if (kind === "panel") record = Draft.panel(d, panel?.id);
            else if (kind === "wallpaper") {
                if (!d.wallpaper) d.wallpaper = {};
                record = d.wallpaper;
            } else if (kind === "desktop") record = d;
            else {
                record = Draft.find(d, selected)?.item;
                if (record && (kind === "settings" || kind === "option")) {
                    if (!record.settings) record.settings = {};
                    record = record.settings;
                    if (kind === "option") {
                        if (!record.custom) record.custom = {};
                        record = record.custom;
                    }
                }
            }
            if (!record) return;
            if (value === undefined) delete record[key];
            else record[key] = value;
        }, gesture);
    }

    function newPanel(edge) {
        const id = LayoutStore.newId();
        if (change(d => d.panels.push({ id, output, edge, height:38,
                zones:{start:[], center:[], end:[]} }))) {
            inspect(output, id, "", "widgets");
            zone = "start";
        }
    }
    function copyPanel(detach) {
        if (!panel) return;
        let next;
        if (change(d => {
            const fresh = () => LayoutStore.newId();
            if (detach) next = Draft.detach(d, panel.id, output, fresh);
            else {
                next = Draft.clonePanel(panel, fresh);
                next.output = output;
                delete next.except;
                d.panels.push(next);
            }
        }) && next) inspect(output, next.id, "", "panel");
    }
    function setOutput(name) {
        if (!panel) return;
        const id = panel.id;
        if (change(d => {
            const p = Draft.panel(d, id);
            p.output = name;
            delete p.except;
        })) inspect(name === "all" ? output : name, id, "", "panel");
    }
    function removePanel() {
        if (panel && change(d => d.panels = d.panels.filter(p => p.id !== panel.id)))
            inspect(output, "", "", "panel");
    }
    function removeWidget() {
        if (widget && change(d => {
            const source = Draft.find(d, selected);
            source.list.splice(source.index, 1);
        })) inspect(output, panel?.id ?? "", "", zone === "desktop" ? "desktop" : "panel");
    }
    function place(type, id, dest, duplicate = false, separate = false) {
        const from = Draft.find(document, id);
        const w = from ? Draft.copy(from.item) : {id:LayoutStore.newId(), type};
        if (!from && separate) w.settings = {access: 0};
        if (duplicate) w.id = LayoutStore.newId();
        if (dest.zone === "desktop" && !Widgets.info(w.type).desktop) return;
        const changed = change(d => {
            if (dest.zone === "desktop") Draft.place(d, w, dest);
            else Draft.insert(d, w, dest);
        });
        if (changed) inspect(dest.output, dest.panelId ?? "", w.id, "widget");
    }
    function add(type, duplicate = false, separate = false) {
        const target = zone === "desktop" || !panel ? "desktop" : zone;
        const dest = { output, panelId:panel?.id, zone:target };
        if (target === "desktop") {
            const n = (document.desktop ?? []).filter(w => Widgets.applies(w, output)).length;
            Object.assign(dest, { x:0.05 + n * 0.04 % 0.5, y:0.12 + n * 0.07 % 0.7,
                                  width:236, height:130 });
        }
        place(type, duplicate ? selected : "", dest, duplicate, separate);
    }
    function toZone(which, id) {
        if (!widget) return;
        place(widget.type, selected, {output, zone:which, panelId:id || panel?.id,
                                     x:0.1, y:0.2, width:236, height:130});
    }
    function nudge(step, vertical) {
        if (!widget) return;
        if (onDesk) {
            const field = vertical ? "y" : "x";
            const available = vertical ? host.modelData.height - (widget.height ?? 130)
                                       : host.modelData.width - (widget.width ?? 236);
            const pos = (widget[field] ?? 0) + step * (snapping ? 12 : 1) / Math.max(1, available);
            update("widget", field, Math.max(0, Math.min(1, pos)));
        } else {
            const current = selection;
            const index = current.index + step;
            if (index < 0 || index >= current.list.length) return;
            place(widget.type, selected, {output, panelId:current.panel.id, zone:current.zone,
                before:current.list[index + (step > 0 ? 1 : 0)]?.id ?? ""});
        }
    }
    function cycle(backward) {
        const ids = Widgets.items(document, output).map(w => w.id);
        if (!ids.length) return;
        let index = ids.indexOf(selected);
        if (index === -1 && backward) index = 0;
        const id = ids[(index + (backward ? -1 : 1) + ids.length) % ids.length];
        inspect(output, Draft.find(document, id)?.panel?.id ?? "", id, "widget");
    }

    property var drag: null
    function start(source, data, x, y) {
        drag = { source, data, startX:x, startY:y, x, y, output:source.name, moving:false };
    }
    function move(x, y) {
        if (!drag) return;
        if (!drag.moving && Math.hypot(x - drag.startX, y - drag.startY) < 5) return;
        const p = drag.source?.monitor;
        if (!p) { drag = null; return; }
        const globalX = x + p.x, globalY = y + p.y;
        for (const dest of shell.hosts) {
            const bounds = dest.monitor;
            if (!bounds) continue;
            const u = globalX - bounds.x, v = globalY - bounds.y;
            if (u >= 0 && v >= 0 && u < bounds.width && v < bounds.height) {
                drag = Object.assign({}, drag, { moving:true, output:dest.name, x:u, y:v,
                                                  target: dest.dropTarget(drag.data, u, v) });
                return;
            }
        }
        drag = Object.assign({}, drag, {moving:true, target:null, output:""});
    }
    function finish() {
        if (!drag) return;
        const { data, target, moving, source } = drag;
        drag = null;
        if (!source?.monitor || (target && !names.includes(target.output))) return;
        if (!moving) {
            if (data.palette) add(data.type);
            else inspect(source.name, data.panelId ?? "", data.id ?? "", data.id ? "widget" : "panel");
        } else if (target) {
            if (data.panel) {
                change(d => {
                    const p = Draft.panel(d, data.panelId);
                    p.edge = target.edge;
                    if (source.name !== target.output) {
                        p.output = target.output;
                        delete p.except;
                    }
                });
                inspect(target.output, data.panelId, "", "panel");
            } else place(data.type, data.id ?? "", target);
        }
    }
}
