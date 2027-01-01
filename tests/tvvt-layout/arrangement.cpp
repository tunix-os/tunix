// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "display_layout.hpp"
#include <cassert>
#include <cstdio>

using namespace displays;

static Head monitor(Role role, int width, int height, unsigned scale) {
    Head h{};
    h.role = role;
    h.scale = scale;
    h.pixels = {width, height};
    return h;
}

int main() {
    Heads heads{monitor(Primary, 3840, 2160, 210), monitor(Extend, 1280, 800, 120),
                monitor(Extend, 2560, 1440, 150)};
    arrange(heads);
    assert(heads[0].logical() == QSize(2194, 1234));
    assert(heads[1].origin == QPoint(2194, 0));
    assert(heads[2].origin == QPoint(3474, 0));

    // Keep an entire attached chain together when the first screen shrinks.
    auto before = heads[0].box();
    heads[0].scale = 240;
    reflow(heads, 0, before);
    assert(heads[1].origin == QPoint(1920, 0));
    assert(heads[2].origin == QPoint(3200, 0));

    // Move above the primary, within snapping distance of its center.
    assert(snap(heads, 2, {-61, -1120}, 8));
    assert(heads[2].origin == QPoint(-64, -1152));
    before = heads[1].box();
    heads[1].transform = 1;
    reflow(heads, 1, before);
    assert(heads[1].logical() == QSize(800, 1280));
    assert(snap(heads, 1, {-806, 7}, 8));
    assert(heads[1].origin == QPoint(-800, 0));
    assert(heads[2].origin == QPoint(-64, -1152));

    // A hidden head shouldn't constrain placement. Removing a bridge must
    // reconnect the remaining extended screens. A mirror uses no space.
    heads.append(monitor(Mirror, 800, 600, 120));
    arrange(heads);
    before = heads[1].box();
    heads[1].role = Off;
    reflow(heads, 1, before);
    assert(heads[2].origin == QPoint(1920, 0));
    assert(snap(heads, 2, {2, 1110}, 8));
    assert(heads[2].origin == QPoint(0, 1080));
    heads[2].role = Mirror;
    assert(!snap(heads, 0, {500, 500}, 8));
    puts("PASS: Settings monitor drag, snap, rotation, scaling and role changes");
}
