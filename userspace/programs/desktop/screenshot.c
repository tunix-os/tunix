// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "desktop.h"
#include <wlr/util/transform.h>
#include <png.h>
#include <pthread.h>

struct Region {
    struct Output* output;
    struct wlr_scene_rect* selection;
    struct wlr_box box;
    int x, y;
    bool dragging;
};

struct Screenshot {
    pthread_t worker;
    int done[2];
    char* directory;
    enum wl_output_transform transform;
    int width, height;
    bool success;
    uint32_t pixels[];
};

// This worker never accesses the Wayland display, output or a driver
// buffer. It owns a tightly packed crop and rotates just that rectangle.
static bool encode(const struct Screenshot* shot, FILE* file) {
    int width = shot->width, height = shot->height;
    uint8_t* rgb = calloc((size_t)width * height, 3);
    if (!rgb)
        return false;
    png_image image = {.version = PNG_IMAGE_VERSION, .format = PNG_FORMAT_RGB};
    image.width = shot->transform % 2 ? height : width;
    image.height = shot->transform % 2 ? width : height;
    for (int y = 0; y < height; y++) {
        struct wlr_box first = {0, y, 1, 1}, second = {1, y, 1, 1};
        wlr_box_transform(&first, &first, shot->transform, width, height);
        wlr_box_transform(&second, &second, shot->transform, width, height);
        int64_t index = (int64_t)first.y * image.width + first.x;
        int64_t step = (int64_t)(second.y - first.y) * image.width + second.x - first.x;
        for (int x = 0; x < width; x++, index += step) {
            uint32_t pixel = shot->pixels[(size_t)y * width + x];
            rgb[index * 3] = pixel >> 16;
            rgb[index * 3 + 1] = pixel >> 8;
            rgb[index * 3 + 2] = pixel;
        }
    }
    bool success = png_image_write_to_stdio(&image, file, 0, rgb, 0, NULL);
    png_image_free(&image);
    free(rgb);
    return success;
}

static void* write_png(void* arg) {
    struct Screenshot* shot = arg;
    struct timespec now;
    char* path = NULL;
    if ((mkdir(shot->directory, 0700) && errno != EEXIST) || clock_gettime(CLOCK_REALTIME, &now) ||
        asprintf(&path, "%s/Screenshot-%lld-%09ld.png", shot->directory, (long long)now.tv_sec,
                 now.tv_nsec) < 0)
        goto done;
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0)
        goto done;
    FILE* file = fdopen(fd, "wb");
    if (file) {
        shot->success = encode(shot, file);
        if (fclose(file))
            shot->success = false;
    } else
        close(fd);
    if (!shot->success)
        unlink(path);
done:
    free(path);
    while (write(shot->done[1], "s", 1) < 0 && errno == EINTR) {
    }
    return NULL;
}

void finish_screenshots(struct Desktop* desktop) {
    struct Screenshot* shot = desktop->saving;
    if (!shot)
        return;
    pthread_join(shot->worker, NULL);
    if (!shot->success)
        wlr_log(WLR_ERROR, "Screenshot failed in %s", shot->directory);
    wl_event_source_remove(desktop->saved);
    desktop->saved = NULL;
    desktop->saving = NULL;
    close(shot->done[0]);
    close(shot->done[1]);
    free(shot->directory);
    free(shot);
}

static int completed(int fd, uint32_t mask, void* data) {
    (void)fd;
    (void)mask;
    finish_screenshots(data);
    return 0;
}

bool save_shot(struct Desktop* desktop, const uint32_t* pixels, size_t pitch, struct wlr_box box,
               enum wl_output_transform transform) {
    const char* home = getenv("HOME");
    if (desktop->saving || !home || *home != '/' || box.x < 0 || box.y < 0 || box.width <= 0 ||
        box.height <= 0 || (size_t)box.x + box.width > pitch)
        return false;
    size_t bytes = (size_t)box.width * box.height * sizeof(*pixels);
    struct Screenshot* shot = malloc(sizeof(*shot) + bytes);
    if (!shot)
        return false;
    *shot = (struct Screenshot){.width = box.width, .height = box.height, .transform = transform};
    for (int y = 0; y < box.height; y++)
        memcpy(shot->pixels + (size_t)y * box.width, pixels + ((size_t)box.y + y) * pitch + box.x,
               (size_t)box.width * sizeof(*pixels));
    if (asprintf(&shot->directory, "%s/Pictures", home) < 0 || pipe2(shot->done, O_CLOEXEC))
        goto fail;
    desktop->saved = wl_event_loop_add_fd(wl_display_get_event_loop(desktop->display),
                                          shot->done[0], WL_EVENT_READABLE, completed, desktop);
    if (desktop->saved && !pthread_create(&shot->worker, NULL, write_png, shot)) {
        desktop->saving = shot;
        return true;
    }
    if (desktop->saved)
        wl_event_source_remove(desktop->saved);
    desktop->saved = NULL;
    close(shot->done[0]);
    close(shot->done[1]);
fail:
    free(shot->directory);
    free(shot);
    return false;
}

void cancel_region(struct Desktop* desktop) {
    if (!desktop->region)
        return;
    wlr_scene_node_destroy(&desktop->region->selection->node);
    free(desktop->region);
    desktop->region = NULL;
    if (desktop->running) {
        wlr_cursor_set_xcursor(desktop->input.cursor, desktop->input.theme, "default");
        keyboard_focus(desktop, desktop->input.layer_focus);
        update_pointer(desktop, probe_clock() / 1000000);
    }
}

static int clamp(double coordinate, int extent) {
    return coordinate <= 0 ? 0 : coordinate >= extent ? extent - 1 : (int)coordinate;
}

void move_region(struct Desktop* desktop) {
    struct Region* region = desktop->region;
    if (!region->dragging)
        return;
    struct Output* out = region->output;
    int x = clamp(desktop->input.cursor->x - out->root->node.x, out->bounds.width);
    int y = clamp(desktop->input.cursor->y - out->root->node.y, out->bounds.height);
    region->box = (struct wlr_box){x < region->x ? x : region->x, y < region->y ? y : region->y,
                                   abs(x - region->x) + 1, abs(y - region->y) + 1};
    wlr_scene_node_set_position(&region->selection->node, out->root->node.x + region->box.x,
                                out->root->node.y + region->box.y);
    wlr_scene_rect_set_size(region->selection, region->box.width, region->box.height);
}

bool select_region(struct Desktop* desktop, bool press) {
    struct Region* region = desktop->region;
    if (press) {
        struct wlr_cursor* cursor = desktop->input.cursor;
        struct wlr_output* wlr = wlr_output_layout_output_at(desktop->layout, cursor->x, cursor->y);
        struct Output* out = wlr ? wlr->data : NULL;
        if (!out || !out->native)
            return false;
        region->output = out;
        region->x = clamp(cursor->x - out->root->node.x, out->bounds.width);
        region->y = clamp(cursor->y - out->root->node.y, out->bounds.height);
        region->dragging = true;
        move_region(desktop);
        return true;
    }
    if (!region->dragging)
        return false;
    move_region(desktop);
    // Scale both edges once, then invert the monitor transform. Clip the
    // far edge to the same output even if the drag ended on a neighbour.
    struct Output* out = region->output;
    struct wlr_box b = region->box;
    int width, height;
    wlr_output_transformed_resolution(out->wlr, &width, &height);
    int x1 = (int64_t)b.x * width / out->bounds.width;
    int y1 = (int64_t)b.y * height / out->bounds.height;
    int x2 = (int64_t)(b.x + b.width) * width / out->bounds.width;
    int y2 = (int64_t)(b.y + b.height) * height / out->bounds.height;
    struct wlr_box box = {x1, y1, x2 - x1, y2 - y1};
    wlr_box_transform(&box, &box, wlr_output_transform_invert(out->wlr->transform), width, height);
    cancel_region(desktop);
    return !wlr_box_empty(&box) && !request_shot(out, box);
}

int screenshot(struct Desktop* desktop, bool select) {
    struct Output* output = desktop->current;
    struct Input* input = &desktop->input;
    if (!output || !output->wlr || !output->native)
        return ENOTSUP;
    if (desktop->prompt || desktop->overview || desktop->region || desktop->saving ||
        desktop->idle.blanked || desktop->idle.parked || desktop->idle.locking)
        return EBUSY;
    if (!select)
        return request_shot(output,
                            (struct wlr_box){0, 0, output->wlr->width, output->wlr->height});
    if (input->grab || input->grab_button || input->seat->pointer_state.button_count ||
        wlr_seat_pointer_has_grab(input->seat) || wlr_seat_keyboard_has_grab(input->seat))
        return EBUSY;
    struct Region* region = calloc(1, sizeof(*region));
    if (!region)
        return ENOMEM;
    const float tint[] = {0.11f, 0.21f, 0.31f, 0.35f};
    region->selection = wlr_scene_rect_create(&desktop->scene->tree, 0, 0, tint);
    if (!region->selection) {
        free(region);
        return ENOMEM;
    }
    desktop->region = region;
    finish_cycle(desktop);
    wlr_seat_keyboard_notify_clear_focus(input->seat);
    wlr_seat_pointer_notify_clear_focus(input->seat);
    wlr_cursor_set_xcursor(input->cursor, input->theme, "crosshair");
    return 0;
}
