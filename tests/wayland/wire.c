// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <wayland-client.h>
#include <wayland-server-core.h>
#include <tunix/display_inventory.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(expression)                                                                          \
    do {                                                                                           \
        if (!(expression)) {                                                                       \
            fprintf(stderr, "Wayland check %d failed: %s (errno=%d)\n", __LINE__, #expression,     \
                    errno);                                                                        \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

union Ancillary {
    struct cmsghdr align;
    char bytes[CMSG_SPACE(2 * sizeof(int))];
};

static int open_leaf(const char* directory, char value) {
    char path[128];
    CHECK(snprintf(path, sizeof(path), "%s/file-XXXXXX", directory) < (int)sizeof(path));
    int fd = mkstemp(path);
    CHECK(fd >= 0 && !unlink(path) && write(fd, &value, 1) == 1);
    return fd;
}

static ssize_t send_leaf(int socket, const char* data, size_t bytes, int fd) {
    union Ancillary ancillary = {0};
    struct iovec span = {(void*)data, bytes};
    struct msghdr msg = {.msg_iov = &span,
                         .msg_iovlen = 1,
                         .msg_control = ancillary.bytes,
                         .msg_controllen = CMSG_SPACE(sizeof(fd))};
    struct cmsghdr* header = CMSG_FIRSTHDR(&msg);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(sizeof(fd));
    memcpy(CMSG_DATA(header), &fd, sizeof(fd));
    return sendmsg(socket, &msg, MSG_DONTWAIT | MSG_NOSIGNAL);
}

static void receive_chunk(int socket, const char** expected, size_t* remaining, unsigned* leaves) {
    union Ancillary ancillary;
    char bytes[4096];
    struct iovec span = {bytes, sizeof(bytes)};
    struct msghdr msg = {.msg_iov = &span,
                         .msg_iovlen = 1,
                         .msg_control = ancillary.bytes,
                         .msg_controllen = sizeof(ancillary)};
    ssize_t received = recvmsg(socket, &msg, MSG_CMSG_CLOEXEC | MSG_DONTWAIT);
    CHECK(received > 0 && (size_t)received <= *remaining && !(msg.msg_flags & MSG_CTRUNC));
    CHECK(!memcmp(*expected, bytes, received));
    *expected += received;
    *remaining -= received;
    for (struct cmsghdr* header = CMSG_FIRSTHDR(&msg); header; header = CMSG_NXTHDR(&msg, header)) {
        CHECK(header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_RIGHTS);
        CHECK(header->cmsg_len >= CMSG_LEN(0));
        size_t count = (header->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (size_t i = 0; i < count; i++) {
            int fd;
            memcpy(&fd, (const char*)CMSG_DATA(header) + i * sizeof(fd), sizeof(fd));
            char tag;
            CHECK(fcntl(fd, F_GETFD) == FD_CLOEXEC);
            CHECK(*leaves < 2 && pread(fd, &tag, 1, 0) == 1 && tag == 'A' + (int)*leaves);
            (*leaves)++;
            close(fd);
        }
    }
}

static void stream_wire(const char* directory, int direct) {
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    CHECK(snprintf(address.sun_path, sizeof(address.sun_path), "%s/wire", directory) <
          (int)sizeof(address.sun_path));
    const socklen_t length = offsetof(struct sockaddr_un, sun_path) + strlen(address.sun_path) + 1;
    int listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(listener >= 0 && !bind(listener, (const struct sockaddr*)&address, length));
    CHECK(!setsockopt(listener, SOL_SOCKET, SO_TUNIX_DIRECT_IO, &direct, sizeof(direct)));
    CHECK(!listen(listener, 4));
    int writer = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(writer >= 0 && !connect(writer, (const struct sockaddr*)&address, length));
    int reader = accept4(listener, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    CHECK(reader >= 0 && fcntl(reader, F_GETFD) == FD_CLOEXEC);
    int capacity = 8192;
    CHECK(!setsockopt(writer, SOL_SOCKET, SO_SNDBUF, &capacity, sizeof(capacity)));
    CHECK(!unlink(address.sun_path));

    // Exercise partial writes and descriptor boundaries on an active
    // direct stream as well as on an ordinary kernel-queued connection.
    char warm;
    CHECK(write(writer, "x", 1) == 1 && read(reader, &warm, 1) == 1 && warm == 'x');
    struct tunix_unix_stream_info info;
    socklen_t size = sizeof(info);
    CHECK(!getsockopt(reader, SOL_SOCKET, SO_TUNIX_STREAM_INFO, &info, &size) &&
          size == sizeof(info) && !!info.active == direct);

    char data[65536];
    for (size_t i = 0; i < sizeof(data); i++)
        data[i] = (char)i;
    int first = open_leaf(directory, 'A');
    int second = open_leaf(directory, 'B');
    const char* expected = data;
    size_t remaining = sizeof(data);
    unsigned leaves = 0;

    ssize_t initial = send_leaf(writer, data, sizeof(data), first);
    CHECK(initial > 0 && initial < (ssize_t)sizeof(data));
    close(first);
    CHECK(send_leaf(writer, data + initial, sizeof(data) - initial, second) < 0 && errno == EAGAIN);
    size_t published = initial;
    bool sent_second = false;
    while (remaining) {
        size_t consumed = sizeof(data) - remaining;
        if (published != consumed) {
            receive_chunk(reader, &expected, &remaining, &leaves);
            continue;
        }
        ssize_t size = sent_second
                           ? send(writer, data + published, sizeof(data) - published,
                                  MSG_DONTWAIT | MSG_NOSIGNAL)
                           : send_leaf(writer, data + published, sizeof(data) - published, second);
        CHECK(size > 0);
        published += size;
        sent_second = true;
    }
    CHECK(leaves == 2);
    close(second);

    // Both control records are queued before the receiver reads the stream.
    // The descriptor order must survive whichever chunking recvmsg chooses.
    first = open_leaf(directory, 'A');
    second = open_leaf(directory, 'B');
    CHECK(send_leaf(writer, "a", 1, first) == 1 && send_leaf(writer, "b", 1, second) == 1);
    close(first);
    close(second);
    expected = "ab";
    remaining = 2;
    leaves = 0;
    while (remaining)
        receive_chunk(reader, &expected, &remaining, &leaves);
    CHECK(leaves == 2);

    close(writer);
    CHECK(read(reader, data, 1) == 0);
    close(reader);
    close(listener);
}

static int on_timer(void* opaque) {
    ++*(unsigned*)opaque;
    return 0;
}

static int on_signal(int number, void* opaque) {
    CHECK(number == SIGUSR1);
    ++*(unsigned*)opaque;
    return 0;
}

static void wait_source(struct wl_event_loop* loop, const unsigned* complete) {
    struct timespec begin, now;
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &begin));
    struct pollfd wait = {wl_event_loop_get_fd(loop), POLLIN, 0};
    do {
        CHECK(poll(&wait, 1, 2000) == 1 && (wait.revents & POLLIN));
        CHECK(!wl_event_loop_dispatch(loop, 0) && !clock_gettime(CLOCK_MONOTONIC, &now));
    } while (!*complete && now.tv_sec - begin.tv_sec < 2);
    CHECK(*complete);
}

static void event_sources(void) {
    sigset_t signals_to_watch;
    sigemptyset(&signals_to_watch);
    sigaddset(&signals_to_watch, SIGUSR1);
    CHECK(!pthread_sigmask(SIG_BLOCK, &signals_to_watch, NULL));
    struct wl_event_loop* loop = wl_event_loop_create();
    CHECK(loop != NULL);
    unsigned timers = 0, signals = 0;
    struct wl_event_source* timer = wl_event_loop_add_timer(loop, on_timer, &timers);
    CHECK(timer && !wl_event_source_timer_update(timer, 1000));
    CHECK(!wl_event_source_timer_update(timer, 5));
    wait_source(loop, &timers);
    CHECK(timers == 1 && !wl_event_source_timer_update(timer, 10));
    CHECK(!wl_event_source_timer_update(timer, 0));
    CHECK(!wl_event_loop_dispatch(loop, 20) && timers == 1);

    struct wl_event_source* watch = wl_event_loop_add_signal(loop, SIGUSR1, on_signal, &signals);
    CHECK(watch && !kill(getpid(), SIGUSR1));
    wait_source(loop, &signals);
    CHECK(signals == 1);
    CHECK(!wl_event_source_remove(watch) && !wl_event_source_remove(timer));
    wl_event_loop_destroy(loop);
}

static int stop_server(int fd, uint32_t mask, void* opaque) {
    (void)fd;
    CHECK(mask & (WL_EVENT_READABLE | WL_EVENT_HANGUP));
    wl_display_terminate(opaque);
    return 0;
}

static size_t fill_socket(int fd) {
    char fill[1024] = {0};
    size_t queued = 0;
    ssize_t n;
    while ((n = write(fd, fill, sizeof(fill))) > 0)
        queued += n;
    CHECK(queued && n == -1 && errno == EAGAIN);
    return queued;
}

static void drain_socket(int fd, size_t queued) {
    char fill[1024];
    while (queued) {
        ssize_t n = read(fd, fill, queued < sizeof(fill) ? queued : sizeof(fill));
        CHECK(n > 0);
        queued -= n;
    }
}

// Exercise the server's output scheduler independently of client dispatch.
// Use a raw peer so we can deliberately stop draining one socket, inspect
// byte order, and distinguish queue-only events from a requested flush.
static void scheduled_output(void) {
    struct wl_display* display = wl_display_create();
    CHECK(display);
    struct wl_event_loop* loop = wl_display_get_event_loop(display);
    int slow[2], fast[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, slow));
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fast));
    struct wl_client* a = wl_client_create(display, slow[0]);
    struct wl_client* b = wl_client_create(display, fast[0]);
    CHECK(a && b);
    struct wl_resource* first = wl_client_get_object(a, 1);
    struct wl_resource* second = wl_client_get_object(b, 1);
    CHECK(first && second);

    // Fill the send queue before posting any events. The other client
    // must still make progress after the first one gets EAGAIN.
    size_t queued = fill_socket(slow[0]);

    enum { delete_id = 1 }; // wl_display.delete_id(uint32_t)

    uint32_t wire[6];
    wl_resource_queue_event(second, delete_id, 11u);
    wl_display_flush_clients(display);
    CHECK(read(fast[1], wire, sizeof(wire)) == -1 && errno == EAGAIN);
    wl_resource_post_event(first, delete_id, 21u);
    wl_resource_post_event(second, delete_id, 12u);
    wl_display_flush_clients(display);
    CHECK(read(fast[1], wire, sizeof(wire)) == sizeof(wire));
    CHECK(wire[2] == 11 && wire[5] == 12);
    wl_resource_post_event(first, delete_id, 22u);
    wl_display_flush_clients(display);
    drain_socket(slow[1], queued);
    // Only the writable notification can deliver the blocked batch.
    CHECK(!wl_event_loop_dispatch(loop, 1000));
    CHECK(read(slow[1], wire, sizeof(wire)) == sizeof(wire));
    CHECK(wire[2] == 21 && wire[5] == 22);

    // A compositor can also flush explicitly before dispatching the
    // writable event. Retry once per call and disarm the watch on success.
    queued = fill_socket(slow[0]);
    wl_resource_post_event(first, delete_id, 23u);
    wl_client_flush(a);
    wl_display_flush_clients(display);
    drain_socket(slow[1], queued);
    wl_display_flush_clients(display);
    CHECK(read(slow[1], wire, sizeof(wire)) == 12 && wire[2] == 23);
    CHECK(!wl_event_loop_dispatch(loop, 0));
    CHECK(read(slow[1], wire, sizeof(wire)) == -1 && errno == EAGAIN);

    wl_resource_post_event(first, delete_id, 24u);
    wl_resource_post_event(second, delete_id, 13u);
    wl_client_destroy(a);
    wl_display_flush_clients(display);
    CHECK(read(fast[1], wire, sizeof(wire)) == 12 && wire[2] == 13);
    wl_client_destroy(b);
    close(fast[1]);
    close(slow[1]);
    wl_display_destroy(display);
}

static void wayland_roundtrip(const char* directory) {
    CHECK(!setenv("XDG_RUNTIME_DIR", directory, 1));
    int ready[2], stop[2];
    CHECK(!pipe2(ready, O_CLOEXEC) && !pipe2(stop, O_CLOEXEC));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(ready[0]);
        close(stop[1]);
        struct wl_display* server = wl_display_create();
        CHECK(server && !wl_display_add_socket(server, "wire-test"));
        struct wl_event_loop* loop = wl_display_get_event_loop(server);
        struct wl_event_source* end =
            wl_event_loop_add_fd(loop, stop[0], WL_EVENT_READABLE, stop_server, server);
        CHECK(end && write(ready[1], "y", 1) == 1);
        close(ready[1]);
        wl_display_run(server);
        wl_event_source_remove(end);
        wl_display_destroy_clients(server);
        wl_display_destroy(server);
        _exit(0);
    }

    close(ready[1]);
    close(stop[0]);
    char byte;
    CHECK(read(ready[0], &byte, 1) == 1);
    close(ready[0]);
    struct wl_display* client = wl_display_connect("wire-test");
    CHECK(client && wl_display_roundtrip(client) >= 0);
    // The library creates this listener itself. Verify actual enrollment
    // and a request/response after both endpoints have joined.
    CHECK(wl_display_roundtrip(client) >= 0);
    struct tunix_unix_stream_info info;
    socklen_t size = sizeof(info);
    CHECK(!getsockopt(wl_display_get_fd(client), SOL_SOCKET, SO_TUNIX_STREAM_INFO, &info, &size) &&
          size == sizeof(info) && info.active && info.send_calls && info.receive_calls);
    // The private sync callback must follow the requested queue, including
    // repeated use of a non-default queue and its eventual destruction.
    struct wl_event_queue* queue = wl_display_create_queue(client);
    CHECK(queue);
    for (int i = 0; i < 128; ++i)
        CHECK(wl_display_roundtrip_queue(client, queue) >= 0);
    wl_event_queue_destroy(queue);
    CHECK(wl_display_roundtrip(client) >= 0);
    wl_display_disconnect(client);
    close(stop[1]);
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
}

static void scanner(const char* directory) {
    char generated[128];
    CHECK(snprintf(generated, sizeof(generated), "%s/header", directory) < (int)sizeof(generated));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        execl("/usr/bin/wayland-scanner", "wayland-scanner", "client-header",
              "/usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml", generated, NULL);
        _exit(127);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    int fd = open(generated, O_RDONLY | O_CLOEXEC);
    struct stat file;
    CHECK(fd >= 0 && !fstat(fd, &file) && file.st_size > 0 && (uint64_t)file.st_size < SIZE_MAX);
    char* contents = malloc((size_t)file.st_size + 1);
    CHECK(contents && read(fd, contents, file.st_size) == file.st_size);
    contents[file.st_size] = 0;
    CHECK(strstr(contents, "xdg_wm_base_get_xdg_surface"));
    free(contents);
    close(fd);
    CHECK(!unlink(generated));
}

int main(void) {
    CHECK(tunix_delegate_display(0, getppid()) == -1 && errno == EPERM);
    char directory[] = "/tmp/wayland-wire-XXXXXX";
    CHECK(mkdtemp(directory));
    CHECK(!chmod(directory, 0700));
    stream_wire(directory, 0);
    stream_wire(directory, 1);
    event_sources();
    scheduled_output();
    wayland_roundtrip(directory);
    scanner(directory);
    CHECK(!rmdir(directory));
    puts("Wayland wire and event-loop qualification passed");
    return 0;
}
