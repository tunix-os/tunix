// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "frame_stats.h"

#include <stdio.h>

uint64_t damaged_pixels(const pixman_region32_t* region, uint64_t area) {
    if (!region)
        return area;
    int count;
    const pixman_box32_t* boxes = pixman_region32_rectangles(region, &count);
    uint64_t pixels = 0;
    for (int i = 0; i < count; ++i)
        pixels += (uint64_t)(boxes[i].x2 - boxes[i].x1) * (boxes[i].y2 - boxes[i].y1);
    return pixels;
}

void account_frame(struct FrameStats* stats, const struct NativeFrameTiming* time, uint64_t area,
                   uint64_t damaged, uint64_t submitted, bool accelerated, bool direct) {
    // A modeset may attach a bootstrap buffer outside a measured scene frame.
    if (!time->paint)
        return;
    uint64_t duration = time->retired - time->paint;
    stats->frames++;
    stats->area += area;
    stats->damaged += damaged;
    stats->partial += damaged < area;
    stats->submitted += submitted;
    stats->paint_ns += time->present - time->paint;
    stats->export_ns += time->exported - time->present;
    stats->wait_ns += time->retired - time->exported;
    if (duration > stats->max_ns)
        stats->max_ns = duration;
    if (direct) {
        stats->direct++;
        stats->direct_ns += duration;
    } else if (accelerated) {
        stats->export_pixels += area;
    }
}

void report_frames(const struct FrameStats* s, const char* name) {
    if (!s->enabled || !s->frames)
        return;
    fprintf(stderr,
            "WCFRAME %s frames=%llu partial=%llu direct=%llu damaged=%llu area=%llu "
            "staged=%llu exported=%llu paint_ns=%llu export_ns=%llu wait_ns=%llu "
            "direct_ns=%llu max_ns=%llu delayed=%llu peer_frames=%llu\n",
            name, (unsigned long long)s->frames, (unsigned long long)s->partial,
            (unsigned long long)s->direct, (unsigned long long)s->damaged,
            (unsigned long long)s->area, (unsigned long long)s->submitted,
            (unsigned long long)s->export_pixels, (unsigned long long)s->paint_ns,
            (unsigned long long)s->export_ns, (unsigned long long)s->wait_ns,
            (unsigned long long)s->direct_ns, (unsigned long long)s->max_ns,
            (unsigned long long)s->delayed, (unsigned long long)s->peer_frames);
}
