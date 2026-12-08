// Exercise the packaged compositor through its actual Wayland sockets.
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <tunix/capability.h>
#include <tunix/ipc.h>
#include <tunix/seat.h>
#include <unistd.h>

#include <wayland-client.h>
#include "decoration.h"
#include "layer.h"
#include "output.h"
#include "tasks.h"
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
    struct zxdg_decoration_manager_v1 *decorations;
    struct zwlr_layer_shell_v1 *layer;
    struct zwlr_foreign_toplevel_manager_v1 *tasks;
    struct wl_seat *seat;
    struct wl_output *output;
    struct zxdg_output_manager_v1 *outputs;
    struct wl_surface *surface;
    unsigned width, height, decoration_mode;
    bool configured, activated, fullscreen, maximized, closing, keymap, keypress;
};

static void output_geometry(void *data, struct wl_output *output, int32_t x, int32_t y,
                            int32_t mm_width, int32_t mm_height, int32_t subpixel, const char *make,
                            const char *model, int32_t transform) {
    (void)data; (void)output; (void)x; (void)y; (void)mm_width; (void)mm_height;
    (void)subpixel; (void)make; (void)model; (void)transform;
}

static void output_mode(void *data, struct wl_output *output, uint32_t flags, int32_t width,
                        int32_t height, int32_t refresh) {
    (void)data; (void)output; (void)flags; (void)width; (void)height; (void)refresh;
}

static void global(void *data, struct wl_registry *registry, uint32_t id,
                   const char *interface, uint32_t version) {
    struct Probe *probe = data;
    if (!strcmp(interface, "wl_compositor"))
        probe->compositor = wl_registry_bind(registry, id, &wl_compositor_interface, 1);
    else if (!strcmp(interface, "wl_shm"))
        probe->shm = wl_registry_bind(registry, id, &wl_shm_interface, 1);
    else if (!strcmp(interface, "xdg_wm_base"))
        probe->shell = wl_registry_bind(registry, id, &xdg_wm_base_interface, 1);
    else if (!strcmp(interface, "zwlr_layer_shell_v1"))
        probe->layer = wl_registry_bind(registry, id, &zwlr_layer_shell_v1_interface, 1);
    else if (!strcmp(interface, "zxdg_decoration_manager_v1"))
        probe->decorations = wl_registry_bind(registry, id, &zxdg_decoration_manager_v1_interface, 1);
    else if (!strcmp(interface, "zxdg_output_manager_v1") && version >= 2)
        probe->outputs = wl_registry_bind(registry, id, &zxdg_output_manager_v1_interface, 2);
    else if (!strcmp(interface, "zwlr_foreign_toplevel_manager_v1"))
        probe->tasks = wl_registry_bind(registry, id, &zwlr_foreign_toplevel_manager_v1_interface, 2);
    else if (!strcmp(interface, "wl_seat"))
        probe->seat = wl_registry_bind(registry, id, &wl_seat_interface, version >= 7 ? 7 : version);
    else if (!strcmp(interface, "wl_output")) {
        static const struct wl_output_listener events = {.geometry = output_geometry, .mode = output_mode};
        probe->output = wl_registry_bind(registry, id, &wl_output_interface, 1);
        CHECK(probe->output && !wl_output_add_listener(probe->output, &events, probe));
    }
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

struct Task {
    struct Probe *panel;
    unsigned states;
    char title[80];
    const char *record;
    bool on_output;
};

static void task_title(void *data, struct zwlr_foreign_toplevel_handle_v1 *handle, const char *title) {
    (void)handle;
    struct Task *task = data;
    snprintf(task->title, sizeof(task->title), "%s", title);
}

static void task_app(void *data, struct zwlr_foreign_toplevel_handle_v1 *handle, const char *app) {
    (void)handle;
    struct Task *task = data;
    // The terminal never contributes a handle. An app using its app ID does.
    CHECK(!strcmp(app, "tvvt") || !strcmp(app, "fixture.second"));
    task->record = !strcmp(app, "tvvt") ? "task-first" : "task-second";
}

static void task_output(void *data, struct zwlr_foreign_toplevel_handle_v1 *handle,
                        struct wl_output *output) {
    (void)handle;
    struct Task *task = data;
    CHECK(output == task->panel->output);
    task->on_output = true;
}

static void task_output_leave(void *data, struct zwlr_foreign_toplevel_handle_v1 *handle,
                               struct wl_output *output) {
    (void)handle; (void)output;
    struct Task *task = data;
    task->on_output = false;
}

static void task_state(void *data, struct zwlr_foreign_toplevel_handle_v1 *handle, struct wl_array *states) {
    (void)handle;
    struct Task *task = data;
    task->states = 0;
    uint32_t *state;
    wl_array_for_each(state, states)
        task->states |= 1u << *state;
}

static void record_task(struct Task *task, const char *state) {
    char path[256], scratch[256];
    CHECK(task->record);
    snprintf(path, sizeof(path), "%s/%s", directory, task->record);
    snprintf(scratch, sizeof(scratch), "%s/task-update", directory);
    FILE *record = fopen(scratch, "w");
    CHECK(record);
    fprintf(record, "%s %u %s\n", state, task->states, task->title);
    CHECK(!fclose(record) && !rename(scratch, path));
}

static void task_done(void *data, struct zwlr_foreign_toplevel_handle_v1 *handle) {
    struct Task *task = data;
    CHECK(task->on_output);
    record_task(task, "live");
    const bool minimized = task->states & (1u << ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MINIMIZED);
    const bool maximized = task->states & (1u << ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MAXIMIZED);
    if (!strcmp(task->title, "Minimize") && !minimized)
        zwlr_foreign_toplevel_handle_v1_set_minimized(handle);
    else if (!strcmp(task->title, "Restore") && minimized)
        zwlr_foreign_toplevel_handle_v1_activate(handle, task->panel->seat);
    else if (!strcmp(task->title, "Maximize") && !maximized)
        zwlr_foreign_toplevel_handle_v1_set_maximized(handle);
    else if (!strcmp(task->title, "Float") && maximized)
        zwlr_foreign_toplevel_handle_v1_unset_maximized(handle);
    else if (!strcmp(task->title, "Close"))
        zwlr_foreign_toplevel_handle_v1_close(handle);
}

static void task_closed(void *data, struct zwlr_foreign_toplevel_handle_v1 *handle) {
    record_task(data, "closed");
    zwlr_foreign_toplevel_handle_v1_destroy(handle);
    free(data);
}

static void task_created(void *data, struct zwlr_foreign_toplevel_manager_v1 *manager,
                         struct zwlr_foreign_toplevel_handle_v1 *handle) {
    (void)manager;
    struct Task *task = calloc(1, sizeof(*task));
    CHECK(task);
    task->panel = data;
    static const struct zwlr_foreign_toplevel_handle_v1_listener events = {
        .title = task_title, .app_id = task_app, .output_enter = task_output, .output_leave = task_output_leave,
        .state = task_state, .done = task_done, .closed = task_closed,
    };
    CHECK(!zwlr_foreign_toplevel_handle_v1_add_listener(handle, &events, task));
}

static void tasks_finished(void *data, struct zwlr_foreign_toplevel_manager_v1 *manager) {
    (void)data; (void)manager;
}

static void logical_position(void *data, struct zxdg_output_v1 *output, int32_t x, int32_t y) {
    (void)data; (void)output;
    CHECK(!x && !y);
}

static void logical_size(void *data, struct zxdg_output_v1 *output, int32_t width, int32_t height) {
    (void)data; (void)output;
    CHECK(width == 960 && height == 600);
}

static void output_name(void *data, struct zxdg_output_v1 *output, const char *name) {
    (void)output;
    bool *named = data;
    *named = name[0] != '\0';
}

static void output_description(void *data, struct zxdg_output_v1 *output, const char *description) {
    (void)data; (void)output; (void)description;
}

static void output_done(void *data, struct zxdg_output_v1 *output) {
    (void)data; (void)output;
}

static int panel(void) {
    struct Probe probe = {0};
    connect_display(&probe);
    CHECK(probe.layer && probe.tasks && probe.seat && probe.output && probe.outputs);
    // Waybar identifies its monitor by the xdg-output name and logical size.
    static const struct zxdg_output_v1_listener output_events = {
        .logical_position = logical_position, .logical_size = logical_size, .done = output_done,
        .name = output_name, .description = output_description,
    };
    bool named = false;
    struct zxdg_output_v1 *output = zxdg_output_manager_v1_get_xdg_output(probe.outputs, probe.output);
    CHECK(output && !zxdg_output_v1_add_listener(output, &output_events, &named));
    CHECK(wl_display_roundtrip(probe.display) >= 0 && named);
    zxdg_output_v1_destroy(output);
    static const struct zwlr_foreign_toplevel_manager_v1_listener tasks = {task_created, tasks_finished};
    CHECK(!zwlr_foreign_toplevel_manager_v1_add_listener(probe.tasks, &tasks, &probe));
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
    probe->maximized = false;
    uint32_t *state;
    wl_array_for_each(state, states) {
        probe->fullscreen |= *state == XDG_TOPLEVEL_STATE_FULLSCREEN;
        probe->activated |= *state == XDG_TOPLEVEL_STATE_ACTIVATED;
        probe->maximized |= *state == XDG_TOPLEVEL_STATE_MAXIMIZED;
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

static void window_close(void *data, struct xdg_toplevel *top) {
    (void)top;
    struct Probe *probe = data;
    probe->closing = true;
}

static void decoration_configure(void *data, struct zxdg_toplevel_decoration_v1 *decoration, uint32_t mode) {
    (void)decoration;
    struct Probe *probe = data;
    probe->decoration_mode = mode;
}

static void keyboard_keymap(void *data, struct wl_keyboard *keyboard, uint32_t format, int fd, uint32_t size) {
    struct Probe *probe = data;
    uint64_t rights;
    CHECK(wl_keyboard_get_version(keyboard) >= 7 && format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 && size > 11);
    CHECK(!tunix_fd_rights_get(fd, &rights) && (rights & TU_RIGHT_MAP_READ) &&
          !(rights & (TU_RIGHT_MAP_WRITE | TU_RIGHT_WRITE | TU_RIGHT_METADATA)));
    const char *keymap = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    CHECK(keymap != MAP_FAILED && !memcmp(keymap, "xkb_keymap ", 11) && !keymap[size - 1]);
    CHECK(!munmap((void *)keymap, size) && !close(fd));
    probe->keymap = true;
}

static void keyboard_enter(void *data, struct wl_keyboard *keyboard, uint32_t serial,
                           struct wl_surface *surface, struct wl_array *keys) {
    (void)data; (void)keyboard; (void)serial; (void)surface; (void)keys;
}

static void keyboard_leave(void *data, struct wl_keyboard *keyboard, uint32_t serial, struct wl_surface *surface) {
    (void)data; (void)keyboard; (void)serial; (void)surface;
}

static void keyboard_key(void *data, struct wl_keyboard *keyboard, uint32_t serial, uint32_t time,
                         uint32_t code, uint32_t state) {
    (void)keyboard; (void)serial; (void)time;
    struct Probe *probe = data;
    if (probe->keymap && code == 30 && state == WL_KEYBOARD_KEY_STATE_PRESSED)
        probe->keypress = true;
}

static void keyboard_mods(void *data, struct wl_keyboard *keyboard, uint32_t serial,
                          uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group) {
    (void)data; (void)keyboard; (void)serial; (void)depressed; (void)latched; (void)locked; (void)group;
}

static void keyboard_repeat(void *data, struct wl_keyboard *keyboard, int32_t rate, int32_t delay) {
    (void)data; (void)keyboard; (void)rate; (void)delay;
}

static void seat_caps(void *data, struct wl_seat *seat, uint32_t capabilities) {
    if (!(capabilities & WL_SEAT_CAPABILITY_KEYBOARD))
        return;
    static const struct wl_keyboard_listener events = {
        .keymap = keyboard_keymap, .enter = keyboard_enter, .leave = keyboard_leave,
        .key = keyboard_key, .modifiers = keyboard_mods, .repeat_info = keyboard_repeat,
    };
    struct wl_keyboard *keyboard = wl_seat_get_keyboard(seat);
    CHECK(keyboard && !wl_keyboard_add_listener(keyboard, &events, data));
}

static void seat_name(void *data, struct wl_seat *seat, const char *name) {
    (void)data; (void)seat; (void)name;
}

static struct xdg_toplevel *open_window(struct Probe *probe, bool frame, const char *app, const char *title) {
    connect_display(probe);
    CHECK(!probe->layer && !probe->tasks && probe->decorations);
    static const struct wl_seat_listener seat_events = {.capabilities = seat_caps, .name = seat_name};
    CHECK(probe->seat && !wl_seat_add_listener(probe->seat, &seat_events, probe));
    static const struct xdg_surface_listener surface_events = {xdg_configure};
    static const struct xdg_toplevel_listener window_events = {
        .configure = window_configure, .close = window_close,
    };
    static const struct zxdg_toplevel_decoration_v1_listener decoration_events = {decoration_configure};
    struct xdg_surface *role = xdg_wm_base_get_xdg_surface(probe->shell, probe->surface);
    struct xdg_toplevel *top = xdg_surface_get_toplevel(role);
    CHECK(role && top && !xdg_surface_add_listener(role, &surface_events, probe) &&
          !xdg_toplevel_add_listener(top, &window_events, probe));
    xdg_toplevel_set_app_id(top, app);
    xdg_toplevel_set_title(top, title);
    struct zxdg_toplevel_decoration_v1 *decoration =
        zxdg_decoration_manager_v1_get_toplevel_decoration(probe->decorations, top);
    const uint32_t mode = frame ? ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE :
                                  ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE;
    CHECK(decoration && !zxdg_toplevel_decoration_v1_add_listener(decoration, &decoration_events, probe));
    zxdg_toplevel_decoration_v1_set_mode(decoration, mode);
    wl_surface_commit(probe->surface);
    while (!probe->configured)
        CHECK(wl_display_dispatch(probe->display) >= 0);
    CHECK(probe->decoration_mode == mode);
    return top;
}

static void expect_task(const char *record, const char *state, unsigned flags, const char *title) {
    char path[256], expected[120], line[120] = "";
    snprintf(path, sizeof(path), "%s/%s", directory, record);
    snprintf(expected, sizeof(expected), "%s %u %s\n", state, flags, title);
    for (unsigned i = 0; i < 100; ++i) {
        FILE *file = fopen(path, "r");
        if (file) {
            const bool matches = fgets(line, sizeof(line), file) && !strcmp(line, expected);
            fclose(file);
            if (matches)
                return;
        }
        const struct timespec delay = {0, 20000000};
        nanosleep(&delay, NULL);
    }
    fprintf(log_file, "expected %s in %s, got %s\n", expected, record, line);
    CHECK(false);
}

static void request_pointer(const char *step) {
    char path[256];
    snprintf(path, sizeof(path), "%s/%s", directory, step);
    CHECK(!close(open(path, O_WRONLY | O_CREAT | O_EXCL, 0600)));
}

static void expect_pixel(const char *capture, unsigned x, unsigned y, uint32_t color) {
    for (unsigned i = 0; i < 100; ++i) {
        if (sample(capture, x, y) == color)
            return;
        const struct timespec delay = {0, 20000000};
        nanosleep(&delay, NULL);
    }
    fprintf(log_file, "pixel %u,%u expected %#x got %#x\n", x, y, color, sample(capture, x, y));
    CHECK(false);
}

static void verify(void) {
    char path[256], capture[256];
    snprintf(capture, sizeof(capture), "%s/capture", directory);
    expect_scene(capture, 0x28a040, 0x23364c, 0x23364c);
    snprintf(path, sizeof(path), "%s/task-first", directory);
    CHECK(access(path, F_OK) < 0 && errno == ENOENT);

    struct Probe probe = {0};
    struct xdg_toplevel *top = open_window(&probe, true, "tvvt", "Application title");
    paint(&probe, 0xd54060);
    CHECK(wl_display_roundtrip(probe.display) >= 0 && probe.activated);

    expect_scene(capture, 0x28a040, 0xd54060, 0x23364c);
    CHECK(sample(capture, 285, 137) == 0x445566);
    const unsigned active = 1u << ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_ACTIVATED;
    const unsigned hidden = 1u << ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MINIMIZED;
    const unsigned large = 1u << ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MAXIMIZED;
    const unsigned full = 1u << ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_FULLSCREEN;
    expect_task("task-first", "live", active, "Application title");
    // wlroots starts at (100,100). The pinned 24px Vimix image has a
    // (4,4) hotspot and this opaque white/gray pair just below its tip.
    CHECK(sample(capture, 100, 101) == 0xffffff && sample(capture, 101, 101) == 0xa2a2a2);

    struct Probe second = {0};
    struct xdg_toplevel *second_top = open_window(&second, false, "fixture.second", "Second application");
    paint(&second, 0x936ba5);
    CHECK(wl_display_roundtrip(second.display) >= 0 && second.activated);
    CHECK(wl_display_roundtrip(probe.display) >= 0 && !probe.activated);
    expect_scene(capture, 0x28a040, 0x936ba5, 0x23364c);
    CHECK(sample(capture, 285, 137) == 0x936ba5);
    expect_task("task-second", "live", active, "Second application");
    xdg_toplevel_set_title(second_top, "Minimize");
    CHECK(wl_display_flush(second.display) >= 0);
    expect_task("task-second", "live", hidden, "Minimize");
    expect_scene(capture, 0x28a040, 0xd54060, 0x23364c);
    xdg_toplevel_set_title(second_top, "Restore");
    CHECK(wl_display_flush(second.display) >= 0);
    expect_task("task-second", "live", active, "Restore");
    expect_scene(capture, 0x28a040, 0x936ba5, 0x23364c);

    second.configured = false;
    xdg_toplevel_set_fullscreen(second_top, NULL);
    wl_surface_commit(second.surface);
    while (!second.configured || !second.fullscreen)
        CHECK(wl_display_dispatch(second.display) >= 0);
    paint(&second, 0x936ba5);
    expect_scene(capture, 0x936ba5, 0x936ba5, 0x936ba5);
    expect_task("task-second", "live", active | full, "Restore");
    xdg_toplevel_set_title(second_top, "Close");
    while (!second.closing)
        CHECK(wl_display_dispatch(second.display) >= 0);
    wl_display_disconnect(second.display);
    expect_task("task-second", "closed", active | full, "Close");
    expect_scene(capture, 0x28a040, 0xd54060, 0x23364c);
    CHECK(wl_display_roundtrip(probe.display) >= 0 && probe.activated);
    probe.configured = false;
    xdg_toplevel_set_title(top, "Maximize");
    while (!probe.configured || !probe.maximized)
        CHECK(wl_display_dispatch(probe.display) >= 0);
    CHECK(probe.width == 954 && probe.height == 532);
    paint(&probe, 0xd54060);
    expect_task("task-first", "live", active | large, "Maximize");
    expect_scene(capture, 0x28a040, 0xd54060, 0xd54060);
    probe.configured = false;
    xdg_toplevel_set_title(top, "Float");
    while (!probe.configured || probe.maximized)
        CHECK(wl_display_dispatch(probe.display) >= 0);
    CHECK(probe.width == 634 && probe.height == 344);
    paint(&probe, 0xd54060);
    expect_task("task-first", "live", active, "Float");
    expect_scene(capture, 0x28a040, 0xd54060, 0x23364c);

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
    expect_scene(capture, 0x28a040, 0xd54060, 0x23364c);

    request_pointer("drag");
    while (!probe.keypress)
        CHECK(wl_display_dispatch(probe.display) >= 0);
    expect_pixel(capture, 200, 145, 0x23364c);
    expect_pixel(capture, 370, 177, 0x445566);
    request_pointer("resize");
    while (probe.width != 684)
        CHECK(wl_display_dispatch(probe.display) >= 0);
    CHECK(probe.height == 344);
    paint(&probe, 0xd54060);
    expect_pixel(capture, 915, 300, 0xd54060);
    request_pointer("click-close");
    while (!probe.closing)
        CHECK(wl_display_dispatch(probe.display) >= 0);
    wl_display_disconnect(probe.display);
    expect_scene(capture, 0x28a040, 0x23364c, 0x23364c);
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

static void inject(int fd, uint32_t kind, int a, int b) {
    const struct tunix_seat_event event = {kind, 1, a, b};
    CHECK(send(fd, &event, sizeof(event), MSG_NOSIGNAL) == sizeof(event));
}

static void pointer_step(int fd, unsigned step) {
    enum { LEFT = 0x110 };
    // Start each operation on a different part of the acknowledged frame.
    if (step == 0) {
        inject(fd, TU_SEAT_KEY, 30, 1); // evdev KEY_A to the focused window.
        inject(fd, TU_SEAT_KEY, 30, 0);
        inject(fd, TU_SEAT_MOTION, 250, 40); // Title at (350,140).
        inject(fd, TU_SEAT_BUTTON, LEFT, 1);
        inject(fd, TU_SEAT_MOTION, 80, 40);
    } else if (step == 1) {
        inject(fd, TU_SEAT_MOTION, 448, 140); // Right edge at (878,320).
        inject(fd, TU_SEAT_BUTTON, LEFT, 1);
        inject(fd, TU_SEAT_MOTION, 50, 0);
    } else {
        inject(fd, TU_SEAT_MOTION, -66, -134); // Reordered close button at (862,186).
        inject(fd, TU_SEAT_BUTTON, LEFT, 1);
    }
    inject(fd, TU_SEAT_BUTTON, LEFT, 0);
}

static int run_fixture(void) {
    char path[256], capture[256];
    snprintf(capture, sizeof(capture), "%s/capture", directory);
    int seat[2];
    CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, seat));
    pid_t parent = fork();
    CHECK(parent >= 0);
    if (!parent) {
        char fd[16];
        CHECK(!fcntl(seat[1], F_SETFD, 0));
        snprintf(fd, sizeof(fd), "%d", seat[1]);
        execl("/usr/bin/tunix-compositor", "tunix-compositor", "--socket", "parent", "--size",
              "1024x640", "--capture", capture, "--seat-fd", fd, NULL);
        _exit(127);
    }
    close(seat[1]);
    snprintf(path, sizeof(path), "%s/parent", directory);
    struct stat info;
    for (unsigned tick = 0; tick < 150 && stat(path, &info); ++tick) {
        const struct timespec delay = {0, 20000000};
        nanosleep(&delay, NULL);
    }
    inject(seat[0], TU_SEAT_MOTION, -412, -220); // Parent starts at (512,320).
    pid_t desktop = fork();
    if (!desktop) {
        execl("/usr/bin/tunix-desktop", "tunix-desktop", "--socket", "desktop",
              "--panel", "/usr/bin/tvvt-desktop-probe", NULL);
        _exit(127);
    }
    bool passed = false;
    static const char *steps[] = {"drag", "resize", "click-close"};
    unsigned step = 0;
    for (unsigned tick = 0; desktop > 0 && tick < 500; ++tick) {
        if (step < sizeof(steps) / sizeof(steps[0])) {
            snprintf(path, sizeof(path), "%s/%s", directory, steps[step]);
            if (!stat(path, &info))
                pointer_step(seat[0], step++);
        }
        snprintf(path, sizeof(path), "%s/result", directory);
        if (!stat(path, &info)) {
            passed = true;
            break;
        }
        const struct timespec delay = {0, 20000000};
        nanosleep(&delay, NULL);
    }

    passed &= stop_child(desktop);
    passed &= stop_child(parent);
    close(seat[0]);
    if (passed) {
        puts("TVVT nested terminal, decorations, panel taskbar and fullscreen passed");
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
    if (argc == 2 && !strcmp(argv[1], "--terminal-size")) {
        struct winsize size;
        CHECK(!ioctl(STDIN_FILENO, TIOCGWINSZ, &size));
        printf("%u %u\n", size.ws_row, size.ws_col);
        return 0;
    }

    if (argc == 2 && !strcmp(argv[1], "--native-window")) {
        struct Probe window = {0};
        open_window(&window, true, "fixture.second", "Tunix native window");
        paint(&window, 0xd54060);
        while (!window.closing)
            CHECK(wl_display_dispatch(window.display) >= 0);
        wl_display_disconnect(window.display);
        return 0;
    }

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
