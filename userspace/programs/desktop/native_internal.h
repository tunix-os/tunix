// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include "native.h"
#include "native_pacing.h"
#include "frame_stats.h"
#include "accel.h"

#include <tunix/seat.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <sys/socket.h>
#include <time.h>
#include <tunix/display_frame.h>
#include <tunix/display_desktop.h>
#include <tunix/display_selection.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/backend/interface.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/interfaces/wlr_keyboard.h>
#include <wlr/interfaces/wlr_output.h>
#include <wlr/interfaces/wlr_pointer.h>
#include <wlr/render/allocator.h>
#include <wlr/render/drm_format_set.h>
#include <wlr/render/swapchain.h>
#include <wlr/render/pixman.h>
#include <wlr/types/wlr_damage_ring.h>
#include <wlr/util/log.h>

// Published by the Wayland thread with present_submitted. The presenter
// writes the completion fields before publishing present_complete.
struct PresentJob {
    struct AccelTarget* target;
    struct wlr_buffer* buffer;
    struct timespec started, retired;
    struct NativeFrameTiming timing;
    size_t rectangles;
    uint32_t commit;
    uint64_t source_ticket;
    uint64_t layouts; // Import mask of the captured output generation.
    uint64_t damaged, staged, primary_frames;
    int scanout_leaf; // Borrowed from the locked imported buffer until completion.
    bool delay, success;
};

// A session has one owner for input/control and a chain of independent heads.
// Each head owns its allocator, frame clock, active lease and present worker.
struct NativeDesktop {
    struct NativeDesktop *seat, *next;
    unsigned connector;
    bool had_frame, detached;
    // The seat owns the subscription. An outstanding snapshot stays pinned
    // by its revision until every affected presenter has finished.
    int monitor;
    struct wl_event_source* monitor_source;
    struct tunix_display_notice notice;
    struct NativeTopology* topology;
    bool synchronizing;
    bool (*attach)(void*, struct NativeDesktop*);
    void* attach_context;
    void (*inventory_changed)(void*);
    struct wlr_backend backend;
    struct wlr_output output;
    struct wlr_allocator allocator;
    struct wlr_keyboard keyboard;
    struct wlr_pointer pointer;
    struct wlr_drm_format_set formats;
    struct wl_display* display;
    struct wl_event_source *control_source, *input_source, *frame_timer;
    struct tunix_pixel_output lease;
    struct tunix_display_pool* pool;
    struct NativeSource* sources;
    struct tunix_gpu_output gpu;
    // Reconcile the provider's ordinary open independently of a local mode.
    struct tunix_display_metadata advertised, metadata;
    bool configured, disabled;
    struct Accel* accel;
    struct tunix_display_damage* rectangles;
    size_t rectangle_capacity;
    struct PresentJob job;
    struct FrameStats stats;
    bool inject_slow_present;
    pthread_t presenter;
    int request[2], completion[2];
    struct wl_event_source* completion_source;
    unsigned job_state;
    void (*transition)(void*, unsigned);
    void* transition_context;
    void (*retired)(void*);
    void* retire_context;
    bool synchronous, presenter_started, park_pending, delay_present;
    struct wlr_buffer* buffer;
    int control, input, scope;
    bool sleep_requested, asleep;
    uint32_t presented;
    struct timespec frame_started_at, presented_at;
    struct NativePacing pacing;
    struct NativeFrameTiming timing;
    uint64_t input_received_at;
    void (*input_batch)(void*);
    void* input_batch_context;
    bool trace_input;
    unsigned width, height;
    bool failed, ready, enabled, accelerated, ending_preview;
};

static inline uint64_t as_ns(struct timespec time) {
    return (uint64_t)time.tv_sec * 1000000000 + time.tv_nsec;
}

void native_fail(struct NativeDesktop* native);
bool native_apply_topology(struct NativeDesktop* seat);
void native_stop_monitor(struct NativeDesktop* seat);
bool native_start_monitor(struct NativeDesktop* seat);
bool native_open_lease(struct NativeDesktop* native, int scope);
bool native_suspend_output(struct NativeDesktop* native);
bool native_park(struct NativeDesktop* native);
bool native_start_seat(struct NativeDesktop* seat, int scope);
void native_init_output(struct NativeDesktop* head, struct wl_event_loop* loop);
struct NativeDesktop* native_allocate_head(struct wl_display* display, struct NativeDesktop* seat,
                                           bool accelerated, unsigned connector);
void native_init_presenter(struct NativeDesktop* head, struct wl_event_loop* loop);
bool native_start_presenter(struct NativeDesktop* head);
void native_stop_presenter(struct NativeDesktop* head);
void native_complete_frame(struct NativeDesktop* head);
