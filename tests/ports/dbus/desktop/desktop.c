// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// A regular GIO desktop application. The only input is a D-Bus method call
// or signal from the real shell. Truecolor markers let QMP check each reply
// through the terminal without giving the application the panel's channel.
#include <gio/gio.h>
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>

#define PLAYER "org.mpris.MediaPlayer2"
#define APP PLAYER ".TunixProbe"
#define NOTIFY "org.freedesktop.Notifications"
#define NOTIFY_PATH "/org/freedesktop/Notifications"
#define WATCHER "org.kde.StatusNotifierWatcher"
#define TRAY "org.kde.StatusNotifierItem"
#define PROPERTY(name, type) "<property name='" name "' type='" type "' access='read'/>"

static const char introspection[] =
    "<node>"
    "<interface name='" TRAY "'>"
    "<method name='Activate'><arg type='i'/><arg type='i'/></method>" PROPERTY("Id", "s")
        PROPERTY("Title", "s") PROPERTY("Status", "s") PROPERTY("Category", "s")
            PROPERTY("IconPixmap",
                     "a(iiay)") "</interface>"
                                "<interface name='" PLAYER "'>" PROPERTY(
                                    "Identity",
                                    "s") "</interface>"
                                         "<interface name='" PLAYER ".Player'>"
                                         "<method name='Play'/><method name='PlayPause'/>" PROPERTY(
                                             "PlaybackStatus", "s") PROPERTY("CanPlay", "b")
                                             PROPERTY("CanControl", "b") PROPERTY("CanPause", "b")
                                                 PROPERTY("CanSeek", "b") PROPERTY("CanGoNext", "b")
                                                     PROPERTY("CanGoPrevious", "b")
                                                         PROPERTY("Metadata", "a{sv}") PROPERTY(
                                                             "Position", "x") "</interface></node>";

static GMainLoop* loop;
static guint32 notice;

enum { TRAY_CLICK = 1, PLAY_CLICK = 2, NOTE_CLICK = 4, NOTE_CLOSED = 8 };

static unsigned received;
static unsigned color_base;

// Match a guest compositor release to entry into the actual GDBus callback.
// Defer writing these samples until after the action and marker checks.
static unsigned long long arrived[3];

static void mark(unsigned part) {
    if (part == TRAY_CLICK || part == PLAY_CLICK || part == NOTE_CLICK) {
        struct timespec now;
        if (clock_gettime(CLOCK_MONOTONIC, &now))
            abort();
        arrived[part == TRAY_CLICK   ? 0
                : part == PLAY_CLICK ? 1
                                     : 2] =
            (unsigned long long)now.tv_sec * 1000000000 + now.tv_nsec;
    }
    received |= part;
    printf("\033[48;2;18;201;%um                    \033[0m\n", color_base + part);
    fflush(stdout);
    if (received == (TRAY_CLICK | PLAY_CLICK | NOTE_CLICK | NOTE_CLOSED))
        g_main_loop_quit(loop);
}

static void method(GDBusConnection* bus, const char* sender, const char* path, const char* iface,
                   const char* name, GVariant* params, GDBusMethodInvocation* invocation,
                   gpointer data) {
    if (!strcmp(name, "Activate"))
        mark(TRAY_CLICK);
    else if (!strcmp(name, "Play") || !strcmp(name, "PlayPause"))
        mark(PLAY_CLICK);
    else
        abort();
    g_dbus_method_invocation_return_value(invocation, NULL);
}

static GVariant* property(GDBusConnection* bus, const char* sender, const char* path,
                          const char* iface, const char* name, GError** error, gpointer data) {
    if (!strcmp(name, "Title") || !strcmp(name, "Identity") || !strcmp(name, "Id"))
        return g_variant_new_string("Tunix player");
    if (!strcmp(name, "Status"))
        return g_variant_new_string("Active");
    if (!strcmp(name, "Category"))
        return g_variant_new_string("ApplicationStatus");
    if (!strcmp(name, "PlaybackStatus"))
        return g_variant_new_string("Paused");
    if (!strcmp(name, "Metadata")) {
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&b, "{sv}", "xesam:title", g_variant_new_string("Night train"));
        return g_variant_builder_end(&b);
    }
    if (!strcmp(name, "IconPixmap")) {
        // SNI pixmaps travel as tightly packed network-order ARGB32.
        unsigned char pixels[16 * 16 * 4];
        for (size_t i = 0; i < sizeof(pixels); i += 4)
            memcpy(pixels + i, "\xff\x19\xcf\x85", 4);
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE("a(iiay)"));
        g_variant_builder_add(
            &b, "(ii@ay)", 16, 16,
            g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, pixels, sizeof(pixels), 1));
        return g_variant_builder_end(&b);
    }
    if (!strcmp(name, "Position"))
        return g_variant_new_int64(0);
    return g_variant_new_boolean(!strcmp(name, "CanPlay") || !strcmp(name, "CanControl"));
}

static void notified(GDBusConnection* bus, const char* sender, const char* path, const char* iface,
                     const char* signal, GVariant* params, gpointer data) {
    guint32 id;
    g_variant_get_child(params, 0, "u", &id);
    if (id != notice)
        return;
    if (!strcmp(signal, "ActionInvoked")) {
        const char* key;
        g_variant_get_child(params, 1, "&s", &key);
        if (!strcmp(key, "default"))
            mark(NOTE_CLICK);
    } else if (!strcmp(signal, "NotificationClosed")) {
        guint32 reason;
        g_variant_get_child(params, 1, "u", &reason);
        if (reason == 2)
            mark(NOTE_CLOSED);
    }
}

static GVariant* call(GDBusConnection* bus, const char* dest, const char* path, const char* name,
                      GVariant* params) {
    GError* error = NULL;
    GVariant* reply = g_dbus_connection_call_sync(bus, dest, path, dest, name, params, NULL,
                                                  G_DBUS_CALL_FLAGS_NONE, 5000, NULL, &error);
    if (!reply) {
        fprintf(stderr, "%s: %s\n", name, error->message);
        exit(1);
    }
    return reply;
}

static guint32 announce(GDBusConnection* bus, guint32 replace, const char* summary) {
    const char* actions[] = {"default", "Open", NULL};
    GVariant* args = g_variant_new("(susss^asa{sv}i)", "Player", replace, "", summary,
                                   "<b>Plain text</b>", actions, NULL, 0);
    GVariant* result = call(bus, NOTIFY, NOTIFY_PATH, "Notify", args);
    guint32 id;
    g_variant_get(result, "(u)", &id);
    g_variant_unref(result);
    return id;
}

// Exercise real storage and a runnable CPU competitor throughout the
// clicks. Readiness follows completed work, and closing the last writer
// (even on probe failure) always stops both children. Fork before GIO.
static pid_t workers[2];
static int stop;

static int compete(int io, int control, int ready) {
    static unsigned char scratch[64 * 1024];
    int fd = -1;
    if (io) {
        char path[] = ".desktop-io-XXXXXX";
        fd = mkstemp(path);
        if (fd < 0 || unlink(path))
            return 1;
    }
    unsigned long long state = 1;
    for (unsigned rounds = 0;; ++rounds) {
        if (io) {
            for (unsigned i = 0; i < 64; ++i) {
                off_t offset = i * sizeof(scratch);
                memcpy(scratch, &rounds, sizeof(rounds));
                if (pwrite(fd, scratch, sizeof(scratch), offset) != sizeof(scratch) ||
                    pread(fd, scratch, sizeof(scratch), offset) != sizeof(scratch) ||
                    memcmp(scratch, &rounds, sizeof(rounds)))
                    return 1;
            }
            if (fdatasync(fd))
                return 1;
        } else {
            for (unsigned i = 0; i < 1000000; ++i)
                state = state * 6364136223846793005ULL + 1;
            __asm__ volatile("" : "+r"(state));
        }
        if (rounds == 0) {
            if (write(ready, "r", 1) != 1)
                return 1;
            close(ready);
        }
        char byte;
        if (read(control, &byte, 1) == 0)
            return rounds > 0 ? 0 : 1;
        if (errno != EAGAIN && errno != EINTR)
            return 1;
    }
}

static void start_load(void) {
    int control[2], ready[2];
    if (pipe(control) || pipe(ready) || fcntl(control[0], F_SETFL, O_NONBLOCK))
        exit(1);
    for (int i = 0; i < 2; ++i) {
        workers[i] = fork();
        if (workers[i] < 0)
            exit(1);
        if (!workers[i]) {
            close(control[1]);
            close(ready[0]);
            _exit(compete(i, control[0], ready[1]));
        }
    }
    close(control[0]);
    close(ready[1]);
    stop = control[1];
    char byte;
    for (int i = 0; i < 2; ++i)
        if (read(ready[0], &byte, 1) != 1)
            exit(1);
    close(ready[0]);
}

static void finish_load(void) {
    close(stop);
    for (int i = 0; i < 2; ++i) {
        int status;
        if (waitpid(workers[i], &status, 0) != workers[i] || !WIFEXITED(status) ||
            WEXITSTATUS(status))
            exit(1);
    }
}

int main(int argc, char** argv) {
    alarm(30);
    int loaded = argc == 2 && !strcmp(argv[1], "--load");
    color_base = loaded ? 200 : 100;
    if (loaded)
        start_load();
    GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    GDBusNodeInfo* node = g_dbus_node_info_new_for_xml(introspection, NULL);
    static const GDBusInterfaceVTable vtable = {.method_call = method, .get_property = property};
    loop = g_main_loop_new(NULL, FALSE);
    if (!bus || !node)
        return 1;
    for (size_t i = 0; node->interfaces[i]; ++i)
        if (!g_dbus_connection_register_object(
                bus, i ? "/org/mpris/MediaPlayer2" : "/StatusNotifierItem", node->interfaces[i],
                &vtable, NULL, NULL, NULL))
            return 1;
    g_variant_unref(call(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "RequestName",
                         g_variant_new("(su)", APP, 4u)));
    g_variant_unref(call(bus, WATCHER, "/StatusNotifierWatcher", "RegisterStatusNotifierItem",
                         g_variant_new("(s)", "/StatusNotifierItem")));
    g_dbus_connection_signal_subscribe(bus, NOTIFY, NOTIFY, NULL, NOTIFY_PATH, NULL,
                                       G_DBUS_SIGNAL_FLAGS_NONE, notified, NULL, NULL);
    notice = announce(bus, 0, "Starting");
    if (!notice || announce(bus, notice, "Playback ready") != notice)
        return 1;
    GIOStream* stream = g_dbus_connection_get_stream(bus);
    if (!G_IS_SOCKET_CONNECTION(stream))
        return 1;
    int fd = g_socket_get_fd(g_socket_connection_get_socket(G_SOCKET_CONNECTION(stream)));
    struct tunix_unix_stream_info info;
    socklen_t length = sizeof(info);
    if (getsockopt(fd, SOL_SOCKET, SO_TUNIX_STREAM_INFO, &info, &length) || !info.active ||
        !info.sent || !info.received) {
        fputs("GDBus transport was not active\n", stderr);
        return 1;
    }
    mark(0);
    g_main_loop_run(loop);
    g_dbus_connection_flush_sync(bus, NULL, NULL);
    g_dbus_node_info_unref(node);
    g_main_loop_unref(loop);
    g_object_unref(bus);
    if (loaded)
        finish_load();
    // Only the timing harness supplies a log descriptor.
    if (getenv("TUNIX_DBUS_TIMING") && dprintf(3, "bus-arrived %u %llu %llu %llu\n", color_base,
                                               arrived[0], arrived[1], arrived[2]) < 0)
        return 1;
    mark(16);
    return 0;
}
