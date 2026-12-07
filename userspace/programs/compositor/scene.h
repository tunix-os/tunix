#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <pixman.h>
#include <wayland-server-core.h>

/* The output owns its CPU buffer and the presentation lease. The scene calls
 * present after composing; the pixels may be reused when present returns. */
struct Output {
    unsigned width, height, refresh_mhz;
    pixman_image_t *pixels;
    int (*present)(struct Output *, const pixman_region32_t *);
    void *backend;
};

struct Scene {
    struct wl_display *display;
    struct Output *output;
    struct wl_list surfaces;
    struct wl_list outputs;
    struct wl_event_source *repaint;
    pixman_region32_t damage;
    bool repaint_pending;
    bool failed;
};

bool scene_start(struct Scene *, struct wl_display *, struct Output *);
void scene_stop(struct Scene *);
