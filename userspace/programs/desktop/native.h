#pragma once

#include <stdbool.h>

struct wl_display;
struct wlr_allocator;
struct wlr_backend;
struct wlr_output;
struct wlr_renderer;

struct NativeDesktop;

/// Open the foreground login's direct connection to display-srv.
struct NativeDesktop *native_create(struct wl_display *, bool accelerated);
struct wlr_allocator *native_allocator(struct NativeDesktop *);
struct wlr_backend *native_backend(struct NativeDesktop *);
struct wlr_output *native_output(struct NativeDesktop *);
struct wlr_renderer *native_renderer(struct NativeDesktop *);
bool native_enable(struct NativeDesktop *);

/// Start the refresh budget before composing a frame.
void native_begin_frame(struct NativeDesktop *);
/// Arm session transitions after the first complete frame is visible.
bool native_publish(struct NativeDesktop *);
bool native_failed(const struct NativeDesktop *);
/// Retire scanout and input, then let display-srv restore the text VT.
void native_stop(struct NativeDesktop *);
