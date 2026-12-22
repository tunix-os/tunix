// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Build unchanged against the host and target libdbus. The wire workload is
// identical on every transport. Only the observations below are OS-specific.
#define _GNU_SOURCE
#include <dbus/dbus.h>
#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef SO_TUNIX_STREAM_INFO
#include <tunix.h>
#include <tunix/ipc_stats.h>
#include <tunix/process_info.h>
#endif

#define NAME "org.tunix.Latency"
#define PATH "/org/tunix/Latency"
#define RULE "type='signal',interface='" NAME "',member='Sample'"
#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            fprintf(stderr, "dbus-bench:%d %s failed (%s)\n", __LINE__, #expr, strerror(errno));   \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

static pid_t daemon_pid, echo_pid;
static const char* mode;
static DBusConnection* client;

static uint64_t now(void) {
    struct timespec t;
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &t));
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

struct usage {
    uint64_t cpu_ns, resident, voluntary;
#ifdef SO_TUNIX_STREAM_INFO
    struct tunix_ipc_stats ipc;
#endif
};

struct sample {
    uint64_t start, duration;
    struct usage app, broker, echo;
#ifdef SO_TUNIX_STREAM_INFO
    struct tunix_unix_stream_info stream;
#endif
};

static int connection_fd(DBusConnection* c) {
    int fd = -1;
    CHECK(dbus_connection_get_unix_fd(c, &fd));
    return fd;
}

#ifdef SO_TUNIX_STREAM_INFO
static struct tunix_unix_stream_info info(DBusConnection* c) {
    struct tunix_unix_stream_info stats;
    socklen_t n = sizeof(stats);
    CHECK(!getsockopt(connection_fd(c), SOL_SOCKET, SO_TUNIX_STREAM_INFO, &stats, &n));
    CHECK(n == sizeof(stats));
    return stats;
}

static int profiled;

static void counters(pid_t pid, struct usage* u) {
    if (!profiled)
        return;
    CHECK(!tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_IPC_STATS, (uintptr_t)&u->ipc, pid, 0, 0, 0));
}

static void observe(pid_t pid, struct usage* u) {
    struct tunix_process_query_v2 query = {
        .version = TU_PROCESS_INFO_VERSION_2, .bytes = sizeof(query), .pid = pid};
    CHECK(!tunix_process_query_v2(&query) && query.count == 1);
    const struct tunix_process_info_v2* p = query.records;
    CHECK((p->base.valid & TU_PROCESS_TIME_VALID) != 0);
    u->cpu_ns = p->base.scheduled_ns;
    u->resident = p->resident_bytes;
}
#else
// Linux is measured natively. Voluntary context switches and guest wake
// dispatches are different counters and are deliberately reported separately.
static void observe(pid_t pid, struct usage* u) {
    clockid_t clock;
    struct timespec time;
    char path[96], line[256];
    CHECK(!clock_getcpuclockid(pid, &clock) && !clock_gettime(clock, &time));
    u->cpu_ns = (uint64_t)time.tv_sec * 1000000000 + time.tv_nsec;
    snprintf(path, sizeof(path), "/proc/%d/status", (int)pid);
    FILE* file = fopen(path, "r");
    CHECK(file);
    while (fgets(line, sizeof(line), file)) {
        if (sscanf(line, "VmRSS: %" SCNu64, &u->resident) == 1)
            u->resident *= 1024;
        else if (sscanf(line, "voluntary_ctxt_switches: %" SCNu64, &u->voluntary) == 1)
            break;
    }
    fclose(file);
}
#endif

static void sample(struct sample* out, int end) {
    if (end) {
        out->duration = now();
#ifdef SO_TUNIX_STREAM_INFO
        counters(0, &out->app);
#endif
    }
    observe(daemon_pid, &out->broker);
    observe(echo_pid, &out->echo);
    observe(getpid(), &out->app);
#ifdef SO_TUNIX_STREAM_INFO
    out->stream = info(client);
    counters(daemon_pid, &out->broker);
    counters(echo_pid, &out->echo);
    if (!end)
        counters(0, &out->app);
#endif
    if (!end)
        out->start = now();
}

static int compare(const void* a, const void* b) {
    uint64_t x = *(const uint64_t*)a, y = *(const uint64_t*)b;
    return (x > y) - (x < y);
}

static void report(const char* name, const struct sample* start, unsigned n, uint64_t* times) {
    struct sample end = {0};
    sample(&end, 1);
    if (times)
        qsort(times, n, sizeof(*times), compare);
    printf("dbus-perf %s %s n=%u ns=%" PRIu64, mode, name, n, end.duration - start->start);
    if (times)
        printf(" p50=%" PRIu64 " p95=%" PRIu64 " p99=%" PRIu64 " max=%" PRIu64, times[(n - 1) / 2],
               times[(n * 95 - 1) / 100], times[(n * 99 - 1) / 100], times[n - 1]);
#define DELTA(field) (end.field - start->field)
    printf(" app=%" PRIu64 " echo=%" PRIu64 " broker=%" PRIu64 " rss=%" PRIu64 " app_rss=%" PRIu64,
           DELTA(app.cpu_ns), DELTA(echo.cpu_ns), DELTA(broker.cpu_ns), end.broker.resident,
           end.app.resident);
#ifdef SO_TUNIX_STREAM_INFO
    printf(" tx=%" PRIu64 " rx=%" PRIu64 " kicks=%" PRIu64 " window=%" PRIu64, DELTA(stream.sent),
           DELTA(stream.received), DELTA(stream.kicks), end.stream.send_window);
    if (profiled) {
        // Sampling the calling thread takes one extra syscall in the interval.
        static const char* names[] = {"sys", "waits", "parks", "wakes", "io", "copied", "ctrl"};
        for (int i = 0; i < TU_IPC_COUNTERS; ++i)
            printf(" %s=%" PRIu64 " b_%s=%" PRIu64 " e_%s=%" PRIu64, names[i],
                   DELTA(app.ipc.value[i]) - (i == TU_IPC_ENTRIES), names[i],
                   DELTA(broker.ipc.value[i]), names[i], DELTA(echo.ipc.value[i]));
    }
#else
    printf(" vcsw=%" PRIu64 " b_vcsw=%" PRIu64, DELTA(app.voluntary), DELTA(broker.voluntary));
#endif
#undef DELTA
    puts("");
    fflush(stdout);
}

static void error_check(DBusError* error) {
    if (dbus_error_is_set(error)) {
        fprintf(stderr, "%s %s\n", error->name, error->message);
        exit(1);
    }
}

static DBusConnection* connect_bus(int subscribe) {
    DBusError error = DBUS_ERROR_INIT;
    DBusConnection* c = dbus_bus_get_private(DBUS_BUS_SESSION, &error);
    error_check(&error);
    CHECK(c && dbus_connection_get_is_authenticated(c));
    dbus_connection_set_exit_on_disconnect(c, FALSE);
    if (subscribe) {
        dbus_bus_add_match(c, RULE, &error);
        error_check(&error);
    }
    return c;
}

static void disconnect_bus(DBusConnection* c) {
    dbus_connection_close(c);
    dbus_connection_unref(c);
}

static DBusMessage* next_message(DBusConnection* c) {
    DBusMessage* m;
    while (!(m = dbus_connection_pop_message(c)))
        CHECK(dbus_connection_read_write(c, 10000) && dbus_connection_get_is_connected(c));
    if (dbus_message_get_type(m) == DBUS_MESSAGE_TYPE_ERROR) {
        DBusError error = DBUS_ERROR_INIT;
        dbus_set_error_from_message(&error, m);
        error_check(&error);
    }
    return m;
}

static void echo_service(int ready) {
    DBusConnection* c = connect_bus(0);
    DBusError error = DBUS_ERROR_INIT;
    int status = dbus_bus_request_name(c, NAME, DBUS_NAME_FLAG_DO_NOT_QUEUE, &error);
    error_check(&error);
    CHECK(status == DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER);
    CHECK(write(ready, "!", 1) == 1);
    close(ready);
    for (;;) {
        DBusMessage* m = next_message(c);
        if (dbus_message_is_method_call(m, NAME, "Exit")) {
            dbus_message_unref(m);
            break;
        }
        if (dbus_message_is_method_call(m, NAME, "Echo")) {
            const unsigned char* data;
            int n;
            DBusMessage* reply = dbus_message_new_method_return(m);
            CHECK(reply);
            if (dbus_message_contains_unix_fds(m)) {
                int fd;
                CHECK(dbus_message_get_args(m, &error, DBUS_TYPE_UNIX_FD, &fd, DBUS_TYPE_INVALID));
                CHECK(dbus_message_append_args(reply, DBUS_TYPE_UNIX_FD, &fd, DBUS_TYPE_INVALID));
                close(fd);
            } else {
                CHECK(dbus_message_get_args(m, &error, DBUS_TYPE_ARRAY, DBUS_TYPE_BYTE, &data, &n,
                                            DBUS_TYPE_INVALID));
                CHECK(dbus_message_append_args(reply, DBUS_TYPE_ARRAY, DBUS_TYPE_BYTE, &data, n,
                                               DBUS_TYPE_INVALID));
            }
            CHECK(dbus_connection_send(c, reply, NULL));
            dbus_message_unref(reply);
            dbus_connection_flush(c);
        }
        dbus_message_unref(m);
    }
    disconnect_bus(c);
    _exit(0);
}

static dbus_uint32_t send_message(DBusMessage* m) {
    dbus_uint32_t serial;
    CHECK(dbus_connection_send(client, m, &serial));
    dbus_message_unref(m);
    return serial;
}

static void bytes(DBusMessage* m, const unsigned char* data, int n) {
    CHECK(m && dbus_message_append_args(m, DBUS_TYPE_ARRAY, DBUS_TYPE_BYTE, &data, n,
                                        DBUS_TYPE_INVALID));
}

// The window is a workload parameter. Track every outstanding serial and
// verify every byte of each reply, including across ring wrap and growth.
static void calls(const char* name, unsigned count, unsigned depth, unsigned size, int rights) {
    uint64_t* times = calloc(count, sizeof(*times));
    dbus_uint32_t* serials = calloc(depth, sizeof(*serials));
    unsigned char* data = malloc(size);
    CHECK(times && serials && data && !(count % depth));
    for (unsigned i = 0; i < size; ++i)
        data[i] = (i * 31) ^ (i >> 8);
    int fds[2] = {-1, -1};
    if (rights)
        CHECK(!pipe(fds));
    struct sample start = {0};
    sample(&start, 0);
    for (unsigned base = 0; base < count; base += depth) {
        for (unsigned i = 0; i < depth; ++i) {
            times[base + i] = now();
            DBusMessage* m = dbus_message_new_method_call(NAME, PATH, NAME, "Echo");
            CHECK(m);
            if (rights)
                CHECK(dbus_message_append_args(m, DBUS_TYPE_UNIX_FD, &fds[1], DBUS_TYPE_INVALID));
            else
                bytes(m, data, size);
            serials[i] = send_message(m);
        }
        dbus_connection_flush(client);
        for (unsigned i = 0; i < depth; ++i) {
            DBusMessage* m;
            while (dbus_message_get_type(m = next_message(client)) == DBUS_MESSAGE_TYPE_SIGNAL)
                dbus_message_unref(m);
            CHECK(dbus_message_get_reply_serial(m) == serials[i]);
            DBusError error = DBUS_ERROR_INIT;
            if (rights) {
                int fd;
                char ch = 0;
                CHECK(dbus_message_get_args(m, &error, DBUS_TYPE_UNIX_FD, &fd, DBUS_TYPE_INVALID));
                CHECK(write(fd, "p", 1) == 1 && read(fds[0], &ch, 1) == 1 && ch == 'p');
                close(fd);
            } else {
                unsigned char* out;
                int n;
                CHECK(dbus_message_get_args(m, &error, DBUS_TYPE_ARRAY, DBUS_TYPE_BYTE, &out, &n,
                                            DBUS_TYPE_INVALID));
                CHECK(n == (int)size && !memcmp(out, data, size));
            }
            dbus_message_unref(m);
            times[base + i] = now() - times[base + i];
        }
    }
    if (name)
        report(name, &start, count, times);
    free(times);
    free(serials);
    free(data);
    if (rights) {
        close(fds[0]);
        close(fds[1]);
    }
}

static void broadcast(unsigned i, unsigned size) {
    static unsigned char block[4096];
    CHECK(size <= sizeof(block) && size >= sizeof(i));
    memcpy(block, &i, sizeof(i));
    DBusMessage* m = dbus_message_new_signal(PATH, NAME, "Sample");
    bytes(m, block, size);
    send_message(m);
}

static void receive_broadcast(DBusConnection* c, unsigned i, unsigned size) {
    DBusMessage* m;
    while (!dbus_message_is_signal(m = next_message(c), NAME, "Sample"))
        dbus_message_unref(m);
    DBusError error = DBUS_ERROR_INIT;
    unsigned char* data;
    int n;
    CHECK(dbus_message_get_args(m, &error, DBUS_TYPE_ARRAY, DBUS_TYPE_BYTE, &data, &n,
                                DBUS_TYPE_INVALID));
    CHECK(n == (int)size && !memcmp(data, &i, sizeof(i)));
    dbus_message_unref(m);
}

// Use a real, authenticated point-to-point libdbus connection for the
// active-endpoint control. Deliver one signal at a time on one thread so
// every receive is immediately ready. This deliberately excludes scheduling
// and routing. The other measurements exercise the complete broker path.
struct peer {
    DBusWatch* listener;
    DBusConnection* accepted;
};

static dbus_bool_t watch_listener(DBusWatch* watch, void* data) {
    struct peer* p = data;
    CHECK(!p->listener);
    p->listener = watch;
    return TRUE;
}

static void remove_listener(DBusWatch* watch, void* data) {
    struct peer* p = data;
    CHECK(watch == p->listener);
    p->listener = NULL;
}

static void new_peer(DBusServer* server, DBusConnection* c, void* data) {
    (void)server;
    struct peer* p = data;
    CHECK(!p->accepted);
    p->accepted = dbus_connection_ref(c);
}

static void active_peers(void) {
    struct peer p = {0};
    DBusError error = DBUS_ERROR_INIT;
    char name[] = "unix:dir=/tmp/tunix-peer-XXXXXX";
    char* directory = name + sizeof("unix:dir=") - 1;
    CHECK(mkdtemp(directory));
    DBusServer* listener = dbus_server_listen(name, &error);
    error_check(&error);
    CHECK(listener && dbus_server_set_watch_functions(listener, watch_listener, remove_listener,
                                                      NULL, &p, NULL));
    dbus_server_set_new_connection_function(listener, new_peer, &p, NULL);
    char* address = dbus_server_get_address(listener);
    CHECK(address);
    client = dbus_connection_open_private(address, &error);
    dbus_free(address);
    error_check(&error);
    CHECK(client && p.listener && dbus_watch_get_enabled(p.listener));
    CHECK(dbus_watch_handle(p.listener, DBUS_WATCH_READABLE) && p.accepted);
    dbus_server_disconnect(listener);
    dbus_server_unref(listener);
    CHECK(!rmdir(directory));

    const uint64_t deadline = now() + UINT64_C(5000000000);
    while (!dbus_connection_get_is_authenticated(client) ||
           !dbus_connection_get_is_authenticated(p.accepted)) {
        CHECK(now() < deadline);
        CHECK(dbus_connection_read_write(client, 0));
        CHECK(dbus_connection_read_write(p.accepted, 0));
    }
    for (unsigned i = 0; i < 64; ++i) {
        broadcast(i, 64);
        dbus_connection_flush(client);
        receive_broadcast(p.accepted, i, 64);
    }
#ifdef SO_TUNIX_STREAM_INFO
    struct tunix_unix_stream_info tx = info(client), rx = info(p.accepted);
    CHECK(tx.active == !getenv("DBUS_TUNIX_MEDIATED") && tx.active == rx.active);
    struct usage before = {0}, after = {0};
#endif
    const unsigned count = 4096;
    uint64_t elapsed = now();
#ifdef SO_TUNIX_STREAM_INFO
    counters(0, &before);
#endif
    for (unsigned i = 0; i < count; ++i) {
        broadcast(i, 64);
        dbus_connection_flush(client);
        receive_broadcast(p.accepted, i, 64);
    }
#ifdef SO_TUNIX_STREAM_INFO
    counters(0, &after);
#endif
    elapsed = now() - elapsed;
    printf("dbus-perf %s active n=%u ns=%" PRIu64, mode, count, elapsed);
#ifdef SO_TUNIX_STREAM_INFO
    const uint64_t sent = info(client).sent - tx.sent;
    const uint64_t received = info(p.accepted).received - rx.received;
    CHECK(sent == received && (!tx.active || sent >= count * 64));
    printf(" tx=%" PRIu64 " rx=%" PRIu64, sent, received);
    if (profiled)
        printf(" sys=%" PRIu64,
               after.ipc.value[TU_IPC_ENTRIES] - before.ipc.value[TU_IPC_ENTRIES] - 1);
#endif
    puts("");
    disconnect_bus(p.accepted);
    disconnect_bus(client);
}

static void fanout(unsigned peers, unsigned count) {
    DBusConnection** watch = calloc(peers, sizeof(*watch));
    uint64_t* times = calloc(count, sizeof(*times));
    CHECK(watch && times);
    for (unsigned i = 0; i < peers; ++i)
        watch[i] = connect_bus(1);
    struct sample start = {0};
    sample(&start, 0);
    for (unsigned i = 0; i < count; ++i) {
        uint64_t before = now();
        broadcast(i, 64);
        dbus_connection_flush(client);
        for (unsigned j = 0; j < peers; ++j)
            receive_broadcast(watch[j], i, 64);
        times[i] = now() - before;
    }
    char label[64];
    snprintf(label, sizeof(label), "fanout%u", peers);
    report(label, &start, count, times);
    for (unsigned i = 0; i < peers; ++i)
        disconnect_bus(watch[i]);
    free(times);
    free(watch);
}

static void pressure(void) {
    DBusConnection* slow = connect_bus(1);
    // One MiB is well above the socket buffer. The broker must make progress
    // on other links, then deliver all queued messages exactly once.
    for (unsigned i = 0; i < 256; ++i)
        broadcast(i, 4096);
    dbus_connection_flush(client);
    calls("backlog", 256, 1, 64, 0);
    for (unsigned i = 0; i < 256; ++i)
        receive_broadcast(slow, i, 4096);
    disconnect_bus(slow);
}

static void idle(unsigned peers) {
    DBusConnection** links = calloc(peers, sizeof(*links));
    CHECK(links);
    struct sample start = {0};
    sample(&start, 0);
    for (unsigned i = 0; i < peers; ++i)
        links[i] = connect_bus(0);
    report("connect", &start, peers, NULL);
    unsigned active = 0;
#ifdef SO_TUNIX_STREAM_INFO
    for (unsigned i = 0; i < peers; ++i)
        active += info(links[i]).active;
#endif
    printf("dbus-links %s n=%u active=%u\n", mode, peers, active);
    // Let the NameAcquired queue drain before observing the idle bus.
    usleep(50000);
    sample(&start, 0);
    usleep(250000);
    report("idle", &start, peers, NULL);
    calls("loaded", 256, 1, 64, 0);
    sample(&start, 0);
    for (unsigned i = 0; i < peers; ++i)
        disconnect_bus(links[i]);
    // A request fences our own connection. Other retirements can still be
    // pending, so sample the settled broker again after an idle interval.
    calls(NULL, 1, 1, 64, 0);
    report("close", &start, peers, NULL);
    usleep(250000);
    calls("after", 128, 1, 64, 0);
    free(links);
}

// Keep the same two connections and one outstanding request. Warm each
// payload separately so buffer growth does not dominate the distribution.
static void sweep(void) {
    for (unsigned size = 1; size <= 256 * 1024; size *= 2) {
        char label[32];
        snprintf(label, sizeof(label), "echo%u", size);
        calls(NULL, 32, 1, size, 0);
        calls(label, 1024, 1, size, 0);
    }
}

int main(int argc, char** argv) {
    CHECK(argc == 2 && getenv("DBUS_SESSION_BUS_ADDRESS"));
    mode = argv[1];
    struct rlimit nofile;
    CHECK(!getrlimit(RLIMIT_NOFILE, &nofile));
    if (nofile.rlim_cur < 4096) {
        nofile.rlim_cur = nofile.rlim_max < 4096 ? nofile.rlim_max : 4096;
        CHECK(!setrlimit(RLIMIT_NOFILE, &nofile));
    }
    int ready[2];
    CHECK(!pipe(ready));
    echo_pid = fork();
    CHECK(echo_pid >= 0);
    if (!echo_pid) {
        close(ready[0]);
        echo_service(ready[1]);
    }
    close(ready[1]);
    char ch;
    CHECK(read(ready[0], &ch, 1) == 1);
    close(ready[0]);
    client = connect_bus(0);
    struct ucred peer;
    socklen_t len = sizeof(peer);
    CHECK(!getsockopt(connection_fd(client), SOL_SOCKET, SO_PEERCRED, &peer, &len));
    daemon_pid = getenv("TEST_BROKER_PID") ? atoi(getenv("TEST_BROKER_PID")) : peer.pid;
    CHECK(daemon_pid > 0);
#ifdef SO_TUNIX_STREAM_INFO
    struct tunix_ipc_stats stats;
    profiled = !tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_IPC_STATS, (uintptr_t)&stats, 0, 0, 0, 0);
#endif
    calls(NULL, 64, 1, 64, 0);
#ifdef SO_TUNIX_STREAM_INFO
    CHECK(info(client).active == !getenv("DBUS_TUNIX_MEDIATED"));
#endif
    int payload_sweep = getenv("DBUS_BENCH_SWEEP") != NULL;
    if (payload_sweep) {
        sweep();
    } else {
        calls("sync", 2048, 1, 64, 0);
        calls("async64", 4096, 64, 64, 0);
        calls(NULL, 4, 1, 256 * 1024, 0);
        calls("large", 64, 1, 256 * 1024, 0);
        calls("rights", 128, 1, 1, 1);
        fanout(8, 128);
        fanout(32, 128);
        pressure();
        idle(128);
        idle(2048);
        // Reconnect at the same peak to expose retained bindings or stale
        // monitors in both the client and a long-lived daemon.
        idle(2048);
    }
    send_message(dbus_message_new_method_call(NAME, PATH, NAME, "Exit"));
    dbus_connection_flush(client);
    int status;
    CHECK(waitpid(echo_pid, &status, 0) == echo_pid && WIFEXITED(status) && !WEXITSTATUS(status));
    disconnect_bus(client);
    if (!payload_sweep)
        active_peers();
    puts("dbus-bench passed");
    return 0;
}
