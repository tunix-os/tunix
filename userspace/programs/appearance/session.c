// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <string.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include "appearance.h"
#include "shell.h"

struct Request {
    const struct wl_interface* interface;
    void* object;
};

static void registry_global(void* data, struct wl_registry* registry, uint32_t name,
                            const char* interface, uint32_t version) {
    (void)version;
    struct Request* request = data;
    if (!request->object && !strcmp(interface, request->interface->name))
        request->object = wl_registry_bind(registry, name, request->interface, 1);
}

static void registry_removed(void* data, struct wl_registry* registry, uint32_t name) {
    (void)data;
    (void)registry;
    (void)name;
}

// Use Qt's connection so review requests retain the focused client's identity.
// Isolate registry callbacks from Qt's event dispatch during the round trip.
bool notify_session(struct wl_display* display, bool share) {
    if (!display)
        return false;
    struct wl_event_queue* queue = wl_display_create_queue(display);
    if (!queue)
        return false;
    static const struct wl_registry_listener listener = {registry_global, registry_removed};
    struct Request request = {.interface = share ? &tvvt_settings_v1_interface
                                                 : &tunix_appearance_v1_interface};
    struct wl_registry* registry = wl_display_get_registry(display);
    if (registry) {
        wl_proxy_set_queue((struct wl_proxy*)registry, queue);
        wl_registry_add_listener(registry, &listener, &request);
    }
    bool sent = registry && wl_display_roundtrip_queue(display, queue) >= 0 && request.object;
    if (request.object && share) {
        if (sent)
            tvvt_settings_v1_review_sharing(request.object);
        tvvt_settings_v1_destroy(request.object);
    } else if (request.object) {
        if (sent)
            tunix_appearance_v1_reload(request.object);
        tunix_appearance_v1_destroy(request.object);
    }
    if (registry)
        wl_registry_destroy(registry);
    if (sent && wl_display_flush(display) < 0 && errno != EAGAIN)
        sent = false;
    wl_event_queue_destroy(queue);
    return sent;
}

bool usable_font(const char* path, unsigned pixels, int columns, int rows) {
    if (*path != '/' || strlen(path) >= PATH_MAX || strpbrk(path, "\r\n") ||
        (strlen(path) && strchr(" \t", path[strlen(path) - 1])))
        return false;
    FT_Library library;
    if (FT_Init_FreeType(&library))
        return false;
    FT_Face face;
    bool valid = false;
    if (!FT_New_Face(library, path, 0, &face)) {
        if (!FT_Set_Pixel_Sizes(face, 0, pixels)) {
            const FT_Size_Metrics* metrics = &face->size->metrics;
            const long width = (metrics->max_advance + 32) >> 6;
            const long height = ((metrics->ascender + 63) >> 6) + ((-metrics->descender + 63) >> 6);
            valid = width > 0 && height > 0 && width < columns && height < rows;
        }
        FT_Done_Face(face);
    }
    FT_Done_FreeType(library);
    return valid;
}
