// SPDX-License-Identifier: GPL-2.0-or-later
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <tunix/capability.h>
#include <tunix/ring.h>
#include <unistd.h>

#define CHECK(expression) do {                                               \
    if (!(expression)) {                                                     \
        fprintf(stderr, "unix sockets: line %d: %s (errno=%d)\n",              \
                __LINE__, #expression, errno);                               \
        exit(1);                                                             \
    }                                                                        \
} while (0)

static const struct sockaddr_un service = {AF_UNIX, "/tmp/unix-socket-test/service"};
static const struct sockaddr_un moved = {AF_UNIX, "/tmp/unix-socket-test/moved"};
static const struct sockaddr_un client = {AF_UNIX, "/tmp/unix-socket-test/client"};

static const struct sockaddr *address(const struct sockaddr_un *name) {
    return (const struct sockaddr *)name;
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
        char *window = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, shared, 0);
        CHECK(window != MAP_FAILED);
        *window = 'q';
        char data[] = "abcde";
        struct iovec iov = {data, 5};
        union {
            struct cmsghdr alignment;
            char storage[CMSG_SPACE(2 * sizeof(int))];
        } control;
        memset(&control, 0, sizeof(control));
        struct msghdr message = {
            .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control.storage,
            .msg_controllen = sizeof(control.storage)
        };
        struct cmsghdr *cmsg = CMSG_FIRSTHDR(&message);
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
    struct msghdr message = {
        .msg_name = &observed, .msg_namelen = sizeof(observed),
        .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control.storage,
        .msg_controllen = sizeof(control.storage)
    };
    struct msghdr fault = message;
    fault.msg_control = (void *)1;
    CHECK(recvmsg(server, &fault, MSG_TRUNC) == -1 && errno == EFAULT);
    CHECK(recvmsg(server, &message, MSG_TRUNC | MSG_CMSG_CLOEXEC) == 5);
    CHECK((message.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) == MSG_TRUNC);
    CHECK(!memcmp(data, "ab", sizeof(data)) && !strcmp(observed.sun_path, client.sun_path));
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&message);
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
    const char *window = mmap(NULL, 4096, PROT_READ, MAP_SHARED, received[1], 0);
    CHECK(window != MAP_FAILED && *window == 'q');
    CHECK(munmap((void *)window, 4096) == 0);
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
    struct msghdr message = {
        .msg_iov = &vector, .msg_iovlen = 1,
        .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes)
    };
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    header->cmsg_len = CMSG_LEN(sizeof(fd));
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    memcpy(CMSG_DATA(header), &fd, sizeof(fd));
    return sendmsg(socket, &message, flags);
}

static int received_descriptor(struct msghdr *message) {
    const struct cmsghdr *header = CMSG_FIRSTHDR(message);
    CHECK(header && header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_RIGHTS &&
          header->cmsg_len == CMSG_LEN(sizeof(int)));
    int descriptor;
    memcpy(&descriptor, CMSG_DATA(header), sizeof(descriptor));
    return descriptor;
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
    char *write_map = mmap(NULL, 4096, PROT_WRITE, MAP_SHARED, shared, 0);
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
    struct msghdr message = {
        .msg_iov = &vector, .msg_iovlen = 1,
        .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes)
    };
    struct msghdr fault = message;
    fault.msg_control = (void *)1;
    CHECK(recvmsg(receiver, &fault, 0) == -1 && errno == EFAULT);
    CHECK(recvmsg(receiver, &message, MSG_PEEK | MSG_CMSG_CLOEXEC) == 2 &&
          !memcmp(data, "ab", 2));
    int received = received_descriptor(&message);
    CHECK(fcntl(received, F_GETFD) == FD_CLOEXEC && close(received) == 0);

    message.msg_controllen = sizeof(control.bytes);
    CHECK(recvmsg(receiver, &message, 0) == 2 && !memcmp(data, "ab", 2));
    received = received_descriptor(&message);
    const char *read_map = mmap(NULL, 4096, PROT_READ, MAP_SHARED, received, 0);
    CHECK(read_map != MAP_FAILED && *read_map == 'x' && close(received) == 0);
    *write_map = 'y';
    CHECK(*(const volatile char *)read_map == 'y');
    CHECK(munmap((void *)read_map, 4096) == 0 && munmap(write_map, 4096) == 0);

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
        struct msghdr message = {
            .msg_iov = &vector, .msg_iovlen = 1,
            .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes)
        };
        struct pollfd ready = {receiver, POLLIN, 0};
        CHECK(poll(&ready, 1, 1000) == 1 && (ready.revents & POLLIN));
        CHECK(recvmsg(receiver, &message, MSG_CMSG_CLOEXEC) == 1 && kind == 'R');
        const int shared = received_descriptor(&message);
        char *area = mmap(NULL, 2 * span, PROT_READ | PROT_WRITE, MAP_SHARED, shared, 0);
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
    char *area = mmap(NULL, 2 * span, PROT_READ | PROT_WRITE, MAP_SHARED, shared, 0);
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
    char *source = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    char *alias = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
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
    struct msghdr send_message = {
        .msg_iov = &vector, .msg_iovlen = 1, .msg_control = input.bytes,
        .msg_controllen = sizeof(input.bytes)
    };
    struct cmsghdr *head = CMSG_FIRSTHDR(&send_message);
    head->cmsg_len = CMSG_LEN(first * sizeof(int));
    head->cmsg_level = SOL_SOCKET;
    head->cmsg_type = SCM_RIGHTS;
    struct cmsghdr *tail = CMSG_NXTHDR(&send_message, head);
    CHECK(tail);
    tail->cmsg_level = SOL_SOCKET;
    tail->cmsg_type = SCM_RIGHTS;
    tail->cmsg_len = CMSG_LEN((maximum + 1 - first) * sizeof(int));
    for (unsigned i = 0; i <= maximum; ++i) {
        const unsigned index = i < first ? i : i - first;
        struct cmsghdr *item = i < first ? head : tail;
        memcpy(CMSG_DATA(item) + index * sizeof(int), &sources[i % 2], sizeof(int));
    }

    CHECK(sendmsg(sender, &send_message, MSG_DONTWAIT) == -1 && errno == EINVAL);
    tail->cmsg_len = CMSG_LEN((maximum - first) * sizeof(int));
    const int invalid = -1;
    unsigned char *last = CMSG_DATA(tail) + (maximum - first - 1) * sizeof(int);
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
    struct msghdr receive_message = {
        .msg_iov = &vector, .msg_iovlen = 1, .msg_control = output.bytes,
        .msg_controllen = sizeof(output.bytes)
    };
    struct msghdr fault = receive_message;
    fault.msg_control = (void *)1;
    CHECK(recvmsg(receiver, &fault, 0) == -1 && errno == EFAULT);
    CHECK(recvmsg(receiver, &receive_message, MSG_CMSG_CLOEXEC) == 1 && byte == 'r');
    CHECK((receive_message.msg_flags & MSG_CTRUNC) == 0);
    struct cmsghdr *rights = CMSG_FIRSTHDR(&receive_message);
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
    struct iovec faults[] = {{input, payload - 1}, {(void *)1, 1}};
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
    CHECK(recv(receiver, (void *)1, payload, 0) == -1 && errno == EFAULT);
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
    struct msghdr message = {
        .msg_iov = &vector, .msg_iovlen = 1, .msg_control = control.bytes
    };
    for (unsigned i = 0; i < 128; ++i) {
        message.msg_controllen = sizeof(control.bytes);
        CHECK(recvmsg(receiver, &message, 0) == 0 && message.msg_controllen == 0);
    }
    message.msg_controllen = sizeof(control.bytes);
    struct msghdr fault = message;
    fault.msg_control = (void *)1;
    CHECK(recvmsg(receiver, &fault, 0) == -1 && errno == EFAULT);
    CHECK(recvmsg(receiver, &message, MSG_CMSG_CLOEXEC) == 1 && byte == 'x');
    const int received = received_descriptor(&message);
    CHECK(fcntl(received, F_GETFD) == FD_CLOEXEC);
    CHECK(read(received, &byte, 1) == 0);
    CHECK(close(received) == 0);
}

static void stream_or_packet(int kind) {
    int listener = socket(AF_UNIX, kind | SOCK_NONBLOCK, 0);
    int sender = socket(AF_UNIX, kind, 0);
    int second = socket(AF_UNIX, kind | SOCK_NONBLOCK, 0);
    CHECK(listener >= 0 && sender >= 0 && second >= 0);
    CHECK(connect(sender, address(&service), sizeof(service)) == -1 && errno == ENOENT);
    CHECK(bind(listener, address(&service), sizeof(service)) == 0);
    CHECK(connect(sender, address(&service), sizeof(service)) == -1 && errno == ECONNREFUSED);
    CHECK(listen(listener, 1) == 0);
    CHECK(bind(sender, address(&client), sizeof(client)) == 0);
    CHECK(connect(sender, address(&service), sizeof(service)) == 0);
    CHECK(connect(second, address(&service), sizeof(service)) == -1 && errno == EAGAIN);
    struct pollfd incoming = {listener, POLLIN, 0};
    CHECK(poll(&incoming, 1, 0) == 1 && (incoming.revents & POLLIN));

    struct sockaddr_un peer;
    socklen_t length = sizeof(peer);
    CHECK(accept(listener, (struct sockaddr *)1, &length) == -1 && errno == EFAULT);
    CHECK(poll(&incoming, 1, 0) == 1 && (incoming.revents & POLLIN));
    int accepted = accept4(listener, (struct sockaddr *)&peer, &length,
                           SOCK_NONBLOCK | SOCK_CLOEXEC);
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
    CHECK(getpeername(sender, (struct sockaddr *)&peer, &length) == 0 &&
          !strcmp(peer.sun_path, service.sun_path));
    CHECK(unlink(service.sun_path) == 0 && unlink(client.sun_path) == 0);
    CHECK(close(listener) == 0);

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

static uint64_t monotonic_ns(void) {
    struct timespec time;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &time) == 0);
    return (uint64_t)time.tv_sec * 1000000000 + time.tv_nsec;
}

static uint64_t connected_copies(const int peers[2], size_t bytes) {
    unsigned char source[4096], received[4096];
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

static int compare_samples(const void *left, const void *right) {
    const uint64_t a = *(const uint64_t *)left, b = *(const uint64_t *)right;
    return (a > b) - (a < b);
}

static void compare_connected_streams(void) {
    int peers[2][2];
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    peers[1][0] = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(listener >= 0 && peers[1][0] >= 0);
    CHECK(bind(listener, address(&service), sizeof(service)) == 0 && listen(listener, 1) == 0);
    CHECK(connect(peers[1][0], address(&service), sizeof(service)) == 0);
    peers[1][1] = accept(listener, NULL, NULL);
    CHECK(peers[1][1] >= 0 && close(listener) == 0 && unlink(service.sun_path) == 0);
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, peers[0]) == 0);

    const size_t sizes[] = {64, 4096};
    for (unsigned i = 0; i < sizeof(sizes) / sizeof(*sizes); ++i) {
        uint64_t samples[2][7];
        for (unsigned sample = 0; sample < 7; ++sample) {
            const unsigned first = sample % 2;
            samples[first][sample] = connected_copies(peers[first], sizes[i]);
            samples[!first][sample] = connected_copies(peers[!first], sizes[i]);
        }
        for (unsigned path = 0; path < 2; ++path)
            qsort(samples[path], 7, sizeof(samples[path][0]), compare_samples);
        printf("unix sockets: bytes=%zu socketpair_ns=%llu pathname_ns=%llu transfers=4096\n",
               sizes[i], (unsigned long long)samples[0][3], (unsigned long long)samples[1][3]);
    }
    for (unsigned i = 0; i < 2; ++i)
        CHECK(close(peers[i][0]) == 0 && close(peers[i][1]) == 0);
}

int main(int argc, char **argv) {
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
    stream_or_packet(SOCK_STREAM);
    stream_or_packet(SOCK_SEQPACKET);
    if (measure)
        compare_connected_streams();
    CHECK(unlink("/tmp/unix-socket-test/data") == 0 && rmdir("/tmp/unix-socket-test") == 0);
    puts("unix sockets: pathname transports passed");
    return 0;
}
