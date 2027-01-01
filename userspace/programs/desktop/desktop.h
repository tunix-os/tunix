// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

// tvvt-wc's event-loop-owned model. Wayland callbacks run on the display
// thread. The native presenter communicates only through the backend API.
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <locale.h>
#include <wchar.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <wayland-client-core.h>
#include <wlr/backend/wayland.h>
#include <wlr/render/allocator.h>
#include <wlr/render/pixman.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_ext_workspace_v1.h>
#include <wlr/types/wlr_xdg_activation_v1.h>
#include <wlr/types/wlr_cursor_shape_v1.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/xcursor.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/types/wlr_server_decoration.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/types/wlr_xdg_output_v1.h>
#include <wlr/types/wlr_foreign_toplevel_management_v1.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/util/log.h>
#include <wlr/xwayland.h>
#include <drm_fourcc.h>
#include <xkbcommon/xkbcommon.h>
#include "native.h"
#include "monitor_layout.h"
#include "xunits.h"
#include "appearance_config.h"
#include "tunix-appearance-v1-server.h"

struct Desktop;

struct Child {
    pid_t pid;
    struct wl_client* connection;
    struct wl_listener destroy;
};

enum Button { MINIMIZE, MAXIMIZE, CLOSE, BUTTON_COUNT };

struct DecorationTheme {
    int border, title_height;
    float active[4], inactive[4], accent[4], muted_accent[4];
    enum appearance_frame_style style;
    uint32_t ink;
    enum Button buttons[BUTTON_COUNT];
    char font[PATH_MAX];
};

/// A branch owns two cells. A view owns the leaf even when it floats.
/// Parent pointers are valid only while linked on the event loop.
struct Cell {
    struct Split* parent;
    struct wlr_box box;
    int min_w, min_h;
};

/// One managed XDG toplevel or associated X11 window. A background view
/// belongs to a monitor. Ordinary views move with their workspace.
struct View {
    struct wl_list recent;
    uint64_t id;
    uint64_t feedback_ns; ///< Last forwarded press awaiting visible damage, monotonic ns.
    struct Workspace* space;
    struct Output* monitor;
    struct wl_list link;
    struct Desktop* desktop;
    // Exactly one shell role owns this association. The X window can
    // outlive the surface (for example, while withdrawn and later remapped).
    struct wlr_surface* surface;
    struct wlr_xdg_toplevel* toplevel;
    struct wlr_xwayland_surface* x11;
    struct wlr_scene_tree *tree, *content, *chrome, *shadow;
    struct wlr_scene_buffer* shade[8]; // Edges and corners of a nine-slice image.
    struct wlr_scene_rect *back, *title_fill;
    struct wlr_scene_buffer* title_image;
    struct wlr_box floating, box, zone;
    struct Cell tile;
    bool floating_override, tiled;
    int content_width, content_height;
    int last_min_w, last_min_h, last_max_w, last_max_h;
    int title_width, title_start, title_span;
    float title_scale;
    bool background, maximized, minimized;
    struct wlr_server_decoration* legacy_frame;
    struct wl_listener legacy_destroy;
    struct wlr_xdg_toplevel_decoration_v1* decoration;
    struct wlr_foreign_toplevel_handle_v1* task;
    struct wl_listener commit, trace_commit, map, unmap, destroy, fullscreen, maximize, minimize,
        move, resize;
    struct wl_listener decoration_mode, decoration_destroy, title, app_id;
    struct wl_listener task_activate, task_maximize, task_minimize, task_close, task_fullscreen;
    unsigned trace_sequence;
};

struct Panel {
    struct wl_list link;
    struct Output* output;
    int width, height; // last configured size, cleared on unmap
    bool mapped, launcher;
    struct wlr_box observed; ///< Last geometry sent to the private layout observer.
    bool covered;
    bool launcher_fresh;     ///< Has attached a new buffer since the current request.
    uint32_t launcher_layer; ///< First admitted serial, zero for other or untrusted layers.
    struct wlr_layer_surface_v1* surface;
    struct wlr_scene_layer_surface_v1* scene;
    struct wl_listener commit, map, unmap, destroy;
};

struct InputFrame {
    char client[48];
    unsigned sequence, input_ms;
    uint64_t dispatch, commit, uploaded;
    struct NativeFrameTiming output;
};

struct FrameProbe {
    struct InputFrame* rows;
    struct InputFrame pending, submitted;
    struct View* target;
    size_t count, capacity;
    struct Output* awaiting;
};

struct KeyForward {
    uint64_t ns, received, flushing, frame_start, frame_end, frame_cpu;
    struct NativeFrameTiming timing;
    uint32_t code;
};

/// Stacking order lives in the scene. Fullscreen is local to one workspace.
struct Workspace {
    struct wl_list link, recent, branches;
    struct Cell* root;
    bool binary;
    struct wlr_ext_workspace_handle_v1* handle;
    uint64_t id;
    size_t residents; // Includes XDG objects negotiating their first configure.
    char* name;
    bool pinned, remove;
    struct Output* output;
    struct wlr_scene_tree *windows, *fullscreen;
    struct wlr_scene_rect* blank;
    struct View* full;
};

/// The origin is in desktop coordinates. Child boxes are output-local.
struct Output {
    struct wl_list link, spaces, panels;
    struct Desktop* desktop;
    uint64_t id;
    uint64_t next_frame_ns;
    uint32_t cadence;
    bool retired;
    struct wl_event_source* pacer;
    // Only a logical desktop has a wl_output, scene, workspace group and
    // panels. A hidden connector can still present a clone of the primary.
    struct wlr_output *wlr, *standby;
    int layout_x, layout_y;
    bool mirror, mirror_waiting;
    struct NativeDesktop* native;
    struct wlr_scene_output* scene;
    struct Capture* capture;
    struct Deck* deck;
    struct Transition* transition;
    struct wlr_scene_tree *root, *background, *stack;
    struct wlr_scene_tree* planes[ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY + 1];
    struct wlr_scene_rect *wallpaper, *shield;
    struct wl_event_source* terminal_retry;
    struct Workspace* active;
    struct wlr_ext_workspace_group_handle_v1* group;
    struct wlr_box bounds, usable;
    struct Child terminal_child;
    struct View* terminal;
    bool terminal_above;
    struct wl_listener frame, mode, committed, destroy;
};

/// One physical foreground seat or one nested Wayland seat.
struct Input {
    struct wl_event_source* repick;
    struct wlr_seat* seat;
    struct wlr_cursor* cursor;
    struct wlr_xcursor_manager* theme;
    struct View *focus, *grab;
    struct Panel* layer_focus;
    struct wlr_box grab_box;
    struct wlr_scene_rect* preview;
    const char* preview_zone;
    struct View* last_title;
    uint32_t title_time;
    int title_x, title_y;
    double grab_x, grab_y, pointer_x, pointer_y;
    uint32_t grab_edges, grab_button;
    struct wlr_keyboard_shortcuts_inhibit_manager_v1* inhibitors;
    struct wlr_pointer_constraints_v1* constraints;
    struct wlr_pointer_constraint_v1* constraint;
    struct wlr_relative_pointer_manager_v1* relative;
    struct wlr_scene_tree* drag_tree;
    struct wl_listener inhibit, inhibitor_destroy, constrain, constraint_destroy, constraint_region;
    struct wl_listener primary, request_drag, start_drag, drag_end, pointer_focus, key_focus;
    uint32_t cycle_modifiers; // Hold focus history stable until the cycle chord is released.
    bool inhibited, split_resize;
    struct wl_listener added, selection, motion, absolute, button, axis, pointer_frame;
    struct wl_listener set_cursor, set_shape;
};

/// The greeter holds the seat during a lock. An optional lock client can
/// observe confirmation but neither its death nor its requests authorize input.
struct Idle {
    struct wlr_idle_notifier_v1* notifier;
    struct wlr_idle_inhibit_manager_v1* inhibit;
    struct wlr_session_lock_manager_v1* locks;
    struct wlr_session_lock_v1* client;
    struct wl_listener request, surface, destroy, inhibitor;
    struct wl_event_source* timer;
    uint64_t activity, blank_ns, lock_ns;
    uint32_t lock_layout;
    bool inhibited, blanked, parked, locking, confirmed;
};

/// Monitor order is independent of the window layout inside each workspace.
enum MonitorOrder { ROW, ROW_REVERSE, COLUMN, COLUMN_REVERSE, BAD_ORDER };

struct Desktop {
    struct NativeDesktop* native;
    struct wl_display* display;
    struct wlr_scene* scene;
    struct wlr_output_layout* layout;
    struct wlr_renderer* renderer;
    struct wlr_allocator* allocator;
    struct wl_list outputs, views, pointers, shells;
    struct wl_global* shell_api;
    unsigned layout_observers, overlap_observers;
    struct wl_event_source* layout_idle;
    struct wlr_xwayland* xwayland;
    struct wl_listener xwindow, xready, xstart, xstop;
    struct wlr_box xwork;
    char* xauthority;
    uint64_t last_output, last_space, last_view;
    struct Overview* overview;
    struct wlr_ext_workspace_manager_v1* spaces;
    struct wlr_xdg_activation_v1* activation;
    struct wl_listener workspace_commit, activate;
    struct wl_event_source* reconcile;
    struct wl_listener layout_changed;
    enum MonitorOrder order;
    bool positioning, placing, manual_layout, draining, has_mirrors;
    struct Output* primary;
    struct MonitorManager* monitors;
    bool x11_native;
    uint32_t x11_preference; ///< Confirmed policy only. A trial cannot retune a new X server.
    uint32_t x11_scale120;   ///< Frozen once the X server starts.
    struct wlr_backend* backend;
    struct Output* current;
    struct Input input;
    struct Idle idle;
    struct wl_listener capture_session;
    struct Region* region;
    struct Screenshot* saving;
    struct wl_event_source* saved;
    bool allow_stream, review_next;
    struct Shortcuts* bindings;
    struct Prompt* prompt;
    struct wl_resource* launcher_owner;
    struct Launcher* launcher;
    bool trace_launcher;
    struct wl_array launcher_samples;
    struct Media* media;
    struct Microphone* microphone;
    struct wl_list actions;
    struct wlr_xdg_shell* xdg;
    struct wlr_layer_shell_v1* layer_shell;
    struct wlr_server_decoration_manager* legacy_frames;
    struct wl_listener new_legacy_frame;
    struct wlr_xdg_decoration_manager_v1* decorations;
    struct wlr_foreign_toplevel_manager_v1* tasks;
    struct DecorationTheme decor_theme;
    struct appearance_themes appearance;
    struct wl_event_source* appearance_reload;
    struct wl_list appearance_bindings;
    FT_Library fonts;
    FT_Face title_font;
    unsigned title_advance;
    struct wl_listener new_decoration, toplevel, popup, layer;
    struct wl_listener keyboard_grab_begin, keyboard_grab_end;
    bool terminal_disabled, running;
    struct Child panel_child;
    const char* panel_path;
    bool panel_mapped;   // This launch produced a first layer buffer.
    bool panel_recovery; // Request a simpler renderer after an early failure.
    struct wl_event_source* panel_retry;
    sigset_t child_mask;

    // Opt-in latency diagnostics. Production does not allocate these arrays.
    struct FrameProbe probe;
    struct PanelProbe* panel_probe;
    uint64_t panel_commits;
    struct KeyForward* key_forwards;
    size_t key_count, key_capacity, key_batch_start;
    uint64_t last_frame_start, last_frame_end, last_frame_cpu;
    struct NativeFrameTiming last_frame_timing;
    struct wl_client* key_flush_client;
    bool key_flush, game_frame_delay;
    int status;
};

static inline struct Output* view_output(const struct View* view) {
    return view->space ? view->space->output : view->monitor;
}

static inline bool is_fullscreen(const struct View* view) {
    return view->space && view->space->full == view;
}

static inline void subscribe(struct wl_signal* signal, struct wl_listener* listener,
                             wl_notify_func_t notify) {
    listener->notify = notify;
    wl_signal_add(signal, listener);
}

// trace.c
uint64_t clock_sample(clockid_t clock);
uint64_t probe_clock(void);
void flush_key_batch(void* opaque);
void probe_key(struct Desktop* desktop, uint32_t time);
void probe_commit(struct wl_listener* listener, void* data);
bool init_probe(struct FrameProbe* probe, const char* count);
void finish_probe(struct FrameProbe* probe);
/// Optional launch-to-map and quiet-period counters. Called on the Wayland thread.
void probe_panel_start(struct Desktop* desktop);
/// First offer of layer shell to the private connection, then first layer creation.
void probe_panel_registry(struct PanelProbe* probe);
void probe_panel_layer(struct PanelProbe* probe);
void probe_panel_map(struct Desktop* desktop);
void probe_panel_stop(struct Desktop* desktop);

// xwayland.c
/// Publish a private session cookie and a lazy local X listener before launching clients.
bool start_xwayland(struct Desktop* desktop, struct wlr_compositor* compositor);
/// Disconnect the XWM and clients before retiring the seat and Wayland display.
void stop_xwayland(struct Desktop* desktop);
/// Publish the logical bounds of the active work areas to the current X server.
void xwayland_workarea(struct Desktop* desktop);

// xwindow.c
/// Manage an X window across zero or more associated Wayland surfaces.
void new_xwindow(struct wl_listener* listener, void* data);
/// Apply TVVT placement in X root coordinates. Force acknowledges a client request.
void configure_xwindow(struct View* view, int width, int height, bool force);

// decorations.c
void new_legacy_frame(struct wl_listener* listener, void* data);
void find_legacy_frame(struct View* view);
bool framed(const struct View* view);
int button_left(const struct DecorationTheme* theme, int width, int index);
void paint_frame(struct View* view);
void select_decoration(struct View* view);
void new_decoration(struct wl_listener* listener, void* data);
void load_decoration_theme(struct Desktop* desktop);

// taskbar.c
void publish_task(struct View* view);
void title_changed(struct wl_listener* listener, void* data);
void app_id_changed(struct wl_listener* listener, void* data);
void add_task(struct View* view);
void remove_task(struct View* view);

// Only decorative labels may omit a suffix. A decision needs the entire
// question and its available responses visible on the same frame.
enum LabelFit { CLIP_LABEL, REQUIRE_FULL_LABEL };

bool label_buffer(struct Output* output, struct wlr_scene_buffer* node, const char* text,
                  uint32_t color, int width, int height, enum LabelFit fit);

// media.c. Intent and cancellation are shell-resource scoped. Only a
// compositor-owned, presented prompt can authorize the one-shot operation.
void request_media(struct Desktop*, struct wl_resource*, uint32_t cookie, const char* partition,
                   const char* operation, const char* attachment);
void cancel_media(struct Desktop*, struct wl_resource*, uint32_t cookie);
void stop_media(struct Desktop*);
void start_microphone(struct Desktop*);
void stop_microphone(struct Desktop*);
void audio_shortcut(struct Desktop*, const char* action);

// shortcuts.c, prompt.c
int check_shortcuts(const char* file);
int list_shortcuts(void);
bool load_shortcuts(struct Desktop* desktop);
void free_shortcuts(struct Desktop* desktop);
bool handle_shortcut(struct Desktop* desktop, struct wlr_keyboard* device, uint32_t keycode);
bool register_actions(struct Desktop* desktop);
bool action_configured(struct Desktop* desktop, const char* name);
void notify_action(struct Desktop* desktop, const char* name);
void revoke_actions(struct Desktop* desktop);
bool start_prompt(struct Desktop* desktop, const char* label, void (*done)(void*, bool),
                  void* data);
bool prompt_available(struct Desktop* desktop);
void cancel_prompt(struct Desktop* desktop);
void prompt_key(struct Desktop* desktop, struct wlr_keyboard* device, uint32_t code);

/// Report final positions once after a batch of layer or window changes.
void queue_layout_report(struct Desktop* desktop);
/// Tell the private shell to toggle Edit Mode, or cancel it for seat retirement.
bool edit_layout(struct Desktop* desktop, const char* output);

// launcher.c. The Wayland thread owns the offer and each temporary opening.
/// Offer or withdraw a launcher on the supervised shell connection.
void subscribe_launcher(struct wl_client*, struct wl_resource*, uint32_t enabled);
/// Finish a matching opening. A late reply cannot dismiss its successor.
void finish_launcher(struct wl_client*, struct wl_resource*, uint32_t serial, uint32_t activate);
/// Open on the selected panel's monitor (empty for focused) or toggle closed.
bool open_launcher(struct Desktop* desktop, const char* name);
void launcher_output_lost(struct Output* output);
void close_launcher(struct Desktop* desktop);
/// Optional timing only. No query text, keycodes or window titles are recorded.
void trace_launcher(struct Desktop* desktop, char event);
void report_launcher(struct Desktop* desktop);
void map_launcher(struct Panel* panel);
/// Reuse a disabled layer only on the same live output and supervised connection.
void resume_launcher(struct wl_client*, struct wl_resource*, uint32_t serial, uint32_t layer);
/// Pace a retained layer only while the shell is preparing a fresh presentation.
void launcher_commit(struct Panel* panel);
struct Panel* launcher_focus(struct Desktop* desktop);
/// Hold input for the requested surface only until its first map.
bool pending_launcher_key(struct Desktop*, struct wlr_keyboard*,
                          const struct wlr_keyboard_key_event*);

// pointer.c
bool start_protocols(struct Desktop* desktop);
void stop_protocols(struct Desktop* desktop);
void refresh_constraints(struct Desktop* desktop);
void move_pointer(struct Desktop* desktop, struct wlr_input_device* device, uint32_t time,
                  double dx, double dy, double raw_dx, double raw_dy);

// overview.c and effects.c
int toggle_overview(struct Desktop* desktop);
void close_overview(struct Desktop* desktop);
void refresh_overview(struct Desktop* desktop);
void preview_commit(struct View* view);
void overview_key(struct Desktop* desktop, xkb_keysym_t key, uint32_t mods);
void overview_scroll(struct Desktop* desktop, bool back);
void overview_motion(struct Desktop* desktop);
void overview_click(struct Desktop* desktop, bool press);
bool animate_cards(struct Output* output, uint64_t now);
bool animate(struct Output* output);
void workspace_feedback(struct Output* output);
void stop_transition(struct Output* output);

// capture.c and screenshot.c
bool start_capture(struct Desktop* desktop);
void stop_capture(struct Desktop* desktop);
void revoke_output(struct Output* output);
void revoke_capture(struct Desktop* desktop);
bool commit_scene(struct Output* output);
void deliver_captures(struct Output* output);
int share_settings(struct Desktop* desktop);
int screenshot(struct Desktop* desktop, bool select);
bool select_region(struct Desktop* desktop, bool press);
void move_region(struct Desktop* desktop);
void cancel_region(struct Desktop* desktop);
void finish_screenshots(struct Desktop* desktop);
int request_shot(struct Output* output, struct wlr_box pixels);
bool save_shot(struct Desktop* desktop, const uint32_t* pixels, size_t pitch, struct wlr_box region,
               enum wl_output_transform transform);
void dismiss_prompt(struct Desktop* desktop, void* data);
bool review_prompt(struct Desktop* desktop, const char* label, void (*done)(void*, bool),
                   void* data);
bool capture_prompt(struct Desktop* desktop, const char* label, void (*done)(void*, bool),
                    void* data);
void prompt_submitted(struct Output* output);
void prompt_visible(struct Output* output);

// idle.c
bool start_idle(struct Desktop* desktop);
void stop_idle(struct Desktop* desktop);
void refresh_idle(struct Desktop* desktop);
bool idle_activity(struct Desktop* desktop);
bool private_lock(const struct Desktop* desktop, const struct wl_global* global);
void reload_lock_style(struct Desktop* desktop);
int set_lock_style(struct Desktop* desktop, const char* style);
int protect_login(struct Desktop* desktop);
int idle_power(struct Desktop* desktop, const char* mode);
void update_shield(struct Output* output);

// input.c
void enter_keyboard(struct Desktop* desktop, struct wlr_surface* surface, bool grabbed_popup);
void repick_pointer(struct Desktop*);
void update_pointer(struct Desktop* desktop, uint32_t time);
void request_selection(struct wl_listener* listener, void* data);
void begin_grab(struct View* view, uint32_t edges);
void end_grab(struct Desktop* desktop);
bool refresh_cursor_theme(struct Desktop* desktop);
bool start_input(struct Desktop* desktop, struct wlr_backend* backend,
                 struct wlr_output_layout* layout);
void stop_input(struct Desktop* desktop);

// workspace.c
bool start_workspaces(struct Desktop* desktop);
void stop_workspaces(struct Desktop* desktop);
struct Workspace* new_workspace(struct Output* output);
void destroy_workspace(struct Workspace* space);
void schedule_spaces(struct Desktop* desktop);
void show_workspace(struct Workspace* space);
void select_workspace(struct Workspace* space);
void move_to_space(struct View* view, struct Workspace* target, bool follow);
void migrate_spaces(struct Output* from, struct Output* to);
void restore_focus(struct Output* output, struct View* except);
void finish_cycle(struct Desktop* desktop);
int workspace_action(struct Desktop* desktop, const char* action, const char* argument);
void track_workspace(struct View* view);
void forget_workspace(struct View* view);
struct View* view_for_surface(struct wlr_surface* surface);

// tiling.c
void untile(struct View* view);
void reflow(struct Workspace* space);
void tile_changed(struct View* view);
int tiling_action(struct Desktop* desktop, const char* action, const char* argument);
bool resize_split(struct View* view, uint32_t edges, bool apply);

// placement.c
struct SizeHints {
    int min_w, min_h, max_w, max_h, extra_w, extra_h;
};
struct SizeHints size_hints(struct View* view);
int clamp_axis(int64_t value, int minimum, int maximum);
void place_window(struct View* view);
struct View* parent_view(struct View* view);
struct View* modal_target(struct View* view);
bool parse_zone(const char* name, struct wlr_box* zone);
struct wlr_box zone_box(struct Output* output, struct wlr_box zone);
int snap(struct View* view, const char* name);
void update_preview(struct View* view);

// view.c
/// Attach a managed view to exactly one shell role. Its lifetime ends with
/// xdg_toplevel.destroy or xwayland_surface.dissociate, respectively.
void create_view(struct Desktop* desktop, struct wlr_xdg_toplevel* xdg,
                 struct wlr_xwayland_surface* x11);
const char* view_title(const struct View* view);
const char* view_app_id(const struct View* view);
struct wlr_box view_geometry(const struct View* view);
void close_view(struct View* view);
void notify_maximized(struct View* view);

static inline bool view_ready(const struct View* view) {
    return view->x11 || view->toplevel->base->initialized;
}

/// An ICCCM No Input window may receive clicks without taking the keyboard.
static inline bool view_accepts_focus(const struct View* view) {
    return !view->x11 ||
           wlr_xwayland_surface_icccm_input_model(view->x11) != WLR_ICCCM_INPUT_MODEL_NONE;
}

void focus_view(struct Desktop* desktop, struct View* view);
void toggle_terminal(struct Desktop* desktop);
void layout_view(struct View* view, bool configure);
void set_fullscreen(struct View* view, bool active);
void set_maximized(struct View* view, bool active);
void set_minimized(struct View* view, bool active);
void new_view(struct wl_listener* listener, void* data);

// layer.c
void arrange_layers(struct Output* output);
void keyboard_focus(struct Desktop* desktop, struct Panel* clicked);
void focus_panel_at(struct Desktop* desktop, struct wlr_scene_node* node);
void new_popup(struct wl_listener* listener, void* data);
void watch_popup_grabs(struct Desktop* desktop);
void new_panel(struct wl_listener* listener, void* data);
bool visible_global(const struct wl_client* client, const struct wl_global* global, void* data);

// appearance.c
bool register_settings(struct Desktop* desktop);
void bind_appearance(struct wl_client* client, void* data, uint32_t version, uint32_t id);

// output.c
void arrange(struct Output* output);
void layout_changed(struct wl_listener*, void*);
enum MonitorOrder monitor_order(const char* name);
void map_pointers(struct Desktop* desktop);

// wlroots 0.20 tracks the visibility of a scene buffer in a uint64_t.
// This bounds simultaneous scene outputs, not connectors or saved layouts.
enum { scene_output_capacity = sizeof(uint64_t) * CHAR_BIT };
bool add_output(struct Desktop* desktop, struct wlr_output* wlr, struct NativeDesktop* native,
                int width, int height, uint32_t cadence, struct Output* reuse);
int attach_virtual(struct Desktop* desktop, struct Output* reuse, int width, int height,
                   uint32_t cadence);
void collect_output(struct Output* output);
void announce_outputs(struct Desktop* desktop);
struct Desktop* shell_desktop(struct wl_resource* resource);
void bind_shell(struct wl_client*, void*, uint32_t version, uint32_t id);
int desktop_action(struct Desktop* desktop, const char* name, const char* argument);
void finish_outputs(struct Desktop* desktop);

// session.c
bool launch(struct Desktop* desktop, struct Child* child, const char* path, const char* argument,
            const sigset_t* restore);
bool spawn_application(struct Desktop* desktop, const char* program, const char* argument);
/// Share the display number and authority path with this login's D-Bus activator.
void publish_x11_environment(struct Desktop* desktop);
int configure_output(struct Output* output, uint32_t scale120, uint32_t transform);
int output_action(struct Desktop* desktop, const char* name, const char* arg);
bool terminal_enabled(const struct Desktop* desktop);
void refresh_terminal(struct Output* output);
int restart_panel(void* data);
/// Stop and reap the exact supervised child after disabling the SIGCHLD watcher.
void stop_panel(struct Desktop* desktop);
int stop(int signal, void* data);
int reap(int signal, void* data);

// monitors.c and output.c. All configuration changes run on the Wayland
// thread, independently of ordinary frame submission and presentation.
bool start_monitors(struct Desktop*);
void stop_monitors(struct Desktop*);
void inventory_changed(void* desktop);
void monitors_changed(struct Desktop*);
/// Update Xwayland and Settings without invalidating an in-progress edit.
void monitors_reference_changed(struct Desktop* desktop);
void monitors_power(struct Desktop*, bool visible);
/// Continue a display transaction on the Wayland loop after an outstanding present.
void monitors_frame_retired(struct Desktop*);
void cancel_monitor_preview(struct Desktop*);
int install_layout(struct Desktop*, const struct MonitorLayout*);
void retire_hidden_spaces(struct Desktop*);
/// Promote a former mirror or reactivated connector if the last independent output left.
bool promote_survivor(struct Desktop* desktop);
struct Output* connected_output(struct Desktop*, uint64_t id);

static inline struct wlr_output* connector(struct Output* output) {
    return output->wlr ?: output->standby;
}

// mirror.c
bool present_scene(struct Output*);
bool mirror_frame(struct Output*, struct wlr_buffer*);
void mirror_ready(struct Output*);

// prompt.c
bool monitor_prompt(struct Desktop*, unsigned seconds, void (*done)(void*, bool), void*);
bool monitor_countdown(struct Desktop*, void* context, unsigned seconds);
void prompt_button(struct Desktop*, bool press);
