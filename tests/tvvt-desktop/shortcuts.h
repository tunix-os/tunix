// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

static void action_state(void* data, struct tvvt_action_v1* action, uint32_t state) {
    (void)action;
    ((struct Probe*)data)->approved = state + 1;
}

static void action_activated(void* data, struct tvvt_action_v1* action) {
    (void)action;
    ++((struct Probe*)data)->fired;
}

static void active(void* data, struct zwp_keyboard_shortcuts_inhibitor_v1* inhibitor) {
    (void)inhibitor;
    ((struct Probe*)data)->inhibited = true;
}

static void inactive(void* data, struct zwp_keyboard_shortcuts_inhibitor_v1* inhibitor) {
    (void)inhibitor;
    ((struct Probe*)data)->inhibited = false;
}

static void verify_shortcuts(struct Probe* a, struct Probe* b) {
    CHECK(b->entered && !a->entered && a->actions && b->inhibitors);
    static const struct tvvt_action_v1_listener events = {action_state, action_activated};
    struct tvvt_action_v1* action =
        tvvt_action_manager_v1_subscribe(a->actions, a->surface, a->serial, "sample");
    CHECK(!tvvt_action_v1_add_listener(action, &events, a));
    CHECK(wl_display_roundtrip(a->display) >= 0 && a->approved == 1);
    tvvt_action_v1_destroy(action);
    request_pointer("alt-tab");
    while (!a->entered)
        CHECK(wl_display_dispatch(a->display) >= 0);
    CHECK(wl_display_roundtrip(b->display) >= 0 && !b->entered);
    request_pointer("alt-tab-back");
    while (!b->entered)
        CHECK(wl_display_dispatch(b->display) >= 0);

    // Ctrl+Tab is user-configured. With three windows, promoting every
    // intermediate choice would just alternate between the two newest.
    struct Probe third = {0};
    open_window(&third, true, "fixture.third", "Third");
    paint(&third, 0x193c65);
    CHECK(wl_display_roundtrip(third.display) >= 0 && third.entered);
    CHECK(wl_display_roundtrip(a->display) >= 0 && !a->entered);
    request_pointer("ctrl-cycle");
    while (!a->entered)
        CHECK(wl_display_dispatch(a->display) >= 0);
    // Drain focus changes and acknowledge pending configures before
    // detaching the buffer. Unmapping invalidates older XDG serials.
    CHECK(wl_display_roundtrip(third.display) >= 0 && !third.entered);
    CHECK(wl_display_roundtrip(a->display) >= 0 && a->entered);
    wl_surface_attach(third.surface, NULL, 0, 0);
    wl_surface_commit(third.surface);
    CHECK(wl_display_roundtrip(third.display) >= 0);
    wl_display_disconnect(third.display);
    CHECK(wl_display_roundtrip(b->display) >= 0 && !b->entered);
    request_pointer("ctrl-return");
    while (!b->entered)
        CHECK(wl_display_dispatch(b->display) >= 0);
    static const struct zwp_keyboard_shortcuts_inhibitor_v1_listener inhibited = {active, inactive};
    struct zwp_keyboard_shortcuts_inhibitor_v1* inhibitor =
        zwp_keyboard_shortcuts_inhibit_manager_v1_inhibit_shortcuts(b->inhibitors, b->surface,
                                                                    b->seat);
    CHECK(!zwp_keyboard_shortcuts_inhibitor_v1_add_listener(inhibitor, &inhibited, b));
    CHECK(wl_display_roundtrip(b->display) >= 0 && b->inhibited);
    request_pointer("inhibit");
    while (b->shortcut < 2)
        CHECK(wl_display_dispatch(b->display) >= 0);
    zwp_keyboard_shortcuts_inhibitor_v1_destroy(inhibitor);
    // Approval must identify the whole action. The F8 action from run.sh
    // is wider than the current monitor, even at the smallest title style.
    char wide[161];
    memset(wide, '0', sizeof(wide) - 1);
    wide[sizeof(wide) - 1] = 0;
    action = tvvt_action_manager_v1_subscribe(b->actions, b->surface, b->serial, wide);
    CHECK(!tvvt_action_v1_add_listener(action, &events, b));
    CHECK(wl_display_roundtrip(b->display) >= 0 && b->approved == 1 && b->entered);
    tvvt_action_v1_destroy(action);
    b->approved = 0;
    action = tvvt_action_manager_v1_subscribe(b->actions, b->surface, b->serial, "sample");
    CHECK(!tvvt_action_v1_add_listener(action, &events, b));
    CHECK(wl_display_roundtrip(b->display) >= 0 && !b->approved && !b->entered);
    request_pointer("allow");
    while (!b->approved)
        CHECK(wl_display_dispatch(b->display) >= 0);
    CHECK(b->approved == 2);
    request_pointer("fire");
    while (!b->fired)
        CHECK(wl_display_dispatch(b->display) >= 0);
    CHECK(wl_display_roundtrip(b->display) >= 0 && b->fired == 1 && b->shortcut == 2);
}
