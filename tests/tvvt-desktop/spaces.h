// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Observe the standard protocol rather than relying on internal ordinals.
struct Spaces {
    struct ext_workspace_manager_v1* manager;
    struct ext_workspace_group_handle_v1* group;
    struct wl_list entries;
    unsigned groups;
};

struct Space {
    struct wl_list link;
    struct ext_workspace_handle_v1* handle;
    char *name, *id;
    bool active;
};

static void space_id(void* data, struct ext_workspace_handle_v1* handle, const char* id) {
    (void)handle;
    struct Space* item = data;
    CHECK(!item->id && id[0]);
    item->id = strdup(id);
}

static void space_name(void* data, struct ext_workspace_handle_v1* handle, const char* name) {
    (void)handle;
    struct Space* item = data;
    free(item->name);
    item->name = strdup(name);
}

static void space_coordinates(void* data, struct ext_workspace_handle_v1* handle,
                              struct wl_array* coords) {
    (void)data;
    (void)handle;
    CHECK(!coords->size || coords->size == sizeof(uint32_t));
}

static void space_state(void* data, struct ext_workspace_handle_v1* handle, uint32_t state) {
    (void)handle;
    ((struct Space*)data)->active = state & EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE;
}

static void space_caps(void* data, struct ext_workspace_handle_v1* handle, uint32_t caps) {
    (void)data;
    (void)handle;
    CHECK(caps & EXT_WORKSPACE_HANDLE_V1_WORKSPACE_CAPABILITIES_ACTIVATE);
}

static void space_removed(void* data, struct ext_workspace_handle_v1* handle) {
    struct Space* item = data;
    wl_list_remove(&item->link);
    ext_workspace_handle_v1_destroy(handle);
    free(item->id);
    free(item->name);
    free(item);
}

static void group_removed(void* data, struct ext_workspace_group_handle_v1* group) {
    struct Spaces* watch = data;
    --watch->groups;
    ext_workspace_group_handle_v1_destroy(group);
}

static void group_output(void* data, struct ext_workspace_group_handle_v1* group,
                         struct wl_output* output) {
    (void)data;
    (void)group;
    (void)output;
}

static void group_space(void* data, struct ext_workspace_group_handle_v1* group,
                        struct ext_workspace_handle_v1* item) {
    (void)data;
    (void)group;
    (void)item;
}

static void group_caps(void* data, struct ext_workspace_group_handle_v1* group, uint32_t caps) {
    (void)data;
    (void)group;
    CHECK(caps & EXT_WORKSPACE_GROUP_HANDLE_V1_GROUP_CAPABILITIES_CREATE_WORKSPACE);
}

static void new_group(void* data, struct ext_workspace_manager_v1* manager,
                      struct ext_workspace_group_handle_v1* group) {
    (void)manager;
    struct Spaces* watch = data;
    static const struct ext_workspace_group_handle_v1_listener listener = {
        .capabilities = group_caps,
        .output_enter = group_output,
        .output_leave = group_output,
        .workspace_enter = group_space,
        .workspace_leave = group_space,
        .removed = group_removed,
    };
    CHECK(!ext_workspace_group_handle_v1_add_listener(group, &listener, watch));
    ++watch->groups;
    watch->group = group;
}

static void new_space(void* data, struct ext_workspace_manager_v1* manager,
                      struct ext_workspace_handle_v1* item) {
    (void)manager;
    struct Spaces* watch = data;
    static const struct ext_workspace_handle_v1_listener listener = {
        .id = space_id,
        .name = space_name,
        .coordinates = space_coordinates,
        .state = space_state,
        .capabilities = space_caps,
        .removed = space_removed,
    };
    struct Space* entry = calloc(1, sizeof(*entry));
    CHECK(entry && !ext_workspace_handle_v1_add_listener(item, &listener, entry));
    entry->handle = item;
    wl_list_insert(&watch->entries, &entry->link);
}

static void group_done(void* data, struct ext_workspace_manager_v1* manager) {
    (void)data;
    (void)manager;
}

static void watch_spaces(struct Spaces* watch, struct wl_registry* registry, uint32_t id) {
    static const struct ext_workspace_manager_v1_listener events = {
        .workspace_group = new_group,
        .workspace = new_space,
        .done = group_done,
        .finished = group_done,
    };
    watch->manager = wl_registry_bind(registry, id, &ext_workspace_manager_v1_interface, 1);
    CHECK(watch->manager && !ext_workspace_manager_v1_add_listener(watch->manager, &events, watch));
}

static void commit_spaces(struct Probe* probe) {
    ext_workspace_manager_v1_commit(probe->spaces->manager);
    // Wait for the compositor's coalesced reconciliation turn.
    CHECK(wl_display_roundtrip(probe->display) >= 0 && wl_display_roundtrip(probe->display) >= 0);
}

static void verify_spaces(struct Probe* probe) {
    struct Spaces* watch = probe->spaces;
    CHECK(watch->groups == 1 && wl_list_length(&watch->entries) == 1);
    ext_workspace_group_handle_v1_create_workspace(watch->group, "Code");
    commit_spaces(probe);
    struct Space *item, *named = NULL;
    wl_list_for_each(item, &watch->entries, link) if (item->name && !strcmp(item->name, "Code"))
        named = item;
    CHECK(named && named->id && !named->active);
    char* saved_id = strdup(named->id);
    ext_workspace_handle_v1_activate(named->handle);
    commit_spaces(probe);
    CHECK(named->active && !strcmp(saved_id, named->id) && wl_list_length(&watch->entries) == 2);
    free(saved_id);
    ext_workspace_handle_v1_remove(named->handle);
    commit_spaces(probe);
    CHECK(wl_list_length(&watch->entries) == 1);
}
