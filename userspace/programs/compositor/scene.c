// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "latency_trace.h"
#include "scene.h"
#include "gpu.h"
#include "pointer.h"
#include "seat.h"
#include <stdio.h>
#include "xdg-shell-server.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wayland-server.h>
#include <wayland-server-tunix.h>

enum WindowMode { WINDOW_NORMAL, WINDOW_MAXIMIZED, WINDOW_FULLSCREEN };

enum SurfaceRole { ROLE_NONE, ROLE_TOPLEVEL, ROLE_POPUP };

struct Configure {
    struct wl_list link;
    uint32_t serial;
    enum WindowMode mode;
    int x, y;
};

struct Surface {
    struct Scene* scene;
    struct wl_list link;
    struct wl_resource *surface, *shell, *role, *wm;
    enum SurfaceRole assigned;
    struct wl_list configure, frames, pending_frames;

    struct wl_listener pending_release;
    struct wl_listener parent_gone;
    struct wl_resource* popup_parent;
    struct wl_resource* pending;
    bool pending_attachment;
    int pending_x, pending_y;

    pixman_image_t* image;
    struct GraphicsBuffer* gpu_buffer;
    unsigned gpu_texture;
    int x, y, width, height;
    int normal_x, normal_y;
    int popup_origin_x, popup_origin_y;
    enum WindowMode mode;
    enum WindowMode requested;
    bool initial_configure, configured, configure_pending;
    bool activated;
    struct Configure accepted;
    int geometry_x, geometry_y;
    int next_geometry_x, next_geometry_y;
    bool geometry_changed;

    pixman_region32_t pending_damage, input, opaque;
    pixman_region32_t next_input, next_opaque;
    bool input_changed, opaque_changed;
};

struct Positioner {
    int width, height, x, y, w, h, offset_x, offset_y;
    uint32_t anchor, gravity, constraints;
};

static uint64_t monotonic_ns(void) {
    struct timespec now;
    return clock_gettime(CLOCK_MONOTONIC, &now) ? 0
                                                : (uint64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}

static int paint(void* opaque);

static void paint_idle(void* opaque) {
    struct Scene* scene = opaque;
    scene->idle_repaint = NULL;
    paint(scene);
}

static void schedule(struct Scene* scene) {
    if (scene->suspended || scene->repaint_pending)
        return;
    // The fallback paces software repaint only. Wayland reports zero when the
    // provider has supplied no measured or configured refresh rate.
    const unsigned reported =
        scene->output->synthetic ? scene->output->refresh_mhz : scene->output->metadata.refresh_mhz;
    const unsigned refresh = reported ? reported : 60000;
    const uint64_t interval = UINT64_C(1000000000000) / refresh;
    const uint64_t now = monotonic_ns();
    const uint64_t elapsed = now ? now - scene->last_frame_ns : 0;
    scene->repaint_pending = true;
    // Coalesce damage until the end of this event-loop turn once the
    // refresh deadline has passed. Rendering and presentation spend part
    // of that interval, so a busy client does not accumulate extra delay.
    if (elapsed >= interval || !scene->last_frame_ns) {
        scene->idle_repaint =
            wl_event_loop_add_idle(wl_display_get_event_loop(scene->display), paint_idle, scene);
        if (scene->idle_repaint)
            return;
    }
    const unsigned delay = elapsed >= interval ? 1 : (interval - elapsed + 999999) / 1000000;
    if (wl_event_source_timer_update(scene->repaint, delay) < 0) {
        scene->failed = true;
        wl_display_terminate(scene->display);
    }
}

static void damage(struct Scene* scene, int x, int y, int width, int height) {
    int64_t x2 = (int64_t)x + width, y2 = (int64_t)y + height;
    if (x < 0)
        x = 0;
    if (y < 0)
        y = 0;
    if (x2 > scene->output->width)
        x2 = scene->output->width;
    if (y2 > scene->output->height)
        y2 = scene->output->height;
    if (x2 <= x || y2 <= y)
        return;
    schedule(scene);
    if (!pixman_region32_union_rect(&scene->damage, &scene->damage, x, y, x2 - x, y2 - y))
        pixman_region32_reset(&scene->damage,
                              &(pixman_box32_t){0, 0, scene->output->width, scene->output->height});
}

static bool mapped(const struct Surface* surface) {
    return surface->image || surface->gpu_buffer;
}

static void draw_gpu(struct Scene* scene) {
    struct Graphics* gpu = scene->output->gpu;
    int count;
    const pixman_box32_t* boxes = pixman_region32_rectangles(&scene->damage, &count);
    for (int i = 0; i < count; ++i) {
        const pixman_box32_t box = boxes[i];
        graphics_begin(&box);
        struct Surface* surface;
        wl_list_for_each(surface, &scene->surfaces, link) {
            if (!mapped(surface) || surface->x >= box.x2 || surface->y >= box.y2 ||
                surface->x + (int64_t)surface->width <= box.x1 ||
                surface->y + (int64_t)surface->height <= box.y1)
                continue;
            const bool opaque =
                surface->image && pixman_image_get_format(surface->image) == PIXMAN_x8r8g8b8;
            graphics_draw(gpu, surface->gpu_buffer, surface->gpu_texture, opaque, surface->x,
                          surface->y, surface->width, surface->height);
        }
        if (scene->cursor_visible)
            graphics_cursor(gpu, &box, scene->cursor_x, scene->cursor_y);
    }
}

static bool draw_software(struct Scene* scene) {
    struct Output* output = scene->output;
    struct Surface* item;
    const pixman_color_t background = {0x1818, 0x2020, 0x3030, 0xffff};
    const pixman_box32_t bounds = {0, 0, output->width, output->height};
    if (!pixman_image_set_clip_region32(output->pixels, &scene->damage) ||
        !pixman_image_fill_boxes(PIXMAN_OP_SRC, output->pixels, &background, 1, &bounds))
        return false;
    wl_list_for_each(item, &scene->surfaces, link) {
        if (!item->image)
            continue;
        const pixman_op_t op = pixman_image_get_format(item->image) == PIXMAN_x8r8g8b8
                                   ? PIXMAN_OP_SRC
                                   : PIXMAN_OP_OVER;
        pixman_image_composite32(op, item->image, NULL, output->pixels, 0, 0, 0, 0, item->x,
                                 item->y, item->width, item->height);
    }
    if (scene->cursor_visible)
        pixman_image_composite32(PIXMAN_OP_OVER, scene->cursor_image, NULL, output->pixels, 0, 0, 0,
                                 0, scene->cursor_x, scene->cursor_y, POINTER_SIZE, POINTER_SIZE);
    pixman_image_set_clip_region32(output->pixels, NULL);
    return true;
}

static int paint(void* opaque) {
    struct Scene* scene = opaque;
    struct Output* output = scene->output;
    struct Surface* item;
    scene->repaint_pending = false;
    if (scene->suspended)
        return 0;
    scene->last_frame_ns = monotonic_ns();
    if (pixman_region32_not_empty(&scene->damage)) {
        PROBE_STAMP(paint);
        if (output->gpu) {
            draw_gpu(scene);
        } else if (!draw_software(scene)) {
            goto failed;
        }
        if (output->present && output->present(output, &scene->damage))
            goto failed;
#ifdef TUNIX_FRAME_TRACE
        if (probe.dispatch && probe.commit >= probe.dispatch) {
            char line[192];
            const int length =
                snprintf(line, sizeof(line), "FRAME %u %u %llu %llu %llu %llu %llu\n",
                         probe.sequence, probe.input_ms, (unsigned long long)probe.dispatch,
                         (unsigned long long)probe.commit, (unsigned long long)probe.paint,
                         (unsigned long long)probe.submit, (unsigned long long)probe_now());
            if (length > 0 && (size_t)length < sizeof(line))
                (void)write(STDOUT_FILENO, line, (size_t)length);
            probe.dispatch = 0;
        }
#endif
        pixman_region32_clear(&scene->damage);
    }

    const uint32_t ms = monotonic_ns() / 1000000;
    wl_list_for_each(item, &scene->surfaces, link) {
        if (!mapped(item))
            continue;
        struct wl_resource *callback, *next;
        wl_resource_for_each_safe(callback, next, &item->frames) {
            wl_callback_send_done(callback, ms);
            wl_resource_destroy(callback);
        }
    }
    return 0;
failed:
    perror("twc: repaint");
    scene->failed = true;
    wl_display_terminate(scene->display);
    return 0;
}

static void free_configs(struct Surface* surface) {
    struct Configure *entry, *next;
    wl_list_for_each_safe(entry, next, &surface->configure, link) {
        wl_list_remove(&entry->link);
        free(entry);
    }
}

static void frame_destroy(struct wl_resource* resource) {
    wl_list_remove(wl_resource_get_link(resource));
}

static void destroy_frames(struct wl_list* list) {
    struct wl_resource *frame, *next;
    wl_resource_for_each_safe(frame, next, list) wl_resource_destroy(frame);
}

static void unregister_buffer(struct Surface* surface) {
    if (surface->pending) {
        wl_list_remove(&surface->pending_release.link);
        surface->pending = NULL;
    }
}

static void buffer_destroyed(struct wl_listener* listener, void* data) {
    (void)data;
    struct Surface* surface = wl_container_of(listener, surface, pending_release);
    unregister_buffer(surface);
    surface->pending_attachment = false;
}

static void announce_output(struct Surface* surface, bool enter) {
    if (!surface->surface)
        return;
    struct wl_resource* output;
    wl_resource_for_each(output, &surface->scene->outputs) {
        if (wl_resource_get_client(output) == wl_resource_get_client(surface->surface)) {
            if (enter)
                wl_surface_send_enter(surface->surface, output);
            else
                wl_surface_send_leave(surface->surface, output);
        }
    }
}

static void unmap(struct Surface* surface) {
    if (!mapped(surface))
        return;
    damage(surface->scene, surface->x, surface->y, surface->width, surface->height);
    announce_output(surface, false);
    if (surface->image)
        pixman_image_unref(surface->image);
    surface->image = NULL;
    graphics_buffer_put(surface->gpu_buffer);
    surface->gpu_buffer = NULL;
    graphics_free_texture(&surface->gpu_texture);
    seat_surface_gone(surface->scene->seat, surface->surface);
}

static void detach_popup(struct Surface* surface) {
    if (surface->popup_parent) {
        wl_list_remove(&surface->parent_gone.link);
        surface->popup_parent = NULL;
    }
}

static void parent_gone(struct wl_listener* listener, void* unused) {
    (void)unused;
    struct Surface* surface = wl_container_of(listener, surface, parent_gone);
    detach_popup(surface);
    if (surface->role)
        xdg_popup_send_popup_done(surface->role);
    unmap(surface);
}

static void release_surface(struct Surface* surface) {
    if (surface->surface || surface->shell || surface->role)
        return;
    unregister_buffer(surface);
    detach_popup(surface);
    unmap(surface);
    destroy_frames(&surface->pending_frames);
    destroy_frames(&surface->frames);
    free_configs(surface);
    pixman_region32_fini(&surface->pending_damage);
    pixman_region32_fini(&surface->input);
    pixman_region32_fini(&surface->opaque);
    pixman_region32_fini(&surface->next_input);
    pixman_region32_fini(&surface->next_opaque);
    wl_list_remove(&surface->link);
    free(surface);
}

static void surface_destroyed(struct wl_resource* resource) {
    struct Surface* surface = wl_resource_get_user_data(resource);
    unregister_buffer(surface);
    unmap(surface);
    surface->surface = NULL;
    seat_scene_changed(surface->scene->seat);
    destroy_frames(&surface->pending_frames);
    destroy_frames(&surface->frames);
    release_surface(surface);
}

static void destroy(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void surface_destroy(struct wl_client* client, struct wl_resource* resource) {
    struct Surface* surface = wl_resource_get_user_data(resource);
    if (surface->shell) {
        wl_resource_post_error(surface->shell, XDG_SURFACE_ERROR_DEFUNCT_ROLE_OBJECT,
                               "destroy the xdg surface before its wl_surface");
        return;
    }
    destroy(client, resource);
}

static void attach(struct wl_client* client, struct wl_resource* resource,
                   struct wl_resource* buffer, int32_t x, int32_t y) {
    (void)client;
    struct Surface* surface = wl_resource_get_user_data(resource);
    unregister_buffer(surface);
    surface->pending = buffer;
    surface->pending_attachment = true;
    surface->pending_x = x;
    surface->pending_y = y;
    if (buffer)
        wl_resource_add_destroy_listener(buffer, &surface->pending_release);
}

static void add_damage(struct wl_client* client, struct wl_resource* resource, int32_t x, int32_t y,
                       int32_t width, int32_t height) {
    struct Surface* surface = wl_resource_get_user_data(resource);
    if (width > 0 && height > 0 &&
        !pixman_region32_union_rect(&surface->pending_damage, &surface->pending_damage, x, y, width,
                                    height))
        wl_client_post_no_memory(client);
}

static void frame(struct wl_client* client, struct wl_resource* resource, uint32_t callback) {
    struct Surface* surface = wl_resource_get_user_data(resource);
    struct wl_resource* object = wl_resource_create(client, &wl_callback_interface, 1, callback);
    if (!object) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(object, NULL, NULL, frame_destroy);
    wl_list_insert(surface->pending_frames.prev, wl_resource_get_link(object));
}

static void region_copy(struct wl_client* client, pixman_region32_t* target,
                        struct wl_resource* region) {
    pixman_region32_clear(target);
    if (region && !pixman_region32_copy(target, wl_resource_get_user_data(region)))
        wl_client_post_no_memory(client);
}

static void set_opaque(struct wl_client* client, struct wl_resource* resource,
                       struct wl_resource* region) {
    struct Surface* surface = wl_resource_get_user_data(resource);
    region_copy(client, &surface->next_opaque, region);
    surface->opaque_changed = true;
}

static void set_input(struct wl_client* client, struct wl_resource* resource,
                      struct wl_resource* region) {
    struct Surface* surface = wl_resource_get_user_data(resource);
    region_copy(client, &surface->next_input, region);
    if (!region)
        pixman_region32_reset(&surface->next_input,
                              &(pixman_box32_t){INT32_MIN, INT32_MIN, INT32_MAX, INT32_MAX});
    surface->input_changed = true;
}

static int clipped_coordinate(int64_t position) {
    return position > INT_MAX ? INT_MAX : position < INT_MIN ? INT_MIN : position;
}

static void configure_window(struct Surface* surface, enum WindowMode mode, int x, int y, int width,
                             int height) {
    struct Configure* entry = calloc(1, sizeof(*entry));
    struct wl_array states;
    wl_array_init(&states);
    uint32_t* state = mode == WINDOW_NORMAL ? NULL : wl_array_add(&states, sizeof(*state));
    if (state)
        *state = mode == WINDOW_FULLSCREEN ? XDG_TOPLEVEL_STATE_FULLSCREEN
                                           : XDG_TOPLEVEL_STATE_MAXIMIZED;
    uint32_t* active = surface->activated ? wl_array_add(&states, sizeof(*active)) : NULL;
    if (!entry || (mode != WINDOW_NORMAL && !state) || (surface->activated && !active)) {
        free(entry);
        wl_array_release(&states);
        wl_client_post_no_memory(wl_resource_get_client(surface->role));
        return;
    }
    if (active)
        *active = XDG_TOPLEVEL_STATE_ACTIVATED;
    entry->mode = mode;
    entry->x = x;
    entry->y = y;
    entry->serial = wl_display_next_serial(surface->scene->display);
    wl_list_insert(surface->configure.prev, &entry->link);
    if (surface->assigned == ROLE_POPUP) {
        entry->x = clipped_coordinate((int64_t)x + surface->popup_origin_x);
        entry->y = clipped_coordinate((int64_t)y + surface->popup_origin_y);
        xdg_popup_send_configure(surface->role, x, y, width, height);
    } else
        xdg_toplevel_send_configure(surface->role, width, height, &states);
    xdg_surface_send_configure(surface->shell, entry->serial);
    wl_array_release(&states);
    surface->initial_configure = true;
}

static bool copy_box(struct Surface* surface, struct wl_shm_buffer* buffer, int source_stride,
                     const pixman_box32_t rect) {
    char* pixels = (char*)pixman_image_get_data(surface->image);
    const int stride = pixman_image_get_stride(surface->image);
    const size_t row_bytes = (size_t)(rect.x2 - rect.x1) * 4;
    const size_t x = (size_t)rect.x1 * 4;
    if (row_bytes == (size_t)stride && stride == source_stride)
        return !wl_tunix_shm_buffer_copy(buffer, (size_t)rect.y1 * stride,
                                         pixels + (size_t)rect.y1 * stride,
                                         (size_t)(rect.y2 - rect.y1) * stride);
    for (int y = rect.y1; y < rect.y2; ++y)
        if (wl_tunix_shm_buffer_copy(buffer, (size_t)y * source_stride + x,
                                     pixels + (size_t)y * stride + x, row_bytes))
            return false;
    return true;
}

static bool import_buffer(struct Surface* surface, struct wl_resource* resource) {
    struct wl_shm_buffer* buffer = wl_shm_buffer_get(resource);
    if (!buffer) {
        int width, height;
        struct GraphicsBuffer* snapshot =
            graphics_buffer(resource, surface->scene->output->gpu, &width, &height);
        if (!snapshot) {
            wl_resource_post_error(surface->surface, WL_DISPLAY_ERROR_INVALID_OBJECT,
                                   "unsupported window buffer");
            return false;
        }
        const bool visible = mapped(surface);
        if (visible)
            damage(surface->scene, surface->x, surface->y, surface->width, surface->height);
        if (surface->image) {
            pixman_image_unref(surface->image);
            surface->image = NULL;
            graphics_free_texture(&surface->gpu_texture);
        }
        graphics_buffer_put(surface->gpu_buffer);
        surface->gpu_buffer = snapshot;
        surface->width = width;
        surface->height = height;
        surface->x = clipped_coordinate((int64_t)surface->x + surface->pending_x);
        surface->y = clipped_coordinate((int64_t)surface->y + surface->pending_y);
        damage(surface->scene, surface->x, surface->y, width, height);
        if (!visible)
            announce_output(surface, true);
        /* An immutable device reference now owns the imported storage. */
        wl_buffer_send_release(resource);
        return true;
    }
    const int width = wl_shm_buffer_get_width(buffer);
    const int height = wl_shm_buffer_get_height(buffer);
    const int stride = wl_shm_buffer_get_stride(buffer);
    const uint32_t format = wl_shm_buffer_get_format(buffer);
    struct Graphics* gpu = surface->scene->output->gpu;
    if (gpu && !graphics_fits_texture(gpu, width, height)) {
        wl_resource_post_error(surface->surface, WL_SURFACE_ERROR_INVALID_SIZE,
                               "software buffer exceeds the render provider's texture dimensions");
        return false;
    }
    pixman_format_code_t pixel_format =
        format == WL_SHM_FORMAT_ARGB8888 ? PIXMAN_a8r8g8b8 : PIXMAN_x8r8g8b8;
    const bool fresh = !surface->image || surface->width != width || surface->height != height ||
                       pixman_image_get_format(surface->image) != pixel_format;
    const bool visible = mapped(surface);
    if (fresh) {
        pixman_image_t* replacement =
            pixman_image_create_bits_no_clear(pixel_format, width, height, NULL, 0);
        if (!replacement) {
            wl_client_post_no_memory(wl_resource_get_client(resource));
            return false;
        }
        if (visible)
            damage(surface->scene, surface->x, surface->y, surface->width, surface->height);
        if (surface->image)
            pixman_image_unref(surface->image);
        graphics_buffer_put(surface->gpu_buffer);
        surface->gpu_buffer = NULL;
        surface->image = replacement;
        surface->width = width;
        surface->height = height;
    }

    const bool moved = surface->pending_x || surface->pending_y;
    if (moved) {
        damage(surface->scene, surface->x, surface->y, width, height);
        surface->x = clipped_coordinate((int64_t)surface->x + surface->pending_x);
        surface->y = clipped_coordinate((int64_t)surface->y + surface->pending_y);
    }
    const pixman_box32_t full = {0, 0, width, height};
    int count = 1;
    const pixman_box32_t* boxes = &full;
    if (!fresh && !moved) {
        if (pixman_region32_intersect_rect(&surface->pending_damage, &surface->pending_damage, 0, 0,
                                           width, height))
            boxes = pixman_region32_rectangles(&surface->pending_damage, &count);
    }
    for (int i = 0; i < count; ++i) {
        const pixman_box32_t rect = boxes[i];
        if (!copy_box(surface, buffer, stride, rect)) {
            unmap(surface);
            return false;
        }
        if (gpu &&
            !graphics_upload(gpu, &surface->gpu_texture, surface->image, &rect, fresh && !i)) {
            unmap(surface);
            wl_client_post_no_memory(wl_resource_get_client(resource));
            return false;
        }
        damage(surface->scene, clipped_coordinate((int64_t)surface->x + rect.x1),
               clipped_coordinate((int64_t)surface->y + rect.y1), rect.x2 - rect.x1,
               rect.y2 - rect.y1);
    }
    if (!visible)
        announce_output(surface, true);
    wl_buffer_send_release(resource);
    return true;
}

static void update_mode(struct Surface* surface) {
    const struct Output* output = surface->scene->output;
    const enum WindowMode mode = surface->requested;
    const bool expanded = mode != WINDOW_NORMAL;
    configure_window(surface, mode, expanded ? 0 : surface->normal_x,
                     expanded ? 0 : surface->normal_y, expanded ? (int)output->width : 0,
                     expanded ? (int)output->height : 0);
}

static struct Surface* toplevel(struct wl_resource* resource) {
    struct Surface* surface = resource ? wl_resource_get_user_data(resource) : NULL;
    while (surface && surface->assigned == ROLE_POPUP)
        surface = surface->popup_parent ? wl_resource_get_user_data(surface->popup_parent) : NULL;
    return surface;
}

void scene_activate(struct wl_resource* previous, struct wl_resource* next) {
    struct Surface *old = toplevel(previous), *active = toplevel(next);
    if (old != active) {
        if (old) {
            old->activated = false;
            if (mapped(old) && old->role)
                update_mode(old);
        }
        if (active) {
            active->activated = true;
            if (active->role)
                update_mode(active);
        }
    }
}

struct wl_resource* scene_pick(struct Scene* scene, int x, int y) {
    struct Surface* surface;
    wl_list_for_each_reverse(surface, &scene->surfaces, link) {
        int64_t sx = x - (int64_t)surface->x, sy = y - (int64_t)surface->y;
        if (mapped(surface) && sx >= 0 && sy >= 0 && sx < surface->width && sy < surface->height &&
            pixman_region32_contains_point(&surface->input, sx, sy, NULL))
            return surface->surface;
    }
    return NULL;
}

struct wl_resource* scene_top(struct Scene* scene) {
    struct Surface* surface;
    wl_list_for_each_reverse(surface, &scene->surfaces,
                             link) if (mapped(surface) &&
                                       surface->assigned == ROLE_TOPLEVEL) return surface->surface;
    return NULL;
}

void scene_surface_position(struct wl_resource* resource, int* x, int* y) {
    const struct Surface* surface = wl_resource_get_user_data(resource);
    *x = surface->x;
    *y = surface->y;
}

bool scene_raise(struct wl_resource* resource) {
    const struct Surface* focused = wl_resource_get_user_data(resource);
    /* An xdg popup already sits above its toplevel. Keep the family in its
     * existing order when promoting it past another window. */
    const struct Surface* root = toplevel(resource);
    if (!root || !mapped(root))
        return false;
    struct Scene* scene = root->scene;
    struct wl_list raised;
    wl_list_init(&raised);
    struct Surface *surface, *next;
    wl_list_for_each_safe(surface, next, &scene->surfaces, link) {
        if (!surface->surface || toplevel(surface->surface) != root)
            continue;
        wl_list_remove(&surface->link);
        wl_list_insert(raised.prev, &surface->link);
        if (mapped(surface))
            damage(scene, surface->x, surface->y, surface->width, surface->height);
    }
    wl_list_insert_list(scene->surfaces.prev, &raised);
    return mapped(focused);
}

void scene_cursor(struct Scene* scene, int x, int y, bool visible) {
    if (scene->cursor_visible)
        damage(scene, scene->cursor_x, scene->cursor_y, POINTER_SIZE, POINTER_SIZE);
    scene->cursor_x = x - POINTER_HOTSPOT;
    scene->cursor_y = y - POINTER_HOTSPOT;
    scene->cursor_visible = visible;
    if (visible)
        damage(scene, scene->cursor_x, scene->cursor_y, POINTER_SIZE, POINTER_SIZE);
}

static void commit(struct wl_client* client, struct wl_resource* resource) {
    PROBE_STAMP(commit);
    (void)client;
    struct Surface* surface = wl_resource_get_user_data(resource);
    struct Scene* scene = surface->scene;
    if (surface->shell && !surface->role) {
        wl_resource_post_error(surface->shell, XDG_SURFACE_ERROR_NOT_CONSTRUCTED,
                               "xdg role required");
        return;
    }
    if (surface->assigned == ROLE_POPUP && !surface->popup_parent)
        return; // A dismissed popup remains inert until its client destroys it.
    if (surface->role && !surface->initial_configure) {
        if (surface->pending) {
            wl_resource_post_error(surface->shell, XDG_SURFACE_ERROR_UNCONFIGURED_BUFFER,
                                   "attach follows the initial configure acknowledgement");
            return;
        }
        if (surface->assigned == ROLE_POPUP)
            configure_window(surface, WINDOW_NORMAL, surface->normal_x, surface->normal_y,
                             surface->width, surface->height);
        else
            update_mode(surface);
    }
    if (surface->pending && surface->role && !surface->configured) {
        wl_resource_post_error(surface->shell, XDG_SURFACE_ERROR_UNCONFIGURED_BUFFER,
                               "no configure acknowledged");
        return;
    }
    if (surface->input_changed) {
        pixman_region32_t old = surface->input;
        surface->input = surface->next_input;
        surface->next_input = old;
        surface->input_changed = false;
    }
    if (surface->opaque_changed) {
        pixman_region32_t old = surface->opaque;
        surface->opaque = surface->next_opaque;
        surface->next_opaque = old;
        surface->opaque_changed = false;
    }
    if (surface->geometry_changed) {
        surface->geometry_x = surface->next_geometry_x;
        surface->geometry_y = surface->next_geometry_y;
        surface->geometry_changed = false;
    }
    if (mapped(surface) && surface->configure_pending)
        damage(scene, surface->x, surface->y, surface->width, surface->height);
    if (surface->configure_pending) {
        surface->mode = surface->accepted.mode;
        surface->x = clipped_coordinate((int64_t)surface->accepted.x - surface->geometry_x);
        surface->y = clipped_coordinate((int64_t)surface->accepted.y - surface->geometry_y);
        surface->configure_pending = false;
        if (mapped(surface))
            damage(scene, surface->x, surface->y, surface->width, surface->height);
    }
    if (surface->pending_attachment) {
        surface->pending_attachment = false;
        if (!surface->pending) {
            if (mapped(surface) && surface->role) {
                surface->configured = surface->initial_configure = false;
                free_configs(surface);
            }
            unmap(surface);
        } else if (surface->role) {
            bool imported = import_buffer(surface, surface->pending);
            unregister_buffer(surface);
            if (!imported)
                return;
        } else {
            // A role determines whether and where committed content is shown.
            wl_buffer_send_release(surface->pending);
            unregister_buffer(surface);
        }
    }
    if (!wl_list_empty(&surface->pending_frames)) {
        wl_list_insert_list(surface->frames.prev, &surface->pending_frames);
        wl_list_init(&surface->pending_frames);
    }
    if (mapped(surface) && !wl_list_empty(&surface->frames))
        schedule(scene);
    pixman_region32_clear(&surface->pending_damage);
    seat_scene_changed(scene->seat);
}

static const struct wl_surface_interface surface_api = {.destroy = surface_destroy,
                                                        .attach = attach,
                                                        .damage = add_damage,
                                                        .frame = frame,
                                                        .set_opaque_region = set_opaque,
                                                        .set_input_region = set_input,
                                                        .commit = commit};

static void new_surface(struct wl_client* client, struct wl_resource* request, uint32_t id) {
    struct Scene* scene = wl_resource_get_user_data(request);
    struct Surface* surface = calloc(1, sizeof(*surface));
    if (!surface) {
        wl_client_post_no_memory(client);
        return;
    }
    surface->surface = wl_resource_create(client, &wl_surface_interface, 1, id);
    if (!surface->surface) {
        free(surface);
        wl_client_post_no_memory(client);
        return;
    }
    surface->scene = scene;
    const struct wl_list* tail = scene->surfaces.prev;
    if (tail != &scene->surfaces) {
        const struct Surface* previous = wl_container_of(tail, previous, link);
        /* Cascade new toplevels within the current output work area. */
        surface->normal_x = (previous->normal_x + 36u) % (scene->output->width / 2u + 1u);
        surface->normal_y = (previous->normal_y + 36u) % (scene->output->height / 2u + 1u);
    }
    surface->x = surface->normal_x;
    surface->y = surface->normal_y;
    wl_list_insert(scene->surfaces.prev, &surface->link);
    wl_list_init(&surface->configure);
    wl_list_init(&surface->pending_frames);
    wl_list_init(&surface->frames);
    pixman_region32_init(&surface->pending_damage);
    pixman_region32_init(&surface->input);
    pixman_region32_reset(&surface->input,
                          &(pixman_box32_t){INT32_MIN, INT32_MIN, INT32_MAX, INT32_MAX});
    pixman_region32_init(&surface->opaque);
    pixman_region32_init(&surface->next_input);
    pixman_region32_init(&surface->next_opaque);
    surface->pending_release.notify = buffer_destroyed;
    wl_resource_set_implementation(surface->surface, &surface_api, surface, surface_destroyed);
}

static void region_destroyed(struct wl_resource* resource) {
    pixman_region32_t* region = wl_resource_get_user_data(resource);
    pixman_region32_fini(region);
    free(region);
}

static void region_add(struct wl_client* client, struct wl_resource* resource, int32_t x, int32_t y,
                       int32_t width, int32_t height) {
    pixman_region32_t* region = wl_resource_get_user_data(resource);
    if (width > 0 && height > 0 && !pixman_region32_union_rect(region, region, x, y, width, height))
        wl_client_post_no_memory(client);
}

static void region_subtract(struct wl_client* client, struct wl_resource* resource, int32_t x,
                            int32_t y, int32_t width, int32_t height) {
    if (width <= 0 || height <= 0)
        return;
    pixman_region32_t rectangle;
    pixman_region32_t* region = wl_resource_get_user_data(resource);
    pixman_region32_init_rect(&rectangle, x, y, width, height);
    if (!pixman_region32_subtract(region, region, &rectangle))
        wl_client_post_no_memory(client);
    pixman_region32_fini(&rectangle);
}

static const struct wl_region_interface region_api = {
    .destroy = destroy, .add = region_add, .subtract = region_subtract};

static void new_region(struct wl_client* client, struct wl_resource* request, uint32_t id) {
    (void)request;
    pixman_region32_t* region = malloc(sizeof(*region));
    struct wl_resource* object =
        region ? wl_resource_create(client, &wl_region_interface, 1, id) : NULL;
    if (!object) {
        free(region);
        wl_client_post_no_memory(client);
        return;
    }
    pixman_region32_init(region);
    wl_resource_set_implementation(object, &region_api, region, region_destroyed);
}

static const struct wl_compositor_interface compositor_api = {.create_surface = new_surface,
                                                              .create_region = new_region};

static void bind_compositor(struct wl_client* client, void* scene, uint32_t version, uint32_t id) {
    struct wl_resource* resource =
        wl_resource_create(client, &wl_compositor_interface, version, id);
    if (!resource)
        wl_client_post_no_memory(client);
    else
        wl_resource_set_implementation(resource, &compositor_api, scene, NULL);
}

static void output_destroyed(struct wl_resource* resource) {
    wl_list_remove(wl_resource_get_link(resource));
}

static const struct wl_output_interface output_api = {.release = destroy};

static void bind_output(struct wl_client* client, void* opaque, uint32_t version, uint32_t id) {
    struct Scene* scene = opaque;
    struct Output* output = scene->output;
    struct wl_resource* resource = wl_resource_create(client, &wl_output_interface, version, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_list_insert(&scene->outputs, wl_resource_get_link(resource));
    wl_resource_set_implementation(resource, &output_api, scene, output_destroyed);
    wl_output_send_geometry(resource, 0, 0, output->metadata.physical_width_mm,
                            output->metadata.physical_height_mm, WL_OUTPUT_SUBPIXEL_UNKNOWN,
                            "Tunix", output->synthetic ? "Virtual output" : "Foreground display",
                            WL_OUTPUT_TRANSFORM_NORMAL);
    wl_output_send_mode(resource,
                        WL_OUTPUT_MODE_CURRENT | ((output->synthetic || (output->metadata.flags &
                                                                         TU_DISPLAY_PREFERRED_MODE))
                                                      ? WL_OUTPUT_MODE_PREFERRED
                                                      : 0),
                        output->width, output->height,
                        output->synthetic ? output->refresh_mhz : output->metadata.refresh_mhz);
    if (version >= WL_OUTPUT_SCALE_SINCE_VERSION)
        wl_output_send_scale(resource, 1);
    if (version >= WL_OUTPUT_NAME_SINCE_VERSION) {
        char name[48];
        snprintf(name, sizeof(name), "TUNIX-%llu-%llu",
                 (unsigned long long)output->metadata.provider,
                 (unsigned long long)output->metadata.output);
        wl_output_send_name(resource, output->synthetic ? "TUNIX-VIRTUAL-1" : name);
    }
    if (version >= WL_OUTPUT_DESCRIPTION_SINCE_VERSION)
        wl_output_send_description(resource, "Tunix session output");
    if (version >= WL_OUTPUT_DONE_SINCE_VERSION)
        wl_output_send_done(resource);
    struct Surface* surface;
    wl_list_for_each(surface, &scene->surfaces, link) {
        if (mapped(surface) && surface->surface &&
            wl_resource_get_client(surface->surface) == client)
            wl_surface_send_enter(surface->surface, resource);
    }
}

static void role_destroyed(struct wl_resource* resource) {
    struct Surface* surface = wl_resource_get_user_data(resource);
    detach_popup(surface);
    surface->role = NULL;
    surface->initial_configure = surface->configured = surface->configure_pending = false;
    free_configs(surface);
    unmap(surface);
    seat_scene_changed(surface->scene->seat);
    release_surface(surface);
}

static void request_mode(struct wl_resource* resource, enum WindowMode mode) {
    struct Surface* surface = wl_resource_get_user_data(resource);
    if (surface->requested == mode)
        return;
    surface->requested = mode;
    if (surface->initial_configure)
        update_mode(surface);
}

static void set_maximized(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    request_mode(resource, WINDOW_MAXIMIZED);
}

static void unset_maximized(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    request_mode(resource, WINDOW_NORMAL);
}

static void set_fullscreen(struct wl_client* client, struct wl_resource* resource,
                           struct wl_resource* output) {
    (void)client;
    (void)output;
    request_mode(resource, WINDOW_FULLSCREEN);
}

static void set_title(struct wl_client* client, struct wl_resource* resource, const char* text) {
    (void)client;
    (void)resource;
    (void)text;
}

static void set_parent(struct wl_client* client, struct wl_resource* resource,
                       struct wl_resource* parent) {
    (void)client;
    (void)resource;
    (void)parent;
}

static void set_size(struct wl_client* client, struct wl_resource* resource, int32_t width,
                     int32_t height) {
    (void)client;
    if (width < 0 || height < 0)
        wl_resource_post_error(resource, XDG_TOPLEVEL_ERROR_INVALID_SIZE,
                               "negative window constraint");
}

static void minimize(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    (void)resource;
}

static void move(struct wl_client* client, struct wl_resource* resource, struct wl_resource* seat,
                 uint32_t serial) {
    (void)client;
    (void)resource;
    (void)seat;
    (void)serial;
}

static void resize(struct wl_client* client, struct wl_resource* resource, struct wl_resource* seat,
                   uint32_t serial, uint32_t edges) {
    (void)edges;
    move(client, resource, seat, serial);
}

static void menu(struct wl_client* client, struct wl_resource* resource, struct wl_resource* seat,
                 uint32_t serial, int32_t x, int32_t y) {
    (void)x;
    (void)y;
    move(client, resource, seat, serial);
}

static const struct xdg_toplevel_interface toplevel_api = {.destroy = destroy,
                                                           .set_parent = set_parent,
                                                           .set_title = set_title,
                                                           .set_app_id = set_title,
                                                           .show_window_menu = menu,
                                                           .move = move,
                                                           .resize = resize,
                                                           .set_max_size = set_size,
                                                           .set_min_size = set_size,
                                                           .set_maximized = set_maximized,
                                                           .unset_maximized = unset_maximized,
                                                           .set_fullscreen = set_fullscreen,
                                                           .unset_fullscreen = unset_maximized,
                                                           .set_minimized = minimize};

static void popup_grab(struct wl_client* client, struct wl_resource* resource,
                       struct wl_resource* seat, uint32_t serial) {
    (void)client;
    (void)seat;
    (void)serial;
    wl_resource_post_error(resource, XDG_POPUP_ERROR_INVALID_GRAB, "output has no input seat");
}

static const struct xdg_popup_interface popup_api = {.destroy = destroy, .grab = popup_grab};

static bool create_role(struct Surface* surface, struct wl_client* client, uint32_t id,
                        enum SurfaceRole role, const struct wl_interface* interface,
                        const void* implementation) {
    if (surface->assigned != ROLE_NONE) {
        wl_resource_post_error(surface->shell, XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED,
                               "wl_surface already has a role");
        return false;
    }
    surface->role = wl_resource_create(client, interface, 1, id);
    if (!surface->role) {
        wl_client_post_no_memory(client);
        return false;
    }
    surface->assigned = role;
    wl_resource_set_implementation(surface->role, implementation, surface, role_destroyed);
    return true;
}

static void new_toplevel(struct wl_client* client, struct wl_resource* resource, uint32_t id) {
    struct Surface* surface = wl_resource_get_user_data(resource);
    create_role(surface, client, id, ROLE_TOPLEVEL, &xdg_toplevel_interface, &toplevel_api);
}

static int direction(uint32_t anchor, bool horizontal) {
    switch (anchor) {
    case XDG_POSITIONER_ANCHOR_TOP:
        return horizontal ? 0 : -1;
    case XDG_POSITIONER_ANCHOR_BOTTOM:
        return horizontal ? 0 : 1;
    case XDG_POSITIONER_ANCHOR_LEFT:
        return horizontal ? -1 : 0;
    case XDG_POSITIONER_ANCHOR_RIGHT:
        return horizontal ? 1 : 0;
    case XDG_POSITIONER_ANCHOR_TOP_LEFT:
        return -1;
    case XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT:
        return 1;
    case XDG_POSITIONER_ANCHOR_TOP_RIGHT:
        return horizontal ? 1 : -1;
    case XDG_POSITIONER_ANCHOR_BOTTOM_LEFT:
        return horizontal ? -1 : 1;
    default:
        return 0;
    }
}

static int64_t popup_axis(int coord, int offset, int anchor_extent, int extent, int anchor,
                          int gravity) {
    return (int64_t)coord + offset + (int64_t)anchor_extent * (1 + anchor) / 2 -
           (int64_t)extent * (1 - gravity) / 2;
}

static int constrain_axis(int origin, int limit, int* extent, int64_t value, int64_t flipped,
                          bool flip, bool slide, bool resize) {
    int64_t base = origin + value;
    const int64_t alternative = origin + flipped;
    if ((base < 0 || base + *extent > limit) && flip && alternative >= 0 &&
        alternative + *extent <= limit)
        base = alternative;
    if (slide) {
        if (base + *extent > limit)
            base = (int64_t)limit - *extent;
        if (base < 0)
            base = 0;
    }
    if (resize) {
        int64_t end = base + *extent;
        if (end > limit)
            end = limit;
        if (base < 0)
            base = 0;
        if (end > base)
            *extent = end - base;
    }
    return clipped_coordinate(base - origin);
}

static void new_popup(struct wl_client* client, struct wl_resource* resource, uint32_t id,
                      struct wl_resource* parent, struct wl_resource* positioner) {
    struct Surface* surface = wl_resource_get_user_data(resource);
    struct Surface* ancestor = parent ? wl_resource_get_user_data(parent) : NULL;
    const struct Positioner* position = wl_resource_get_user_data(positioner);
    if (!ancestor || !ancestor->role || !ancestor->image || ancestor == surface ||
        !position->width || !position->w) {
        wl_resource_post_error(resource, XDG_SURFACE_ERROR_NOT_CONSTRUCTED,
                               "popup requires a mapped parent and complete positioner");
        return;
    }
    if (!create_role(surface, client, id, ROLE_POPUP, &xdg_popup_interface, &popup_api))
        return;

    surface->width = position->width;
    surface->height = position->height;
    surface->popup_origin_x = clipped_coordinate((int64_t)ancestor->x + ancestor->geometry_x);
    surface->popup_origin_y = clipped_coordinate((int64_t)ancestor->y + ancestor->geometry_y);
    const int ax = direction(position->anchor, true), gx = direction(position->gravity, true);
    const int ay = direction(position->anchor, false), gy = direction(position->gravity, false);
    const uint32_t c = position->constraints;
    surface->normal_x = constrain_axis(
        surface->popup_origin_x, surface->scene->output->width, &surface->width,
        popup_axis(position->x, position->offset_x, position->w, position->width, ax, gx),
        popup_axis(position->x, position->offset_x, position->w, position->width, -ax, -gx),
        c & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X,
        c & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X,
        c & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_X);
    surface->normal_y = constrain_axis(
        surface->popup_origin_y, surface->scene->output->height, &surface->height,
        popup_axis(position->y, position->offset_y, position->h, position->height, ay, gy),
        popup_axis(position->y, position->offset_y, position->h, position->height, -ay, -gy),
        c & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y,
        c & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y,
        c & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_Y);
    surface->popup_parent = parent;
    surface->parent_gone.notify = parent_gone;
    wl_resource_add_destroy_listener(parent, &surface->parent_gone);
}

static void shell_destroyed(struct wl_resource* resource) {
    struct Surface* surface = wl_resource_get_user_data(resource);
    surface->shell = NULL;
    release_surface(surface);
}

static void shell_destroy(struct wl_client* client, struct wl_resource* resource) {
    struct Surface* surface = wl_resource_get_user_data(resource);
    if (surface->role) {
        wl_resource_post_error(resource, XDG_SURFACE_ERROR_DEFUNCT_ROLE_OBJECT,
                               "destroy the role before its xdg_surface");
        return;
    }
    destroy(client, resource);
}

static void geometry(struct wl_client* client, struct wl_resource* resource, int32_t x, int32_t y,
                     int32_t width, int32_t height) {
    (void)client;
    struct Surface* surface = wl_resource_get_user_data(resource);
    if (width <= 0 || height <= 0) {
        wl_resource_post_error(resource, XDG_SURFACE_ERROR_INVALID_SIZE, "empty window geometry");
        return;
    }
    surface->next_geometry_x = x;
    surface->next_geometry_y = y;
    surface->geometry_changed = true;
}

static void acknowledge(struct wl_client* client, struct wl_resource* resource, uint32_t serial) {
    (void)client;
    struct Surface* surface = wl_resource_get_user_data(resource);
    struct Configure *entry, *next;
    wl_list_for_each(entry, &surface->configure, link) {
        if (entry->serial == serial) {
            surface->accepted = *entry;
            surface->configured = surface->configure_pending = true;
            wl_list_for_each_safe(entry, next, &surface->configure, link) {
                const bool done = entry->serial == serial;
                wl_list_remove(&entry->link);
                free(entry);
                if (done)
                    break;
            }
            return;
        }
    }
    wl_resource_post_error(resource, XDG_SURFACE_ERROR_INVALID_SERIAL, "unknown configure serial");
}

static const struct xdg_surface_interface shell_api = {.destroy = shell_destroy,
                                                       .get_toplevel = new_toplevel,
                                                       .get_popup = new_popup,
                                                       .set_window_geometry = geometry,
                                                       .ack_configure = acknowledge};

static void positioner_destroyed(struct wl_resource* resource) {
    free(wl_resource_get_user_data(resource));
}

static void positioner_size(struct wl_client* client, struct wl_resource* resource, int32_t width,
                            int32_t height) {
    (void)client;
    struct Positioner* positioner = wl_resource_get_user_data(resource);
    if (width <= 0 || height <= 0) {
        wl_resource_post_error(resource, XDG_POSITIONER_ERROR_INVALID_INPUT,
                               "invalid popup extent");
        return;
    }
    positioner->width = width;
    positioner->height = height;
}

static void positioner_anchor_rect(struct wl_client* client, struct wl_resource* resource,
                                   int32_t x, int32_t y, int32_t width, int32_t height) {
    (void)client;
    struct Positioner* positioner = wl_resource_get_user_data(resource);
    if (width <= 0 || height <= 0) {
        wl_resource_post_error(resource, XDG_POSITIONER_ERROR_INVALID_INPUT,
                               "invalid anchor extent");
        return;
    }
    positioner->x = x;
    positioner->y = y;
    positioner->w = width;
    positioner->h = height;
}

static void positioner_anchor(struct wl_client* client, struct wl_resource* resource,
                              uint32_t value) {
    (void)client;
    struct Positioner* positioner = wl_resource_get_user_data(resource);
    if (value > XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT) {
        wl_resource_post_error(resource, XDG_POSITIONER_ERROR_INVALID_INPUT, "invalid anchor");
        return;
    }
    positioner->anchor = value;
}

static void positioner_gravity(struct wl_client* client, struct wl_resource* resource,
                               uint32_t value) {
    (void)client;
    struct Positioner* positioner = wl_resource_get_user_data(resource);
    if (value > XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT) {
        wl_resource_post_error(resource, XDG_POSITIONER_ERROR_INVALID_INPUT, "invalid gravity");
        return;
    }
    positioner->gravity = value;
}

static void positioner_constraint(struct wl_client* client, struct wl_resource* resource,
                                  uint32_t value) {
    (void)client;
    const uint32_t supported = XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X |
                               XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y |
                               XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X |
                               XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y |
                               XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_X |
                               XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_Y;
    if (value & ~supported) {
        wl_resource_post_error(resource, XDG_POSITIONER_ERROR_INVALID_INPUT,
                               "invalid popup constraints");
        return;
    }
    struct Positioner* positioner = wl_resource_get_user_data(resource);
    positioner->constraints = value;
}

static void positioner_offset(struct wl_client* client, struct wl_resource* resource, int32_t x,
                              int32_t y) {
    (void)client;
    struct Positioner* positioner = wl_resource_get_user_data(resource);
    positioner->offset_x = x;
    positioner->offset_y = y;
}

static const struct xdg_positioner_interface positioner_api = {
    .destroy = destroy,
    .set_size = positioner_size,
    .set_anchor_rect = positioner_anchor_rect,
    .set_anchor = positioner_anchor,
    .set_gravity = positioner_gravity,
    .set_constraint_adjustment = positioner_constraint,
    .set_offset = positioner_offset};

static void create_positioner(struct wl_client* client, struct wl_resource* wm, uint32_t id) {
    (void)wm;
    struct Positioner* positioner = calloc(1, sizeof(*positioner));
    struct wl_resource* resource =
        positioner ? wl_resource_create(client, &xdg_positioner_interface, 1, id) : NULL;
    if (!resource) {
        free(positioner);
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &positioner_api, positioner, positioner_destroyed);
}

static void create_shell(struct wl_client* client, struct wl_resource* wm, uint32_t id,
                         struct wl_resource* resource) {
    struct Surface* surface = wl_resource_get_user_data(resource);
    if (surface->shell || surface->image || surface->pending) {
        wl_resource_post_error(wm, XDG_WM_BASE_ERROR_ROLE, "wl_surface already in use");
        return;
    }
    surface->shell = wl_resource_create(client, &xdg_surface_interface, 1, id);
    if (!surface->shell)
        wl_client_post_no_memory(client);
    else {
        surface->wm = wm;
        wl_resource_set_implementation(surface->shell, &shell_api, surface, shell_destroyed);
    }
}

static void pong(struct wl_client* client, struct wl_resource* resource, uint32_t serial) {
    (void)client;
    (void)resource;
    (void)serial;
}

static void wm_destroy(struct wl_client* client, struct wl_resource* resource) {
    const struct Scene* scene = wl_resource_get_user_data(resource);
    struct Surface* surface;
    wl_list_for_each(surface, &scene->surfaces, link) {
        if (surface->shell && surface->wm == resource) {
            wl_resource_post_error(resource, XDG_WM_BASE_ERROR_DEFUNCT_SURFACES,
                                   "xdg surfaces still exist");
            return;
        }
    }
    destroy(client, resource);
}

static const struct xdg_wm_base_interface wm_api = {.destroy = wm_destroy,
                                                    .create_positioner = create_positioner,
                                                    .get_xdg_surface = create_shell,
                                                    .pong = pong};

static void bind_wm(struct wl_client* client, void* scene, uint32_t version, uint32_t id) {
    struct wl_resource* resource = wl_resource_create(client, &xdg_wm_base_interface, version, id);
    if (!resource)
        wl_client_post_no_memory(client);
    else
        wl_resource_set_implementation(resource, &wm_api, scene, NULL);
}

bool scene_start(struct Scene* scene, struct wl_display* display, struct Output* output) {
    scene->display = display;
    scene->output = output;
    wl_list_init(&scene->surfaces);
    wl_list_init(&scene->outputs);
    pixman_region32_init(&scene->damage);
    scene->cursor_image = pixman_image_create_bits(PIXMAN_a8r8g8b8, POINTER_SIZE, POINTER_SIZE,
                                                   NULL, POINTER_SIZE * sizeof(uint32_t));
    if (!scene->cursor_image) {
        scene_stop(scene);
        return false;
    }
    memcpy(pixman_image_get_data(scene->cursor_image), pointer_pixels, sizeof(pointer_pixels));
    struct wl_event_loop* loop = wl_display_get_event_loop(display);
    scene->repaint = wl_event_loop_add_timer(loop, paint, scene);
    if (!scene->repaint || wl_display_init_shm(display) ||
        (output->gpu && !graphics_protocol(display, output->gpu)) ||
        !wl_global_create(display, &wl_compositor_interface, 1, scene, bind_compositor) ||
        !wl_global_create(display, &wl_output_interface, 4, scene, bind_output) ||
        !wl_global_create(display, &xdg_wm_base_interface, 1, scene, bind_wm)) {
        scene_stop(scene);
        return false;
    }
    damage(scene, 0, 0, output->width, output->height);
    return true;
}

void scene_stop(struct Scene* scene) {
    if (scene->idle_repaint)
        wl_event_source_remove(scene->idle_repaint);
    if (scene->repaint)
        wl_event_source_remove(scene->repaint);
    if (scene->cursor_image)
        pixman_image_unref(scene->cursor_image);
    pixman_region32_fini(&scene->damage);
}

bool scene_present_initial(struct Scene* scene) {
    scene->suspended = false;
    if (!pixman_region32_union_rect(&scene->damage, &scene->damage, 0, 0, scene->output->width,
                                    scene->output->height))
        pixman_region32_reset(&scene->damage,
                              &(pixman_box32_t){0, 0, scene->output->width, scene->output->height});
    if (scene->idle_repaint) {
        wl_event_source_remove(scene->idle_repaint);
        scene->idle_repaint = NULL;
    }
    if (wl_event_source_timer_update(scene->repaint, 0) < 0)
        return false;
    paint(scene);
    return !scene->failed;
}

void scene_output_changed(struct Scene* scene) {
    const struct Output* output = scene->output;
    struct wl_resource* resource;
    wl_resource_for_each(resource, &scene->outputs) {
        wl_output_send_mode(
            resource,
            WL_OUTPUT_MODE_CURRENT |
                ((output->synthetic || (output->metadata.flags & TU_DISPLAY_PREFERRED_MODE))
                     ? WL_OUTPUT_MODE_PREFERRED
                     : 0),
            output->width, output->height,
            output->synthetic ? output->refresh_mhz : output->metadata.refresh_mhz);
        if (wl_resource_get_version(resource) >= WL_OUTPUT_DONE_SINCE_VERSION)
            wl_output_send_done(resource);
    }
    struct Surface* surface;
    wl_list_for_each(surface, &scene->surfaces,
                     link) if (surface->role && surface->assigned == ROLE_TOPLEVEL &&
                               surface->initial_configure && surface->requested != WINDOW_NORMAL)
        update_mode(surface);
}

void scene_suspend(struct Scene* scene) {
    scene->suspended = true;
    scene->repaint_pending = false;
    if (scene->idle_repaint) {
        wl_event_source_remove(scene->idle_repaint);
        scene->idle_repaint = NULL;
    }
    wl_event_source_timer_update(scene->repaint, 0);
}
