// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <sys/socket.h>
#include <tunix/confinement.h>
#include <tunix/capability.h>
#if TUNIX_SELF_TESTS
namespace {
void check(bool ok, const char* message) {
    if (!ok) {
        write(2, "rights: FAILED ", 15);
        write(2, message, strlen(message));
        write(2, "\n", 1);
        _exit(89);
    }
}

struct Control {
    alignas(cmsghdr) unsigned char bytes[CMSG_SPACE(4 * sizeof(int))]{};
};

ssize_t send_rights(int socket, const int* descriptors, unsigned count) {
    uint16_t first = 0x1234, second = 0x5678;
    iovec vectors[2]{{&first, sizeof(first)}, {&second, sizeof(second)}};
    Control control;
    msghdr message{};
    message.msg_iov = vectors;
    message.msg_iovlen = 2;
    message.msg_control = control.bytes;
    message.msg_controllen = CMSG_SPACE(count * sizeof(int));
    auto* header = CMSG_FIRSTHDR(&message);
    header->cmsg_len = CMSG_LEN(count * sizeof(int));
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    memcpy(CMSG_DATA(header), descriptors, count * sizeof(int));
    return sendmsg(socket, &message, 0);
}

struct Receive {
    uint16_t first = 0, second = 0;
    iovec vectors[2]{{&first, sizeof(first)}, {&second, sizeof(second)}};
    Control control;
    msghdr message{};

    Receive(unsigned room = 4) {
        message.msg_iov = vectors;
        message.msg_iovlen = 2;
        message.msg_control = control.bytes;
        // Use LEN deliberately to test non-padded last ancillary item too.
        message.msg_controllen = room ? CMSG_LEN(room * sizeof(int)) : 0;
    }

    unsigned descriptors(int* output) {
        auto* header = CMSG_FIRSTHDR(&message);
        if (!header)
            return 0;
        check(header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_RIGHTS &&
                  !CMSG_NXTHDR(&message, header),
              "ancillary header");
        const unsigned count = unsigned((header->cmsg_len - CMSG_LEN(0)) / sizeof(int));
        check(count <= 4, "received descriptor bound");
        memcpy(output, CMSG_DATA(header), count * sizeof(int));
        return count;
    }
};
}

extern "C" void ipc_rights_tests() {
    int pair[2];
    check(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair), "socket pair");
    int source = open("/dev/zero", O_RDWR);
    check(source >= 0, "open source");
    const uint64_t rights = TU_RIGHT_READ | TU_RIGHT_STAT | TU_RIGHT_TRANSFER;
    check(!tunix_fd_rights_limit(source, rights), "attenuate source");
    check(send_rights(pair[0], &source, 1) == 4, "queue descriptor");
    close(source);
    Receive faulty;
    faulty.message.msg_control = reinterpret_cast<void*>(1);
    check(recvmsg(pair[1], &faulty.message, MSG_CMSG_CLOEXEC) == -1 && errno == EFAULT,
          "failed control copy retains message");
    Receive received;
    check(recvmsg(pair[1], &received.message, MSG_CMSG_CLOEXEC) == 4 && received.first == 0x1234 &&
              received.second == 0x5678,
          "scatter receive");
    int descriptors[4];
    check(received.descriptors(descriptors) == 1, "received one descriptor");
    uint64_t actual;
    check(!tunix_fd_rights_get(descriptors[0], &actual) && actual == rights,
          "rights preserved through transfer");
    check(fcntl(descriptors[0], F_GETFD) == FD_CLOEXEC, "received CLOEXEC");
    uint32_t value = 1;
    check(read(descriptors[0], &value, sizeof(value)) == sizeof(value) && !value,
          "queue retained description after sender close");
    check(write(descriptors[0], &value, sizeof(value)) == -1 && errno == EPERM,
          "transfer does not regain write rights");
    source = descriptors[0];

    const pid_t child = fork();
    check(child >= 0, "receiver fork");
    if (!child) {
        close(source);
        close(pair[0]);
        Receive message;
        check(recvmsg(pair[1], &message.message, 0) == 4, "cross-process receive");
        int fd[4];
        check(message.descriptors(fd) == 1 && fcntl(fd[0], F_GETFD) == 0,
              "received FD flags are independent");
        check(read(fd[0], &value, sizeof(value)) == sizeof(value), "delegated read");
        close(fd[0]);
        close(pair[1]);
        _exit(0);
    }
    check(send_rights(pair[0], &source, 1) == 4, "cross-process send");
    int status;
    check(waitpid(child, &status, 0) == child && status == 0, "receiver completion");

    // Already queued records keep their data. A receiver that has declined
    // descriptors sees truncation and never gets an installed slot.
    check(send_rights(pair[0], &source, 1) == 4, "offer before confinement");
    const pid_t narrowed = fork();
    check(narrowed >= 0, "narrow receiver fork");
    if (!narrowed) {
        check(!tunix_confine(0), "disable descriptor passing");
        Receive truncated;
        check(recvmsg(pair[1], &truncated.message, 0) == 4 &&
                  (truncated.message.msg_flags & MSG_CTRUNC) && !truncated.descriptors(descriptors),
              "declined SCM_RIGHTS");
        check(send_rights(pair[0], &source, 1) < 0 && errno == EPERM, "declined descriptor send");
        _exit(0);
    }
    check(waitpid(narrowed, &status, 0) == narrowed && status == 0, "narrow receiver completion");

    check(send_rights(pair[0], pair, 1) == -1 && errno == ENOTSUP, "reject endpoint cycle");
    int channel[2];
    check(!pipe(channel) && send_rights(pair[0], &channel[1], 1) == 4, "pass pipe writer");
    close(channel[1]);
    Receive clipboard;
    check(recvmsg(pair[1], &clipboard.message, MSG_CMSG_CLOEXEC) == 4 &&
              clipboard.descriptors(descriptors) == 1,
          "receive pipe writer");
    check(send_rights(descriptors[0], &source, 1) == -1 && errno == ENOTSOCK,
          "pipe cannot own descriptors");
    check(write(descriptors[0], "x", 1) == 1, "write delegated pipe");
    close(descriptors[0]);
    char byte;
    check(read(channel[0], &byte, 1) == 1 && byte == 'x' && read(channel[0], &byte, 1) == 0,
          "last delegated writer publishes EOF");
    close(channel[0]);

    int repeated[4]{source, source, source, source};
    check(send_rights(pair[0], repeated, 4) == 4, "multiple descriptors");
    Receive short_control(1);
    check(recvmsg(pair[1], &short_control.message, 0) == 4 &&
              (short_control.message.msg_flags & MSG_CTRUNC) &&
              short_control.descriptors(descriptors) == 1,
          "control truncation");
    close(descriptors[0]);

    check(send_rights(pair[0], &source, 1) == 4, "peek setup");
    Receive peek;
    check(recvmsg(pair[1], &peek.message, MSG_PEEK) == 4 && peek.descriptors(descriptors) == 1,
          "peek duplicates owning reference");
    close(descriptors[0]);
    Receive consume;
    check(recvmsg(pair[1], &consume.message, 0) == 4 && consume.descriptors(descriptors) == 1,
          "peek retains queued ownership");
    close(descriptors[0]);

    check(send_rights(pair[0], &source, 1) == 4, "FD exhaustion setup");
    int occupied[TU_OPEN_MAX];
    unsigned count = 0;
    while (count < TU_OPEN_MAX) {
        const int fd = dup(source);
        if (fd < 0)
            break;
        occupied[count++] = fd;
    }
    check(errno == EMFILE, "fill receiver descriptors");
    Receive full;
    check(recvmsg(pair[1], &full.message, 0) == 4 && (full.message.msg_flags & MSG_CTRUNC) &&
              full.descriptors(descriptors) == 0,
          "FD exhaustion truncates ancillary data");
    for (unsigned i = 0; i < count; ++i)
        close(occupied[i]);

    check(!tunix_fd_rights_limit(source, TU_RIGHT_READ), "remove transfer authority");
    check(send_rights(pair[0], &source, 1) == -1 && errno == EPERM, "source transfer right");
    close(source);
    close(pair[0]);
    close(pair[1]);
    // Exercise queued-reference destruction on receiver close and SHUT_RD.
    for (unsigned round = 0; round < 20; ++round) {
        check(!socketpair(AF_UNIX, round & 1 ? SOCK_DGRAM : SOCK_SEQPACKET, 0, pair),
              "cleanup pair");
        source = open("/dev/null", O_RDONLY);
        check(source >= 0 && send_rights(pair[0], &source, 1) == 4, "cleanup enqueue");
        close(source);
        if (round & 1)
            check(!shutdown(pair[1], SHUT_RD), "discard queued rights on shutdown");
        close(pair[1]);
        close(pair[0]);
    }
    const char done[] = "userspace: descriptor transfer passed\n";
    write(1, done, sizeof(done) - 1);
}
#endif
