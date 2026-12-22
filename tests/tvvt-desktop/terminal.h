// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <poll.h>
#include <termios.h>

// The shell probe is a child of the Big Terminal. Talk to it through the
// PTY and create an unrelated, public Wayland connection for the clipboard.
static size_t read_paste(char* text, size_t capacity) {
    const char start[] = "\033[200~", end[] = "\033[201~";
    size_t used = 0;
    while (used < capacity) {
        struct pollfd fd = {STDIN_FILENO, POLLIN, 0};
        CHECK(poll(&fd, 1, 1500) == 1);
        ssize_t n = read(fd.fd, text + used, capacity - used);
        CHECK(n > 0);
        used += n;
        if (used >= 12 && !memcmp(text + used - 6, end, 6)) {
            CHECK(!memcmp(text, start, 6));
            memmove(text, text + 6, used - 12);
            return used - 12;
        }
    }
    CHECK(false);
    return 0;
}

static void send_terminal_text(void* data, struct wl_data_source* source, const char* type,
                               int fd) {
    (void)source;
    CHECK(!strcmp(type, "text/plain;charset=utf-8"));
    *(int*)data = fd;
}

// Make the transfer larger than both the clipboard pipe and PTY input queue.
// Throttle the slave briefly, so the terminal must handle a partial write
// without reordering input or replaying the bracket markers.
static void verify_long_paste(int fd) {
    enum { payload = 96 * 1024 + 13 };

    static const char bytes[] = "ok\033[201~\001\302\233\342\202\254";
    static const char filtered[] = "ok[201~\342\202\254";
    char* text = malloc(payload + sizeof(filtered) + 12);
    CHECK(text);
    for (size_t i = 0; i < payload; ++i)
        text[i] = 'a' + i % 26;

    pid_t writer = fork();
    CHECK(writer >= 0);
    if (!writer) {
        // Split a UTF-8 code point and send a bogus end marker.
        if (write(fd, bytes, sizeof(bytes) - 2) != sizeof(bytes) - 2)
            _exit(1);
        nanosleep(&(struct timespec){0, 20000000}, NULL);
        if (write(fd, bytes + sizeof(bytes) - 2, 1) != 1)
            _exit(1);
        for (size_t sent = 0; sent < payload;) {
            ssize_t n = write(fd, text + sent, payload - sent);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                _exit(1);
            sent += n;
        }
        _exit(0);
    }
    close(fd);
    nanosleep(&(struct timespec){0, 100000000}, NULL);
    const size_t prefix = sizeof(filtered) - 1;
    CHECK(read_paste(text, payload + prefix + 12) == payload + prefix);
    CHECK(!memcmp(text, filtered, prefix));
    for (size_t i = 0; i < payload; ++i)
        CHECK(text[prefix + i] == 'a' + (int)(i % 26));
    free(text);
    int status;
    CHECK(waitpid(writer, &status, 0) == writer && WIFEXITED(status) && !WEXITSTATUS(status));
}

static void verify_terminal_clipboard(void) {
    struct termios raw;
    CHECK(!tcgetattr(STDIN_FILENO, &raw));
    cfmakeraw(&raw);
    CHECK(!tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw));
    fputs("\033[?2004h\033[H", stdout);
    for (int row = 0; row < 12; ++row)
        printf("\033[%d;1H%.*s", row + 1, 60,
               "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx");
    fflush(stdout);
    nanosleep(&(struct timespec){0, 50000000}, NULL);
    request_pointer("terminal-select");
    char text[128];
    size_t length = read_paste(text, sizeof(text));
    CHECK(length >= 5);
    for (size_t i = 0; i < length; ++i)
        CHECK(text[i] == 'x');

    struct Probe app = {0};
    open_window(&app, true, "fixture.second", "Clipboard");
    struct wl_data_device* device = wl_data_device_manager_get_data_device(app.clipboard, app.seat);
    static const struct wl_data_device_listener clipboard = {.data_offer = offer,
                                                             .selection = selection};
    CHECK(!wl_data_device_add_listener(device, &clipboard, &app));
    paint(&app, 0x18395b);
    CHECK(wl_display_roundtrip(app.display) >= 0 && app.entered && app.selection);
    // This receiver goes away with a full pipe. Its stalled send must
    // neither starve the following reader nor deliver SIGPIPE to tvvtt.
    int full[2], ready[2];
    CHECK(!pipe2(full, O_NONBLOCK | O_CLOEXEC) && !pipe(ready));
    char fill[4096] = {0};
    while (write(full[1], fill, sizeof(fill)) > 0) {
    }
    CHECK(errno == EAGAIN);
    wl_data_offer_receive(app.selection, "text/plain", full[1]);
    wl_data_offer_receive(app.selection, "text/plain", ready[1]);
    close(full[1]);
    close(ready[1]);
    CHECK(wl_display_roundtrip(app.display) >= 0);
    struct pollfd readable = {ready[0], POLLIN, 0};
    CHECK(poll(&readable, 1, 1500) == 1);
    char copy[128];
    CHECK(read(ready[0], copy, sizeof(copy)) == (ssize_t)length && !memcmp(copy, text, length));
    close(full[0]);
    close(ready[0]);

    struct wl_data_source* source = wl_data_device_manager_create_data_source(app.clipboard);
    static const struct wl_data_source_listener events = {.send = send_terminal_text};
    int writer = -1;
    CHECK(!wl_data_source_add_listener(source, &events, &writer));
    wl_data_source_offer(source, "text/plain;charset=utf-8");
    wl_data_device_set_selection(device, source, app.serial);
    CHECK(wl_display_roundtrip(app.display) >= 0);
    request_pointer("terminal-paste");
    while (writer < 0)
        CHECK(wl_display_dispatch(app.display) >= 0);
    verify_long_paste(writer);
    wl_display_disconnect(app.display);
    fputs("TVVT primary, independent clipboard pipes and bracketed paste passed\n", log_file);
}
