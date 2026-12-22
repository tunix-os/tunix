// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Run with and without per-monitor terminals. The control channel is the
// normal private shell connection. No fixture globals exist in the compositor.
struct Snapshot {
    unsigned active, detached, terminals, replies;
    int error;
    bool done, side;
    int primary_x, primary_y, secondary_x, secondary_y;
    char primary[32], secondary[32];
};

static void monitor(void* data, struct tvvt_shell_v1* control, const char* slot, const char* name,
                    int32_t x, int32_t y, int32_t width, int32_t height, uint32_t rate,
                    uint32_t terminal) {
    (void)control;
    struct Snapshot* state = data;
    if (*name)
        ++state->active;
    else
        ++state->detached;
    state->terminals += terminal;
    if (*name && width == 700 && height == 520 && rate == 24000) {
        state->side = x == 960 && y == 0;
        state->secondary_x = x;
        state->secondary_y = y;
        snprintf(state->secondary, sizeof(state->secondary), "%s", slot);
    }
    if (*name && width == 960) {
        snprintf(state->primary, sizeof(state->primary), "%s", slot);
        state->primary_x = x;
        state->primary_y = y;
    }
}

static void snapshot_done(void* data, struct tvvt_shell_v1* control) {
    (void)control;
    ((struct Snapshot*)data)->done = true;
}

static void shell_result(void* data, struct tvvt_shell_v1* control, int32_t error) {
    (void)control;
    struct Snapshot* state = data;
    state->error = error;
    ++state->replies;
}

static void outputs_changed(void* data, struct tvvt_shell_v1* control) {
    (void)data;
    (void)control;
}

static void read_outputs(struct Probe* probe, struct Snapshot* state, unsigned terminals) {
    for (unsigned i = 0; i < 200; ++i) {
        state->active = state->detached = state->terminals = 0;
        state->done = state->side = false;
        tvvt_shell_v1_enumerate(probe->control);
        CHECK(wl_display_roundtrip(probe->display) >= 0 && state->done);
        if (state->terminals == terminals)
            return;
        const struct timespec delay = {0, 10000000};
        nanosleep(&delay, NULL);
    }
    CHECK(state->terminals == terminals);
}

static void command(struct Probe* shell, struct Snapshot* state, const char* action,
                    const char* arg, int error) {
    unsigned before = state->replies;
    tvvt_shell_v1_action(shell->control, action, arg);
    CHECK(wl_display_roundtrip(shell->display) >= 0 && state->replies == before + 1 &&
          state->error == error);
}

static void size_is(struct Probe* window, unsigned w, unsigned h) {
    for (int i = 0; i < 4; ++i) {
        CHECK(wl_display_roundtrip(window->display) >= 0);
        if (window->width == w && window->height == h)
            break;
    }
    if (window->width != w || window->height != h)
        fprintf(stderr, "expected %u x %u, got %u x %u\n", w, h, window->width, window->height);
    CHECK(window->width == w && window->height == h);
    paint(window, 0x476193);
    CHECK(wl_display_roundtrip(window->display) >= 0);
}

static void verify_zones(struct Probe* shell, struct Snapshot* state, struct Probe* window) {
    command(shell, state, "snap", "left", 0);
    size_is(window, 474, 568);
    command(shell, state, "snap", "up-right", 0);
    size_is(window, 474, 268);
    command(shell, state, "snap", "65,0,35,100", 0);
    size_is(window, 330, 568);
    command(shell, state, "snap", "65,0,36,100", EINVAL);
    command(shell, state, "snap", "restore", 0);
    size_is(window, 634, 368);
    struct Probe client = {0};
    struct xdg_toplevel* top = open_window(&client, false, "fixture.csd", "Custom frame");
    size_is(&client, 640, 400);
    command(shell, state, "snap", "down-left", 0);
    size_is(&client, 480, 300);
    command(shell, state, "snap", "restore", 0);
    command(shell, state, "layout", "binary", 0);
    size_is(window, 474, 568);
    size_is(&client, 480, 600);
    command(shell, state, "ratio", "35", 0);
    size_is(&client, 624, 600);
    command(shell, state, "split", "vertical", 0);
    size_is(&client, 960, 390);
    command(shell, state, "floating", "", 0);
    size_is(&client, 640, 400);
    size_is(window, 954, 568);
    command(shell, state, "floating", "", 0);
    command(shell, state, "swap", "", 0);
    size_is(&client, 960, 210);
    xdg_toplevel_set_min_size(top, 0, 400);
    wl_surface_commit(client.surface);
    size_is(&client, 960, 400);
    xdg_toplevel_set_min_size(top, 0, 0);
    wl_surface_commit(client.surface);
    size_is(&client, 960, 210);
    command(shell, state, "layout", "stacking", 0);
    size_is(&client, 640, 400);
    size_is(window, 634, 368);
    command(shell, state, "layout", "binary", 0);
    size_is(&client, 960, 210);
    // Start a client-decoration resize, move the separator, then destroy
    // the grabbed client before releasing the physical pointer button.
    bool crash = !strcmp(getenv("TVVT_VIRTUAL"), "wallpaper");
    if (crash) {
        static const struct wl_pointer_listener events = {
            .enter = hover,
            .leave = leave,
            .button = press,
            .motion = motion,
            .frame = frame,
        };
        struct wl_pointer* pointer = wl_seat_get_pointer(client.seat);
        CHECK(!wl_pointer_add_listener(pointer, &events, &client));
        CHECK(wl_display_roundtrip(client.display) >= 0);
        // The host compositor overlaps the two nested outputs. Synchronize
        // with a visible point on the first output before pressing.
        char capture[256];
        snprintf(capture, sizeof(capture), "%s/capture", directory);
        paint(&client, 0x307d5f);
        expect_pixel(capture, 920, 114, 0x307d5f);
        request_pointer("split.begin");
        while (!client.button)
            CHECK(wl_display_dispatch(client.display) >= 0);
        xdg_toplevel_resize(top, client.seat, client.button, XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM);
        while (!client.resizing)
            CHECK(wl_display_dispatch(client.display) >= 0);
        request_pointer("split.resize");
        while (client.height == 210)
            CHECK(wl_display_dispatch(client.display) >= 0);
        CHECK(client.height > 210 && client.resizing);
    }
    wl_display_disconnect(client.display);
    for (int i = 0; i < 30 && !window->activated; ++i)
        CHECK(wl_display_roundtrip(window->display) >= 0);
    CHECK(window->activated);
    size_is(window, 954, 568);
    if (crash)
        request_pointer("split.cancel");
    command(shell, state, "layout", "stacking", 0);
    size_is(window, 634, 368);
}

#include "scaling.h"

// A maximized window changes its client extent on each move. This catches
// a shell inventory changing while the window still belongs to the old head.
static void verify_order(struct Probe* panel, struct Snapshot* state, struct Probe* window) {
    const unsigned terminals = state->terminals;
    command(panel, state, "monitor-layout", "invalid", EINVAL);
    command(panel, state, "maximize", "", 0);
    size_is(window, 954, 568);
    command(panel, state, "monitor-layout", "column", 0);
    read_outputs(panel, state, terminals);
    CHECK(!state->secondary_x && state->secondary_y == 600);
    command(panel, state, "move-monitor", "down", 0);
    size_is(window, 694, 488);
    command(panel, state, "move-monitor", "up", 0);
    size_is(window, 954, 568);
    command(panel, state, "monitor-layout", "column-reverse", 0);
    read_outputs(panel, state, terminals);
    CHECK(!state->primary_x && state->primary_y == 520 && !state->secondary_y);
    command(panel, state, "move-monitor", "up", 0);
    size_is(window, 694, 488);
    command(panel, state, "monitor-layout", "row-reverse", 0);
    read_outputs(panel, state, terminals);
    CHECK(state->primary_x == 700 && !state->primary_y && !state->secondary_x);
    command(panel, state, "move-monitor", "right", 0);
    size_is(window, 954, 568);
    command(panel, state, "monitor-layout", "row", 0);
    read_outputs(panel, state, terminals);
    CHECK(state->side && !state->primary_x);
    command(panel, state, "maximize", "", 0);
    size_is(window, 634, 368);
}

static int virtual_panel(bool wallpaper) {
    log_file = stderr;
    struct Spaces spaces = {0};
    wl_list_init(&spaces.entries);
    struct Probe probe = {.spaces = &spaces};
    struct Snapshot state = {0};
    static const struct tvvt_shell_v1_listener events = {
        .monitor = monitor,
        .done = snapshot_done,
        .result = shell_result,
        .changed = outputs_changed,
    };
    connect_display(&probe);
    CHECK(probe.control && !tvvt_shell_v1_add_listener(probe.control, &events, &state));
    read_outputs(&probe, &state, !wallpaper);
    CHECK(state.active == 1 && state.primary[0]);
    verify_spaces(&probe);
    struct wl_output* primary = probe.output;
    tvvt_shell_v1_attach(probe.control, "", -1, 400, 0);
    CHECK(wl_display_roundtrip(probe.display) >= 0 && state.replies == 1 && state.error == EINVAL);
    tvvt_shell_v1_attach(probe.control, "", 700, 520, 24000);
    read_outputs(&probe, &state, wallpaper ? 0 : 2);
    CHECK(state.side && state.replies == 2 && !state.error && state.active == 2);
    CHECK(spaces.groups == 2);
    struct Probe window = {0};
    open_window(&window, true, "fixture.migrate", "Move me");
    paint(&window, 0x476193);
    CHECK(wl_display_roundtrip(window.display) >= 0 && window.activated);
    verify_zones(&probe, &state, &window);
    verify_order(&probe, &state, &window);
    tvvt_shell_v1_action(probe.control, "move-monitor", "right");
    CHECK(wl_display_roundtrip(probe.display) >= 0 && !state.error);
    verify_scale(&probe, &state, &window);
    struct wl_output* side = probe.output;
    CHECK(side != primary);
    tvvt_shell_v1_detach(probe.control, side);
    read_outputs(&probe, &state, wallpaper ? 0 : 2);
    CHECK(wl_display_roundtrip(window.display) >= 0 && window.activated);
    wl_display_disconnect(window.display);
    CHECK(wl_display_roundtrip(probe.display) >= 0 && spaces.groups == 1);
    CHECK(state.active == 1 && state.detached == (unsigned)!wallpaper && !state.error);
    if (!wallpaper) {
        // Restore the exact slot, then explicitly retire it while detached.
        tvvt_shell_v1_attach(probe.control, state.secondary, 700, 520, 24000);
        read_outputs(&probe, &state, 2);
        CHECK(!state.error && state.side && state.active == 2);
        tvvt_shell_v1_retire(probe.control, state.secondary);
        CHECK(wl_display_roundtrip(probe.display) >= 0 && state.error == EBUSY);
        tvvt_shell_v1_detach(probe.control, probe.output);
        tvvt_shell_v1_retire(probe.control, state.secondary);
        read_outputs(&probe, &state, 1);
        CHECK(!state.error && state.active == 1 && !state.detached);
        tvvt_shell_v1_attach(probe.control, state.secondary, 700, 520, 24000);
        CHECK(wl_display_roundtrip(probe.display) >= 0 && state.error == ENOENT);

        // Do not wait for a buffer from tvvtt. Disconnect as soon as the
        // output is advertised, including while its child is starting. The
        // initial configure or map may still be queued at withdrawal.
        for (unsigned i = 0; i < 3; ++i) {
            struct wl_output* previous = probe.output;
            // Capture the new opaque ID in the same roundtrip as attach.
            // An earlier retired slot cannot name the next 700x520 output.
            state.active = state.detached = state.terminals = 0;
            state.done = state.side = false;
            tvvt_shell_v1_attach(probe.control, "", 700, 520, 24000);
            tvvt_shell_v1_enumerate(probe.control);
            CHECK(wl_display_roundtrip(probe.display) >= 0 && !state.error && state.done);
            CHECK(previous != probe.output && state.side && state.active == 2);
            tvvt_shell_v1_detach(probe.control, probe.output);
            read_outputs(&probe, &state, 2);
            CHECK(!state.error && state.active == 1 && state.detached == 1);
            tvvt_shell_v1_attach(probe.control, state.secondary, 700, 520, 24000);
            read_outputs(&probe, &state, 2);
            CHECK(!state.error && state.active == 2 && state.side);
            tvvt_shell_v1_detach(probe.control, probe.output);
            tvvt_shell_v1_retire(probe.control, state.secondary);
            read_outputs(&probe, &state, 1);
            CHECK(!state.error && state.active == 1 && !state.detached);
        }
    }
    tvvt_shell_v1_detach(probe.control, primary);
    read_outputs(&probe, &state, !wallpaper);
    CHECK(!state.active && state.detached == 1 && !state.error);
    tvvt_shell_v1_attach(probe.control, state.primary, 640, 480, 75000);
    read_outputs(&probe, &state, !wallpaper);
    CHECK(state.active == 1 && !state.detached && !state.error);
    request_pointer(wallpaper ? "wallpaper.ready" : "mobile.ready");
    for (;;)
        pause();
}

static bool virtual_session(bool wallpaper, int seat) {
    const char* name = wallpaper ? "wallpaper" : "mobile";
    pid_t desktop = fork();
    if (!desktop) {
        setenv("TVVT_VIRTUAL", name, 1);
        execl("/usr/bin/tvvt-wc", "tvvt-wc", "--socket", name, "--panel",
              "/usr/bin/tvvt-desktop-probe", wallpaper ? "--no-terminal" : NULL, NULL);
        _exit(127);
    }
    CHECK(desktop > 0);
    char path[256];
    snprintf(path, sizeof(path), "%s/%s.ready", directory, name);
    const char* steps[] = {"split.begin", "split.resize", "split.cancel"};
    unsigned step = 0;
    for (unsigned tick = 0; tick < 250; ++tick) {
        if (wallpaper && step < sizeof(steps) / sizeof(*steps)) {
            char event[256];
            snprintf(event, sizeof(event), "%s/%s", directory, steps[step]);
            if (!access(event, F_OK)) {
                if (!step) {
                    inject(seat, TU_SEAT_MOTION, -1500, -1500);
                    inject(seat, TU_SEAT_MOTION, 920, 114);
                    inject(seat, TU_SEAT_BUTTON, 0x110, 1);
                } else if (step == 1)
                    inject(seat, TU_SEAT_MOTION, 0, 140);
                else {
                    inject(seat, TU_SEAT_MOTION, 20, 5);
                    inject(seat, TU_SEAT_BUTTON, 0x110, 0);
                }
                step++;
            }
        }
        if (!access(path, F_OK))
            return stop_child(desktop);
        const struct timespec delay = {0, 20000000};
        nanosleep(&delay, NULL);
    }
    fprintf(stderr, "Timed out in %s after %u split events\n", name, step);
    stop_child(desktop);
    return false;
}
