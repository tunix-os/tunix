// Exercise the packaged compositor through its actual Wayland sockets.
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <tunix/ipc.h>
#include <unistd.h>

#include <wayland-client.h>
#include "layer.h"
#include "xdg.h"

static FILE *log_file;
static const char *directory;

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(log_file ? log_file : stderr, "desktop probe failed at %d: %s\n", __LINE__, #expr); \
        if (log_file) fflush(log_file); \
        exit(1); \
    } \
} while (0)

struct Probe {
    struct wl_display *display;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct xdg_wm_base *shell;
    struct zwlr_layer_shell_v1 *layer;
    struct wl_surface *surface;
    unsigned width, height;
    bool configured, activated, fullscreen;
};

static void global(void *data, struct wl_registry *registry, uint32_t id,
                   const char *interface, uint32_t version) {
    (void)version;
    struct Probe *probe = data;
    if (!strcmp(interface, "wl_compositor"))
        probe->compositor = wl_registry_bind(registry, id, &wl_compositor_interface, 1);
    else if (!strcmp(interface, "wl_shm"))
        probe->shm = wl_registry_bind(registry, id, &wl_shm_interface, 1);
    else if (!strcmp(interface, "xdg_wm_base"))
        probe->shell = wl_registry_bind(registry, id, &xdg_wm_base_interface, 1);
    else if (!strcmp(interface, "zwlr_layer_shell_v1"))
        probe->layer = wl_registry_bind(registry, id, &zwlr_layer_shell_v1_interface, 1);
}

static void removed(void *data, struct wl_registry *registry, uint32_t id) {
    (void)data; (void)registry; (void)id;
}

static void ping(void *data, struct xdg_wm_base *shell, uint32_t serial) {
    (void)data;
    xdg_wm_base_pong(shell, serial);
}

static void connect_display(struct Probe *probe) {
    static const struct wl_registry_listener registry = {global, removed};
    static const struct xdg_wm_base_listener shell = {ping};
    CHECK((probe->display = wl_display_connect(NULL)));
    struct wl_registry *object = wl_display_get_registry(probe->display);
    CHECK(object && !wl_registry_add_listener(object, &registry, probe));
    CHECK(wl_display_roundtrip(probe->display) >= 0 && probe->compositor && probe->shm && probe->shell);
    CHECK(!xdg_wm_base_add_listener(probe->shell, &shell, probe));
    CHECK((probe->surface = wl_compositor_create_surface(probe->compositor)));
}

static void paint(struct Probe *probe, uint32_t color) {
    CHECK(probe->width && probe->height);
    const size_t bytes = probe->width * probe->height * 4;
    int fd = tunix_shm_create((bytes + 4095) & ~(size_t)4095, O_CLOEXEC);
    CHECK(fd >= 0);
    uint32_t *pixels = mmap(NULL, bytes, PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(pixels != MAP_FAILED);
    for (size_t i = 0; i < bytes / 4; ++i)
        pixels[i] = color;
    munmap(pixels, bytes);
    struct wl_shm_pool *pool = wl_shm_create_pool(probe->shm, fd, bytes);
    close(fd);
    CHECK(pool);
    struct wl_buffer *buffer = wl_shm_pool_create_buffer(pool, 0, probe->width, probe->height,
                                                        probe->width * 4, WL_SHM_FORMAT_XRGB8888);
    CHECK(buffer);
    wl_surface_attach(probe->surface, buffer, 0, 0);
    wl_surface_damage(probe->surface, 0, 0, probe->width, probe->height);
    wl_surface_commit(probe->surface);
    CHECK(wl_display_roundtrip(probe->display) >= 0);
    wl_buffer_destroy(buffer);
    wl_shm_pool_destroy(pool);
}

static void layer_configure(void *data, struct zwlr_layer_surface_v1 *surface, uint32_t serial,
                            uint32_t width, uint32_t height) {
    struct Probe *probe = data;
    probe->width = width;
    probe->height = height;
    probe->configured = true;
    zwlr_layer_surface_v1_ack_configure(surface, serial);
}

static void layer_closed(void *data, struct zwlr_layer_surface_v1 *surface) {
    (void)data; (void)surface;
    exit(0);
}

static int panel(void) {
    struct Probe probe = {0};
    connect_display(&probe);
    CHECK(probe.layer);
    struct zwlr_layer_surface_v1 *layer = zwlr_layer_shell_v1_get_layer_surface(
        probe.layer, probe.surface, NULL, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "test-panel");
    static const struct zwlr_layer_surface_v1_listener listener = {layer_configure, layer_closed};
    CHECK(layer && !zwlr_layer_surface_v1_add_listener(layer, &listener, &probe));
    zwlr_layer_surface_v1_set_anchor(layer, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
        ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_size(layer, 0, 36);
    zwlr_layer_surface_v1_set_exclusive_zone(layer, 36);
    wl_surface_commit(probe.surface);
    while (!probe.configured)
        CHECK(wl_display_dispatch(probe.display) >= 0);
    paint(&probe, 0x28a040);
    char path[256];
    snprintf(path, sizeof(path), "%s/panel", directory);
    FILE *pid = fopen(path, "w");
    CHECK(pid);
    fprintf(pid, "%d\n", getpid());
    fclose(pid);
    while (wl_display_dispatch(probe.display) >= 0) {}
    return 0;
}

static void xdg_configure(void *data, struct xdg_surface *surface, uint32_t serial) {
    struct Probe *probe = data;
    probe->configured = true;
    xdg_surface_ack_configure(surface, serial);
}

static void window_configure(void *data, struct xdg_toplevel *top, int32_t width,
                             int32_t height, struct wl_array *states) {
    (void)top;
    struct Probe *probe = data;
    if (width > 0 && height > 0) {
        probe->width = width;
        probe->height = height;
    }
    probe->fullscreen = probe->activated = false;
    uint32_t *state;
    wl_array_for_each(state, states) {
        probe->fullscreen |= *state == XDG_TOPLEVEL_STATE_FULLSCREEN;
        probe->activated |= *state == XDG_TOPLEVEL_STATE_ACTIVATED;
    }
}

static uint32_t sample(const char *path, unsigned x, unsigned y) {
    FILE *stream = fopen(path, "rb");
    if (!stream)
        return UINT32_MAX;
    unsigned width, height, maximum;
    unsigned char rgb[3];
    const bool okay = fscanf(stream, "P6\n%u %u\n%u", &width, &height, &maximum) == 3 &&
        maximum == 255 && x < width && y < height && fgetc(stream) == '\n' &&
        !fseek(stream, (y * width + x) * 3, SEEK_CUR) &&
        fread(rgb, 1, sizeof(rgb), stream) == sizeof(rgb);
    fclose(stream);
    return okay ? ((uint32_t)rgb[0] << 16 | (uint32_t)rgb[1] << 8 | rgb[2]) : UINT32_MAX;
}

static void expect_scene(const char *capture, uint32_t top, uint32_t middle, uint32_t edge) {
    for (unsigned i = 0; i < 100; ++i) {
        if (sample(capture, 75, 20) == top && sample(capture, 480, 300) == middle &&
            sample(capture, 75, 520) == edge)
            return;
        const struct timespec delay = {0, 20000000};
        nanosleep(&delay, NULL);
    }
    fprintf(log_file, "expected %#x/%#x/%#x, got %#x/%#x/%#x\n", top, middle, edge,
            sample(capture, 75, 20), sample(capture, 480, 300), sample(capture, 75, 520));
    CHECK(false);
}

static struct xdg_toplevel *open_window(struct Probe *probe) {
    connect_display(probe);
    CHECK(!probe->layer);
    static const struct xdg_surface_listener surface_events = {xdg_configure};
    static const struct xdg_toplevel_listener window_events = {.configure = window_configure};
    struct xdg_surface *role = xdg_wm_base_get_xdg_surface(probe->shell, probe->surface);
    struct xdg_toplevel *top = xdg_surface_get_toplevel(role);
    CHECK(role && top && !xdg_surface_add_listener(role, &surface_events, probe) &&
          !xdg_toplevel_add_listener(top, &window_events, probe));
    // An ordinary client cannot turn itself into the background terminal.
    xdg_toplevel_set_app_id(top, "tvvt");
    wl_surface_commit(probe->surface);
    while (!probe->configured)
        CHECK(wl_display_dispatch(probe->display) >= 0);
    return top;
}

static void verify(void) {
    struct Probe probe = {0};
    struct xdg_toplevel *top = open_window(&probe);
    paint(&probe, 0xd54060);
    CHECK(wl_display_roundtrip(probe.display) >= 0 && probe.activated);

    char path[256], capture[256];
    snprintf(capture, sizeof(capture), "%s/capture", directory);
    expect_scene(capture, 0x28a040, 0xd54060, 0x23364c);
    // wlroots starts at (100,100). The pinned 24px Vimix image has a
    // (4,4) hotspot and this opaque white/gray pair just below its tip.
    CHECK(sample(capture, 100, 101) == 0xffffff && sample(capture, 101, 101) == 0xa2a2a2);

    struct Probe second = {0};
    struct xdg_toplevel *second_top = open_window(&second);
    paint(&second, 0x936ba5);
    CHECK(wl_display_roundtrip(second.display) >= 0 && second.activated);
    CHECK(wl_display_roundtrip(probe.display) >= 0 && !probe.activated);
    expect_scene(capture, 0x28a040, 0x936ba5, 0x23364c);
    second.configured = false;
    xdg_toplevel_set_fullscreen(second_top, NULL);
    wl_surface_commit(second.surface);
    while (!second.configured || !second.fullscreen)
        CHECK(wl_display_dispatch(second.display) >= 0);
    paint(&second, 0x936ba5);
    expect_scene(capture, 0x936ba5, 0x936ba5, 0x936ba5);
    wl_display_disconnect(second.display);
    expect_scene(capture, 0x28a040, 0xd54060, 0x23364c);
    CHECK(wl_display_roundtrip(probe.display) >= 0 && probe.activated);
    probe.configured = false;
    xdg_toplevel_set_fullscreen(top, NULL);
    wl_surface_commit(probe.surface);
    while (!probe.configured || !probe.fullscreen)
        CHECK(wl_display_dispatch(probe.display) >= 0);
    paint(&probe, 0xd54060);
    expect_scene(capture, 0xd54060, 0xd54060, 0xd54060);

    probe.configured = false;
    xdg_toplevel_unset_fullscreen(top);
    wl_surface_commit(probe.surface);
    while (!probe.configured || probe.fullscreen)
        CHECK(wl_display_dispatch(probe.display) >= 0);
    paint(&probe, 0xd54060);
    expect_scene(capture, 0x28a040, 0xd54060, 0x23364c);
    snprintf(path, sizeof(path), "%s/panel", directory);
    FILE *panel = fopen(path, "r");
    int pid = 0;
    CHECK(panel && fscanf(panel, "%d", &pid) == 1 && pid > 0);
    fclose(panel);
    CHECK(!kill(pid, SIGTERM));
    expect_scene(capture, 0x23364c, 0xd54060, 0x23364c);
    wl_display_disconnect(probe.display);
    expect_scene(capture, 0x23364c, 0x23364c, 0x23364c);
}

static bool stop_child(pid_t child) {
    if (child <= 0)
        return false;
    kill(child, SIGTERM);
    for (unsigned tick = 0; tick < 150; ++tick) {
        int status;
        pid_t waited = waitpid(child, &status, WNOHANG);
        if (waited == child) {
            if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
                return true;
            fprintf(stderr, "desktop fixture child %d exit status %#x\n", child, status);
            return false;
        }
        if (waited < 0 && errno != EINTR)
            break;
        const struct timespec delay = {0, 20000000};
        nanosleep(&delay, NULL);
    }
    fprintf(stderr, "desktop fixture child %d failed to retire\n", child);
    kill(child, SIGKILL);
    while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {}
    return false;
}

static int run_fixture(void) {
    char path[256], capture[256];
    snprintf(capture, sizeof(capture), "%s/capture", directory);
    pid_t parent = fork();
    CHECK(parent >= 0);
    if (!parent) {
        execl("/usr/bin/tunix-compositor", "tunix-compositor", "--socket", "parent", "--size",
              "1024x640", "--capture", capture, NULL);
        _exit(127);
    }
    snprintf(path, sizeof(path), "%s/parent", directory);
    struct stat info;
    for (unsigned tick = 0; tick < 150 && stat(path, &info); ++tick) {
        const struct timespec delay = {0, 20000000};
        nanosleep(&delay, NULL);
    }
    pid_t desktop = fork();
    if (!desktop) {
        execl("/usr/bin/tunix-desktop", "tunix-desktop", "--socket", "desktop",
              "--panel", "/usr/bin/tvvt-desktop-probe", NULL);
        _exit(127);
    }
    bool passed = false;
    snprintf(path, sizeof(path), "%s/result", directory);
    for (unsigned tick = 0; desktop > 0 && tick < 300; ++tick) {
        if (!stat(path, &info)) {
            passed = true;
            break;
        }
        const struct timespec delay = {0, 20000000};
        nanosleep(&delay, NULL);
    }

    passed &= stop_child(desktop);
    passed &= stop_child(parent);
    if (passed) {
        puts("TVVT nested terminal, panel geometry, application focus and fullscreen passed");
    } else {
        snprintf(path, sizeof(path), "%s/report", directory);
        FILE *report = fopen(path, "r");
        if (report) {
            char line[256];
            while (fgets(line, sizeof(line), report))
                fputs(line, stderr);
            fclose(report);
        }
    }
    return passed ? 0 : 1;
}

int main(int argc, char **argv) {
    directory = getenv("TVVT_TEST_DIR");
    CHECK(directory);
    if (argc == 2 && !strcmp(argv[1], "--run"))
        return run_fixture();
    if (argv[0][0] != '-')
        return panel();

    char path[256];
    snprintf(path, sizeof(path), "%s/report", directory);
    log_file = fopen(path, "w");
    CHECK(log_file && isatty(0) && !getenv("WAYLAND_SOCKET") && getenv("WAYLAND_DISPLAY"));
    fputs("\033[48;2;35;54;76m\033[2J", stdout);
    fflush(stdout);
    verify();
    fputs("TVVT nested pixel and focus checks passed\n", log_file);
    fclose(log_file);
    log_file = NULL;
    snprintf(path, sizeof(path), "%s/completed", directory);
    FILE *result = fopen(path, "w");
    CHECK(result);
    fputs("0\n", result);
    CHECK(!fclose(result));
    char final[256];
    snprintf(final, sizeof(final), "%s/result", directory);
    CHECK(!rename(path, final));
    for (;;)
        pause();
}
