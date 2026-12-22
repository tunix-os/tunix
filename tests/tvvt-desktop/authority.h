// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// One-use activation must follow a live input serial and its issuing surface.
// A second connection may redeem the token. A stale token cannot steal focus.
static void token_ready(void* data, struct xdg_activation_token_v1* token, const char* name) {
    (void)token;
    *(char**)data = strdup(name);
}

static char* activation_token(struct Probe* issuer, uint32_t serial) {
    static const struct xdg_activation_token_v1_listener events = {.done = token_ready};
    struct xdg_activation_token_v1* token =
        xdg_activation_v1_get_activation_token(issuer->activation);
    char* text = NULL;
    CHECK(token && !xdg_activation_token_v1_add_listener(token, &events, &text));
    xdg_activation_token_v1_set_serial(token, serial, issuer->seat);
    xdg_activation_token_v1_set_surface(token, issuer->surface);
    xdg_activation_token_v1_commit(token);
    CHECK(wl_display_roundtrip(issuer->display) >= 0 && text);
    xdg_activation_token_v1_destroy(token);
    return text;
}

static void activate(struct Probe* receiver, const char* token, bool expect) {
    xdg_activation_v1_activate(receiver->activation, token, receiver->surface);
    CHECK(wl_display_roundtrip(receiver->display) >= 0 && receiver->entered == expect);
}

static void verify_activation(struct Probe* a, struct Probe* b) {
    CHECK(b->entered && !a->entered && a->activation && b->activation);
    char* bad = activation_token(b, 0);
    activate(a, bad, false);
    free(bad);
    char* good = activation_token(b, b->serial);
    activate(a, good, true);
    char* back = activation_token(a, a->serial);
    activate(b, back, true);
    activate(a, good, false);
    free(back);
    free(good);
}

static void idled(void* data, struct ext_idle_notification_v1* notice) {
    (void)notice;
    *(int*)data = 1;
}

static void resumed(void* data, struct ext_idle_notification_v1* notice) {
    (void)notice;
    *(int*)data = 2;
}

static void lock_done(void* data, struct ext_session_lock_v1* lock) {
    (void)lock;
    *(int*)data = 1;
}

static void lock_finished(void* data, struct ext_session_lock_v1* lock) {
    (void)lock;
    *(int*)data = -1;
}

static void lock_size(void* data, struct ext_session_lock_surface_v1* surface, uint32_t serial,
                      uint32_t width, uint32_t height) {
    CHECK(width && height);
    ext_session_lock_surface_v1_ack_configure(surface, serial);
    *(bool*)data = true;
}

// Run as the compositor's private panel. A second connection models a regular
// app, even in the same process. Test input suppression through an unlock
// request and loss of the requesting shell, both without authenticating.
static int qualify_shell(void) {
    static const struct ext_idle_notification_v1_listener activity = {idled, resumed};
    static const struct ext_session_lock_v1_listener locks = {lock_done, lock_finished};
    static const struct ext_session_lock_surface_v1_listener configure = {lock_size};
    struct Probe panel = {0}, app = {0};
    connect_display(&panel);
    CHECK(panel.locks && panel.control && panel.layer && panel.output);
    CHECK(!chdir(getenv("XDG_RUNTIME_DIR")));
    if (!unlink("locked-marker")) {
        fprintf(stderr, "TVVT panel restarted on protected seat\n");
        while (wl_display_dispatch(panel.display) >= 0) {
        }
        return 0;
    }
    CHECK(errno == ENOENT);
    open_window(&app, true, "fixture.activity", "Presentation");
    paint(&app, 0xd54060);
    CHECK(wl_display_roundtrip(app.display) >= 0 && app.entered);
    CHECK(!app.locks && app.inhibit_idle && app.idle);
    struct zwp_idle_inhibitor_v1* keep =
        zwp_idle_inhibit_manager_v1_create_inhibitor(app.inhibit_idle, app.surface);
    int idle = 0;
    struct ext_idle_notification_v1* signal =
        ext_idle_notifier_v1_get_idle_notification(app.idle, 350, app.seat);
    CHECK(keep && signal && !ext_idle_notification_v1_add_listener(signal, &activity, &idle));
    CHECK(wl_display_roundtrip(app.display) >= 0);
    sleep(2);
    CHECK(wl_display_roundtrip(app.display) >= 0 && !idle);
    fprintf(stderr, "TVVT visible inhibitor active\n");

    // A retained inhibitor on an unmapped surface cannot keep the seat awake.
    wl_surface_attach(app.surface, NULL, 0, 0);
    wl_surface_commit(app.surface);
    while (!idle)
        CHECK(wl_display_dispatch(app.display) >= 0);
    fprintf(stderr, "TVVT hidden inhibitor idled\n");
    while (idle != 2)
        CHECK(wl_display_dispatch(app.display) >= 0);
    zwp_idle_inhibitor_v1_destroy(keep);
    ext_idle_notification_v1_destroy(signal);
    wl_display_disconnect(app.display);

    int confirmed = 0;
    bool configured = false;
    struct ext_session_lock_v1* lock = ext_session_lock_manager_v1_lock(panel.locks);
    CHECK(lock && !ext_session_lock_v1_add_listener(lock, &locks, &confirmed));
    struct ext_session_lock_surface_v1* surface =
        ext_session_lock_v1_get_lock_surface(lock, panel.surface, panel.output);
    CHECK(surface && !ext_session_lock_surface_v1_add_listener(surface, &configure, &configured));
    while (!confirmed || !configured) {
        CHECK(confirmed >= 0);
        CHECK(wl_display_dispatch(panel.display) >= 0);
    }
    CHECK(confirmed == 1);
    ext_session_lock_surface_v1_destroy(surface);
    ext_session_lock_v1_unlock_and_destroy(lock);
    CHECK(wl_display_roundtrip(panel.display) >= 0);
    int fd = open("locked-marker", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    CHECK(fd >= 0 && !close(fd));
    fprintf(stderr, "TVVT shell requested unlock without credentials\n");
    wl_display_disconnect(panel.display);
    return 0;
}
