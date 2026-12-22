// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/* Same protocol and timing boundaries in the Tunix and Linux KVM guests.
 * Separate untimed setup, pure round trips and the mixed workload. Guest
 * scheduling and wakeup overhead are part of the reported application cost. */
#define _GNU_SOURCE
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifdef __tunix__
#include <tunix.h>
#include <tunix/confinement.h>
#include <tunix/ipc_stats.h>
#include <tunix/jit.h>
#include <tunix/workload.h>
#endif

#define PROGRAM "/usr/bin/platform-probe"
#define PLUGIN "/usr/lib/platform-draw.so"
#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            fprintf(stderr, "platform failure line=%d pid=%d errno=%d condition=%s\n", __LINE__,   \
                    getpid(), errno, #expr);                                                       \
            _exit(1);                                                                              \
        }                                                                                          \
    } while (0)

#include "presentation.h"

enum {
    channel = 3,
    page = 4096,
    mib = 1024 * 1024,
    buffer_bytes = 16 * mib,
    small = 64,
    large = 64 * 1024
};

enum role { content, graphics, network };

enum phase { warmup, ping, bulk, mixed, phases };

static const unsigned rounds[phases] = {128, 4096, 256, tile_frames* tile_period};
static const char* names[phases] = {"warmup", "ping", "bulk", "mixed"};
static const char* roles[] = {"content", "graphics", "network"};
static const int seals = F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL;

#ifdef __tunix__
struct sample {
    struct tunix_ipc_stats ipc;
    struct tunix_wake_stats wakes;
};

static int snapshot(struct sample* sample) {
    return !tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_IPC_STATS, (uintptr_t)&sample->ipc, 0, 0, 0, 0) &&
           !tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_WAKE_STATS, (uintptr_t)&sample->wakes, 0, 0, 0,
                           0);
}
#endif

struct peer {
    int fd;
    pid_t pid;
    enum role role;
    uint64_t domain;
    uint64_t* elapsed;
    uint64_t cpu_ns[phases];
#ifdef __tunix__
    int profile;
    struct sample before, after;
#endif
};

static unsigned clients = 4;
static int mediated;
static int app_data, pixels;
static volatile uint32_t* tile;
static const struct presentation* display;
static const char* mode;

static uint64_t read_clock(clockid_t clock) {
    struct timespec time;
    CHECK(!clock_gettime(clock, &time));
    return (uint64_t)time.tv_sec * 1000000000 + time.tv_nsec;
}

static uint64_t now(void) {
    return read_clock(CLOCK_MONOTONIC);
}

static void transfer(int fd, void* data, size_t size, int sending) {
    char* at = data;
    while (size) {
        ssize_t n = sending ? write(fd, at, size) : read(fd, at, size);
        if (n < 0 && errno == EINTR)
            continue;
        CHECK(n > 0);
        at += n;
        size -= n;
    }
}

// Only ordinary stream data can take the userspace path. Transfer a sealed
// description on the same stream at known message boundaries between RPCs.
static int pass(int socket, int fd, unsigned char marker) {
    unsigned char tag = fd < 0 ? 0 : marker;
    struct iovec payload = {&tag, 1};

    union {
        struct cmsghdr align;
        char data[CMSG_SPACE(sizeof(fd))];
    } control = {0};
    struct msghdr msg = {.msg_iov = &payload,
                         .msg_iovlen = 1,
                         .msg_control = control.data,
                         .msg_controllen = sizeof(control.data)};
    if (fd >= 0) {
        struct cmsghdr* c = CMSG_FIRSTHDR(&msg);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(fd));
        memcpy(CMSG_DATA(c), &fd, sizeof(fd));
        CHECK(sendmsg(socket, &msg, MSG_NOSIGNAL) == 1);
    } else {
        CHECK(recvmsg(socket, &msg, MSG_CMSG_CLOEXEC) == 1);
        struct cmsghdr* c = CMSG_FIRSTHDR(&msg);
        CHECK(tag == marker && !(msg.msg_flags & MSG_CTRUNC) && c && c->cmsg_level == SOL_SOCKET &&
              c->cmsg_type == SCM_RIGHTS && c->cmsg_len == CMSG_LEN(sizeof(fd)));
        memcpy(&fd, CMSG_DATA(c), sizeof(fd));
        CHECK(fd >= 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC));
    }
    return fd;
}

static size_t message_size(enum phase phase, unsigned sequence) {
    if (phase == bulk)
        return large;
    if (phase == mixed && !(sequence % 16))
        return sequence % tile_period ? page : large;
    return small;
}

static void reload(enum role role, unsigned frame) {
    void* module = dlopen(PLUGIN, RTLD_NOW | RTLD_LOCAL);
    if (!module) {
        fprintf(stderr, "platform: cannot load module %s\n", dlerror());
        _exit(1);
    }
    uint32_t (*pixel)(uint32_t, uint32_t, unsigned) = dlsym(module, "platform_pixel");
    uint32_t (*drawn)(void) = dlsym(module, "platform_draw_count");
    CHECK(pixel && drawn && !drawn());
    if (role == graphics) {
        for (unsigned y = 0; y < tile_height; ++y)
            for (unsigned x = 0; x < tile_width; ++x)
                tile[frame % slots * tile_pixels + y * tile_width + x] = pixel(x, y, frame);
        CHECK(drawn() == tile_width * tile_height);
    } else {
        CHECK((pixel(3, 5, frame) & 255) == 6 && drawn() == 1);
    }
    CHECK(!dlclose(module));
}

static int loopback(enum role role) {
    const int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (role != network) {
#ifdef __tunix__
        CHECK(fd == -1 && (errno == EPERM || errno == EACCES));
#else
        CHECK(fd >= 0 && !close(fd));
#endif
        return -1;
    }
    // Stay inside the guest. Both systems use the ordinary UDP stack.
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr = {htonl(INADDR_LOOPBACK)}};
    socklen_t length = sizeof(address);
    CHECK(fd >= 0 && !bind(fd, (struct sockaddr*)&address, length));
    CHECK(!getsockname(fd, (struct sockaddr*)&address, &length) && address.sin_port);
    CHECK(!connect(fd, (struct sockaddr*)&address, length));
    return fd;
}

static void exchange(int fd, unsigned frame) {
    unsigned data = 0;
    CHECK(send(fd, &frame, sizeof(frame), 0) == sizeof(frame));
    struct pollfd ready = {fd, POLLIN, 0};
    CHECK(poll(&ready, 1, 5000) == 1);
    CHECK(recv(fd, &data, sizeof(data), 0) == sizeof(data) && data == frame);
}

#ifdef __tunix__
static uint64_t permissions(enum role role) {
    const uint64_t base = TU_ALLOW_RECEIVE_FDS;
    return base | (role == network ? TU_ALLOW_NETWORK : role == content ? TU_ALLOW_JIT : 0);
}
#endif

static uint64_t qualify(enum role role) {
#ifdef __tunix__
    struct tunix_confinement policy;
    CHECK(!tunix_confinement_get(&policy) && policy.active && policy.domain &&
          policy.allowed == permissions(role));
    CHECK(open("/etc/passwd", O_RDONLY) == -1 && errno == EPERM);
    CHECK(fork() == -1 && errno == EPERM);
    CHECK(tunix_jit_available() == (role == content));
    if (role == content) {
        // ENDBR64, set a constant return value, RET. No writable alias survives.
        const unsigned char code[] = {0xf3, 0x0f, 0x1e, 0xfa, 0xb8, 42, 0, 0, 0, 0xc3};
        void* draft = tunix_jit_allocate(page);
        CHECK(draft != MAP_FAILED);
        memcpy(draft, code, sizeof(code));
        CHECK(!tunix_jit_publish(draft, page));
        CHECK(((int (*)(void))draft)() == 42);
        CHECK(!munmap(draft, page));
    }
    return policy.domain;
#else
    (void)role;
    return getpid();
#endif
}

static uint32_t* map_pixels(int fd, int writer) {
    const size_t bytes = pool_bytes;
    CHECK(fcntl(fd, F_GET_SEALS) == (seals & ~F_SEAL_WRITE));
    void* address = mmap(NULL, bytes, PROT_READ | (writer ? PROT_WRITE : 0), MAP_SHARED, fd, 0);
    CHECK(address != MAP_FAILED);
    return address;
}

static void* shared_view(int fd) {
    CHECK(fcntl(fd, F_GET_SEALS) == seals);
    unsigned char* view = mmap(NULL, buffer_bytes, PROT_READ, MAP_SHARED, fd, 0);
    CHECK(view != MAP_FAILED && !madvise(view, buffer_bytes, MADV_HUGEPAGE));
    for (unsigned i = 0; i < buffer_bytes; i += page)
        CHECK(view[i] == (unsigned char)(i / page));
    return view;
}

static int worker(enum role role) {
    uint64_t domain = qualify(role);
    int udp = loopback(role);
    const int data = pass(channel, -1, 'D');
    unsigned char* view = shared_view(data);
    CHECK(!close(data));
    if (role == graphics) {
        int out = pass(channel, -1, 'P');
        tile = map_pixels(out, 1);
        CHECK(!close(out));
    }

    const int rw = PROT_READ | PROT_WRITE;
    const int flags = MAP_ANONYMOUS | MAP_PRIVATE;
    unsigned char* area = mmap(NULL, buffer_bytes, rw, flags, -1, 0);
    unsigned char* sparse = mmap(NULL, buffer_bytes, rw, flags, -1, 0);
    CHECK(area != MAP_FAILED && sparse != MAP_FAILED);
    CHECK(!madvise(area, buffer_bytes, MADV_HUGEPAGE));
    CHECK(!madvise(sparse, buffer_bytes, MADV_NOHUGEPAGE));
    memset(area, 17, buffer_bytes);
    for (size_t i = 0; i < buffer_bytes; i += 2 * mib)
        sparse[i] = 32;
    // Split and repopulate a subpage, then relocate with a live shared alias.
    CHECK(!madvise(area + page, page, MADV_DONTNEED));
    CHECK(area[0] == 17 && !area[page] && area[page * 2] == 17);
    area[page] = 17;
    area = mremap(area, buffer_bytes, buffer_bytes + page, MREMAP_MAYMOVE);
    CHECK(area != MAP_FAILED && area[page] == 17 && !area[buffer_bytes]);
    reload(role, 0);
    if (udp >= 0)
        exchange(udp, 1);
    transfer(channel, &domain, sizeof(domain), 1);
    unsigned char* request = malloc(large);
    CHECK(request);
    uint64_t cpu_ns[phases];
    for (enum phase phase = warmup; phase < phases; ++phase) {
        const uint64_t start = read_clock(CLOCK_THREAD_CPUTIME_ID);
        for (unsigned i = 0; i < rounds[phase]; ++i) {
            if (phase == mixed && i % tile_period == 0) {
                int file = pass(channel, -1, 'F');
                CHECK(fcntl(file, F_GET_SEALS) == seals && !close(file));
            }
            size_t bytes = message_size(phase, i);
            transfer(channel, request, bytes, 0);
            CHECK(request[0] == (unsigned char)i);
            if (phase == mixed) {
                const unsigned offset = i * page;
                CHECK(view[offset] == (unsigned char)i);
                if (!(i % tile_period)) {
                    reload(role, 1 + i / tile_period);
                    if (udp >= 0)
                        exchange(udp, i);
                    void* temp = mmap(NULL, bytes, rw, flags, -1, 0);
                    CHECK(temp != MAP_FAILED);
                    memset(temp, (int)i, bytes);
                    CHECK(!munmap(temp, bytes));
                }
                if (i == rounds[mixed] / 2) {
                    CHECK(!madvise(area, 2 * mib, MADV_PAGEOUT));
                    for (size_t j = 0; j < 2 * mib; j += page)
                        CHECK(area[j] == (unsigned char)(17 ^ (j / page)));
                }
                if (!(i % 8)) {
                    // Exercise allocator bins alongside explicit VM ranges.
                    // Growth must preserve data when the allocation moves.
                    const size_t first = 9 + (i * 37) % 251;
                    unsigned char* item = malloc(first);
                    CHECK(item);
                    memset(item, (unsigned char)i, first);
                    item = realloc(item, first + bytes);
                    CHECK(item && item[first - 1] == (unsigned char)i);
                    item[first] = (unsigned char)(i + 3);
                    free(item);
                }
                area[offset] ^= view[offset];
            }
            request[0] ^= 0xff;
            transfer(channel, request, bytes, 1);
        }
        cpu_ns[phase] = read_clock(CLOCK_THREAD_CPUTIME_ID) - start;
    }
    transfer(channel, cpu_ns, sizeof(cpu_ns), 1);
    CHECK(sparse[2 * mib] == 32);
    if (udp >= 0)
        CHECK(!close(udp));
    if (tile)
        CHECK(!munmap((void*)tile, pool_bytes));
    CHECK(!munmap(area, buffer_bytes + page) && !munmap(sparse, buffer_bytes) &&
          !munmap(view, buffer_bytes));
    free(request);
#ifdef __tunix__
    struct tunix_unix_stream_info info = {0};
    socklen_t length = sizeof(info);
    CHECK(!getsockopt(channel, SOL_SOCKET, SO_TUNIX_STREAM_INFO, &info, &length));
    transfer(channel, &info, sizeof(info), 1);
#endif
    // Keep the parent able to query lane statistics before final shutdown.
    unsigned char done;
    transfer(channel, &done, 1, 0);
    CHECK(done == 'Q' && !close(channel));
    return 0;
}

static pid_t spawn(int fd, enum role role) {
    char* arguments[] = {PROGRAM, "worker", (char*)roles[role], NULL};
#ifdef __tunix__
    const int executable = open(PROGRAM, O_EXEC | O_CLOEXEC);
    const int interpreter = open("/lib/ld-tunix.so", O_EXEC | O_CLOEXEC);
    const int flags = O_TUNIX_IMAGE_SOURCE | O_CLOEXEC | O_RDONLY;
    struct tunix_worker_library sources[] = {{"/lib/libc.so.1", open("/lib/libc.so.1", flags), 0},
                                             {PLUGIN, open(PLUGIN, flags), 0}};
    CHECK(executable >= 0 && interpreter >= 0 && sources[0].source >= 0 && sources[1].source >= 0);
    struct tunix_worker_fd files[] = {{2, 2, TU_RIGHT_WRITE},
                                      {fd, channel,
                                       TU_RIGHT_READ | TU_RIGHT_WRITE | TU_RIGHT_STAT |
                                           TU_RIGHT_TRANSFER | TU_RIGHT_POLL |
                                           TU_RIGHT_SOCKET_CONTROL}};
    struct tunix_worker request = {.version = TU_CONFINEMENT_VERSION,
                                   .size = sizeof(request),
                                   .allowed = permissions(role),
                                   .executable = executable,
                                   .interpreter = interpreter,
                                   .mounts = -1,
                                   .argv = arguments,
                                   .descriptors = files,
                                   .descriptor_count = 2,
                                   .libraries = sources,
                                   .library_count = 2};
    // Each role has a separate job account inside one application.
    // No additional cap or scheduling bias during timing.
    struct tunix_workload_limits account = {.version = TUNIX_WORKLOAD_VERSION,
                                            .size = sizeof(account)};
    const pid_t result = tunix_worker_spawn_limited(&request, &account);
    CHECK(result > 0);
    CHECK(!close(executable) && !close(interpreter) && !close(sources[0].source) &&
          !close(sources[1].source));
#else
    const pid_t result = fork();
    CHECK(result != -1);
    if (!result) {
        CHECK(dup2(fd, channel) == channel && !fcntl(channel, F_SETFD, 0));
        execv(PROGRAM, arguments);
        _exit(127);
    }
#endif
    return result;
}

static void start(struct peer* peers) {
    const uint64_t birth = now();
    app_data = memfd_create("application", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    CHECK(app_data >= 0 && !ftruncate(app_data, buffer_bytes));
    unsigned char* src = mmap(NULL, buffer_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, app_data, 0);
    CHECK(src != MAP_FAILED && !madvise(src, buffer_bytes, MADV_HUGEPAGE));
    for (size_t at = 0; at < buffer_bytes; at += page)
        src[at] = (unsigned char)(at / page);
    CHECK(!munmap(src, buffer_bytes) && !fcntl(app_data, F_ADD_SEALS, seals));
    pixels = memfd_create("pixels", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    CHECK(pixels >= 0 && !ftruncate(pixels, pool_bytes) &&
          !fcntl(pixels, F_ADD_SEALS, seals & ~F_SEAL_WRITE));
    tile = map_pixels(pixels, 0);

    for (unsigned i = 0; i < clients; ++i) {
        struct peer* peer = &peers[i];
        peer->role = i == 0 ? network : i == 1 ? graphics : content;
        int pair[2];
        CHECK(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair));
#ifdef __tunix__
        if (mediated) {
            int offer = 0;
            CHECK(!setsockopt(pair[0], SOL_SOCKET, SO_TUNIX_DIRECT_IO, &offer, sizeof(offer)));
        }
#endif
        peer->fd = pair[0];
        peer->pid = spawn(pair[1], peer->role);
        CHECK(!close(pair[1]));
        pass(peer->fd, app_data, 'D');
        if (peer->role == graphics)
            pass(peer->fd, pixels, 'P');
    }
    for (unsigned i = 0; i < clients; ++i) {
        transfer(peers[i].fd, &peers[i].domain, sizeof(peers[i].domain), 0);
        CHECK(peers[i].domain);
        for (unsigned j = 0; j < i; ++j)
            CHECK(peers[j].domain != peers[i].domain);
    }
    printf("platform start mode=%s workers=%u ready_us=%llu\n", mode, clients,
           (unsigned long long)((now() - birth) / 1000));
}

static pthread_barrier_t ready;
static enum phase run_phase;

static void barrier(void) {
    int result = pthread_barrier_wait(&ready);
    CHECK(!result || result == PTHREAD_BARRIER_SERIAL_THREAD);
}

static void* requests(void* context) {
    struct peer* peer = context;
    unsigned char* send_data = malloc(large);
    unsigned char* reply = malloc(large);
    CHECK(send_data && reply);
    memset(send_data, 0x5a, large);
    memset(reply, 0, large);
#ifdef __tunix__
    peer->profile = snapshot(&peer->before);
#endif
    barrier(); // Exclude task creation and buffer preparation from wall time.
    barrier();
    const uint64_t start = read_clock(CLOCK_THREAD_CPUTIME_ID);
    for (unsigned i = 0; i < rounds[run_phase]; ++i) {
        const size_t size = message_size(run_phase, i);
        send_data[0] = (unsigned char)i;
        send_data[size - 1] = (unsigned char)(i + 9);
        const int draw = run_phase == mixed && peer->role == graphics && !(i % tile_period);
        const unsigned frame = 1 + i / tile_period;
        const unsigned slot = frame % slots;
        if (display && draw)
            display->prepare(slot);
        const uint64_t begin = now();
        if (run_phase == mixed && !(i % tile_period))
            pass(peer->fd, app_data, 'F');
        transfer(peer->fd, send_data, size, 1);
        transfer(peer->fd, reply, size, 0);
        peer->elapsed[i] = now() - begin;
        send_data[0] ^= 0xff;
        CHECK(!memcmp(send_data, reply, size));
        if (draw) {
            CHECK(tile[slot * tile_pixels] == (0xff000000u | (frame << 16) | (frame << 8)));
            if (display)
                display->submit(slot);
        }
    }
    peer->cpu_ns[run_phase] = read_clock(CLOCK_THREAD_CPUTIME_ID) - start;
    barrier();
#ifdef __tunix__
    if (peer->profile)
        CHECK(snapshot(&peer->after));
#endif
    free(reply);
    free(send_data);
    return NULL;
}

static int compare(const void* pa, const void* pb) {
    uint64_t a = *(const uint64_t*)pa, b = *(const uint64_t*)pb;
    return (a > b) - (a < b);
}

#ifdef __tunix__
// Optional diagnostic kernel. Include the two start barriers and final join
// barrier in the counters. Only sample the parent request threads here.
static void profile(const struct peer* peers, enum phase phase) {
    if (!peers->profile)
        return;
    unsigned long long counters[TU_IPC_COUNTERS] = {0}, wake_ns = 0, wake_samples = 0;
    for (unsigned i = 0; i < clients; ++i) {
        CHECK(peers[i].profile);
        const struct sample *after = &peers[i].after, *before = &peers[i].before;
        for (unsigned j = 0; j < TU_IPC_COUNTERS; ++j)
            counters[j] += after->ipc.value[j] - before->ipc.value[j];
        wake_samples += after->wakes.wake_samples - before->wakes.wake_samples;
        wake_ns += after->wakes.wake_ns - before->wakes.wake_ns;
    }
    printf("platform profile mode=%s phase=%s entries=%llu parks=%llu io=%llu "
           "bytes=%llu bindings=%llu wake_samples=%llu wake_ns=%llu\n",
           mode, names[phase], counters[TU_IPC_ENTRIES], counters[TU_IPC_PARKS],
           counters[TU_IPC_IO], counters[TU_IPC_BYTES], counters[TU_IPC_BINDINGS], wake_samples,
           wake_ns);
}
#endif

static void measure(struct peer* peers, enum phase phase) {
    const unsigned n = rounds[phase];
    const size_t count = (size_t)clients * n;
    uint64_t* times = calloc(count, sizeof(*times));
    pthread_t* threads = calloc(clients, sizeof(*threads));
    CHECK(times && threads);
    run_phase = phase;
    for (unsigned i = 0; i < clients; ++i) {
        peers[i].elapsed = times + (size_t)n * i;
        CHECK(!pthread_create(&threads[i], NULL, requests, &peers[i]));
    }
    barrier();
    const uint64_t begin = now();
    barrier();
    barrier();
    const uint64_t elapsed = now() - begin;
    for (unsigned i = 0; i < clients; ++i)
        CHECK(!pthread_join(threads[i], NULL));
    if (phase != warmup) {
#ifdef __tunix__
        profile(peers, phase);
#endif
        qsort(times, count, sizeof(*times), compare);
        printf("platform rpc mode=%s phase=%s workers=%u samples=%zu wall_us=%llu "
               "p50_ns=%llu p95_ns=%llu p99_ns=%llu max_ns=%llu\n",
               mode, names[phase], clients, count, (unsigned long long)(elapsed / 1000),
               (unsigned long long)times[count / 2], (unsigned long long)times[count * 95 / 100],
               (unsigned long long)times[count * 99 / 100], (unsigned long long)times[count - 1]);
    }
    free(threads);
    free(times);
}

// CPU clocks cover the same message loops, including copies, checks and
// blocking syscalls. Exchange their totals after timing to keep short RPCs
// independent of telemetry. This does not count unrelated kernel workers.
static void cpu_usage(const struct peer* peers) {
    uint64_t app[phases] = {0}, workers[phases] = {0};
    for (unsigned i = 0; i < clients; ++i) {
        uint64_t remote[phases];
        transfer(peers[i].fd, remote, sizeof(remote), 0);
        for (enum phase phase = ping; phase < phases; ++phase) {
            app[phase] += peers[i].cpu_ns[phase];
            workers[phase] += remote[phase];
        }
    }
    for (enum phase phase = ping; phase < phases; ++phase)
        printf("platform cpu mode=%s phase=%s client_ns=%llu worker_ns=%llu\n", mode, names[phase],
               (unsigned long long)app[phase], (unsigned long long)workers[phase]);
}

#ifdef __tunix__
static void inspect(struct peer* peers) {
    // Count every ordinary byte, including warmup, ready and CPU totals.
    // The one-byte SCM_RIGHTS markers use the kernel even on direct streams.
    uint64_t stream = sizeof(peers->domain) + sizeof(peers->cpu_ns);
    for (enum phase phase = warmup; phase < phases; ++phase)
        for (unsigned i = 0; i < rounds[phase]; ++i)
            stream += 2 * message_size(phase, i);
    stream *= clients;
    uint64_t sent = 0, received = 0;
    struct tunix_workload_resources usage = {.version = TUNIX_WORKLOAD_VERSION,
                                             .size = sizeof(usage)};
    CHECK(!tunix_workload_resources(&usage));
    uint64_t child_tasks = 0;
    for (unsigned i = 0; i < clients; ++i) {
        struct tunix_unix_stream_info local = {0}, remote;
        // Both endpoints must snapshot before the statistics transfer.
        // Otherwise its bytes appear in just the receiver's counter.
        socklen_t length = sizeof(local);
        CHECK(!getsockopt(peers[i].fd, SOL_SOCKET, SO_TUNIX_STREAM_INFO, &local, &length));
        transfer(peers[i].fd, &remote, sizeof(remote), 0);
        // A blocking read can consume a direct publication in the kernel.
        // Count that separately from userspace consumption. Both producers
        // must have used the direct path during the trial.
        if (mediated) {
            CHECK(!local.active && !remote.active && !local.sent && !remote.sent);
        } else {
            CHECK(local.active && remote.active && local.sent && remote.sent);
        }
        sent += local.sent + remote.sent;
        received += local.received + remote.received;
        struct tunix_workload_resources job = {
            .version = TUNIX_WORKLOAD_VERSION, .size = sizeof(job), .pid = peers[i].pid};
        CHECK(!tunix_workload_resources(&job));
        CHECK(job.identity && job.identity != usage.identity && job.tasks && job.cpu_ns &&
              job.peak && job.peak <= usage.peak && !job.tasks_denied && !job.memory_denied &&
              !job.ipc_denied);
        child_tasks += job.tasks;
    }
    CHECK(usage.tasks > child_tasks && !usage.tasks_denied && !usage.memory_denied &&
          !usage.ipc_denied && usage.memory >= usage.ipc && usage.peak >= usage.memory);
    CHECK(sent <= stream && received <= sent);
    printf("platform usage mode=%s stream=%llu sent=%llu received=%llu resident=%llu peak=%llu "
           "compressed=%llu cached=%llu wired=%llu ipc=%llu io_read=%llu io_write=%llu\n",
           mode, (unsigned long long)stream, (unsigned long long)sent, (unsigned long long)received,
           (unsigned long long)usage.memory, (unsigned long long)usage.peak,
           (unsigned long long)usage.compressed, (unsigned long long)usage.cached,
           (unsigned long long)usage.wired, (unsigned long long)usage.ipc,
           (unsigned long long)usage.io_read, (unsigned long long)usage.io_written);
}
#endif

int main(int argc, char** argv) {
    if (argc == 3 && !strcmp(argv[1], "worker")) {
        for (enum role role = content; role <= network; ++role)
            if (!strcmp(roles[role], argv[2]))
                return worker(role);
        return 2;
    }
    CHECK(argc == 3);
    char* end;
    unsigned long requested = strtoul(argv[1], &end, 10);
    CHECK(!*end && requested && requested < UINT32_MAX);
    clients = requested;
    mode = argv[2];
    mediated = !strcmp(mode, "mediated");
#ifdef __tunix__
    CHECK(mediated || !strcmp(mode, "direct"));
    struct tunix_workload_limits policy = {.version = TUNIX_WORKLOAD_VERSION,
                                           .size = sizeof(policy)};
    CHECK(!tunix_workload_enter_limited(&policy));
#else
    CHECK(!strcmp(mode, "linux"));
    // Record this on the benchmark executable itself. The initramfs uses a
    // static shell, so reading the shell's thread flags would be misleading.
    FILE* status = fopen("/proc/self/status", "r");
    CHECK(status);
    char line[256];
    while (fgets(line, sizeof(line), status))
        if (!strncmp(line, "x86_Thread_features:", 20))
            printf("platform linux %s", line);
    fclose(status);
#endif
    struct peer* peers = calloc(clients, sizeof(*peers));
    CHECK(peers);
    start(peers);
    void* ui = NULL;
    if (getenv("PLATFORM_TVVT")) {
        CHECK(clients >= 2);
        ui = dlopen("/usr/lib/platform-tvvt.so", RTLD_NOW | RTLD_LOCAL);
        CHECK(ui && (display = dlsym(ui, "platform_surface")));
        display->open(pixels);
    }
    CHECK(!pthread_barrier_init(&ready, NULL, clients + 1));
    for (enum phase phase = warmup; phase < phases; ++phase)
        measure(peers, phase);
    CHECK(!pthread_barrier_destroy(&ready));
    cpu_usage(peers);
    if (display) {
        display->close();
        CHECK(!dlclose(ui));
        display = NULL;
    }
#ifdef __tunix__
    inspect(peers);
#endif
    for (unsigned i = 0; i < clients; ++i) {
        char marker = 'Q';
        transfer(peers[i].fd, &marker, 1, 1);
        CHECK(!close(peers[i].fd));
    }
    for (unsigned i = 0; i < clients; ++i) {
        int status;
        CHECK(waitpid(peers[i].pid, &status, 0) == peers[i].pid && !status);
    }
    free(peers);
    CHECK(!close(pixels) && !close(app_data) && !munmap((void*)tile, pool_bytes));
    printf("platform verified mode=%s workers=%u\n", mode, clients);
    return 0;
}
