// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Work in logical pixels on one axis. Both orientations, the live strip,
// drop targets and the host geometry test use the same layout calculation.
function arrange(cells, span, inset, gap) {
    const groups = {
        start: { items: [], min: 0, springs: 0 },
        center: { items: [], min: 0, springs: 0 },
        end: { items: [], min: 0, springs: 0 }
    };
    let minimum = inset * 2;
    let count = 0;
    for (const cell of cells) {
        if (!cell.present) continue;
        const g = groups[cell.zone];
        const size = Math.ceil(cell.preferred);
        g.min += size + (g.items.length ? gap : 0);
        if (cell.stretchy) ++g.springs;
        g.items.push({cell, size});
        minimum += size + (count++ ? gap : 0);
    }
    // Never discard a widget to make a narrow output fit. Only the part
    // past the edge scrolls, and the editor sees the same content offset.
    const extent = Math.max(span, minimum);
    const left = groups.start, middle = groups.center, right = groups.end;
    const extra = extent - minimum;
    const boxes = [];
    function place(group, origin, available) {
        let pos = origin, space = Math.max(0, available - group.min);
        let remaining = group.springs;
        for (const entry of group.items) {
            const addition = entry.cell.stretchy ? Math.floor(space / remaining--) : 0;
            space -= addition;
            const length = entry.size + addition;
            boxes.push({ cell: entry.cell, pos, length });
            pos += length + gap;
        }
    }

    // With a centre group, clamp its midpoint only as far as is necessary
    // to clear the two ends. A flexible centre may take its full corridor.
    if (middle.items.length) {
        const low = inset + left.min + (left.items.length ? gap : 0);
        const high = extent - inset - right.min - (right.items.length ? gap : 0);
        const length = middle.springs ? high - low : middle.min;
        const start = Math.max(low, Math.min(high - length, Math.round((extent - length) / 2)));
        const l = left.min + start - low;
        const r = right.min + high - start - length;
        place(left, inset, l);
        place(middle, start, length);
        const end = right.springs ? r : right.min;
        place(right, extent - inset - end, end);
    } else {
        const total = left.springs + right.springs;
        const leftSpace = total ? Math.floor(extra * left.springs / total) : 0;
        const end = right.min + (right.springs ? extra - leftSpace : 0);
        place(left, inset, left.min + leftSpace);
        place(right, extent - inset - end, end);
    }
    return {extent, boxes};
}

function limits(spec, size, cross) {
    const margin = Math.min(Math.floor(Math.min(size, cross) / 3),
                            spec.margin ?? (spec.floating ? 8 : 0));
    const remaining = Math.max(0, size - margin * 2);
    const spare = Math.floor(remaining * (1 - (spec.length ?? 100) / 100));
    const before = spec.align === "start" ? 0 : spec.align === "end" ? spare : Math.floor(spare / 2);
    return {margin, leading: margin + before, trailing: margin + spare - before};
}

// Resolve a position along a panel to a persistent insertion point. A
// vacant third also serves as the target for an empty zone.
function insertion(boxes, vertical, extent, pos, skip) {
    const start = b => vertical ? b.y : b.x;
    const end = b => start(b) + (vertical ? b.height : b.width);
    const groups = ["start", "center", "end"];
    let i = Math.max(0, Math.min(2, Math.floor(3 * pos / Math.max(1, extent))));
    const hit = boxes.find(b => start(b) <= pos && pos < end(b));
    const zone = groups[i];
    const others = boxes.filter(b => b.id !== skip);
    // Empty zones need a way to accept drops even when a neighbouring
    // flexible task strip extends across them.
    const selected = hit && others.some(b => b.zone === zone) ? hit.zone : zone;
    const group = others.filter(b => b.zone === selected);
    const next = group.find(b => pos < (start(b) + end(b)) / 2);
    const line = next ? start(next) : group.length ? end(group[group.length - 1]) : pos;
    return { zone:selected, before:next?.id ?? "", line };
}

function placeCard(spec, w, h) {
    const width = Math.min(w, Math.max(1, spec.width ?? 236));
    const height = Math.min(h, Math.max(1, spec.height ?? 130));
    return { width, height, left: Math.round((w - width) * (spec.x ?? 0.05)),
            top: Math.round((h - height) * (spec.y ?? 0.1)) };
}
