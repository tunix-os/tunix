// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Run real native clients against a real Wayland connection. The capture is
// made by the outer compositor, independently of the X server's own readback.
#include "checks.h"
#include <sys/file.h>
#include <sys/un.h>
#include <xkbcommon/xkbcommon-x11.h>

void pause_tick(void) {
    const struct timespec tick = {.tv_nsec = 20000000};
    nanosleep(&tick, NULL);
}

static pid_t parent = -1, desktop = -1, server = -1;

void stop_child(pid_t* child) {
    if (*child <= 0)
        return;
    kill(*child, SIGTERM);
    for (unsigned i = 0; i < 100; ++i) {
        if (waitpid(*child, NULL, WNOHANG) == *child) {
            *child = -1;
            return;
        }
        pause_tick();
    }
    kill(*child, SIGKILL);
    waitpid(*child, NULL, 0);
    *child = -1;
    fputs("Xwayland fixture failed to retire child\n", stderr);
}

static void cleanup(void) {
    stop_child(&server);
    stop_child(&desktop);
    stop_child(&parent);
}

static int seat, control;

void inject(unsigned kind, int a, int b) {
    const struct tunix_seat_event event = {kind, 1, a, b};
    CHECK(send(seat, &event, sizeof(event), MSG_NOSIGNAL) == sizeof(event));
}

static void start_parent(void) {
    int pair[2];
    CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair));
    seat = pair[0];
    parent = fork();
    CHECK(parent >= 0);
    if (!parent) {
        char fd[16];
        CHECK(!fcntl(pair[1], F_SETFD, 0));
        snprintf(fd, sizeof(fd), "%d", pair[1]);
        execl("/usr/bin/twc", "twc", "--socket", "parent", "--size", "1024x640", "--capture",
              "capture", "--seat-fd", fd, NULL);
        _exit(127);
    }
    close(pair[1]);
    for (unsigned i = 0; i < 150 && access("parent", F_OK); ++i)
        pause_tick();
    CHECK(!access("parent", F_OK));
}

static void start_desktop(bool with_x11) {
    int pair[2];
    unlink("session");
    CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair));
    control = pair[0];
    desktop = fork();
    CHECK(desktop >= 0);
    if (!desktop) {
        char fd[16];
        CHECK(!fcntl(pair[1], F_SETFD, 0));
        snprintf(fd, sizeof(fd), "%d", pair[1]);
        CHECK(!setenv("PANEL_COMMANDS", fd, 1) && !setenv("WAYLAND_DISPLAY", "parent", 1));
        if (with_x11) {
            // Delay publication until a first launch fails at exec.
            char* path;
            CHECK(asprintf(&path, "%s/Xwayland", getenv("XDG_RUNTIME_DIR")) >= 0);
            CHECK(!setenv("WLR_XWAYLAND", path, 1));
            free(path);
        } else {
            // Emulate an X-enabled parent desktop with an existing display.
            CHECK(getenv("DISPLAY") && getenv("XAUTHORITY"));
            CHECK(!setenv("EXPECT_WAYLAND_ONLY", "1", 1));
        }
        execl("/usr/bin/tvvt-wc", "tvvt-wc", "--socket", "desktop", "--no-terminal", "--panel",
              "/usr/bin/xwayland-smoke", with_x11 ? NULL : "--no-xwayland", NULL);
        _exit(127);
    }
    close(pair[1]);
    for (unsigned i = 0; i < 150 && access("session", F_OK); ++i)
        pause_tick();
    CHECK(!access("session", F_OK));
    CHECK(!setenv("WAYLAND_DISPLAY", "desktop", 1));
}

// Model a disk boot that reused the PID recorded by an earlier session.
// In this isolated guest :0 still has a listener, :1 is reserved during
// teardown and :2 is abandoned. Only the last display may be reclaimed.
static void test_reservations(void) {
    int locks[3], listener = -1;
    for (unsigned i = 0; i < 3; ++i) {
        char lock[64];
        snprintf(lock, sizeof(lock), "/tmp/.X%u-lock", i);
        locks[i] = open(lock, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0444);
        CHECK(locks[i] >= 0 && dprintf(locks[i], "%10d\n", getpid()) == 11);
        if (i == 1)
            CHECK(!flock(locks[i], LOCK_EX | LOCK_NB));
        for (unsigned j = 0; j < 2; ++j) {
            struct sockaddr_un addr = {.sun_family = AF_UNIX};
            snprintf(addr.sun_path, sizeof(addr.sun_path), "/tmp/.X11-unix/X%u%s", i, j ? "_" : "");
            int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
            CHECK(fd >= 0 && !bind(fd, (struct sockaddr*)&addr, sizeof(addr)));
            if (!i && !j) {
                CHECK(!listen(fd, 1));
                listener = fd;
            } else {
                close(fd);
            }
        }
    }
    start_desktop(true);
    FILE* file = fopen("session", "r");
    char name[32];
    CHECK(file && fgets(name, sizeof(name), file) && !fclose(file) && !strcmp(name, ":2\n"));
    CHECK(accept(listener, NULL, NULL) < 0 && errno == EAGAIN);
    close(listener);
    int fd = open("/tmp/.X2-lock", O_RDONLY | O_CLOEXEC);
    CHECK(fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) < 0 && errno == EAGAIN);
    close(fd);
    for (unsigned i = 0; i < 2; ++i) {
        char path[64];
        snprintf(path, sizeof(path), "/tmp/.X11-unix/X%u", i);
        CHECK(!unlink(path));
        strcat(path, "_");
        CHECK(!unlink(path));
        snprintf(path, sizeof(path), "/tmp/.X%u-lock", i);
        CHECK(!unlink(path));
    }
    for (unsigned i = 0; i < 3; ++i)
        close(locks[i]);
    puts("Xwayland active, reserved and abandoned displays passed");
}

// A rootful server chooses its display number. Authorize this disposable
// session before opening the listener, then read the display from -displayfd.
static void rootful(void) {
    char secret[16];
    CHECK(!getentropy(secret, sizeof(secret)));
    char name[] = "MIT-MAGIC-COOKIE-1";
    Xauth auth = {.family = FamilyWild,
                  .name = name,
                  .name_length = sizeof(name) - 1,
                  .data = secret,
                  .data_length = sizeof(secret)};
    FILE* file = fopen("authority", "wb");
    CHECK(file && XauWriteAuth(file, &auth) && !fclose(file));
    CHECK(!setenv("XAUTHORITY", "authority", 1));
    int ready[2];
    CHECK(!pipe(ready));
    server = fork();
    CHECK(server >= 0);
    if (!server) {
        char fd[32];
        close(ready[0]);
        snprintf(fd, sizeof(fd), "%d", ready[1]);
        execl("/usr/bin/Xwayland", "Xwayland", "-displayfd", fd, "-auth", "authority", "-geometry",
              "800x500", "-noreset", NULL);
        _exit(127);
    }
    close(ready[1]);
    struct pollfd p = {.fd = ready[0], .events = POLLIN};
    char display[32] = ":";
    size_t n = 0;
    do {
        CHECK(poll(&p, 1, 8000) == 1);
        CHECK(n + 2 < sizeof(display) && read(ready[0], display + ++n, 1) == 1);
    } while (display[n] >= '0' && display[n] <= '9');
    close(ready[0]);
    CHECK(n > 1 && display[n] == '\n');
    display[n] = 0;
    CHECK(!setenv("DISPLAY", display, 1));
    printf("Xwayland rootful ready on %s\n", display);
}

void expect_pixels(unsigned color) {
    unsigned max_area = 0;
    for (int i = 0; i < 150; ++i) {
        FILE* f = fopen("capture", "rb");
        if (f) {
            unsigned width, height, max;
            bool found = false;
            if (fscanf(f, "P6\n%u %u\n%u", &width, &height, &max) == 3 && getc(f) == '\n' &&
                max == 255) {
                CHECK(width == 1024 && height == 640);
                unsigned char rgb[1024 * 3];
                unsigned area = 0;
                for (unsigned j = 0; j < height && fread(rgb, sizeof(rgb), 1, f); ++j) {
                    for (unsigned i = 0; i < sizeof(rgb); i += 3)
                        area += ((unsigned)rgb[i] << 16 | rgb[i + 1] << 8 | rgb[i + 2]) == color;
                    if (area > max_area)
                        max_area = area;
                    if (area > 12000) {
                        found = true;
                        break;
                    }
                }
            }
            fclose(f);
            if (found)
                return;
        }
        pause_tick();
    }
    fprintf(stderr, "Expected #%06x, found at most %u pixels\n", color, max_area);
    CHECK(!"expected X11 pixels in parent capture");
}

static void render(void) {
    unlink("capture");
    Display* dpy = XOpenDisplay(NULL);
    CHECK(dpy);
    int screen = DefaultScreen(dpy);
    Window win =
        XCreateSimpleWindow(dpy, RootWindow(dpy, screen), 80, 80, 320, 200, 0, 0, 0x9346d1);
    XStoreName(dpy, win, "Native X11");
    XMapWindow(dpy, win);
    XSync(dpy, False);
    xcb_connection_t* conn = xcb_connect(NULL, NULL);
    CHECK(conn && !xcb_connection_has_error(conn));
    xcb_get_geometry_reply_t* g = xcb_get_geometry_reply(conn, xcb_get_geometry(conn, win), NULL);
    CHECK(g && g->width == 320 && g->height == 200);
    free(g);
    expect_pixels(0x9346d1);
    xcb_disconnect(conn);
    XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);
    puts("Xlib and independent XCB geometry and Wayland presentation passed");
}

// Run as the session's panel to observe exactly the environment given to
// desktop applications. The actual X and Wayland probes run outside the panel.
static int export_session(void) {
    const char *dpy = getenv("DISPLAY"), *auth = getenv("XAUTHORITY");
    if (getenv("EXPECT_WAYLAND_ONLY"))
        CHECK(!dpy && !auth);
    else
        CHECK(dpy && auth);
    FILE* f = fopen("session.new", "w");
    CHECK(f && fprintf(f, "%s\n%s\n", dpy ? dpy : "", auth ? auth : "") > 0 && !fclose(f));
    CHECK(!rename("session.new", "session"));
    return serve_panel(atoi(getenv("PANEL_COMMANDS")));
}

static pid_t xserver(void) {
    struct tunix_process_query query = {.version = TU_PROCESS_INFO_VERSION, .bytes = sizeof(query)};
    while (!tunix_process_query(&query) && query.count) {
        for (unsigned i = 0; i < query.count; ++i)
            if (query.records[i].state == TU_PROCESS_LIVE &&
                !strcmp(query.records[i].name, "Xwayland"))
                return query.records[i].pid;
    }
    return -1;
}

static void expect_refusal(void) {
    char cookie[16] = {0}, name[] = "MIT-MAGIC-COOKIE-1";
    xcb_auth_info_t auth = {sizeof(name) - 1, name, sizeof(cookie), cookie};
    xcb_connection_t* conn = xcb_connect_to_display_with_auth_info(NULL, &auth, NULL);
    CHECK(conn && xcb_connection_has_error(conn));
    xcb_disconnect(conn);
}

// Query the actual server keyboard, as a toolkit would. The fixture uses
// the default US layout. Discover its keycode by name rather than assuming
// that native seat, Wayland and X11 keycodes are interchangeable.
static void check_keymap(xcb_connection_t* conn) {
    CHECK(xkb_x11_setup_xkb_extension(
        conn, XKB_X11_MIN_MAJOR_XKB_VERSION, XKB_X11_MIN_MINOR_XKB_VERSION,
        XKB_X11_SETUP_XKB_EXTENSION_NO_FLAGS, NULL, NULL, NULL, NULL));
    int32_t keyboard = xkb_x11_get_core_keyboard_device_id(conn);
    struct xkb_context* context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    CHECK(keyboard >= 0 && context);
    struct xkb_keymap* map =
        xkb_x11_keymap_new_from_device(context, conn, keyboard, XKB_KEYMAP_COMPILE_NO_FLAGS);
    CHECK(map);
    struct xkb_state* state = xkb_x11_state_new_from_device(map, conn, keyboard);
    xkb_keycode_t key = xkb_keymap_key_by_name(map, "AC01");
    CHECK(state && key != XKB_KEYCODE_INVALID &&
          xkb_state_key_get_one_sym(state, key) == XKB_KEY_a);
    xkb_state_unref(state);
    xkb_keymap_unref(map);
    xkb_context_unref(context);
    puts("Xwayland XKB keyboard discovery, keymap and state passed");
}

static void rootless(void) {
    char display[32], path[1024];
    FILE* f = fopen("session", "r");
    CHECK(f && fgets(display, sizeof(display), f) && fgets(path, sizeof(path), f) && !fclose(f));
    display[strcspn(display, "\n")] = 0;
    path[strcspn(path, "\n")] = 0;
    struct stat st;
    CHECK(!lstat(path, &st) && S_ISREG(st.st_mode) && !(st.st_mode & 077));
    CHECK(!setenv("DISPLAY", display, 1) && !setenv("XAUTHORITY", path, 1));
    CHECK(xserver() < 0);
    printf("Requesting lazy Xwayland on %s\n", display);
    xcb_connection_t* conn = xcb_connect(NULL, NULL);
    CHECK(conn && xcb_connection_has_error(conn));
    xcb_disconnect(conn);
    CHECK(xserver() < 0 && !symlink("/usr/bin/Xwayland", "Xwayland"));
    conn = xcb_connect(NULL, NULL);
    CHECK(conn && !xcb_connection_has_error(conn));
    puts("Xwayland retry after failed exec passed");
    expect_refusal();
    check_keymap(conn);
    render();
    test_exchange();
    test_programs();
    test_windows();
    test_outputs(control);
    test_shm(conn);
    // Kill a live server with an associated window, not an empty, idle one.
    xcb_screen_t* screen = xcb_setup_roots_iterator(xcb_get_setup(conn)).data;
    xcb_window_t live = xcb_generate_id(conn);
    xcb_create_window(conn, XCB_COPY_FROM_PARENT, live, screen->root, 40, 40, 240, 170, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, XCB_CW_BACK_PIXEL,
                      (uint32_t[]){0x18f2ed});
    xcb_map_window(conn, live);
    CHECK(xcb_flush(conn) > 0);
    expect_pixels(0x18f2ed);
    pid_t pid = xserver();
    CHECK(pid > 0);
    CHECK(!kill(pid, SIGKILL));
    for (unsigned tick = 0; tick < 150 && xserver() == pid; ++tick)
        pause_tick();
    xcb_disconnect(conn);
    CHECK(xserver() < 0);
    puts("Checking lazy Xwayland recovery");
    // Missing credentials must not put the next server in local-trust mode.
    CHECK(!rename(path, "saved-authority"));
    expect_refusal();
    CHECK(!rename("saved-authority", path));
    conn = xcb_connect(NULL, NULL);
    CHECK(conn && !xcb_connection_has_error(conn));
    CHECK(xserver() > 0);
    test_exchange();
    render();
    xcb_disconnect(conn);
    // The 10 s idle grace should retire only the server, leaving its X
    // sockets and credentials usable for a new generation on this login.
    for (int i = 0; i < 750 && xserver() > 0; ++i)
        pause_tick();
    CHECK(xserver() < 0 && !access(path, F_OK));
    render();
    CHECK(xserver() > 0);
    puts("Xwayland idle retirement and reactivation passed");
    // Losing the login's controlling terminal must follow the same
    // retirement path as logout, even with a running X server.
    CHECK(!kill(desktop, SIGHUP));
    int status;
    CHECK(waitpid(desktop, &status, 0) == desktop && WIFEXITED(status) && !WEXITSTATUS(status));
    desktop = -1;
    char listener[128];
    snprintf(listener, sizeof(listener), "/tmp/.X11-unix/X%s", display + 1);
    CHECK(access(listener, F_OK) && errno == ENOENT);
    snprintf(listener, sizeof(listener), "/tmp/.X%s-lock", display + 1);
    CHECK(access(listener, F_OK) && errno == ENOENT);
    CHECK(access(path, F_OK) && errno == ENOENT);
    close(control);
    puts("Xwayland lazy activation, cookie rejection and recovery passed");
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (getenv("WAYLAND_SOCKET"))
        return export_session();
    // Exercise the same DAC checks as a regular graphical login. The shell
    // harness retains ownership of cleanup after this process drops privileges.
    if (!getuid()) {
        CHECK(!chown(".", 1000, 1000));
        CHECK(!setgroups(0, NULL) && !setgid(1000) && !setuid(1000));
    }
    CHECK(geteuid() && !atexit(cleanup));
    start_parent();
    test_reservations();
    rootful();
    render();
    expect_refusal();
    stop_child(&server);
    rootless();
    start_desktop(false);
    CHECK(xserver() < 0);
    puts("Wayland-only desktop cleared inherited X display and authority");
    cleanup();
    close(control);
    close(seat);
    return 0;
}
