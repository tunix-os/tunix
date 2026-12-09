#pragma once

#include <stdbool.h>
#include <stdint.h>

struct wl_display;
struct wlr_allocator;
struct wlr_backend;
struct wlr_output;
struct wlr_renderer;

struct NativeDesktop;
struct NativeFrameTiming {
    uint64_t paint, present, exported, retired;
};

/// Open the foreground login's direct connection to display-srv.
struct NativeDesktop *native_create(struct wl_display *, bool accelerated);
/// Optional seat diagnostics, sampled once per received packet.
void native_trace_input(struct NativeDesktop *, bool trace, void (*batch)(void *), void *context);
uint64_t native_input_received(const struct NativeDesktop *);
struct wlr_allocator *native_allocator(struct NativeDesktop *);
struct wlr_backend *native_backend(struct NativeDesktop *);
struct wlr_output *native_output(struct NativeDesktop *);
struct wlr_renderer *native_renderer(struct NativeDesktop *);
bool native_enable(struct NativeDesktop *);

/// Start the refresh budget before composing a frame.
void native_begin_frame(struct NativeDesktop *, bool profile, bool delay_present);
bool native_frame_pending(const struct NativeDesktop *);
/// Invoke the callback on the Wayland loop after an asynchronous frame retires.
void native_on_retired(struct NativeDesktop *, void (*callback)(void *), void *context);
struct NativeFrameTiming native_frame_timing(const struct NativeDesktop *);
/// Arm session transitions after the first complete frame is visible.
bool native_publish(struct NativeDesktop *);
bool native_failed(const struct NativeDesktop *);
/// Retire scanout and input, then let display-srv restore the text VT.
void native_stop(struct NativeDesktop *);
