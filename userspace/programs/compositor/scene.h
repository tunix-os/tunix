// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <pixman.h>
#include <tunix/display_metadata.h>
#include <wayland-server-core.h>

/* The output owns its rendering storage and presentation lease. Successful
 * presentation leaves the scene free to update its local render target. */
struct Output {
    unsigned width, height, refresh_mhz;
    bool synthetic;
    struct tunix_display_metadata metadata;
    pixman_image_t* pixels;
    struct Graphics* gpu;
    int (*present)(struct Output*, const pixman_region32_t*);
    void* backend;
};

struct Scene {
    struct wl_display* display;
    struct Output* output;
    struct wl_list surfaces;
    struct wl_list outputs;
    struct wl_event_source *repaint, *idle_repaint;
    pixman_region32_t damage;
    struct Seat* seat;
    pixman_image_t* cursor_image;
    int cursor_x, cursor_y;
    bool cursor_visible;
    bool suspended;
    bool repaint_pending;
    bool failed;
    uint64_t last_frame_ns;
};

bool scene_start(struct Scene*, struct wl_display*, struct Output*);
void scene_stop(struct Scene*);
/** Commit the initial background before reporting readiness. */
bool scene_present_initial(struct Scene*);
void scene_output_changed(struct Scene*);
void scene_suspend(struct Scene*);

/* Seat queries use committed geometry and top-to-bottom input hit testing. */
struct wl_resource* scene_pick(struct Scene*, int x, int y);
struct wl_resource* scene_top(struct Scene*);
void scene_surface_position(struct wl_resource*, int* x, int* y);
void scene_activate(struct wl_resource* previous, struct wl_resource* next);
bool scene_raise(struct wl_resource*);
void scene_cursor(struct Scene*, int x, int y, bool visible);
