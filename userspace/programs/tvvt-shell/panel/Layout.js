// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Layout mutation helpers operate exclusively on a draft. The live model
// is replaced by LayoutStore only after the entire mutation validates.
var zones = ["start", "center", "end"];

function copy(object) {
    return JSON.parse(JSON.stringify(object));
}

function panel(doc, id) {
    return doc.panels.find(p => p.id === id);
}

function find(doc, id) {
    if (!id) return null;
    for (const p of doc.panels) {
        for (const zone of zones) {
            const list = p.zones[zone] ?? [];
            const index = list.findIndex(item => item.id === id);
            if (index !== -1) return {item:list[index], list, index, zone, panel:p};
        }
    }
    const list = doc.desktop ?? [];
    const index = list.findIndex(item => item.id === id);
    if (index === -1) return null;
    return {item:list[index], list, index, zone:"desktop", panel:null};
}

function clonePanel(src, newId) {
    const p = copy(src);
    p.id = newId();
    for (const zone of zones)
        for (const w of p.zones[zone] ?? []) w.id = newId();
    return p;
}

function detach(doc, id, output, newId) {
    const src = panel(doc, id);
    if (!src || (src.output && src.output !== "all") || src.except?.includes(output))
        return null;
    const p = clonePanel(src, newId);
    p.output = output;
    delete p.except;
    src.except = (src.except ?? []).concat(output);
    doc.panels.push(p);
    return p;
}

// The insertion point follows a stable neighbour, independent of which
// index was removed. This also handles a drag past the last item.
function insert(doc, w, target) {
    const p = panel(doc, target.panelId);
    if (!p || !zones.includes(target.zone)) return false;
    const old = find(doc, w.id);
    if (old) old.list.splice(old.index, 1);
    for (const k of ["x", "y", "width", "height", "output", "except"]) delete w[k];
    const list = p.zones[target.zone] ?? [];
    const i = list.findIndex(next => next.id === target.before);
    list.splice(i < 0 ? list.length : i, 0, w);
    p.zones[target.zone] = list;
    return true;
}

function place(doc, w, target) {
    const old = find(doc, w.id);
    if (old) old.list.splice(old.index, 1);
    if (!doc.desktop) doc.desktop = [];
    delete w.except;
    Object.assign(w, {output:target.output, x:target.x, y:target.y,
                      width:target.width, height:target.height});
    doc.desktop.push(w);
}
