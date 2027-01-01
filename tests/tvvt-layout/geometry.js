// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

function check(v) {
    if (!v) throw Error("Layout invariant failed");
}

for (let span of [1, 17, 200, 599, 1024, 2001, 12000]) {
    for (let mask = 0; mask < 512; mask++) {
        let cells = [];
        for (let i = 0; i < 9; i++)
            cells.push({zone:zones[Math.floor(i / 3)], present:!!(mask & (1 << i)),
                        preferred:i * 11, stretchy:i % 3 === 1});
        const layout = arrange(cells, span, 4, 7);
        let edge = 4;
        check(layout.extent >= span);
        check(layout.boxes.length === cells.filter(c => c.present).length);
        for (const box of layout.boxes) {
            check(box.pos >= edge && box.length >= box.cell.preferred);
            check(box.pos + box.length <= layout.extent - 4);
            edge = box.pos + box.length + 7;
        }
        const edges = limits({length:73, margin:50, align:"center"}, span, 640);
        check(edges.leading + edges.trailing < span);
    }
}
const mid = arrange([{zone:"start", present:true, preferred:100, stretchy:true},
                     {zone:"center", present:true, preferred:60},
                     {zone:"end", present:true, preferred:50}], 800, 8, 6);
check(mid.boxes[1].pos === 370);
const doc = {panels:[{id:"main", output:"all", zones:{start:[
    {id:"x", type:"note"}, {id:"y", type:"clock"}]}}]};
let id = 0;
const detached = detach(doc, "main", "test", () => String(++id));
check(detached.output === "test" && doc.panels[0].except[0] === "test");
check(detached.zones.start[1].id !== "y" && !detach(doc, "main", "test", () => ""));
const y = find(doc, "y").item;
check(insert(doc, y, {panelId:"main", zone:"start", before:"x"}));
check(find(doc, "y").index === 0);
check(insert(doc, y, {panelId:detached.id, zone:"center"}));
check(find(doc, "y").zone === "center" && doc.panels[0].zones.start.length === 1);
place(doc, y, {output:"test", width:100, height:240, x:1, y:0});
check(find(doc, "y").zone === "desktop" && placeCard(y, 80, 80).left === 0);
check(insert(doc, y, {panelId:"main", zone:"end"}) && !("output" in y) && !doc.desktop.length);
