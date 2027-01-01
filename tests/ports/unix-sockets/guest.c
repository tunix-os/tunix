// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <tunix/capability.h>
#include <tunix/event.h>
#include <tunix/ipc.h>
#include <tunix/ipc_stats.h>
#include <tunix/service.h>
#include <tunix/service_io.h>
#include <tunix/socket_pair.h>
#include <tunix/stack.h>
#include <tunix/sysctl.h>
#include <tunix/ring.h>
#include <unistd.h>

_Static_assert(TU_ARCH_MAIN_STACK != TU_ARCH_IPC_STATS, "independent arch_prctl requests");

#define CHECK(expression)                                                                          \
    do {                                                                                           \
        if (!(expression)) {                                                                       \
            fprintf(stderr, "unix sockets: line %d: %s (errno=%d)\n", __LINE__, #expression,       \
                    errno);                                                                        \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

static const struct sockaddr_un service = {AF_UNIX, "/tmp/unix-socket-test/service"};
static const struct sockaddr_un moved = {AF_UNIX, "/tmp/unix-socket-test/moved"};
static const struct sockaddr_un client = {AF_UNIX, "/tmp/unix-socket-test/client"};

static const struct sockaddr* address(const struct sockaddr_un* name) {
    return (const struct sockaddr*)name;
}

static int endpoint(void) {
    const int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    CHECK(fd >= 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC);
    return fd;
}

static void wait_child(pid_t pid) {
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void credential_and_transfer(int server, int sender) {
    int on = 1;
    CHECK(setsockopt(server, SOL_SOCKET, SO_PASSCRED, &on, sizeof(on)) == 0);
    CHECK(chmod(service.sun_path, 0666) == 0);
    int source = open("/tmp/unix-socket-test/data", O_RDWR | O_CREAT | O_TRUNC, 0666);
    CHECK(source >= 0 && write(source, "z", 1) == 1 && lseek(source, 0, SEEK_SET) == 0);
    int shared = shm_open("/unix-socket-test", O_RDWR | O_CREAT | O_EXCL, 0600);
    CHECK(shared >= 0 && ftruncate(shared, 4096) == 0);
    CHECK(shm_unlink("/unix-socket-test") == 0);

    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(setgroups(0, NULL) == 0 && setgid(1001) == 0 && setuid(1001) == 0);
        char* window = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, shared, 0);
        CHECK(window != MAP_FAILED);
        *window = 'q';
        char data[] = "abcde";
        struct iovec iov = {data, 5};

        union {
            struct cmsghdr alignment;
            char storage[CMSG_SPACE(2 * sizeof(int))];
        } control;

        memset(&control, 0, sizeof(control));
        struct msghdr message = {.msg_iov = &iov,
                                 .msg_iovlen = 1,
                                 .msg_control = control.storage,
                                 .msg_controllen = sizeof(control.storage)};
        struct cmsghdr* cmsg = CMSG_FIRSTHDR(&message);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        const int descriptors[] = {source, shared};
        cmsg->cmsg_len = CMSG_LEN(sizeof(descriptors));
        memcpy(CMSG_DATA(cmsg), descriptors, sizeof(descriptors));
        CHECK(sendmsg(sender, &message, 0) == 5);
        _exit(0);
    }
    wait_child(child);
    CHECK(close(source) == 0 && close(shared) == 0);

    union {
        struct cmsghdr alignment;
        char storage[CMSG_SPACE(sizeof(struct ucred)) + CMSG_SPACE(2 * sizeof(int))];
    } control;

    char data[2];
    struct iovec iov = {data, sizeof(data)};
    struct sockaddr_un observed;
    struct msghdr message = {.msg_name = &observed,
                             .msg_namelen = sizeof(observed),
                             .msg_iov = &iov,
                             .msg_iovlen = 1,
                             .msg_control = control.storage,
                             .msg_controllen = sizeof(control.storage)};
    struct msghdr fault = message;
    fault.msg_control = (void*)1;
    CHECK(recvmsg(server, &fault, MSG_TRUNC) == -1 && errno == EFAULT);
    CHECK(recvmsg(server, &message, MSG_TRUNC | MSG_CMSG_CLOEXEC) == 5);
    CHECK((message.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) == MSG_TRUNC);
    CHECK(!memcmp(data, "ab", sizeof(data)) && !strcmp(observed.sun_path, client.sun_path));
    struct cmsghdr* cmsg = CMSG_FIRSTHDR(&message);
    CHECK(cmsg && cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_CREDENTIALS);
    struct ucred credentials;
    memcpy(&credentials, CMSG_DATA(cmsg), sizeof(credentials));
    CHECK(credentials.pid == child && credentials.uid == 1001 && credentials.gid == 1001);
    cmsg = CMSG_NXTHDR(&message, cmsg);
    CHECK(cmsg && cmsg->cmsg_type == SCM_RIGHTS);
    int received[2];
    CHECK(cmsg->cmsg_len == CMSG_LEN(sizeof(received)));
    memcpy(received, CMSG_DATA(cmsg), sizeof(received));
    CHECK(fcntl(received[0], F_GETFD) == FD_CLOEXEC);
    CHECK(fcntl(received[1], F_GETFD) == FD_CLOEXEC);
    CHECK(read(received[0], data, 1) == 1 && *data == 'z');
    const char* window = mmap(NULL, 4096, PROT_READ, MAP_SHARED, received[1], 0);
    CHECK(window != MAP_FAILED && *window == 'q');
    CHECK(munmap((void*)window, 4096) == 0);
    CHECK(close(received[0]) == 0 && close(received[1]) == 0);
}

static void pressure(int server, int sender) {
    int budget = 4096;
    CHECK(setsockopt(server, SOL_SOCKET, SO_RCVBUF, &budget, sizeof(budget)) == 0);
    unsigned count = 0;
    while (send(sender, "", 0, 0) == 0) {
        ++count;
        CHECK(count <= (unsigned)budget);
    }
    CHECK(count > 0 && errno == EAGAIN);
    struct pollfd events = {sender, POLLOUT, 0};
    CHECK(poll(&events, 1, 0) == 0);
    const pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        const struct timespec delay = {.tv_nsec = 30000000};
        CHECK(nanosleep(&delay, NULL) == 0 && recv(server, NULL, 0, 0) == 0);
        _exit(0);
    }
    CHECK(poll(&events, 1, 1000) == 1 && (events.revents & POLLOUT));
    wait_child(child);
    while (--count)
        CHECK(recv(server, NULL, 0, 0) == 0);
    CHECK(recv(server, NULL, 0, 0) == -1 && errno == EAGAIN);
}

static void fan_in(int server) {
    int senders[64];
    for (unsigned i = 0; i < sizeof(senders) / sizeof(*senders); ++i) {
        senders[i] = endpoint();
        CHECK(connect(senders[i], address(&service), sizeof(service)) == 0);
        CHECK(send(senders[i], &i, sizeof(i), 0) == sizeof(i));
    }
    for (unsigned i = 0; i < sizeof(senders) / sizeof(*senders); ++i) {
        unsigned value;
        CHECK(recv(server, &value, sizeof(value), 0) == sizeof(value) && value == i);
        CHECK(close(senders[i]) == 0);
    }
}

union control_buffer {
    struct cmsghdr alignment;
    char bytes[CMSG_SPACE(sizeof(int))];
};

static ssize_t send_descriptor(int socket, int fd, char byte, int flags) {
    union control_buffer control = {0};
    struct iovec vector = {&byte, 1};
    struct msghdr message = {.msg_iov = &vector,
                             .msg_iovlen = 1,
                             .msg_control = control.bytes,
                             .msg_controllen = sizeof(control.bytes)};
    struct cmsghdr* header = CMSG_FIRSTHDR(&message);
    header->cmsg_len = CMSG_LEN(sizeof(fd));
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    memcpy(CMSG_DATA(header), &fd, sizeof(fd));
    return sendmsg(socket, &message, flags);
}

static int received_descriptor(struct msghdr* message) {
    const struct cmsghdr* header = CMSG_FIRSTHDR(message);
    CHECK(header && header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_RIGHTS &&
          header->cmsg_len == CMSG_LEN(sizeof(int)));
    int descriptor;
    memcpy(&descriptor, CMSG_DATA(header), sizeof(descriptor));
    return descriptor;
}

// An explicitly data-only pair rejects descriptor batches on both queues.
// Test both directions, including re-export of the received file description.
static void byte_stream_pair(void) {
    int bus[2], stream[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, bus) == 0);
    CHECK(socketpair(AF_UNIX, SOCK_DGRAM | TU_SOCK_DATA_ONLY, 0, stream) == -1 && errno == EINVAL);
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | TU_SOCK_DATA_ONLY, 0, stream) == 0);
    CHECK(send_descriptor(bus[0], bus[1], 'n', 0) == -1 && errno == ENOTSUP);
    for (unsigned i = 0; i < 2; ++i) {
        CHECK(send_descriptor(stream[i], stream[1 - i], 'n', 0) == -1 && errno == ENOTSUP);
        CHECK(send_descriptor(bus[0], stream[1], 's', 0) == 1);
        CHECK(close(stream[1]) == 0);
        char byte;
        struct iovec vector = {&byte, 1};
        union control_buffer control = {0};
        struct msghdr message = {.msg_iov = &vector,
                                 .msg_iovlen = 1,
                                 .msg_control = control.bytes,
                                 .msg_controllen = sizeof(control.bytes)};
        CHECK(recvmsg(bus[1], &message, MSG_CMSG_CLOEXEC) == 1 && byte == 's');
        stream[1] = received_descriptor(&message);
        CHECK(fcntl(stream[1], F_GETFD) == FD_CLOEXEC);
        CHECK(write(stream[i], "t", 1) == 1 && read(stream[1 - i], &byte, 1) == 1 && byte == 't');
    }
    CHECK(close(stream[0]) == 0 && close(stream[1]) == 0);
    CHECK(close(bus[0]) == 0 && close(bus[1]) == 0);
}

static int take_descriptor(int fd, int flags) {
    char byte;
    struct iovec vector = {&byte, 1};
    union control_buffer control = {0};
    struct msghdr message = {.msg_iov = &vector,
                             .msg_iovlen = 1,
                             .msg_control = control.bytes,
                             .msg_controllen = sizeof(control.bytes)};
    CHECK(recvmsg(fd, &message, MSG_CMSG_CLOEXEC | flags) == 1 && byte == 'p');
    int received = received_descriptor(&message);
    CHECK(fcntl(received, F_GETFD) == FD_CLOEXEC);
    return received;
}

struct reciprocal_transfer {
    pthread_barrier_t* start;
    int sender, offered, error;
};

static void* send_reciprocal(void* opaque) {
    struct reciprocal_transfer* op = opaque;
    int ready = pthread_barrier_wait(op->start);
    CHECK(!ready || ready == PTHREAD_BARRIER_SERIAL_THREAD);
    int n = send_descriptor(op->sender, op->offered, 'p', MSG_DONTWAIT);
    op->error = n < 0 ? errno : 0;
    CHECK(n == 1 || (n == -1 && op->error == ENOTSUP));
    return NULL;
}

// Both directions are legal in isolation. The reachability test and edge
// reservation need one linearization point across distinct receiving queues.
static void reciprocal_pairs(int a[2], int b[2]) {
    pthread_barrier_t start;
    CHECK(!pthread_barrier_init(&start, NULL, 2));
    struct reciprocal_transfer left = {&start, a[0], b[1], 0};
    struct reciprocal_transfer right = {&start, b[0], a[1], 0};
    pthread_t thread;
    CHECK(!pthread_create(&thread, NULL, send_reciprocal, &left));
    send_reciprocal(&right);
    CHECK(!pthread_join(thread, NULL));
    CHECK(!pthread_barrier_destroy(&start));
    CHECK(!left.error != !right.error);
    CHECK(!close(take_descriptor(left.error ? b[1] : a[1], 0)));
}

static void nested_pairs(void) {
    int a[2], b[2], c[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, a) == 0);
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, b) == 0);
    CHECK(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, c) == 0);
    reciprocal_pairs(a, b);

    // This is how a browser connects existing workers. Both ends of a new
    // descriptor-capable pair travel through independent parent channels.
    CHECK(send_descriptor(a[0], c[0], 'p', 0) == 1 && !close(c[0]));
    CHECK(send_descriptor(b[0], c[1], 'p', 0) == 1 && !close(c[1]));
    c[0] = take_descriptor(a[1], 0);
    c[1] = take_descriptor(b[1], 0);
    int stream[2];
    CHECK(!pipe(stream));
    CHECK(send_descriptor(c[0], stream[0], 'p', 0) == 1 && !close(stream[0]));
    stream[0] = take_descriptor(c[1], 0);
    char byte;
    CHECK(write(stream[1], "z", 1) == 1 && read(stream[0], &byte, 1) == 1 && byte == 'z');
    CHECK(!close(stream[0]) && !close(stream[1]));

    // A -> B -> C. A peek and a failed receive must both retain the edge.
    CHECK(send_descriptor(a[0], b[1], 'p', 0) == 1);
    CHECK(send_descriptor(b[0], c[1], 'p', 0) == 1);
    CHECK(!close(take_descriptor(a[1], MSG_PEEK)));
    struct iovec bad = {(void*)1, 1};
    struct msghdr msg = {.msg_iov = &bad, .msg_iovlen = 1};
    CHECK(recvmsg(a[1], &msg, 0) == -1 && errno == EFAULT);
    CHECK(send_descriptor(c[0], a[1], 'p', 0) == -1 && errno == ENOTSUP);
    CHECK(recv(c[1], &byte, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN);
    CHECK(!close(take_descriptor(a[1], 0)));
    CHECK(send_descriptor(c[0], a[1], 'p', 0) == 1);
    CHECK(!close(take_descriptor(c[1], 0)));
    CHECK(!close(take_descriptor(b[1], 0)));

    // A failed send cannot leave a phantom edge blocking the reverse path.
    CHECK(!shutdown(a[1], SHUT_RD));
    CHECK(send_descriptor(a[0], b[1], 'p', MSG_NOSIGNAL) == -1 && errno == EPIPE);
    CHECK(send_descriptor(b[0], a[1], 'p', 0) == 1);
    CHECK(!close(take_descriptor(b[1], 0)));
    for (unsigned i = 0; i < 2; ++i)
        CHECK(!close(a[i]) && !close(b[i]) && !close(c[i]));

    // Only the first input and last output retain external owners. Closing
    // the head discards every intermediate receiver on a single kernel stack.
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, a));
    for (unsigned i = 0; i < 256; ++i) {
        CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, b));
        CHECK(send_descriptor(a[0], b[1], 'p', 0) == 1);
        CHECK(!close(b[1]) && !close(a[0]));
        a[0] = b[0];
    }
    CHECK(!close(a[1]));
    CHECK(recv(a[0], &byte, 1, MSG_DONTWAIT) == 0);
    CHECK(!close(a[0]));
}

static void stream_capacity(int receiver, int sender) {
    int size;
    socklen_t length = sizeof(size);
    CHECK(getsockopt(sender, SOL_SOCKET, SO_SNDBUF, &size, &length) == 0);
    CHECK(length == sizeof(size) && size == 212992);

    int hint = 32768;
    CHECK(setsockopt(sender, SOL_SOCKET, SO_SNDBUF, &hint, sizeof(hint)) == 0);
    CHECK(getsockopt(sender, SOL_SOCKET, SO_SNDBUF, &size, &length) == 0 && size == 65536);
    unsigned char input[65536], output[65536];
    for (size_t i = 0; i < sizeof(input); ++i)
        input[i] = (unsigned char)(i ^ (i >> 8));
    CHECK(send(sender, input, sizeof(input), MSG_DONTWAIT) == sizeof(input));
    CHECK(send(sender, "!", 1, MSG_DONTWAIT) == -1 && errno == EAGAIN);

    hint = 8192;
    CHECK(setsockopt(sender, SOL_SOCKET, SO_SNDBUF, &hint, sizeof(hint)) == 0);
    struct pollfd event = {sender, POLLOUT, 0};
    CHECK(poll(&event, 1, 0) == 0);
    CHECK(recv(receiver, output, sizeof(output), MSG_PEEK) == sizeof(output));
    CHECK(memcmp(input, output, sizeof(output)) == 0);
    CHECK(recv(receiver, output, sizeof(output), 0) == sizeof(output));
    CHECK(memcmp(input, output, sizeof(output)) == 0);
    CHECK(poll(&event, 1, 0) == 1 && (event.revents & POLLOUT));
}

static void stream_control(int receiver, int sender) {
    int shared = shm_open("/unix-stream-control-test", O_RDWR | O_CREAT | O_EXCL, 0600);
    CHECK(shared >= 0 && ftruncate(shared, 4096) == 0);
    CHECK(shm_unlink("/unix-stream-control-test") == 0);
    char* write_map = mmap(NULL, 4096, PROT_WRITE, MAP_SHARED, shared, 0);
    CHECK(write_map != MAP_FAILED);
    *write_map = 'x';

    const int send_hint = 8192;
    CHECK(setsockopt(sender, SOL_SOCKET, SO_SNDBUF, &send_hint, sizeof(send_hint)) == 0);
    unsigned char fill[16384];
    for (size_t i = 0; i < sizeof(fill); ++i)
        fill[i] = (unsigned char)i;
    CHECK(send(sender, fill, sizeof(fill), MSG_DONTWAIT) == sizeof(fill));
    CHECK(send_descriptor(sender, shared, '!', MSG_DONTWAIT) == -1 && errno == EAGAIN);
    size_t drained = 0;
    while (drained < sizeof(fill)) {
        unsigned char bytes[4096];
        struct iovec vectors[] = {{bytes, 2048}, {bytes + 2048, 2048}};
        struct msghdr message = {.msg_iov = vectors, .msg_iovlen = 2};
        const ssize_t count = recvmsg(receiver, &message, 0);
        CHECK(count > 0);
        CHECK(!memcmp(bytes, fill + drained, count));
        drained += count;
    }

    CHECK(send(sender, "a", 1, 0) == 1);
    CHECK(send_descriptor(sender, shared, 'b', 0) == 1);
    CHECK(send_descriptor(sender, shared, 'c', 0) == 1);
    CHECK(send(sender, "d", 1, 0) == 1);
    CHECK(close(shared) == 0);

    char data[4];
    struct iovec vector = {data, sizeof(data)};
    union control_buffer control;
    struct msghdr message = {.msg_iov = &vector,
                             .msg_iovlen = 1,
                             .msg_control = control.bytes,
                             .msg_controllen = sizeof(control.bytes)};
    struct msghdr fault = message;
    fault.msg_control = (void*)1;
    CHECK(recvmsg(receiver, &fault, 0) == -1 && errno == EFAULT);
    CHECK(recvmsg(receiver, &message, MSG_PEEK | MSG_CMSG_CLOEXEC) == 2 && !memcmp(data, "ab", 2));
    int received = received_descriptor(&message);
    CHECK(fcntl(received, F_GETFD) == FD_CLOEXEC && close(received) == 0);

    message.msg_controllen = sizeof(control.bytes);
    CHECK(recvmsg(receiver, &message, 0) == 2 && !memcmp(data, "ab", 2));
    received = received_descriptor(&message);
    const char* read_map = mmap(NULL, 4096, PROT_READ, MAP_SHARED, received, 0);
    CHECK(read_map != MAP_FAILED && *read_map == 'x' && close(received) == 0);
    *write_map = 'y';
    CHECK(*(const volatile char*)read_map == 'y');
    CHECK(munmap((void*)read_map, 4096) == 0 && munmap(write_map, 4096) == 0);

    message.msg_controllen = 0;
    CHECK(recvmsg(receiver, &message, 0) == 2 && !memcmp(data, "cd", 2) &&
          (message.msg_flags & MSG_CTRUNC));
    CHECK(recv(receiver, data, sizeof(data), MSG_DONTWAIT) == -1 && errno == EAGAIN);
}

static void stream_rings(int receiver, int sender) {
    const size_t slots = 16, payload = sizeof(unsigned);
    const size_t span = (tunix_ring_bytes(slots, payload) + 63) & ~(size_t)63;
    CHECK(span && tunix_ring_bytes(131072, 1) > 0);
    CHECK(tunix_ring_bytes(1, 1048577) > 0 && !tunix_ring_bytes(1, UINT64_C(1) << 32));
    CHECK(!tunix_ring_bytes(SIZE_MAX / 2 + 1, 1));

    struct timespec deadline;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &deadline) == 0);
    deadline.tv_sec += 5;
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(close(sender) == 0);
        char kind;
        struct iovec vector = {&kind, 1};
        union control_buffer control;
        struct msghdr message = {.msg_iov = &vector,
                                 .msg_iovlen = 1,
                                 .msg_control = control.bytes,
                                 .msg_controllen = sizeof(control.bytes)};
        struct pollfd ready = {receiver, POLLIN, 0};
        CHECK(poll(&ready, 1, 1000) == 1 && (ready.revents & POLLIN));
        CHECK(recvmsg(receiver, &message, MSG_CMSG_CLOEXEC) == 1 && kind == 'R');
        const int shared = received_descriptor(&message);
        char* area = mmap(NULL, 2 * span, PROT_READ | PROT_WRITE, MAP_SHARED, shared, 0);
        CHECK(area != MAP_FAILED && close(shared) == 0);
        CHECK(close(receiver) == 0);
        tunix_ring input, output;
        CHECK(tunix_ring_attach(&input, area, span, slots, payload) == 0);
        CHECK(tunix_ring_attach(&output, area + span, span, slots, payload) == 0);
        for (unsigned i = 0; i < 128; ++i) {
            unsigned value;
            CHECK(tunix_ring_receive(&input, &value, sizeof(value), 0, &deadline) == sizeof(value));
            CHECK(value == i);
            ++value;
            CHECK(tunix_ring_send(&output, &value, sizeof(value), 0, &deadline) == sizeof(value));
        }
        unsigned value;
        CHECK(tunix_ring_receive(&input, &value, sizeof(value), 0, &deadline) == 0);
        CHECK(tunix_ring_close(&output, 1) == 0);
        CHECK(munmap(area, 2 * span) == 0);
        _exit(0);
    }
    // Create the object after fork. The child obtains its only reference
    // through SCM_RIGHTS and its only mapping through that descriptor.
    int shared = shm_open("/unix-stream-ring-test", O_RDWR | O_CREAT | O_EXCL, 0600);
    CHECK(shared >= 0 && ftruncate(shared, 2 * span) == 0);
    CHECK(shm_unlink("/unix-stream-ring-test") == 0);
    char* area = mmap(NULL, 2 * span, PROT_READ | PROT_WRITE, MAP_SHARED, shared, 0);
    CHECK(area != MAP_FAILED);
    tunix_ring input, output;
    CHECK(tunix_ring_init(&output, area, span, slots, payload) == 0);
    CHECK(tunix_ring_init(&input, area + span, span, slots, payload) == 0);
    CHECK(send_descriptor(sender, shared, 'R', 0) == 1 && close(shared) == 0);
    for (unsigned i = 0; i < 128; ++i) {
        unsigned value;
        CHECK(tunix_ring_send(&output, &i, sizeof(i), 0, &deadline) == sizeof(i));
        CHECK(tunix_ring_receive(&input, &value, sizeof(value), 0, &deadline) == sizeof(value));
        CHECK(value == i + 1);
    }
    CHECK(tunix_ring_close(&output, 1) == 0);
    unsigned value;
    CHECK(tunix_ring_receive(&input, &value, sizeof(value), 0, &deadline) == 0);
    CHECK(munmap(area, 2 * span) == 0);
    wait_child(child);
}

static void accepted_bytes(int receiver, int sender) {
    int fd = shm_open("/unix-send-buffer", O_RDWR | O_CREAT | O_EXCL, 0600);
    CHECK(fd >= 0 && shm_unlink("/unix-send-buffer") == 0 && ftruncate(fd, 4096) == 0);
    char* source = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    char* alias = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(source != MAP_FAILED && alias != MAP_FAILED && close(fd) == 0);
    memcpy(source, "sent", 4);
    CHECK(send(sender, source, 4, 0) == 4);
    memcpy(alias, "edit", 4);
    CHECK(!memcmp(source, "edit", 4));
    CHECK(munmap(source, 4096) == 0 && munmap(alias, 4096) == 0);
    char received[4];
    CHECK(recv(receiver, received, sizeof(received), 0) == 4 && !memcmp(received, "sent", 4));
}

static void many_rights(int receiver, int sender, int credentials) {
    enum { maximum = 253, first = 128 };

    const int sources[] = {open("/dev/null", O_RDONLY), open("/dev/zero", O_RDONLY)};
    CHECK(sources[0] >= 0 && sources[1] >= 0);
    char byte = 'r';
    struct iovec vector = {&byte, 1};

    union {
        struct cmsghdr alignment;
        unsigned char bytes[CMSG_SPACE(first * sizeof(int)) +
                            CMSG_SPACE((maximum + 1 - first) * sizeof(int))];
    } input = {0};
    struct msghdr send_message = {.msg_iov = &vector,
                                  .msg_iovlen = 1,
                                  .msg_control = input.bytes,
                                  .msg_controllen = sizeof(input.bytes)};
    struct cmsghdr* head = CMSG_FIRSTHDR(&send_message);
    head->cmsg_len = CMSG_LEN(first * sizeof(int));
    head->cmsg_level = SOL_SOCKET;
    head->cmsg_type = SCM_RIGHTS;
    struct cmsghdr* tail = CMSG_NXTHDR(&send_message, head);
    CHECK(tail);
    tail->cmsg_level = SOL_SOCKET;
    tail->cmsg_type = SCM_RIGHTS;
    tail->cmsg_len = CMSG_LEN((maximum + 1 - first) * sizeof(int));
    for (unsigned i = 0; i <= maximum; ++i) {
        const unsigned index = i < first ? i : i - first;
        struct cmsghdr* item = i < first ? head : tail;
        memcpy(CMSG_DATA(item) + index * sizeof(int), &sources[i % 2], sizeof(int));
    }

    CHECK(sendmsg(sender, &send_message, MSG_DONTWAIT) == -1 && errno == EINVAL);
    tail->cmsg_len = CMSG_LEN((maximum - first) * sizeof(int));
    const int invalid = -1;
    unsigned char* last = CMSG_DATA(tail) + (maximum - first - 1) * sizeof(int);
    memcpy(last, &invalid, sizeof(invalid));
    CHECK(sendmsg(sender, &send_message, MSG_DONTWAIT) == -1 && errno == EBADF);
    CHECK(recv(receiver, &byte, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN);

    memcpy(last, &sources[(maximum - 1) % 2], sizeof(int));
    CHECK(sendmsg(sender, &send_message, MSG_DONTWAIT) == 1);
    CHECK(close(sources[0]) == 0 && close(sources[1]) == 0);

    union {
        struct cmsghdr alignment;
        unsigned char bytes[CMSG_SPACE(sizeof(struct ucred)) + CMSG_SPACE(maximum * sizeof(int))];
    } output;
    struct msghdr receive_message = {.msg_iov = &vector,
                                     .msg_iovlen = 1,
                                     .msg_control = output.bytes,
                                     .msg_controllen = sizeof(output.bytes)};
    struct msghdr fault = receive_message;
    fault.msg_control = (void*)1;
    CHECK(recvmsg(receiver, &fault, 0) == -1 && errno == EFAULT);
    CHECK(recvmsg(receiver, &receive_message, MSG_CMSG_CLOEXEC) == 1 && byte == 'r');
    CHECK((receive_message.msg_flags & MSG_CTRUNC) == 0);
    struct cmsghdr* rights = CMSG_FIRSTHDR(&receive_message);
    if (credentials) {
        CHECK(rights && rights->cmsg_type == SCM_CREDENTIALS);
        rights = CMSG_NXTHDR(&receive_message, rights);
    }
    CHECK(rights && rights->cmsg_level == SOL_SOCKET && rights->cmsg_type == SCM_RIGHTS);
    CHECK(rights->cmsg_len == CMSG_LEN(maximum * sizeof(int)));
    for (unsigned i = 0; i < maximum; ++i) {
        int fd;
        memcpy(&fd, CMSG_DATA(rights) + i * sizeof(fd), sizeof(fd));
        CHECK(fcntl(fd, F_GETFD) == FD_CLOEXEC);
        CHECK(read(fd, &byte, 1) == (ssize_t)(i % 2));
        CHECK(close(fd) == 0);
    }
}

static void large_packet(int receiver, int sender, int bounded_queue) {
    enum { budget = 65536, payload = budget - 32 };

    const int hint = budget / 2;
    CHECK(setsockopt(sender, SOL_SOCKET, SO_SNDBUF, &hint, sizeof(hint)) == 0);
    static unsigned char input[payload + 1], output[payload];
    for (size_t i = 0; i < sizeof(input); ++i)
        input[i] = (unsigned char)(i ^ (i >> 8));

    char marker;
    CHECK(send(sender, input, sizeof(input), MSG_DONTWAIT) == -1 && errno == EMSGSIZE);
    struct iovec faults[] = {{input, payload - 1}, {(void*)1, 1}};
    struct msghdr fault = {.msg_iov = faults, .msg_iovlen = 2};
    CHECK(sendmsg(sender, &fault, MSG_DONTWAIT) == -1 && errno == EFAULT);
    CHECK(recv(receiver, &marker, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN);

    // Queue both record sizes together so a prepared large send must splice
    // after a partially occupied segment and leave the following data intact.
    CHECK(send(sender, "a", 1, MSG_DONTWAIT) == 1);
    CHECK(send(sender, input, payload, MSG_DONTWAIT) == payload);
    if (bounded_queue)
        CHECK(send(sender, input, payload, MSG_DONTWAIT) == -1 && errno == EAGAIN);
    CHECK(send(sender, "b", 1, MSG_DONTWAIT) == 1);
    CHECK(recv(receiver, &marker, 1, 0) == 1 && marker == 'a');
    CHECK(recv(receiver, (void*)1, payload, 0) == -1 && errno == EFAULT);
    CHECK(recv(receiver, &marker, 1, MSG_TRUNC | MSG_PEEK) == payload &&
          (unsigned char)marker == input[0]);
    CHECK(recv(receiver, output, sizeof(output), 0) == payload);
    CHECK(memcmp(input, output, sizeof(output)) == 0);
    CHECK(recv(receiver, &marker, 1, 0) == 1 && marker == 'b');

    // Truncating the large record releases its entire span in one receive.
    CHECK(send(sender, input, payload, MSG_DONTWAIT) == payload);
    CHECK(send(sender, "c", 1, MSG_DONTWAIT) == 1);
    CHECK(recv(receiver, &marker, 1, MSG_TRUNC) == payload);
    CHECK(recv(receiver, &marker, 1, 0) == 1 && marker == 'c');
}

static void packet_control(int receiver, int sender) {
    const int source = open("/dev/null", O_RDONLY);
    CHECK(source >= 0);
    for (unsigned i = 0; i < 128; ++i)
        CHECK(send(sender, "", 0, MSG_DONTWAIT) == 0);
    CHECK(send_descriptor(sender, source, 'x', MSG_DONTWAIT) == 1);
    CHECK(close(source) == 0);

    union control_buffer control = {0};
    char byte;
    struct iovec vector = {&byte, 1};
    struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1, .msg_control = control.bytes};
    for (unsigned i = 0; i < 128; ++i) {
        message.msg_controllen = sizeof(control.bytes);
        CHECK(recvmsg(receiver, &message, 0) == 0 && message.msg_controllen == 0);
    }
    message.msg_controllen = sizeof(control.bytes);
    struct msghdr fault = message;
    fault.msg_control = (void*)1;
    CHECK(recvmsg(receiver, &fault, 0) == -1 && errno == EFAULT);
    CHECK(recvmsg(receiver, &message, MSG_CMSG_CLOEXEC) == 1 && byte == 'x');
    const int received = received_descriptor(&message);
    CHECK(fcntl(received, F_GETFD) == FD_CLOEXEC);
    CHECK(read(received, &byte, 1) == 0);
    CHECK(close(received) == 0);
}

static void stamped(int fd, size_t capacity, const char* expected, pid_t pid, unsigned uid,
                    int flags) {
    char data[32];
    struct iovec vector = {data, capacity};

    union {
        struct cmsghdr align;
        unsigned char bytes[CMSG_SPACE(sizeof(struct ucred))];
    } control;
    struct msghdr msg = {.msg_iov = &vector,
                         .msg_iovlen = 1,
                         .msg_control = control.bytes,
                         .msg_controllen = sizeof(control.bytes)};
    CHECK(recvmsg(fd, &msg, flags | MSG_DONTWAIT) == (ssize_t)strlen(expected));
    CHECK(!memcmp(data, expected, strlen(expected)) && !msg.msg_flags);
    struct cmsghdr* header = CMSG_FIRSTHDR(&msg);
    if (!pid) {
        CHECK(!header);
        return;
    }
    CHECK(header && header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_CREDENTIALS &&
          header->cmsg_len == CMSG_LEN(sizeof(struct ucred)));
    struct ucred cred;
    memcpy(&cred, CMSG_DATA(header), sizeof(cred));
    CHECK(cred.pid == pid && cred.uid == uid && cred.gid == uid);
}

static void stream_or_packet(int kind) {
    int listener = socket(AF_UNIX, kind | SOCK_NONBLOCK, 0);
    int sender = socket(AF_UNIX, kind, 0);
    int second = socket(AF_UNIX, kind | SOCK_NONBLOCK, 0);
    CHECK(listener >= 0 && sender >= 0 && second >= 0);
    CHECK(connect(sender, address(&service), sizeof(service)) == -1 && errno == ENOENT);
    CHECK(bind(listener, address(&service), sizeof(service)) == 0);
    CHECK(connect(sender, address(&service), sizeof(service)) == -1 && errno == ECONNREFUSED);
    int passcred = 1;
    CHECK(!setsockopt(listener, SOL_SOCKET, SO_PASSCRED, &passcred, sizeof(passcred)));
    CHECK(listen(listener, 1) == 0);
    CHECK(bind(sender, address(&client), sizeof(client)) == 0);
    CHECK(connect(sender, address(&service), sizeof(service)) == 0);
    CHECK(connect(second, address(&service), sizeof(service)) == -1 && errno == EAGAIN);
    struct pollfd incoming = {listener, POLLIN, 0};
    CHECK(poll(&incoming, 1, 0) == 1 && (incoming.revents & POLLIN));

    struct sockaddr_un peer;
    socklen_t length = sizeof(peer);
    CHECK(accept(listener, (struct sockaddr*)1, &length) == -1 && errno == EFAULT);
    CHECK(poll(&incoming, 1, 0) == 1 && (incoming.revents & POLLIN));
    int accepted =
        accept4(listener, (struct sockaddr*)&peer, &length, SOCK_NONBLOCK | SOCK_CLOEXEC);
    CHECK(accepted >= 0 && !strcmp(peer.sun_path, client.sun_path));
    CHECK((fcntl(accepted, F_GETFL) & O_NONBLOCK) && fcntl(accepted, F_GETFD) == FD_CLOEXEC);
    CHECK(poll(&incoming, 1, 0) == 0);
    CHECK(connect(second, address(&service), sizeof(service)) == 0);
    CHECK(close(second) == 0);

    struct ucred credentials;
    length = sizeof(credentials);
    CHECK(getsockopt(accepted, SOL_SOCKET, SO_PEERCRED, &credentials, &length) == 0);
    CHECK(credentials.pid == getpid() && credentials.uid == geteuid() &&
          credentials.gid == getegid());
    length = sizeof(peer);
    CHECK(getpeername(sender, (struct sockaddr*)&peer, &length) == 0 &&
          !strcmp(peer.sun_path, service.sun_path));
    CHECK(unlink(service.sun_path) == 0 && unlink(client.sun_path) == 0);
    CHECK(close(listener) == 0);

    CHECK(write(sender, "first", 5) == 5);
    stamped(accepted, 32, "first", getpid(), 0, 0);
    many_rights(accepted, sender, 1);
    passcred = 0;
    CHECK(!setsockopt(accepted, SOL_SOCKET, SO_PASSCRED, &passcred, sizeof(passcred)));
    accepted_bytes(accepted, sender);
    struct iovec vec[] = {{"abc", 3}, {"de", 2}};
    struct msghdr msg = {.msg_iov = vec, .msg_iovlen = 2};
    const pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        const struct timespec delay = {.tv_nsec = 30000000};
        CHECK(nanosleep(&delay, NULL) == 0 && sendmsg(sender, &msg, 0) == 5);
        _exit(0);
    }
    struct pollfd data = {accepted, POLLIN, 0};
    CHECK(poll(&data, 1, 1000) == 1 && (data.revents & POLLIN));
    wait_child(child);
    char bytes[5];
    if (kind == SOCK_STREAM) {
        CHECK(read(accepted, bytes, sizeof(bytes)) == sizeof(bytes) &&
              !memcmp(bytes, "abcde", sizeof(bytes)));
        stream_capacity(accepted, sender);
        stream_control(accepted, sender);
        stream_rings(accepted, sender);
    } else {
        CHECK(recv(accepted, bytes, 3, MSG_TRUNC) == 5 && !memcmp(bytes, "abc", 3));
        packet_control(accepted, sender);
        large_packet(accepted, sender, 1);
    }
    many_rights(accepted, sender, 0);
    CHECK(shutdown(sender, SHUT_WR) == 0);
    CHECK(recv(accepted, bytes, sizeof(bytes), 0) == 0);
    CHECK(send(accepted, "r", 1, 0) == 1 && recv(sender, bytes, sizeof(bytes), 0) == 1 &&
          *bytes == 'r');
    CHECK(close(accepted) == 0 && close(sender) == 0);
}

static struct tunix_unix_stream_info stream_info(int fd) {
    struct tunix_unix_stream_info info;
    socklen_t size = sizeof(info);
    CHECK(getsockopt(fd, SOL_SOCKET, SO_TUNIX_STREAM_INFO, &info, &size) == 0 &&
          size == sizeof(info));
    return info;
}

static int offer_stream(void) {
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    int yes = 1;
    CHECK(listener >= 0);
    CHECK(setsockopt(listener, SOL_SOCKET, SO_TUNIX_DIRECT_IO, &yes, sizeof(yes)) == 0);
    CHECK(bind(listener, address(&service), sizeof(service)) == 0 && listen(listener, 1) == 0);
    CHECK(setsockopt(listener, SOL_SOCKET, SO_TUNIX_DIRECT_IO, &yes, sizeof(yes)) == -1 &&
          errno == EINVAL);
    return listener;
}

static int anonymous_streams;

static void direct_pair(int pair[2]) {
    if (anonymous_streams) {
        CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    } else {
        int server = offer_stream();
        pair[0] = socket(AF_UNIX, SOCK_STREAM, 0);
        CHECK(pair[0] >= 0 && connect(pair[0], address(&service), sizeof(service)) == 0);
        pair[1] = accept(server, NULL, NULL);
        CHECK(pair[1] >= 0 && unlink(service.sun_path) == 0 && close(server) == 0);
    }
    char byte;
    for (int i = 0; i < 2; ++i) {
        CHECK(stream_info(pair[i]).eligible);
        CHECK(recv(pair[i], &byte, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN);
    }
    CHECK(stream_info(pair[0]).active && stream_info(pair[1]).active);
}

static struct tunix_service_binding enroll_unix(int fd) {
    struct tunix_service_binding data = {
        .version = 1,
        .bytes = sizeof data,
        .interface = TU_INTERFACE_FD,
        .descriptor = fd,
    };
    CHECK(!tunix_service_binding_control(TU_BINDING_ENROLL, &data));
    CHECK(data.interface == TU_INTERFACE_UNIX && data.identity && data.control);
    return data;
}

static int inherited_writer(void* arg) {
    const struct tunix_service_binding* old = arg;
    const int fd = old->descriptor;
    // Never dereference a new peer through a stale mapping. Even a raw
    // fork, with no libc reset on entry, sees an inert view at the old VA.
    if (*(const volatile uint32_t*)old->control)
        return 1;
    struct tunix_service_binding kick = {
        .version = 1,
        .bytes = sizeof kick,
        .interface = TU_INTERFACE_UNIX,
        .descriptor = -1,
        .identity = old->identity,
    };
    if (!tunix_service_binding_control(TU_BINDING_KICK, &kick) || errno != ENOENT)
        return 2;
    if (tunix_syscall6(TU_SERVICE_CONTROL, TU_SERVICE_BINDING, TU_BINDING_KICK, old->identity,
                       TU_INTERFACE_UNIX, 0, 0) != -ENOENT)
        return 4;
    return write(fd, "b", 1) == 1 ? 0 : 3;
}

static void process_lifetime(void) {
    const unsigned sharing[] = {0, TU_CLONE_VM, TU_CLONE_FILES};
    void* stack = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(stack != MAP_FAILED);
    for (unsigned i = 0; i < sizeof sharing / sizeof(*sharing); ++i) {
        int pair[2];
        direct_pair(pair);
        struct tunix_service_binding old = enroll_unix(pair[0]);
        const volatile uint32_t* open = (const volatile uint32_t*)old.control;
        CHECK(*open == 1 && write(pair[0], "a", 1) == 1);
        pid_t pid;
        if (sharing[i]) {
            pid = clone(inherited_writer, (char*)stack + 65536, sharing[i] | SIGCHLD, &old, NULL,
                        NULL, NULL);
        } else {
            pid = tunix_syscall6(TU_FORK, 0, 0, 0, 0, 0, 0);
            if (!pid)
                _exit(inherited_writer(&old));
        }
        CHECK(pid > 0);
        wait_child(pid);
        // Only a private fork can leave the parent's binding live.
        CHECK(*open == !sharing[i] && stream_info(pair[1]).active == !sharing[i]);
        char c;
        CHECK(read(pair[1], &c, 1) == 1 && c == 'a');
        CHECK(read(pair[1], &c, 1) == 1 && c == 'b');
        CHECK(write(pair[0], "c", 1) == 1 && stream_info(pair[0]).sent == (sharing[i] ? 1 : 2));
        CHECK(!close(pair[0]) && !*open);
        CHECK(read(pair[1], &c, 1) == 1 && c == 'c' && !read(pair[1], &c, 1));
        CHECK(!close(pair[1]));
    }
    CHECK(!munmap(stack, 65536));
}

static void image_lifetime(const char* executable) {
    int listener = offer_stream(), ready[2];
    CHECK(!pipe(ready));
    pid_t pid = fork();
    CHECK(pid >= 0);
    char c;
    if (!pid) {
        CHECK(!close(listener) && !close(ready[1]));
        int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        CHECK(fd >= 0 && !connect(fd, address(&service), sizeof service));
        CHECK(read(ready[0], &c, 1) == 1 && !close(ready[0]));
        enroll_unix(fd);
        CHECK(write(fd, "a", 1) == 1 && stream_info(fd).sent == 1);
        char number[16];
        snprintf(number, sizeof number, "%d", fd);
        execl(executable, executable, "--inherited-stream", number, (char*)NULL);
        _exit(1);
    }
    int rx = accept(listener, NULL, NULL);
    CHECK(rx >= 0 && !close(listener) && !unlink(service.sun_path) && !close(ready[0]));
    enroll_unix(rx);
    CHECK(write(ready[1], "!", 1) == 1 && !close(ready[1]));
    wait_child(pid);
    // The post-exec writer inherits the FD, never the old binding. Wait
    // until it exits before draining the direct and then mediated bytes.
    CHECK(!stream_info(rx).active && read(rx, &c, 1) == 1 && c == 'a');
    CHECK(read(rx, &c, 1) == 1 && c == 'b' && !read(rx, &c, 1) && !close(rx));
}

// Start with a duplicate and a pre-existing poll watch. Neither enrolment
// nor an exec in the other process may lose queued bytes or readiness.
static void inherited_pair(const char* executable) {
    int streams[2], ready[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, streams) && !pipe(ready));
    // Abandon a dormant offer on exec. The parent never acquires a
    // mapping to the child's payload, even though it held a duplicate.
    enroll_unix(streams[1]);
    int child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(!close(streams[0]) && !close(ready[1]));
        char c;
        CHECK(read(ready[0], &c, 1) == 1 && !close(ready[0]));
        char number[16];
        snprintf(number, sizeof number, "%d", streams[1]);
        execl(executable, executable, "--pair-worker", number, (char*)NULL);
        _exit(1);
    }
    int tx = streams[0], alias = dup(tx);
    CHECK(alias >= 0 && !close(streams[1]) && !close(ready[0]));
    int events = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event e = {.events = EPOLLIN, .data.fd = tx};
    CHECK(events >= 0 && !epoll_ctl(events, EPOLL_CTL_ADD, tx, &e));
    CHECK(write(tx, "p", 1) == 1 && !stream_info(tx).active);
    CHECK(!close(alias) && write(ready[1], "!", 1) == 1 && !close(ready[1]));
    CHECK(epoll_wait(events, &e, 1, 5000) == 1 && e.events & EPOLLIN);
    char c;
    CHECK(read(tx, &c, 1) == 1 && c == 'r' && stream_info(tx).active);
    CHECK(!epoll_wait(events, &e, 1, 0));
    CHECK(write(tx, "d", 1) == 1 && stream_info(tx).sent == 1);
    CHECK(epoll_wait(events, &e, 1, 5000) == 1 && e.events & EPOLLIN);
    wait_child(child);
    CHECK(read(tx, &c, 1) == 1 && c == 'q' && !read(tx, &c, 1));
    CHECK(!close(events) && !close(tx));

    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, streams));
    int zero = 0;
    CHECK(!setsockopt(streams[0], SOL_SOCKET, SO_TUNIX_DIRECT_IO, &zero, sizeof zero));
    CHECK(!stream_info(streams[1]).eligible);
    CHECK(write(streams[1], "s", 1) == 1 && read(streams[0], &c, 1) == 1 && c == 's');
    CHECK(!stream_info(streams[1]).active && !close(streams[0]) && !close(streams[1]));
}

static void direct_credentials(void) {
    int pair[2], passcred = 1;
    direct_pair(pair);
    const int tx = pair[0], rx = pair[1];
    CHECK(write(tx, "old", 3) == 3);
    CHECK(!setsockopt(rx, SOL_SOCKET, SO_PASSCRED, &passcred, sizeof(passcred)));
    CHECK(write(tx, "before", 6) == 6);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(!setgroups(0, NULL) && !setgid(1001) && !setuid(1001));
        CHECK(write(tx, "child", 5) == 5);
        _exit(0);
    }
    wait_child(child);
    CHECK(write(tx, "after", 5) == 5);
    // The old direct prefix has no credentials. Every later receive gets
    // the actual writer, including peeks, partial reads and identity changes.
    stamped(rx, 32, "old", 0, 0, 0);
    stamped(rx, 32, "before", getpid(), 0, 0);
    stamped(rx, 32, "child", child, 1001, MSG_PEEK);
    stamped(rx, 2, "ch", child, 1001, 0);
    stamped(rx, 32, "ild", child, 1001, 0);
    stamped(rx, 32, "after", getpid(), 0, 0);
    CHECK(stream_info(tx).sent == 3);
    CHECK(write(rx, "opposite", 8) == 8 && stream_info(rx).sent == 8);
    stamped(tx, 32, "opposite", 0, 0, 0);
    many_rights(rx, tx, 1);
    CHECK(write(tx, "!", 1) == 1);
    char c;
    struct iovec iov = {&c, 1};
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1};
    CHECK(recvmsg(rx, &msg, 0) == 1 && c == '!' && (msg.msg_flags & MSG_CTRUNC));
    passcred = 0;
    CHECK(!setsockopt(rx, SOL_SOCKET, SO_PASSCRED, &passcred, sizeof(passcred)));
    CHECK(write(tx, "again", 5) == 5 && stream_info(tx).sent == 8);
    stamped(rx, 32, "again", 0, 0, 0);
    CHECK(!close(tx) && !close(rx));
}

static void direct_exchange(void) {
    int pair[2];
    direct_pair(pair);
    const int tx = pair[0], rx = pair[1];
    char bytes[8];
    struct iovec out[] = {{"a", 1}, {NULL, 0}, {"bc", 2}};
    struct iovec in[] = {{bytes, 2}, {bytes + 2, sizeof(bytes) - 2}};
    CHECK(writev(tx, out, 3) == 3);
    struct pollfd p = {rx, POLLIN, 0};
    CHECK(poll(&p, 1, 0) == 1 && (p.revents & POLLIN));
    CHECK(recv(rx, bytes, 3, MSG_PEEK) == 3 && !memcmp(bytes, "abc", 3));
    CHECK(recv(rx, (void*)1, 3, 0) == -1 && errno == EFAULT);
    CHECK(readv(rx, in, 2) == 3 && !memcmp(bytes, "abc", 3));
    CHECK(stream_info(tx).sent == 3 && stream_info(rx).received == 3);
    CHECK(stream_info(tx).kicks + stream_info(rx).kicks == 0);
    stream_capacity(rx, tx);
    CHECK(stream_info(tx).send_window == 65536 && stream_info(rx).receive_window == 65536);
    CHECK(send(tx, (void*)1, 1, 0) == -1 && errno == EFAULT);

    // Ordinary syscall and proxy fd writes must enter at an exact cut.
    int alias = dup(tx);
    CHECK(alias >= 0 && write(tx, "x", 1) == 1 && write(alias, "y", 1) == 1);
    CHECK(tunix_syscall6(TU_READ, rx, (uintptr_t)bytes, 1, 0, 0, 0) == 1 && *bytes == 'x');
    CHECK(read(rx, bytes, sizeof(bytes)) == 1 && *bytes == 'y');
    CHECK(close(alias) == 0);
    int object = open("/tmp/unix-socket-test/data", O_RDONLY);
    CHECK(object >= 0 && write(tx, "A", 1) == 1 && send_descriptor(tx, object, 'B', 0) == 1);
    CHECK(close(object) == 0);
    union control_buffer control;
    struct msghdr msg = {.msg_iov = in,
                         .msg_iovlen = 2,
                         .msg_control = control.bytes,
                         .msg_controllen = sizeof(control.bytes)};
    CHECK(recvmsg(rx, &msg, MSG_CMSG_CLOEXEC) == 1 && bytes[0] == 'A' && !msg.msg_controllen);
    msg.msg_controllen = sizeof(control.bytes);
    CHECK(recvmsg(rx, &msg, MSG_CMSG_CLOEXEC) == 1 && bytes[0] == 'B');
    object = received_descriptor(&msg);
    CHECK(fcntl(object, F_GETFD) == FD_CLOEXEC && close(object) == 0);
    CHECK(send(tx, "C", 1, 0) == 1);
    msg.msg_controllen = sizeof(control.bytes);
    CHECK(recvmsg(rx, &msg, MSG_CMSG_CLOEXEC) == 1 && *bytes == 'C' && !msg.msg_controllen);

    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(send(tx, "D", 1, 0) == 1);
        _exit(0);
    }
    wait_child(pid);
    CHECK(read(rx, bytes, 1) == 1 && *bytes == 'D');
    CHECK(stream_info(tx).active && write(tx, "E", 1) == 1);
    CHECK(tunix_fd_rights_limit(tx, TU_RIGHT_READ) == 0);
    CHECK(!stream_info(rx).active);
    CHECK(write(tx, "F", 1) == -1 && errno == EPERM);
    CHECK(read(rx, bytes, 1) == 1 && *bytes == 'E');
    CHECK(close(rx) == 0 && close(tx) == 0);
    direct_pair(pair);
    CHECK(send(pair[0], "Q", 1, 0) == 1 && shutdown(pair[0], SHUT_WR) == 0);
    CHECK(read(pair[1], bytes, 1) == 1 && *bytes == 'Q' && !read(pair[1], bytes, 1));
    CHECK(send(pair[0], "R", 1, MSG_NOSIGNAL) == -1 && errno == EPIPE);
    CHECK(close(pair[0]) == 0 && close(pair[1]) == 0);
}

// A proxy writer seals the direct queue while other producer threads can
// already be copying. Check per-writer byte order across many transitions.
// No interleaving between distinct writers is assumed.
enum { thread_bytes = 256 * 1024, senders = 3 };

struct sender {
    int fd;
    unsigned index;
};

static void* send_thread(void* data) {
    const struct sender* s = data;
    unsigned char bytes[401];
    for (size_t i = 0; i < thread_bytes;) {
        size_t n = thread_bytes - i;
        if (n > sizeof(bytes))
            n = sizeof(bytes);
        for (size_t j = 0; j < n; ++j)
            bytes[j] = (unsigned char)((s->index << 6) | ((i + j) & 63));
        ssize_t sent = s->index == 2 ? tunix_syscall6(TU_WRITE, s->fd, (uintptr_t)bytes, n, 0, 0, 0)
                                     : write(s->fd, bytes, n);
        CHECK(sent > 0 && (size_t)sent <= n);
        i += sent;
    }
    return NULL;
}

static void competing_writers(void) {
    int pair[2];
    direct_pair(pair);
    pthread_t threads[senders];
    struct sender args[senders];
    int events = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event e = {.events = EPOLLIN, .data.fd = pair[1]};
    CHECK(events >= 0 && !epoll_ctl(events, EPOLL_CTL_ADD, pair[1], &e));
    for (unsigned i = 0; i < senders; ++i) {
        args[i] = (struct sender){pair[0], i};
        CHECK(!pthread_create(&threads[i], NULL, send_thread, &args[i]));
    }
    unsigned char bytes[1021];
    size_t read_by[senders] = {0}, count = 0;
    while (count < thread_bytes * senders) {
        CHECK(epoll_wait(events, &e, 1, 5000) == 1 && e.events & EPOLLIN);
        ssize_t got = read(pair[1], bytes, sizeof(bytes));
        CHECK(got > 0);
        for (ssize_t i = 0; i < got; ++i) {
            unsigned stream = bytes[i] >> 6;
            CHECK(stream < senders && (bytes[i] & 63) == (read_by[stream] & 63));
            ++read_by[stream];
        }
        count += got;
    }
    for (unsigned i = 0; i < senders; ++i) {
        CHECK(!pthread_join(threads[i], NULL));
        CHECK(read_by[i] == thread_bytes);
    }
    CHECK(stream_info(pair[0]).active && !close(events));
    CHECK(!close(pair[0]) && !close(pair[1]));
}

// Keep an input packet unread after its edge. Neither sending a reply nor
// the client collecting it may manufacture another request notification.
static void packet_readiness(void) {
    int pair[2];
    CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, pair));
    int requests = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event e = {.events = EPOLLIN | EPOLLET, .data.fd = pair[1]};
    CHECK(requests >= 0 && !epoll_ctl(requests, EPOLL_CTL_ADD, pair[1], &e));
    CHECK(!epoll_wait(requests, &e, 1, 0));
    CHECK(send(pair[0], "a", 1, 0) == 1);
    CHECK(epoll_wait(requests, &e, 1, 0) == 1 && e.events == EPOLLIN);
    CHECK(send(pair[1], "b", 1, 0) == 1);
    CHECK(!epoll_wait(requests, &e, 1, 0));
    char byte;
    CHECK(recv(pair[0], &byte, 1, 0) == 1 && byte == 'b');
    CHECK(!epoll_wait(requests, &e, 1, 0));
    CHECK(recv(pair[1], &byte, 1, 0) == 1 && byte == 'a');
    CHECK(send(pair[0], "c", 1, 0) == 1);
    CHECK(epoll_wait(requests, &e, 1, 0) == 1 && e.events == EPOLLIN);
    CHECK(recv(pair[1], &byte, 1, 0) == 1 && byte == 'c');
    CHECK(!shutdown(pair[0], SHUT_WR));
    CHECK(epoll_wait(requests, &e, 1, 0) == 1 && (e.events & EPOLLHUP));
    CHECK(!close(requests) && !close(pair[1]) && !close(pair[0]));
}

static void direct_readiness(void) {
    int pair[2];
    direct_pair(pair);
    int tx = pair[0], rx = pair[1];
    int alias = dup(rx);
    char data[4];
    CHECK(alias >= 0 && !fcntl(alias, F_SETFL, O_NONBLOCK));
    CHECK(read(rx, data, 1) == -1 && errno == EAGAIN);
    CHECK(!fcntl(alias, F_SETFL, 0) && !close(alias));

    int events = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event e = {.events = EPOLLIN, .data.fd = rx};
    CHECK(events >= 0 && !epoll_ctl(events, EPOLL_CTL_ADD, rx, &e));
    CHECK(!epoll_wait(events, &e, 1, 0));
    // An input watch only needs one notification per queued readiness check.
    CHECK(write(rx, "a", 1) == 1 && read(tx, data, 1) == 1);
    CHECK(!stream_info(tx).kicks);
    CHECK(write(tx, "x", 1) == 1 && write(tx, "y", 1) == 1);
    CHECK(stream_info(tx).kicks == 1);
    CHECK(epoll_wait(events, &e, 1, 0) == 1 && e.events == EPOLLIN);
    CHECK(write(tx, "z", 1) == 1 && stream_info(tx).kicks == 1);
    CHECK(epoll_wait(events, &e, 1, 0) == 1 && e.events == EPOLLIN);
    CHECK(read(rx, data, sizeof(data)) == 3 && !memcmp(data, "xyz", 3));
    CHECK(!epoll_wait(events, &e, 1, 0));

    e.events = EPOLLIN | EPOLLONESHOT;
    CHECK(!epoll_ctl(events, EPOLL_CTL_MOD, rx, &e));
    CHECK(!epoll_wait(events, &e, 1, 0));
    CHECK(write(tx, "1", 1) == 1 && epoll_wait(events, &e, 1, 0) == 1);
    CHECK(write(tx, "2", 1) == 1 && !epoll_wait(events, &e, 1, 0));
    CHECK(stream_info(tx).kicks == 2);
    e.events = EPOLLIN | EPOLLET;
    CHECK(!epoll_ctl(events, EPOLL_CTL_MOD, rx, &e));
    CHECK(epoll_wait(events, &e, 1, 0) == 1 && !epoll_wait(events, &e, 1, 0));
    CHECK(read(rx, data, 2) == 2 && !memcmp(data, "12", 2));
    CHECK(write(tx, "3", 1) == 1 && epoll_wait(events, &e, 1, 0) == 1);
    CHECK(read(rx, data, 1) == 1 && data[0] == '3');
    CHECK(!close(events));

    // A cached poll needs the same right as a fresh kernel poll.
    CHECK(!tunix_fd_rights_limit(rx, TU_RIGHT_READ | TU_RIGHT_WRITE));
    struct pollfd poller = {rx, POLLOUT, 0};
    CHECK(poll(&poller, 1, 0) == -1 && errno == EPERM);
    poller.events = POLLIN;
    CHECK(ppoll(&poller, 1, NULL, NULL) == -1 && errno == EPERM);
    CHECK(!close(tx) && !close(rx));
}

static uint64_t setting(const char* name, int update, uint64_t value) {
    struct tunix_sysctl_request r = {.version = TUNIX_SYSCTL_VERSION,
                                     .bytes = sizeof(r),
                                     .operation = update ? TU_SYSCTL_WRITE : TU_SYSCTL_READ,
                                     .value = value};
    strcpy(r.name, name);
    CHECK(!tunix_sysctl(&r));
    return r.value;
}

static void pressure_fallback(void) {
    int listener = offer_stream();
    int a = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(a >= 0 && !connect(a, address(&service), sizeof(service)));
    int b = accept(listener, NULL, NULL);
    char c;
    CHECK(b >= 0 && write(a, "p", 1) == 1 && read(b, &c, 1) == 1 && c == 'p');
    CHECK(!stream_info(a).active);
    CHECK(!close(a) && !close(b) && !close(listener) && !unlink(service.sun_path));
}

static void direct_pressure(void) {
    const char* budget = "vm.wired_shm_uid_limit";
    uint64_t before = setting(budget, 0, 0);
    // One page cannot fund a duplex connection. The listener and socket
    // still work, and restoring funding permits new direct connections.
    setting(budget, 1, 1);
    pressure_fallback();
    setting(budget, 1, before);

    int pair[2], fresh[2];
    direct_pair(pair);
    static unsigned char src[65536], dst[sizeof(src)];
    for (size_t i = 0; i < sizeof(src); ++i)
        src[i] = (unsigned char)(i * 53u + (i >> 8));
    // Leave a nonzero cursor offset so both wrap masks are exercised.
    CHECK(write(pair[0], "!", 1) == 1 && read(pair[1], dst, 1) == 1 && *dst == '!');
    CHECK(write(pair[0], src, sizeof(src)) == sizeof(src));
    CHECK(stream_info(pair[0]).send_window == sizeof(src));
    budget = "vm.wired_shm_system_limit";
    before = setting(budget, 0, 0);
    uint64_t full = setting("vm.wired_shm_pages_used", 0, 0);
    setting(budget, 1, full);

    // No headroom. Reclaim must leave the unread stream intact.
    pressure_fallback();
    CHECK(stream_info(pair[1]).receive_window == sizeof(src));
    CHECK(read(pair[1], dst, sizeof(dst)) == sizeof(dst) && !memcmp(src, dst, sizeof(src)));

    // The same request can now reclaim the idle extents. The pair remains
    // direct, with one page on both views and fresh mappings on regrowth.
    direct_pair(fresh);
    CHECK(stream_info(pair[0]).send_window == 4096 && stream_info(pair[1]).receive_window == 4096);
    CHECK(setting("vm.wired_shm_pages_used", 0, 0) < full);
    setting(budget, 1, before);
    memset(dst, 0, sizeof(dst));
    CHECK(write(pair[0], src, sizeof(src)) == sizeof(src));
    CHECK(read(pair[1], dst, sizeof(dst)) == sizeof(dst) && !memcmp(src, dst, sizeof(src)));
    CHECK(stream_info(pair[0]).active && stream_info(pair[0]).send_window == sizeof(src));
    CHECK(!close(fresh[0]) && !close(fresh[1]));
    CHECK(!close(pair[0]) && !close(pair[1]));
}

static void barrier(int send_end, int read_end) {
    char c;
    CHECK(write(send_end, "#", 1) == 1 && read(read_end, &c, 1) == 1 && c == '#');
}

static int ipc_stats(struct tunix_ipc_stats* out) {
    return !tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_IPC_STATS, (uintptr_t)out, 0, 0, 0, 0);
}

// Count only the dispatch and read. The second stats call costs one entry.
static void cold_file(void) {
    int fd = open("/etc/passwd", O_RDONLY);
    CHECK(fd >= 0);
    struct tunix_ipc_stats start, first, second;
    char c;
    if (ipc_stats(&start)) {
        CHECK(read(fd, &c, 1) == 1 && ipc_stats(&first));
        CHECK(read(fd, &c, 1) == 1 && ipc_stats(&second));
        unsigned long cold = first.value[TU_IPC_ENTRIES] - start.value[TU_IPC_ENTRIES] - 1;
        unsigned long warm = second.value[TU_IPC_ENTRIES] - first.value[TU_IPC_ENTRIES] - 1;
        printf("unix sockets: ordinary file read entries cold=%lu warm=%lu\n", cold, warm);
        CHECK(cold == 2 && warm == 1);
    }
    CHECK(!close(fd));
}

static void active_peers(void) {
    // Seed both queues before the timing boundary. Even if one participant
    // runs its entire batch first, neither needs to wait for the other.
    int server = offer_stream(), left[2], right[2];
    CHECK(!pipe(left) && !pipe(right));
    pid_t pid = fork();
    CHECK(pid >= 0);
    int s;
    if (!pid) {
        s = socket(AF_UNIX, SOCK_STREAM, 0);
        CHECK(s >= 0 && !connect(s, address(&service), sizeof(service)));
    } else {
        s = accept(server, NULL, NULL);
        CHECK(s >= 0 && !unlink(service.sun_path));
    }
    CHECK(!close(server));
    const int output = pid ? left[1] : right[1], input = pid ? right[0] : left[0];
    CHECK(!close(pid ? right[1] : left[1]) && !close(pid ? left[0] : right[0]));
    unsigned char buffer[65536], record[64];
    memset(buffer, pid ? 'A' : 'B', sizeof(buffer));
    CHECK(recv(s, record, sizeof(record), MSG_DONTWAIT) == -1 && errno == EAGAIN);
    barrier(output, input);
    CHECK(stream_info(s).active);
    CHECK(write(s, buffer, sizeof(buffer)) == sizeof(buffer));
    barrier(output, input);
    CHECK(read(s, buffer, sizeof(buffer) / 2) == sizeof(buffer) / 2);
    barrier(output, input);
    struct tunix_unix_stream_info begin = stream_info(s);
    struct tunix_ipc_stats first, last;
    struct tunix_stack_extent stack;
    CHECK(tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_MAIN_STACK, (uintptr_t)&stack, 0, 0, 0, 0) == 0);
    CHECK((uintptr_t)&stack >= stack.base && (uintptr_t)&stack - stack.base < stack.bytes);
    const int profiled = ipc_stats(&first);
    for (unsigned i = 0; i < sizeof(buffer) / 2 / sizeof(record); ++i) {
        struct pollfd p = {s, POLLIN | POLLOUT, 0};
        int ready = i % 2 ? poll(&p, 1, 0) : ppoll(&p, 1, NULL, NULL);
        CHECK(ready == 1 && p.revents == (POLLIN | POLLOUT));
        CHECK(recv(s, record, sizeof(record), 0) == sizeof(record));
        CHECK(record[0] == (pid ? 'B' : 'A'));
        struct iovec v[] = {{record, 17}, {record + 17, sizeof(record) - 17}};
        struct msghdr msg = {.msg_iov = v, .msg_iovlen = 2};
        CHECK(sendmsg(s, &msg, MSG_NOSIGNAL) == sizeof(record));
    }
    if (profiled) {
        CHECK(ipc_stats(&last));
        CHECK(last.value[TU_IPC_ENTRIES] - first.value[TU_IPC_ENTRIES] == 1);
    }
    struct tunix_unix_stream_info end = stream_info(s);
    CHECK(end.sent - begin.sent == sizeof(buffer) / 2);
    CHECK(end.received - begin.received == sizeof(buffer) / 2 && end.kicks == begin.kicks);
    barrier(output, input);
    CHECK(read(s, buffer, sizeof(buffer)) == sizeof(buffer) / 2);
    for (unsigned i = 0; i < sizeof(buffer) / 2; ++i)
        CHECK(buffer[i] == (pid ? 'A' : 'B'));
    CHECK(!close(s) && !close(input) && !close(output));
    if (!pid)
        _exit(0);
    wait_child(pid);
    if (profiled)
        puts("unix sockets: 1024 active poll, recv and sendmsg triples, zero syscall entries");
}

static uint64_t monotonic_ns(void);

static volatile sig_atomic_t poll_signal;

static void interrupt_poll(int signal) {
    poll_signal = signal;
}

static void direct_parked_peer(void) {
    int server = offer_stream();
    pid_t pid = fork();
    CHECK(pid >= 0);
    char byte = 0;
    if (!pid) {
        int s = socket(AF_UNIX, SOCK_STREAM, 0);
        CHECK(s >= 0 && connect(s, address(&service), sizeof(service)) == 0);
        CHECK(send(s, "!", 1, 0) == 1);
        CHECK(recv(s, &byte, 1, 0) == 1 && byte == 'R');
        CHECK(stream_info(s).active);
        const struct timespec delay = {.tv_nsec = 20000000};
        for (unsigned i = 0; i < 2; ++i) {
            CHECK(!nanosleep(&delay, NULL));
            CHECK(write(s, "P", 1) == 1);
            CHECK(read(s, &byte, 1) == 1 && byte == 'R');
        }
        CHECK(nanosleep(&delay, NULL) == 0);
        CHECK(write(s, "E", 1) == 1);
        CHECK(read(s, &byte, 1) == 1 && byte == 'X');
        CHECK(stream_info(s).kicks > 0);
        _exit(0);
    }
    int rx = accept(server, NULL, NULL);
    CHECK(rx >= 0 && close(server) == 0 && unlink(service.sun_path) == 0);
    CHECK(read(rx, &byte, 1) == 1 && byte == '!');
    // The underlying read may be nonblocking even when the event loop
    // wants to sleep. Neither wait can consume the byte it announced.
    CHECK(!fcntl(rx, F_SETFL, O_NONBLOCK));
    // Unlike a blocking read, poll must report EINTR even for SA_RESTART.
    // The child waits for our acknowledgement before sending the next byte.
    struct sigaction action = {.sa_handler = interrupt_poll, .sa_flags = SA_RESTART}, saved;
    CHECK(!sigemptyset(&action.sa_mask) && !sigaction(SIGALRM, &action, &saved));
    struct pollfd interrupted = {rx, POLLIN, 0};
    struct itimerval timer = {.it_value.tv_usec = 20000};
    CHECK(!setitimer(ITIMER_REAL, &timer, NULL));
    CHECK(ppoll(&interrupted, 1, NULL, NULL) == -1 && errno == EINTR && poll_signal == SIGALRM);
    CHECK(!sigaction(SIGALRM, &saved, NULL));
    for (unsigned i = 0; i < 2; ++i) {
        struct pollfd item = {rx, POLLIN, 0};
        CHECK(write(rx, "R", 1) == 1);
        int ready = i ? ppoll(&item, 1, NULL, NULL) : poll(&item, 1, -1);
        CHECK(ready == 1 && item.revents == POLLIN);
        CHECK(read(rx, &byte, 1) == 1 && byte == 'P');
    }
    CHECK(!fcntl(rx, F_SETFL, 0));
    int events = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event event = {.events = EPOLLIN, .data.fd = rx};
    CHECK(events >= 0 && epoll_ctl(events, EPOLL_CTL_ADD, rx, &event) == 0);
    // A native loop can park on a shared word and a whole set of socket
    // subscriptions. Drain ADD's readiness hint before releasing the peer.
    CHECK(!epoll_wait(events, &event, 1, 0));
    int shared = tunix_shm_create(4096, O_CLOEXEC);
    CHECK(shared >= 0);
    uint64_t* word = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, shared, 0);
    CHECK(word != MAP_FAILED && !close(shared));
    struct tunix_event_spec spec = {(uintptr_t)word, 0};
    struct pollfd watch = {events, POLLIN, 0};
    uint64_t bits = 0;
    struct tunix_event_wait_vector wait = {.version = 3,
                                           .bytes = sizeof(wait),
                                           .events = (uintptr_t)&spec,
                                           .event_count = 1,
                                           .descriptors = (uintptr_t)&watch,
                                           .count = 1,
                                           .ready_words = (uintptr_t)&bits};
    CHECK(!tunix_wait_events_vector(&wait) && !bits && !watch.revents);
    __atomic_store_n(word, 1, __ATOMIC_RELEASE);
    CHECK(!tunix_wait_events_vector(&wait) && bits == 1 && !watch.revents);
    spec.expected = 1;
    wait.deadline_ns = monotonic_ns() + 2000000000;
    CHECK(write(rx, "R", 1) == 1);
    int count;
    do {
        CHECK(tunix_wait_events_vector(&wait) == 1 && watch.revents == POLLIN && !bits);
        count = epoll_wait(events, &event, 1, 0);
    } while (!count && monotonic_ns() < wait.deadline_ns);
    CHECK(count == 1 && event.data.fd == rx && (event.events & EPOLLIN));
    CHECK(!munmap(word, 4096));
    CHECK(read(rx, &byte, 1) == 1 && byte == 'E');
    CHECK(write(rx, "X", 1) == 1);
    wait_child(pid);
    CHECK(!read(rx, &byte, 1) && close(events) == 0 && close(rx) == 0);
}

static uint64_t monotonic_ns(void) {
    struct timespec time;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &time) == 0);
    return (uint64_t)time.tv_sec * 1000000000 + time.tv_nsec;
}

static uint64_t connected_copies(const int peers[2], size_t bytes) {
    static unsigned char source[65536], received[65536];
    CHECK(bytes <= sizeof source);
    memset(source, 0x5a, bytes);
    // Both endpoints run on the same task. This isolates the established
    // copy/dispatch path from peer scheduling and endpoint setup time.
    for (unsigned i = 0; i < 64; ++i) {
        CHECK(write(peers[0], source, bytes) == (ssize_t)bytes);
        CHECK(read(peers[1], received, bytes) == (ssize_t)bytes);
    }
    CHECK(!memcmp(source, received, bytes));
    const uint64_t start = monotonic_ns();
    for (unsigned i = 0; i < 4096; ++i) {
        CHECK(write(peers[0], source, bytes) == (ssize_t)bytes);
        CHECK(read(peers[1], received, bytes) == (ssize_t)bytes);
    }
    return monotonic_ns() - start;
}

static int compare_samples(const void* left, const void* right) {
    const uint64_t a = *(const uint64_t*)left, b = *(const uint64_t*)right;
    return (a > b) - (a < b);
}

// Compare just the notification cost without a receiver or a clock
// read in the loop. Alternate the first ABI to reduce ordering effects.
static void compare_notifications(int fd) {
    enum { trials = 7, calls = 4096 };

    uint64_t samples[2][trials];
    const struct tunix_service_binding record = {
        .version = 1,
        .bytes = sizeof record,
        .interface = TU_INTERFACE_UNIX,
        .descriptor = -1,
        .identity = enroll_unix(fd).identity,
    };
    CHECK(tunix_syscall6(TU_SERVICE_CONTROL, TU_SERVICE_BINDING, TU_BINDING_RELEASE,
                         record.identity, TU_INTERFACE_UNIX, 0, 0) == -EINVAL);
    CHECK(tunix_syscall6(TU_SERVICE_CONTROL, TU_SERVICE_BINDING, TU_BINDING_KICK, record.identity,
                         TU_INTERFACE_FD, 0, 0) == -EINVAL);
    for (unsigned i = 0; i < trials; ++i)
        for (unsigned j = 0; j < 2; ++j) {
            const unsigned scalar = (i + j) % 2;
            const uintptr_t argument = scalar ? record.identity : (uintptr_t)&record;
            const unsigned protocol = scalar ? TU_INTERFACE_UNIX : 0;
            const uint64_t start = monotonic_ns();
            for (unsigned k = 0; k < calls; ++k)
                CHECK(!tunix_syscall6(TU_SERVICE_CONTROL, TU_SERVICE_BINDING, TU_BINDING_KICK,
                                      argument, protocol, 0, 0));
            samples[scalar][i] = (monotonic_ns() - start) / calls;
        }
    for (unsigned i = 0; i < 2; ++i)
        qsort(samples[i], trials, sizeof(uint64_t), compare_samples);
    printf("unix sockets: kick_record_ns=%llu kick_scalar_ns=%llu calls=%d\n",
           (unsigned long long)samples[0][trials / 2], (unsigned long long)samples[1][trials / 2],
           calls);
}

static void compare_connected_streams(void) {
    enum { paths = 4 };

    int peers[paths][2];
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    peers[1][0] = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(listener >= 0 && peers[1][0] >= 0);
    CHECK(bind(listener, address(&service), sizeof(service)) == 0 && listen(listener, 1) == 0);
    CHECK(connect(peers[1][0], address(&service), sizeof(service)) == 0);
    peers[1][1] = accept(listener, NULL, NULL);
    CHECK(peers[1][1] >= 0 && close(listener) == 0 && unlink(service.sun_path) == 0);
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, peers[0]) == 0);

    direct_pair(peers[2]);
    compare_notifications(peers[2][0]);
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, peers[3]));
    const int no = 0;
    CHECK(!setsockopt(peers[3][0], SOL_SOCKET, SO_TUNIX_DIRECT_IO, &no, sizeof no));
    // Give each kernel queue enough room to measure one 64 KiB write.
    const int send = 65536;
    for (unsigned j = 0; j < paths; ++j)
        CHECK(!setsockopt(peers[j][0], SOL_SOCKET, SO_SNDBUF, &send, sizeof send));
    const size_t sizes[] = {64, 4096, 65536};
    for (unsigned i = 0; i < sizeof(sizes) / sizeof(*sizes); ++i) {
        uint64_t samples[paths][7];
        for (unsigned sample = 0; sample < 7; ++sample) {
            for (unsigned offset = 0; offset < paths; ++offset) {
                const unsigned path = (sample + offset) % paths;
                samples[path][sample] = connected_copies(peers[path], sizes[i]);
            }
        }
        for (unsigned path = 0; path < paths; ++path)
            qsort(samples[path], 7, sizeof(samples[path][0]), compare_samples);
        printf("unix sockets: bytes=%zu socketpair_ns=%llu pathname_ns=%llu direct_ns=%llu "
               "mediated_pair_ns=%llu transfers=4096\n",
               sizes[i], (unsigned long long)samples[0][3], (unsigned long long)samples[1][3],
               (unsigned long long)samples[2][3], (unsigned long long)samples[3][3]);
    }
    CHECK(stream_info(peers[2][0]).sent && !stream_info(peers[2][0]).kicks);
    CHECK(stream_info(peers[0][0]).sent && !stream_info(peers[0][0]).kicks);
    CHECK(!stream_info(peers[3][0]).active);
    for (unsigned i = 0; i < paths; ++i)
        CHECK(close(peers[i][0]) == 0 && close(peers[i][1]) == 0);
}

int main(int argc, char** argv) {
    if (argc == 3 && !strcmp(argv[1], "--pair-worker")) {
        int fd = atoi(argv[2]);
        char c;
        CHECK(read(fd, &c, 1) == 1 && c == 'p' && write(fd, "r", 1) == 1);
        CHECK(read(fd, &c, 1) == 1 && c == 'd' && stream_info(fd).active);
        CHECK(write(fd, "q", 1) == 1 && stream_info(fd).sent == 1);
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "--inherited-stream")) {
        int fd = atoi(argv[2]);
        CHECK(!stream_info(fd).eligible && write(fd, "b", 1) == 1 && !close(fd));
        return 0;
    }
    const int measure = argc == 2 && !strcmp(argv[1], "--measure");
    CHECK(argc == 1 || measure);
    CHECK(mkdir("/tmp/unix-socket-test", 0777) == 0);
    CHECK(chmod("/tmp/unix-socket-test", 0777) == 0);
    const mode_t previous = umask(0077);
    int server = endpoint(), sender = endpoint();
    CHECK(bind(server, address(&service), sizeof(service)) == 0);
    umask(previous);
    struct stat status;
    CHECK(stat(service.sun_path, &status) == 0 && S_ISSOCK(status.st_mode) &&
          (status.st_mode & 0777) == 0700);
    CHECK(open(service.sun_path, O_RDONLY) == -1 && errno == ENXIO);
    CHECK(bind(sender, address(&service), sizeof(service)) == -1 && errno == EADDRINUSE);
    CHECK(bind(sender, address(&client), sizeof(client)) == 0);

    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(setgroups(0, NULL) == 0 && setgid(1001) == 0 && setuid(1001) == 0);
        CHECK(connect(sender, address(&service), sizeof(service)) == -1 && errno == EACCES);
        _exit(0);
    }
    wait_child(child);

    CHECK(connect(sender, address(&service), sizeof(service)) == 0);
    accepted_bytes(server, sender);
    credential_and_transfer(server, sender);
    many_rights(server, sender, 1);
    large_packet(server, sender, 0);
    fan_in(server);
    pressure(server, sender);

    child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(tunix_cap_enter() == 0);
        CHECK(connect(sender, address(&service), sizeof(service)) == -1 && errno == EPERM);
        CHECK(send(sender, "c", 1, 0) == 1);
        _exit(0);
    }
    wait_child(child);
    char byte;
    CHECK(recv(server, &byte, 1, 0) == 1 && byte == 'c');

    CHECK(rename(service.sun_path, moved.sun_path) == 0);
    CHECK(sendto(sender, "v", 1, 0, address(&moved), sizeof(moved)) == 1);
    CHECK(unlink(moved.sun_path) == 0);
    int replacement = endpoint();
    CHECK(bind(replacement, address(&service), sizeof(service)) == 0);
    CHECK(write(sender, "w", 1) == 1);
    CHECK(recv(server, &byte, 1, MSG_PEEK) == 1 && byte == 'v');
    CHECK(recv(server, &byte, 1, 0) == 1 && byte == 'v');
    CHECK(recv(server, &byte, 1, 0) == 1 && byte == 'w');
    CHECK(recv(replacement, &byte, 1, 0) == -1 && errno == EAGAIN);
    CHECK(close(server) == 0);
    CHECK(send(sender, "x", 1, 0) == -1 && errno == ECONNREFUSED);

    CHECK(connect(sender, address(&service), sizeof(service)) == 0);
    CHECK(send(sender, "n", 1, 0) == 1);
    CHECK(recv(replacement, &byte, 1, 0) == 1 && byte == 'n');
    CHECK(close(replacement) == 0);
    CHECK(connect(sender, address(&service), sizeof(service)) == -1 && errno == ECONNREFUSED);
    CHECK(close(sender) == 0);
    CHECK(unlink(service.sun_path) == 0 && unlink(client.sun_path) == 0);
    byte_stream_pair();
    nested_pairs();
    stream_or_packet(SOCK_STREAM);
    stream_or_packet(SOCK_SEQPACKET);
    packet_readiness();
    for (anonymous_streams = 1; anonymous_streams >= 0; --anonymous_streams) {
        direct_exchange();
        process_lifetime();
        direct_credentials();
        direct_readiness();
        competing_writers();
    }
    anonymous_streams = 0;
    inherited_pair(argv[0]);
    image_lifetime(argv[0]);
    cold_file();
    direct_pressure();
    active_peers();
    direct_parked_peer();
    if (measure)
        compare_connected_streams();
    CHECK(unlink("/tmp/unix-socket-test/data") == 0 && rmdir("/tmp/unix-socket-test") == 0);
    puts("unix sockets: pathname transports passed");
    return 0;
}
