#include "xdg-shell-client.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wayland-client.h>

#define CHECK(expression) do { \
    if (!(expression)) { \
        fprintf(stderr, "Wayland scene check %d failed: %s (errno=%d)\n", __LINE__, #expression, errno); \
        exit(1); \
    } \
} while (0)

struct Window {
    struct wl_display *display;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct xdg_wm_base *shell;
    struct wl_surface *surface;
    struct xdg_surface *xdg;
    struct xdg_toplevel *toplevel;
    int width, height;
    unsigned configs, frames, released;
};

static void global(void *opaque, struct wl_registry *registry, uint32_t id, const char *name,
                   uint32_t version) {
    (void)version;
    struct Window *window = opaque;
    if (!strcmp(name, wl_compositor_interface.name))
        window->compositor = wl_registry_bind(registry, id, &wl_compositor_interface, 1);
    else if (!strcmp(name, wl_shm_interface.name))
        window->shm = wl_registry_bind(registry, id, &wl_shm_interface, 1);
    else if (!strcmp(name, xdg_wm_base_interface.name))
        window->shell = wl_registry_bind(registry, id, &xdg_wm_base_interface, 1);
}
static void removed(void *opaque, struct wl_registry *registry, uint32_t id) {
    (void)opaque; (void)registry; (void)id;
}
static const struct wl_registry_listener registry_events = {global, removed};

static void configure(void *opaque, struct xdg_surface *surface, uint32_t serial) {
    struct Window *window = opaque;
    ++window->configs;
    xdg_surface_ack_configure(surface, serial);
}
static const struct xdg_surface_listener surface_events = {.configure = configure};

static void toplevel_configure(void *opaque, struct xdg_toplevel *resource, int32_t width,
                               int32_t height, struct wl_array *states) {
    (void)resource; (void)states;
    struct Window *window = opaque;
    if (width) window->width = width;
    if (height) window->height = height;
}
static void closed(void *opaque, struct xdg_toplevel *resource) {
    (void)opaque; (void)resource;
    CHECK(false);
}
static const struct xdg_toplevel_listener window_events = {.configure = toplevel_configure, .close = closed};

static void render_done(void *opaque, struct wl_callback *callback, uint32_t time) {
    (void)time;
    struct Window *window = opaque;
    ++window->frames;
    wl_callback_destroy(callback);
}
static const struct wl_callback_listener frame_events = {.done = render_done};

static void buffer_released(void *opaque, struct wl_buffer *buffer) {
    (void)buffer;
    struct Window *window = opaque;
    ++window->released;
}
static const struct wl_buffer_listener buffer_events = {.release = buffer_released};

static void create_window(struct Window *window, int width, int height) {
    window->width = width;
    window->height = height;
    struct wl_registry *registry = wl_display_get_registry(window->display);
    wl_registry_add_listener(registry, &registry_events, window);
    CHECK(wl_display_roundtrip(window->display) >= 0);
    CHECK(window->compositor && window->shell && window->shm);
    window->surface = wl_compositor_create_surface(window->compositor);
    window->xdg = xdg_wm_base_get_xdg_surface(window->shell, window->surface);
    xdg_surface_add_listener(window->xdg, &surface_events, window);
    window->toplevel = xdg_surface_get_toplevel(window->xdg);
    xdg_toplevel_add_listener(window->toplevel, &window_events, window);
    xdg_toplevel_set_title(window->toplevel, "Tunix software window");
    struct wl_region *region = wl_compositor_create_region(window->compositor);
    wl_region_add(region, 0, 0, width, height);
    wl_region_subtract(region, width / 2, 0, width / 2, height);
    wl_surface_set_opaque_region(window->surface, region);
    wl_region_destroy(region);
    wl_surface_commit(window->surface);
    while (!window->configs)
        CHECK(wl_display_dispatch(window->display) >= 0);
    wl_registry_destroy(registry);
}

static void destroy_window(struct Window *window) {
    xdg_toplevel_destroy(window->toplevel);
    xdg_surface_destroy(window->xdg);
    wl_surface_destroy(window->surface);
    xdg_wm_base_destroy(window->shell);
    wl_shm_destroy(window->shm);
    wl_compositor_destroy(window->compositor);
    wl_display_roundtrip(window->display);
    wl_display_disconnect(window->display);
}

static int backing(const struct Window *window, uint32_t color) {
    char path[128];
    CHECK(snprintf(path, sizeof(path), "%s/buffer-XXXXXX", getenv("XDG_RUNTIME_DIR")) < (int)sizeof(path));
    int fd = mkstemp(path);
    size_t bytes = (size_t)window->width * window->height * 4;
    CHECK(fd >= 0 && !unlink(path) && !ftruncate(fd, bytes));
    uint32_t *pixels = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(pixels != MAP_FAILED);
    for (size_t i = 0; i < bytes / 4; ++i)
        pixels[i] = color;
    CHECK(!munmap(pixels, bytes));
    return fd;
}

static void render(struct Window *window, uint32_t color, uint32_t format, bool truncate) {
    const int bytes = window->width * window->height * 4;
    const int fd = backing(window, color);
    struct wl_shm_pool *pool = wl_shm_create_pool(window->shm, fd, bytes);
    struct wl_buffer *buffer = wl_shm_pool_create_buffer(pool, 0, window->width, window->height,
                                                       window->width * 4, format);
    wl_shm_pool_destroy(pool);
    wl_buffer_add_listener(buffer, &buffer_events, window);
    const unsigned expected_frames = window->frames + 1;
    const unsigned expected_releases = window->released + 1;
    if (truncate) {
        CHECK(wl_display_roundtrip(window->display) >= 0);
        CHECK(!ftruncate(fd, 0));
    }
    close(fd);
    wl_surface_attach(window->surface, buffer, 0, 0);
    wl_surface_damage(window->surface, 0, 0, window->width, window->height);
    wl_callback_add_listener(wl_surface_frame(window->surface), &frame_events, window);
    wl_surface_commit(window->surface);
    if (truncate) {
        CHECK(wl_display_roundtrip(window->display) < 0 && wl_display_get_error(window->display) == EPROTO);
        wl_display_disconnect(window->display);
        return;
    }
    while (window->frames < expected_frames)
        CHECK(wl_display_dispatch(window->display) >= 0);
    CHECK(window->released == expected_releases);
    wl_buffer_destroy(buffer);
}

static uint32_t pixel(const char *file, unsigned x, unsigned y) {
    FILE *stream = fopen(file, "rb");
    unsigned width, height;
    CHECK(stream && fscanf(stream, "P6\n%u %u\n255", &width, &height) == 2 && fgetc(stream) == '\n');
    CHECK(width > x && height > y && !fseek(stream, ((size_t)width * y + x) * 3, SEEK_CUR));
    unsigned char rgb[3];
    CHECK(fread(rgb, 1, sizeof(rgb), stream) == sizeof(rgb) && !fclose(stream));
    return (uint32_t)rgb[0] << 16 | (uint32_t)rgb[1] << 8 | rgb[2];
}

static void popup_geometry(void *opaque, struct xdg_popup *resource,
                           int32_t x, int32_t y, int32_t width, int32_t height) {
    (void)opaque; (void)resource;
    CHECK(x == 20 && y == 18 && width == 20 && height == 20);
}
static void popup_unexpected_dismiss(void *opaque, struct xdg_popup *resource) {
    (void)opaque; (void)resource;
    CHECK(false);
}
static const struct xdg_popup_listener popup_events = {
    .configure = popup_geometry, .popup_done = popup_unexpected_dismiss
};

static void popup_test(struct Window *parent, const char *capture) {
    struct Window child = {.display = parent->display, .shm = parent->shm, .width = 20, .height = 20};
    child.surface = wl_compositor_create_surface(parent->compositor);
    child.xdg = xdg_wm_base_get_xdg_surface(parent->shell, child.surface);
    xdg_surface_add_listener(child.xdg, &surface_events, &child);
    struct xdg_positioner *position = xdg_wm_base_create_positioner(parent->shell);
    xdg_positioner_set_size(position, child.width, child.height);
    xdg_positioner_set_anchor_rect(position, 20, 18, 1, 1);
    xdg_positioner_set_anchor(position, XDG_POSITIONER_ANCHOR_TOP_LEFT);
    xdg_positioner_set_gravity(position, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
    xdg_positioner_set_constraint_adjustment(position, XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X);
    struct xdg_popup *popup = xdg_surface_get_popup(child.xdg, parent->xdg, position);
    xdg_popup_add_listener(popup, &popup_events, NULL);
    xdg_positioner_destroy(position);
    wl_surface_commit(child.surface);
    while (!child.configs)
        CHECK(wl_display_dispatch(child.display) >= 0);
    render(&child, 0x55bb99, WL_SHM_FORMAT_XRGB8888, false);
    CHECK(pixel(capture, 60, 60) == 0x55bb99 && pixel(capture, 42, 42) == 0x558008);
    xdg_popup_destroy(popup);
    xdg_surface_destroy(child.xdg);
    wl_surface_destroy(child.surface);
    CHECK(wl_display_roundtrip(child.display) >= 0);
}

static void run_clients(const char *capture, bool native) {
    struct Window first = {.display = wl_display_connect(NULL)};
    CHECK(first.display);
    create_window(&first, 140, 110);
    render(&first, 0xaa0010, WL_SHM_FORMAT_XRGB8888, false);
    CHECK(pixel(capture, 16, 16) == 0xaa0010 && pixel(capture, 280, 220) == 0x182030);

    struct Window second = {.display = wl_display_connect(NULL)};
    CHECK(second.display);
    create_window(&second, 120, 100);
    render(&second, 0x80008000, WL_SHM_FORMAT_ARGB8888, false);
    CHECK(pixel(capture, 40, 40) == 0x558008 && pixel(capture, 16, 16) == 0xaa0010);
    popup_test(&second, capture);

    unsigned previous = second.configs;
    xdg_toplevel_set_maximized(second.toplevel);
    while (second.configs == previous)
        CHECK(wl_display_dispatch(second.display) >= 0);
    CHECK(second.width >= 320 && second.height >= 240);
    render(&second, 0x004499, WL_SHM_FORMAT_XRGB8888, false);
    CHECK(pixel(capture, 280, 220) == 0x004499);
    destroy_window(&second);

    struct Window bad = {.display = wl_display_connect(NULL)};
    CHECK(bad.display);
    create_window(&bad, 64, 64);
    render(&bad, 0xeeeeee, WL_SHM_FORMAT_XRGB8888, true);
    render(&first, 0xaaff55, WL_SHM_FORMAT_XRGB8888, false);
    CHECK(pixel(capture, 16, 16) == 0xaaff55 && pixel(capture, 280, 220) == 0x182030);
    pid_t demo = fork();
    CHECK(demo >= 0);
    if (!demo) {
        execl("/usr/bin/weston-simple-shm", "weston-simple-shm", "6", NULL);
        _exit(127);
    }
    int status;
    CHECK(waitpid(demo, &status, 0) == demo && WIFEXITED(status) && !WEXITSTATUS(status));
    if (native) {
        render(&first, 0xaaff55, WL_SHM_FORMAT_XRGB8888, false);
        puts("Wayland native pixels visible");
        fflush(stdout);
        sleep(3);
    }
    destroy_window(&first);
    puts("Wayland scene qualification passed");
}

int main(int argc, char **argv) {
    if (argc == 2) {
        run_clients(argv[1], true);
        return 0;
    }
    CHECK(argc == 1);
    char runtime[] = "/tmp/wayland-test-XXXXXX";
    CHECK(mkdtemp(runtime) && !setenv("XDG_RUNTIME_DIR", runtime, 1));
    CHECK(!setenv("WAYLAND_DISPLAY", "scene-test", 1));
    char capture[128];
    CHECK(snprintf(capture, sizeof(capture), "%s/capture", runtime) < (int)sizeof(capture));

    pid_t server = fork();
    CHECK(server >= 0);
    if (!server) {
        execl("/usr/bin/tunix-compositor", "tunix-compositor", "--socket", "scene-test", "--size", "320x240",
              "--capture", capture, NULL);
        _exit(127);
    }
    bool ready = false;
    for (unsigned attempt = 0; attempt < 300 && !ready; ++attempt) {
        ready = access(capture, R_OK) == 0;
        if (!ready) usleep(10000);
    }
    CHECK(ready);
    run_clients(capture, false);
    int status;
    CHECK(!kill(server, SIGTERM) && waitpid(server, &status, 0) == server &&
          WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(!unlink(capture) && !rmdir(runtime));
    return 0;
}
