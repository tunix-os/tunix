// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "checks.h"

static void diagnostic(const char* command) {
    int result = system(command);
    if (result)
        fprintf(stderr, "diagnostic exit %d: %s\n", result, command);
    CHECK(result == 0);
}

static Window mapped(Display* display, const char* title) {
    Window root, parent, *children;
    unsigned count;
    Window result = None;
    CHECK(XQueryTree(display, DefaultRootWindow(display), &root, &parent, &children, &count));
    for (unsigned i = 0; i < count; ++i) {
        char* name = NULL;
        if (XFetchName(display, children[i], &name) && name) {
            XWindowAttributes attr;
            if (!strcmp(name, title) && XGetWindowAttributes(display, children[i], &attr) &&
                attr.map_state == IsViewable)
                result = children[i];
            XFree(name);
        }
    }
    XFree(children);
    return result;
}

// Check the actual process, a mapped window and its title. For xterm also
// check the PTY side with real compositor keyboard input, no XTEST injection.
static void application(Display* display, const char* program, const char* title) {
    bool terminal = !strcmp(program, "/usr/bin/xterm"), events = !strcmp(program, "/usr/bin/xev");
    printf("Opening %s\n", program);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(ConnectionNumber(display));
        if (terminal)
            execl(program, program, "-T", title, "-geometry", "60x16", "-e", "/bin/sh", "-c",
                  "test -t 0 && echo ready >pty-ready && read key && echo \"$key\" >pty-result",
                  NULL);
        else if (events) {
            CHECK(freopen("xev.log", "w", stdout));
            execl(program, program, "-name", title, "-event", "keyboard", NULL);
        } else
            execl(program, program, "-title", title, NULL);
        _exit(127);
    }
    Window window = 0;
    for (int i = 0; i < 200; ++i) {
        int status;
        if (waitpid(child, &status, WNOHANG) == child) {
            fprintf(stderr, "%s exited early status=%d\n", program, status);
            CHECK(false);
        }
        window = mapped(display, title);
        if (window && (!terminal || !access("pty-ready", F_OK)))
            break;
        pause_tick();
    }
    CHECK(window);
    if (events) {
        expect_focus(display, window);
        inject(TU_SEAT_KEY, 30, 1);
        inject(TU_SEAT_KEY, 30, 0);
        bool got = false;
        for (int i = 0; i < 100 && !got; ++i) {
            char line[512];
            FILE* f = fopen("xev.log", "r");
            CHECK(f);
            while (fgets(line, sizeof(line), f))
                got |= strstr(line, "keysym 0x61, a") != NULL;
            fclose(f);
            if (!got)
                pause_tick();
        }
        CHECK(got);
    }
    if (terminal) {
        CHECK(!access("pty-ready", F_OK));
        expect_focus(display, window);
        inject(TU_SEAT_KEY, 30, 1);
        inject(TU_SEAT_KEY, 30, 0);
        inject(TU_SEAT_KEY, 28, 1);
        inject(TU_SEAT_KEY, 28, 0);
        for (int i = 0; i < 100 && access("pty-result", F_OK); ++i)
            pause_tick();
        FILE* file = fopen("pty-result", "r");
        CHECK(file && fgetc(file) == 'a' && fgetc(file) == '\n');
        fclose(file);
        puts("Xterm PTY and real seat input passed");
    }
    stop_child(&child);
}

void test_programs(void) {
    diagnostic("xdpyinfo >info && grep -q MIT-SHM info");
    diagnostic("xrandr --query >outputs && grep ' connected' outputs");
    diagnostic("xprop -root _NET_WORKAREA");
    diagnostic("xauth info");
    Display* display = XOpenDisplay(NULL);
    CHECK(display);
    // The embedded fallback has no ISO 10646 PCF. Verify the installed font path.
    XFontStruct* font =
        XLoadQueryFont(display, "-misc-fixed-medium-r-semicondensed--13-120-75-75-c-60-iso10646-1");
    CHECK(font);
    XFreeFont(display, font);
    application(display, "/usr/bin/xeyes", "Tunix Xeyes");
    application(display, "/usr/bin/xclock", "Tunix Xclock");
    application(display, "/usr/bin/xev", "Tunix Keyboard");
    application(display, "/usr/bin/xterm", "Tunix Terminal");
    XCloseDisplay(display);
    diagnostic(
        "x11perf -repeat 1 -reps 128 -putimage100 -shmput100 >perf && grep 'ShmPutImage 100' perf");
}
