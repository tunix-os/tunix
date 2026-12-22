// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Check standard D-Bus behavior alongside Tunix account and transport invariants.
// The separate benchmark in bench.c also runs unchanged against Linux brokers.
#include <dbus/dbus.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <grp.h>
#include <pwd.h>
#include <tunix/internal/system_account.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define NAME "org.tunix.BusProbe"
#define PATH "/org/tunix/BusProbe"
#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            fprintf(stderr, "dbus-probe:%d %s failed (%s)\n", __LINE__, #expr, strerror(errno));   \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

static void no_error(DBusError* error) {
    if (dbus_error_is_set(error)) {
        fprintf(stderr, "%s %s\n", error->name, error->message);
        exit(1);
    }
}

static DBusConnection* connect_bus(DBusBusType bus) {
    DBusError error = DBUS_ERROR_INIT;
    DBusConnection* connection = dbus_bus_get_private(bus, &error);
    no_error(&error);
    CHECK(connection && dbus_connection_get_is_authenticated(connection));
    dbus_connection_set_exit_on_disconnect(connection, FALSE);
    return connection;
}

static void disconnect_bus(DBusConnection* connection) {
    dbus_connection_close(connection);
    dbus_connection_unref(connection);
}

static DBusMessage* call(DBusConnection* connection, DBusMessage* message) {
    DBusError error = DBUS_ERROR_INIT;
    DBusMessage* reply =
        dbus_connection_send_with_reply_and_block(connection, message, 10000, &error);
    dbus_message_unref(message);
    no_error(&error);
    CHECK(reply && dbus_message_get_type(reply) == DBUS_MESSAGE_TYPE_METHOD_RETURN);
    return reply;
}

static DBusMessage* request(const char* method) {
    DBusMessage* m = dbus_message_new_method_call(NAME, PATH, NAME, method);
    CHECK(m);
    return m;
}

static void verify_transport(DBusConnection* connection) {
#ifdef SO_TUNIX_STREAM_INFO
    int fd;
    struct tunix_unix_stream_info info;
    socklen_t n = sizeof(info);
    CHECK(dbus_connection_get_unix_fd(connection, &fd));
    CHECK(!getsockopt(fd, SOL_SOCKET, SO_TUNIX_STREAM_INFO, &info, &n) && n == sizeof(info));
    printf("dbus: active=%u direct TX=%llu/%llu RX=%llu/%llu kicks=%llu\n", info.active,
           (unsigned long long)info.send_calls, (unsigned long long)info.sent,
           (unsigned long long)info.receive_calls, (unsigned long long)info.received,
           (unsigned long long)info.kicks);
    if (getenv("DBUS_TUNIX_MEDIATED"))
        CHECK(!info.eligible && !info.sent && !info.received);
    else
        CHECK(info.active && info.sent);
#else
    (void)connection;
#endif
}

static void serve(DBusConnection* connection) {
    DBusError error = DBUS_ERROR_INIT;
    int status = dbus_bus_request_name(connection, NAME, DBUS_NAME_FLAG_DO_NOT_QUEUE, &error);
    no_error(&error);
    CHECK(status == DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER);
    while (dbus_connection_get_is_connected(connection)) {
        DBusMessage* m;
        while ((m = dbus_connection_pop_message(connection))) {
            DBusMessage* reply = NULL;
            if (dbus_message_is_method_call(m, NAME, "Echo")) {
                const char* text;
                CHECK(dbus_message_get_args(m, &error, DBUS_TYPE_STRING, &text, DBUS_TYPE_INVALID));
                reply = dbus_message_new_method_return(m);
                CHECK(reply &&
                      dbus_message_append_args(reply, DBUS_TYPE_STRING, &text, DBUS_TYPE_INVALID));
            } else if (dbus_message_is_method_call(m, NAME, "Descriptor")) {
                int fd = -1;
                CHECK(dbus_message_get_args(m, &error, DBUS_TYPE_UNIX_FD, &fd, DBUS_TYPE_INVALID));
                CHECK(fcntl(fd, F_GETFD) & FD_CLOEXEC);
                CHECK(write(fd, "passing", 7) == 7);
                reply = dbus_message_new_method_return(m);
                CHECK(reply &&
                      dbus_message_append_args(reply, DBUS_TYPE_UNIX_FD, &fd, DBUS_TYPE_INVALID));
                close(fd);
            } else if (dbus_message_is_method_call(m, NAME, "Quit")) {
                dbus_message_unref(m);
                return;
            }
            if (reply) {
                CHECK(dbus_connection_send(connection, reply, NULL));
                dbus_message_unref(reply);
            }
            dbus_message_unref(m);
        }
        dbus_connection_flush(connection);
        if (!dbus_connection_read_write(connection, -1))
            return;
    }
}

static void verify_session(DBusConnection* c) {
    CHECK(dbus_connection_can_send_type(c, DBUS_TYPE_UNIX_FD));
    for (unsigned i = 0; i < 3; ++i) {
        DBusMessage* m = request("Echo");
        const char *text = "desktop method", *received = NULL;
        CHECK(dbus_message_append_args(m, DBUS_TYPE_STRING, &text, DBUS_TYPE_INVALID));
        DBusMessage* reply = call(c, m);
        CHECK(dbus_message_get_args(reply, NULL, DBUS_TYPE_STRING, &received, DBUS_TYPE_INVALID));
        CHECK(!strcmp(text, received));
        dbus_message_unref(reply);
        if (i != 1)
            continue;

        // An fd goes through two connections in both directions.
        int channel[2], fd = -1;
        CHECK(!pipe(channel));
        DBusMessage* pass = request("Descriptor");
        CHECK(dbus_message_append_args(pass, DBUS_TYPE_UNIX_FD, &channel[1], DBUS_TYPE_INVALID));
        close(channel[1]);
        reply = call(c, pass);
        CHECK(dbus_message_get_args(reply, NULL, DBUS_TYPE_UNIX_FD, &fd, DBUS_TYPE_INVALID));
        dbus_message_unref(reply);
        CHECK(fcntl(fd, F_GETFD) & FD_CLOEXEC);
        CHECK(write(fd, "!", 1) == 1);
        close(fd);
        char bytes[8];
        CHECK(read(channel[0], bytes, sizeof(bytes)) == 8 && !memcmp(bytes, "passing!", 8));
        close(channel[0]);
    }
    verify_transport(c);
    puts("dbus: activation, EXTERNAL, round-trip Unix FD and ordered replies passed");
}

static uint64_t milliseconds(void) {
    struct timespec time;
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &time));
    return time.tv_sec * UINT64_C(1000) + time.tv_nsec / 1000000;
}

static void pending_rights(DBusConnection* c) {
    // The private test bus has a short pending-fd timeout. Supply the first
    // byte of a header with a descriptor, then leave the frame incomplete.
    // An ordinary connection, including one that just passed a complete
    // descriptor, must stay usable across the same timeout.
    int fd = -1, input = open("/dev/null", O_RDONLY);
    CHECK(input >= 0 && dbus_connection_get_unix_fd(c, &fd));
    CHECK(dbus_connection_can_send_type(c, DBUS_TYPE_UNIX_FD));
    dbus_connection_flush(c);
    char first = 'l';
    struct iovec iov = {&first, 1};

    union {
        struct cmsghdr align;
        unsigned char data[CMSG_SPACE(sizeof(input))];
    } control = {0};
    struct msghdr m = {.msg_iov = &iov,
                       .msg_iovlen = 1,
                       .msg_control = control.data,
                       .msg_controllen = sizeof(control.data)};
    struct cmsghdr* h = CMSG_FIRSTHDR(&m);
    h->cmsg_level = SOL_SOCKET;
    h->cmsg_type = SCM_RIGHTS;
    h->cmsg_len = CMSG_LEN(sizeof(input));
    memcpy(CMSG_DATA(h), &input, sizeof(input));
    uint64_t start = milliseconds();
    CHECK(sendmsg(fd, &m, MSG_NOSIGNAL) == 1 && !close(input));
    DBusConnection* good = connect_bus(DBUS_BUS_SESSION);
    verify_session(good);
    while (dbus_connection_get_is_connected(c)) {
        dbus_connection_read_write(c, 500);
        CHECK(milliseconds() - start < 5000);
    }
    CHECK(milliseconds() - start >= 100);
    verify_session(good);
    disconnect_bus(good);
    puts("dbus: incomplete descriptor expired, complete peer stayed live");
}

static void verify_system(void) {
    struct passwd* pw = getpwnam("busclient");
    CHECK(pw && pw->pw_uid >= 1000);
    CHECK(!setgroups(0, NULL) && !setgid(pw->pw_gid) && !setuid(pw->pw_uid));
    DBusConnection* c = connect_bus(DBUS_BUS_SYSTEM);
    DBusError error = DBUS_ERROR_INIT;
    CHECK(dbus_bus_get_unix_user(c, dbus_bus_get_unique_name(c), &error) == geteuid());
    no_error(&error);
    // Verify the credentials the running broker actually reports, not
    // just the account files generated by the image builder.
    unsigned long broker = dbus_bus_get_unix_user(c, DBUS_SERVICE_DBUS, &error);
    no_error(&error);
    CHECK(tunix_system_account_matches("messagebus", broker, broker));
    unsigned long bridge = dbus_bus_get_unix_user(c, "org.freedesktop.UDisks2", &error);
    no_error(&error);
    CHECK(tunix_system_account_matches("udisks", bridge, bridge));
    CHECK(dbus_bus_request_name(c, NAME, DBUS_NAME_FLAG_DO_NOT_QUEUE, &error) == -1);
    CHECK(dbus_error_has_name(&error, DBUS_ERROR_ACCESS_DENIED));
    dbus_error_free(&error);
    CHECK(dbus_bus_request_name(c, "org.freedesktop.UDisks2", DBUS_NAME_FLAG_DO_NOT_QUEUE,
                                &error) == -1);
    CHECK(dbus_error_has_name(&error, DBUS_ERROR_ACCESS_DENIED));
    dbus_error_free(&error);
    verify_transport(c);
    disconnect_bus(c);
    puts("dbus: system peer UID and name policy passed");
}

// The launcher passes its address pipe through exec. All other FDs must
// be close-on-exec, including an existing sparse FD above a lowered limit.
// Install another such FD before execing the real broker to check activation.
enum { high_fd = 8192 };

static void prepare_sparse_fd(void) {
    struct rlimit limit;
    CHECK(getrlimit(RLIMIT_NOFILE, &limit) == 0);
    if (limit.rlim_max <= high_fd)
        limit.rlim_max = high_fd + 1;
    limit.rlim_cur = high_fd + 1;
    CHECK(!setrlimit(RLIMIT_NOFILE, &limit));
    int fd = open("/dev/null", O_RDONLY);
    CHECK(fd >= 0 && dup2(fd, high_fd) == high_fd && !close(fd));
    limit.rlim_cur = 512;
    CHECK(!setrlimit(RLIMIT_NOFILE, &limit));
    CHECK(!fcntl(high_fd, F_GETFD));
}

int main(int argc, char** argv) {
    if (argc == 2 && !strcmp(argv[1], "sparse")) {
        prepare_sparse_fd();
        CHECK(!setenv("TUNIX_DBUS_CHECK_INHERITANCE", "1", 1));
        execl("/usr/bin/dbus-run-session", "dbus-run-session", "--dbus-daemon=/usr/bin/dbus-probe",
              "--", "dbus-probe", (char*)NULL);
        return 1;
    }
    if (argc > 1 && !strcmp(argv[1], "--nofork")) {
        CHECK(getenv("TUNIX_DBUS_CHECK_INHERITANCE"));
        CHECK(fcntl(high_fd, F_GETFD) == -1 && errno == EBADF);
        prepare_sparse_fd();
        argv[0] = "/usr/bin/dbus-daemon";
        execv(argv[0], argv);
        return 1;
    }
    alarm(25);
    if (argc == 2 && !strcmp(argv[1], "policy")) {
        verify_system();
        return 0;
    }
    DBusConnection* c = connect_bus(DBUS_BUS_SESSION);
    if (argc == 2 && !strcmp(argv[1], "serve")) {
        if (getenv("TUNIX_DBUS_CHECK_INHERITANCE"))
            CHECK(fcntl(high_fd, F_GETFD) == -1 && errno == EBADF);
        if (getenv("TUNIX_DBUS_CHECK_ENV")) {
            CHECK(getenv("WAYLAND_DISPLAY") && !strcmp(getenv("WAYLAND_DISPLAY"), "wayland-test"));
            CHECK(!getenv("WAYLAND_SOCKET") && !getenv("TUNIX_LOGIN_NOTIFY_FD") &&
                  !getenv("TUNIX_USER_FD") && !getenv("TUNIX_STORAGE_FD"));
        }
        alarm(0);
        serve(c);
    } else if (argc == 2 && !strcmp(argv[1], "pending")) {
        pending_rights(c);
    } else {
        CHECK(argc == 1);
        verify_session(c);
    }
    disconnect_bus(c);
    return 0;
}
