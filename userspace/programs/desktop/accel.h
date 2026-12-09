#pragma once

#include <stdbool.h>
#include <stdint.h>

struct Accel;
struct wl_display;
struct wlr_renderer;
struct tunix_gpu_output;

struct Accel *accel_create(struct wl_display *, uint64_t provider);
struct wlr_renderer *accel_renderer(struct Accel *);
bool accel_flush(struct Accel *);
bool accel_present(struct Accel *, const struct tunix_gpu_output *, uint64_t *exported);
