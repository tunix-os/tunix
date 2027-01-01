// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <tunix/capture.h>
#include <tunix/greeter.h>
struct wlr_buffer;

struct wl_display;
struct wlr_allocator;
struct wlr_backend;
struct wlr_output;
struct wlr_renderer;

struct NativeDesktop;

/// CLOCK_MONOTONIC timestamps in nanoseconds. Zero denotes an unsampled stage.
/// Retirement is observed in software and does not record a hardware vblank.
struct NativeFrameTiming {
    uint64_t paint, present, exported, retired;
};

/// Open the foreground login's direct connection to display-srv.
struct NativeDesktop* native_create(struct wl_display*, bool accelerated);
/// Iterate the independently leased heads of this seat in policy order.
struct NativeDesktop* native_next(struct NativeDesktop*);
/// Publish a newly authorized or reconnected output on the Wayland thread.
/// Backend removal uses the ordinary wlr_output destroy notification.
void native_on_output(struct NativeDesktop*, bool (*add)(void*, struct NativeDesktop*), void*);
/// Optional seat diagnostics, sampled once per received packet.
void native_trace_input(struct NativeDesktop*, bool trace, void (*batch)(void*), void* context);
uint64_t native_input_received(const struct NativeDesktop*);
struct wlr_allocator* native_allocator(struct NativeDesktop*);
struct wlr_backend* native_backend(struct NativeDesktop*);
struct wlr_output* native_output(struct NativeDesktop*);
struct wlr_renderer* native_renderer(struct NativeDesktop*);
bool native_enable(struct NativeDesktop*);

/// Snapshot the immutable driver identity. False for unrevisioned providers.
bool native_capture_id(struct NativeDesktop*, struct tunix_capture_source*);
/// Read an owned, fully composed target before presentation takes its lease.
bool native_read_pixels(struct NativeDesktop*, struct wlr_buffer*, uint32_t* pixels);

/// Start the refresh budget before composing a frame.
void native_begin_frame(struct NativeDesktop*, bool profile, bool delay_present);
bool native_frame_pending(const struct NativeDesktop*);
/// Wayland loop only. A focused view damaged its surface after a local press
/// at the given monotonic time in ns. Never interrupts a presentation.
void native_feedback(struct NativeDesktop*, uint64_t pressed_ns);
/// Invoke the callback on the Wayland loop after an asynchronous frame retires.
void native_on_retired(struct NativeDesktop*, void (*callback)(void*), void* context);
struct NativeFrameTiming native_frame_timing(const struct NativeDesktop*);
/// Arm session transitions after the first complete frame is visible.
bool native_publish(struct NativeDesktop*);
/// Suspend the seat's scanouts on providers supporting fenced blanking.
/// Retain input for wake and the same process-bound display grant.
bool native_power(struct NativeDesktop*, bool on);
/// Request an authenticated lock. Confirmation follows the greeter's first visible frames.
bool native_lock(struct NativeDesktop*, const struct tunix_lock_request*);
/// Report seat transitions on the compositor thread, including VT changes.
void native_watch(struct NativeDesktop*, void (*transition)(void*, unsigned), void* context);
bool native_failed(const struct NativeDesktop*);
/// Retire scanout and input, then let display-srv restore the text VT.
void native_stop(struct NativeDesktop*);

struct tunix_display_metadata;
struct tunix_display_sink;
/// Mode operations run on the display thread. Query and test do not alter the
/// active lease. Select requires a retired presenter and returns errno.
const struct tunix_display_metadata* native_current_mode(struct NativeDesktop*);
int native_query_mode(struct NativeDesktop*, unsigned ordinal, struct tunix_display_metadata*);
int native_test_mode(struct NativeDesktop*, const struct tunix_display_metadata*,
                     struct tunix_display_sink*);
int native_select_mode(struct NativeDesktop*, const struct tunix_display_metadata*, bool enabled);
bool native_configuration_ready(const struct NativeDesktop*);
/// True after each enabled lease has retired at least one complete frame.
bool native_scanouts_presented(const struct NativeDesktop* seat);
/// Keep display-srv's recovery deadline armed until the replacement leases
/// have presented. A seat handoff cancels the deadline separately.
bool native_preview(struct NativeDesktop*, bool active);
/// Observe coherent inventory changes, including metadata-only revisions.
void native_on_inventory(struct NativeDesktop*, void (*changed)(void*));
