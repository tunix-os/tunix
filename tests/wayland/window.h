// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

struct Window {
    struct wl_display* display;
    struct wl_compositor* compositor;
    struct wl_shm* shm;
    struct xdg_wm_base* shell;
    struct wl_surface* surface;
    struct xdg_surface* xdg;
    struct xdg_toplevel* toplevel;
    struct SeatEvents input;
    int width, height;
    unsigned configs, frames, released;
};

static void global(void* opaque, struct wl_registry* registry, uint32_t id, const char* name,
                   uint32_t version) {
    (void)version;
    struct Window* window = opaque;
    if (!strcmp(name, wl_compositor_interface.name))
        window->compositor = wl_registry_bind(registry, id, &wl_compositor_interface, 1);
    else if (!strcmp(name, wl_shm_interface.name))
        window->shm = wl_registry_bind(registry, id, &wl_shm_interface, 1);
    else if (!strcmp(name, xdg_wm_base_interface.name))
        window->shell = wl_registry_bind(registry, id, &xdg_wm_base_interface, 1);
    else if (!strcmp(name, wl_seat_interface.name) && version >= 5)
        bind_seat_events(&window->input, registry, id);
}

static void removed(void* opaque, struct wl_registry* registry, uint32_t id) {
    (void)opaque;
    (void)registry;
    (void)id;
}
static const struct wl_registry_listener registry_events = {global, removed};

static void configure(void* opaque, struct xdg_surface* surface, uint32_t serial) {
    struct Window* window = opaque;
    ++window->configs;
    xdg_surface_ack_configure(surface, serial);
}
static const struct xdg_surface_listener surface_events = {.configure = configure};

static void toplevel_configure(void* opaque, struct xdg_toplevel* resource, int32_t width,
                               int32_t height, struct wl_array* states) {
    (void)resource;
    (void)states;
    struct Window* window = opaque;
    if (width)
        window->width = width;
    if (height)
        window->height = height;
}

static void closed(void* opaque, struct xdg_toplevel* resource) {
    (void)opaque;
    (void)resource;
    CHECK(false);
}
static const struct xdg_toplevel_listener window_events = {.configure = toplevel_configure,
                                                           .close = closed};

static void render_done(void* opaque, struct wl_callback* callback, uint32_t time) {
    (void)time;
    struct Window* window = opaque;
    ++window->frames;
    wl_callback_destroy(callback);
}
static const struct wl_callback_listener frame_events = {.done = render_done};

static void buffer_released(void* opaque, struct wl_buffer* buffer) {
    (void)buffer;
    struct Window* window = opaque;
    ++window->released;
}
static const struct wl_buffer_listener buffer_events = {.release = buffer_released};

static void create_window(struct Window* window, int width, int height) {
    window->width = width;
    window->height = height;
    struct wl_registry* registry = wl_display_get_registry(window->display);
    wl_registry_add_listener(registry, &registry_events, window);
    CHECK(wl_display_roundtrip(window->display) >= 0);
    CHECK(window->compositor && window->shell && window->shm);
    window->surface = wl_compositor_create_surface(window->compositor);
    window->xdg = xdg_wm_base_get_xdg_surface(window->shell, window->surface);
    xdg_surface_add_listener(window->xdg, &surface_events, window);
    window->toplevel = xdg_surface_get_toplevel(window->xdg);
    xdg_toplevel_add_listener(window->toplevel, &window_events, window);
    xdg_toplevel_set_title(window->toplevel, "Tunix software window");
    struct wl_region* region = wl_compositor_create_region(window->compositor);
    wl_region_add(region, 0, 0, width, height);
    wl_region_subtract(region, width / 2, 0, width / 2, height);
    wl_surface_set_opaque_region(window->surface, region);
    wl_region_destroy(region);
    wl_surface_commit(window->surface);
    while (!window->configs)
        CHECK(wl_display_dispatch(window->display) >= 0);
    wl_registry_destroy(registry);
}

static void destroy_window(struct Window* window) {
    release_seat_events(&window->input);
    xdg_toplevel_destroy(window->toplevel);
    xdg_surface_destroy(window->xdg);
    wl_surface_destroy(window->surface);
    xdg_wm_base_destroy(window->shell);
    wl_shm_destroy(window->shm);
    wl_compositor_destroy(window->compositor);
    wl_display_roundtrip(window->display);
    wl_display_disconnect(window->display);
}

static inline int backing(const struct Window* window, uint32_t color) {
    char path[128];
    CHECK(snprintf(path, sizeof(path), "%s/buffer-XXXXXX", getenv("XDG_RUNTIME_DIR")) <
          (int)sizeof(path));
    int fd = mkstemp(path);
    size_t bytes = (size_t)window->width * window->height * 4;
    CHECK(fd >= 0 && !unlink(path) && !ftruncate(fd, bytes));
    uint32_t* pixels = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(pixels != MAP_FAILED);
    for (size_t i = 0; i < bytes / 4; ++i)
        pixels[i] = color;
    CHECK(!munmap(pixels, bytes));
    return fd;
}
