// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <stdbool.h>
#include <wayland-server-core.h>

struct Scene;
struct Seat;

/* The inherited descriptor supplies events for this session alone. The seat
 * consumes it on success. Applications can only obtain focused Wayland events. */
struct Seat* seat_start(struct Scene*, int fd, bool managed);
void seat_stop(struct Seat*);
void seat_detach(struct Seat*);
bool seat_resume(struct Seat*, int fd);
void seat_scene_changed(struct Seat*);
void seat_surface_gone(struct Seat*, struct wl_resource*);
