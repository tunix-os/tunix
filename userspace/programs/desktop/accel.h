// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <stdbool.h>
#include <stdint.h>

struct Accel;
struct AccelTarget;
struct wlr_buffer;
struct wl_display;
struct wlr_renderer;
struct tunix_gpu_output;

struct Accel* accel_create(uint64_t provider);
/// Each admitted output must accept an export layout from this exact screen.
bool accel_supports(const struct Accel*, uint64_t provider, uint64_t layouts);
/// Publish Wayland image admission only after all initial heads are compatible.
bool accel_publish(struct Accel*, struct wl_display*);
struct wlr_renderer* accel_renderer(struct Accel*);
/// Borrow an immutable, sample-only allocation from this renderer until
/// wlr_buffer_unlock. Any other type of client image requires composition.
int accel_scanout_leaf(struct Accel*, struct wlr_buffer*, uint64_t layouts);
/// Flush this target on the scene thread. The present job holds the buffer
/// until the worker has finished exporting the associated immutable image.
struct AccelTarget* accel_flush(struct Accel*, struct wlr_buffer*);
bool accel_read_pixels(struct Accel*, struct wlr_buffer*, uint32_t* pixels);
bool accel_present(const struct AccelTarget*, const struct tunix_gpu_output*, uint64_t layouts,
                   uint64_t* exported);
