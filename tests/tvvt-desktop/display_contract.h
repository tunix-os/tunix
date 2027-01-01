// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "display_control.h"

struct DisplayCheck {
    uint32_t serial, heads, modes, error;
};

static void reference(void* data, struct tvvt_display_manager_v1* manager, const char* name,
                      uint32_t running) {
    (void)data;
    (void)manager;
    (void)running;
    CHECK(*name);
}

static void head(void* data, struct tvvt_display_manager_v1* manager, uint32_t index,
                 const char* name, uint32_t role, int32_t x, int32_t y, uint32_t scale,
                 uint32_t transform, uint32_t flags, uint32_t w, uint32_t h) {
    struct DisplayCheck* check = data;
    (void)manager;
    (void)flags;
    (void)w;
    (void)h;
    CHECK(*name && role <= TVVT_DISPLAY_MANAGER_V1_ROLE_MIRROR && x >= 0 && y >= 0);
    CHECK(scale && transform <= WL_OUTPUT_TRANSFORM_270);
    CHECK(index == check->heads++);
    check->modes = 0;
}

static void mode(void* data, struct tvvt_display_manager_v1* manager, uint32_t index,
                 uint32_t ordinal, uint32_t w, uint32_t h, uint32_t refresh, uint32_t flags) {
    struct DisplayCheck* check = data;
    (void)manager;
    (void)refresh;
    (void)flags;
    CHECK(w && h && index + 1 == check->heads && ordinal == check->modes++);
}

static void done(void* data, struct tvvt_display_manager_v1* manager, uint32_t serial,
                 uint32_t error, uint32_t policy) {
    struct DisplayCheck* check = data;
    (void)manager;
    CHECK(serial && !error && policy <= TVVT_DISPLAY_MANAGER_V1_X11_POLICY_APPLICATIONS);
    CHECK(check->heads && check->modes);
    check->serial = serial;
}

static void changed(void* data, struct tvvt_display_manager_v1* manager) {
    (void)data;
    (void)manager;
    CHECK(false); // No rejected request may consume the live snapshot.
}

static void rejected(void* data, struct tvvt_display_manager_v1* manager, uint32_t status,
                     uint32_t error) {
    struct DisplayCheck* check = data;
    (void)manager;
    CHECK(status == TVVT_DISPLAY_MANAGER_V1_STATUS_FAILED && error && !check->error);
    check->error = error;
}

static int display_contract(void) {
    struct Probe probe = {0};
    open_window(&probe, true, "fixture.display", "Display requests");
    CHECK(probe.display_registry);
    struct tvvt_display_manager_v1* manager = wl_registry_bind(
        probe.display_registry, probe.display_global, &tvvt_display_manager_v1_interface, 1);
    static const struct tvvt_display_manager_v1_listener events = {reference, head,    mode,
                                                                   done,      changed, rejected};
    struct DisplayCheck check = {0};
    CHECK(manager && !tvvt_display_manager_v1_add_listener(manager, &events, &check));
    tvvt_display_manager_v1_snapshot(manager);
    CHECK(wl_display_roundtrip(probe.display) >= 0 && check.serial);
    // A configured but unmapped application doesn't have keyboard focus.
    tvvt_display_manager_v1_apply(manager, check.serial, 0);
    CHECK(wl_display_roundtrip(probe.display) >= 0 && check.error == EACCES);
    paint(&probe, 0x344562);
    CHECK(wl_display_roundtrip(probe.display) >= 0 && probe.entered);
    check.error = 0;
    tvvt_display_manager_v1_apply(manager, check.serial + 1, 0);
    CHECK(wl_display_roundtrip(probe.display) >= 0 && check.error == ESTALE);
    check.error = 0;
    tvvt_display_manager_v1_apply(manager, check.serial, 0);
    CHECK(wl_display_roundtrip(probe.display) >= 0 && check.error == EINVAL);
    check.error = 0;
    tvvt_display_manager_v1_stage(manager, check.heads, 0, 1, 1, 0, 0, 0, 120, 0);
    tvvt_display_manager_v1_apply(manager, check.serial, 0);
    CHECK(wl_display_roundtrip(probe.display) >= 0 && check.error == EINVAL);
    tvvt_display_manager_v1_destroy(manager);
    wl_display_disconnect(probe.display);
    return 0;
}
