// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

static void preferred(void* data, struct wp_fractional_scale_v1* scale, uint32_t value) {
    (void)scale;
    ((struct Probe*)data)->scale = value;
}

static void sync_output(void* data, struct wp_presentation_feedback* feedback,
                        struct wl_output* output) {
    (void)data;
    (void)feedback;
    (void)output;
}

static void presented(void* data, struct wp_presentation_feedback* feedback, uint32_t hi,
                      uint32_t lo, uint32_t ns, uint32_t refresh, uint32_t seq_hi, uint32_t seq_lo,
                      uint32_t flags) {
    (void)feedback;
    (void)refresh;
    (void)seq_hi;
    (void)seq_lo;
    CHECK((hi || lo || ns) && ns < 1000000000 && !flags);
    ((struct Probe*)data)->presented = true;
}

static void verify_scale(struct Probe* shell, struct Snapshot* state, struct Probe* window) {
    CHECK(window->viewporter && window->fractional && window->feedback);
    struct wp_fractional_scale_v1* scale =
        wp_fractional_scale_manager_v1_get_fractional_scale(window->fractional, window->surface);
    static const struct wp_fractional_scale_v1_listener listener = {preferred};
    CHECK(!wp_fractional_scale_v1_add_listener(scale, &listener, window));
    struct wp_viewport* viewport = wp_viewporter_get_viewport(window->viewporter, window->surface);
    command(shell, state, "rotate", "300", EINVAL);
    command(shell, state, "scale", "0", EINVAL);
    command(shell, state, "scale", "125", 0);
    // The default floating frame is 640x400. Fit it into 560x416 logical
    // pixels and recover the original size on returning to the larger head.
    size_is(window, 554, 368);
    command(shell, state, "move-monitor", "left", 0);
    size_is(window, 634, 368);
    command(shell, state, "move-monitor", "right", 0);
    size_is(window, 554, 368);
    command(shell, state, "maximize", "", 0);
    size_is(window, 554, 384); // 700x520 / 1.25 less the frame.
    CHECK(window->scale == 150);
    command(shell, state, "rotate", "90", 0);
    size_is(window, 410, 528);
    static const struct wp_presentation_feedback_listener report = {
        .sync_output = sync_output,
        .presented = presented,
    };
    struct wp_presentation_feedback* feedback =
        wp_presentation_feedback(window->feedback, window->surface);
    CHECK(!wp_presentation_feedback_add_listener(feedback, &report, window));
    wp_viewport_set_destination(viewport, 410, 528);
    window->width = 513;
    window->height = 660;
    paint(window, 0x884432);
    while (!window->presented)
        CHECK(wl_display_dispatch(window->display) >= 0);
    wp_viewport_destroy(viewport);
    command(shell, state, "move-monitor", "left", 0);
    size_is(window, 954, 568);
    CHECK(window->scale == 120);
    command(shell, state, "move-monitor", "right", 0);
    size_is(window, 410, 528);
    CHECK(window->scale == 150);
    command(shell, state, "rotate", "0", 0);
    command(shell, state, "scale", "100", 0);
    command(shell, state, "maximize", "", 0);
    size_is(window, 634, 368);
}
