// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <stdbool.h>
#include <pixman.h>
#include <wayland-server-core.h>

struct Output;
struct Graphics;
struct GraphicsBuffer;

bool graphics_start(struct Output*, int scope, unsigned connector);
int graphics_stop(struct Output*);
bool graphics_park(struct Output*);
bool graphics_resume(struct Output*, int scope, unsigned connector);
bool graphics_protocol(struct wl_display*, struct Graphics*);
struct GraphicsBuffer* graphics_buffer(struct wl_resource*, struct Graphics*, int* width,
                                       int* height);
void graphics_buffer_put(struct GraphicsBuffer*);
bool graphics_fits_texture(const struct Graphics*, int width, int height);

bool graphics_upload(struct Graphics*, unsigned* texture, pixman_image_t*, const pixman_box32_t*,
                     bool fresh);
void graphics_free_texture(unsigned*);
void graphics_begin(const pixman_box32_t*);
void graphics_draw(struct Graphics*, const struct GraphicsBuffer*, unsigned texture, bool opaque,
                   int x, int y, int width, int height);
void graphics_cursor(struct Graphics*, const pixman_box32_t* damage, int x, int y);
int graphics_present(struct Output*, const pixman_region32_t*);
