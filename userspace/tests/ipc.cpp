// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <pthread.h>
#include <poll.h>
#include <signal.h>
#include <unistd.h>
#include <sys/uio.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <tunix/ipc.h>
#include <tunix/internal/unix_direct.hpp>
#include <tunix/service_io.h>
#include <tunix/capability.h>
#include <tunix/sysctl.h>
#if TUNIX_SELF_TESTS
namespace {
void check(bool ok, const char* message) {
    if (!ok) {
        write(2, "ipc: FAILED ", 12);
        write(2, message, strlen(message));
        write(2, "\n", 1);
        _exit(87);
    }
}

void collect(pid_t child) {
    int status;
    check(child > 0 && waitpid(child, &status, 0) == child && status == 0, "child completion");
}

void pipe_resize_checks() {
    constexpr unsigned page = 4096;
    int pipefd[2];
    check(!pipe2(pipefd, O_NONBLOCK), "open resizable pipe");
    check(fcntl(pipefd[0], F_GETPIPE_SZ) == 16 * page, "Linux default pipe capacity");
    check(fcntl(pipefd[1], F_SETPIPE_SZ, page + 1) == 2 * page, "round pipe capacity up");
    uint8_t block[page];
    for (unsigned value = 0x41; value <= 0x42; ++value) {
        memset(block, value, sizeof(block));
        check(write(pipefd[1], block, sizeof(block)) == sizeof(block), "fill resized pipe");
    }
    check(write(pipefd[1], block, 1) == -1 && errno == EAGAIN, "resized capacity backpressure");
    check(read(pipefd[0], block, sizeof(block)) == sizeof(block) && block[0] == 0x41,
          "retire first page");
    memset(block, 0x43, sizeof(block));
    check(write(pipefd[1], block, sizeof(block)) == sizeof(block), "write across ring wrap");
    check(read(pipefd[0], block, 1) == 1 && block[0] == 0x42, "partial head page");
    check(fcntl(pipefd[0], F_SETPIPE_SZ, page) == -1 && errno == EBUSY,
          "shrink refuses live wrapped pages");
    check(fcntl(pipefd[0], F_SETPIPE_SZ, 4 * page) == 4 * page &&
              fcntl(pipefd[1], F_GETPIPE_SZ) == 4 * page,
          "grow wrapped contents and share capacity across endpoints");
    check(read(pipefd[0], reinterpret_cast<void*>(1), page) == -1 && errno == EFAULT,
          "failed copyout preserves relocated pages");
    check(read(pipefd[0], block, page - 1) == page - 1, "read beginning after relocation");
    for (unsigned i = 0; i < page - 1; ++i)
        check(block[i] == 0x42, "preserve partial head bytes");
    check(read(pipefd[0], block, page) == page, "read wrapped page after relocation");
    for (auto byte : block)
        check(byte == 0x43, "preserve wrapped bytes");
    check(fcntl(pipefd[1], F_SETPIPE_SZ, 0) == page, "drained pipe shrinks to one page");
    close(pipefd[0]);
    close(pipefd[1]);
}

// A reader may hold the head across a faulting copy while another reader
// and F_SETPIPE_SZ both want it. Check progress and exact byte ownership
// across independent, unaligned read boundaries.
void pipe_competition() {
    int fds[2];
    check(!pipe(fds), "competition pipe");

    struct Reader {
        int fd;
        unsigned counts[2]{};
    } readers[]{{fds[0]}, {fds[0]}};

    const auto drain = [](void* context) -> void* {
        auto& state = *static_cast<Reader*>(context);
        unsigned char buffer[367];
        for (;;) {
            const auto n = read(state.fd, buffer, sizeof(buffer));
            if (!n)
                return nullptr;
            check(n > 0, "competing read");
            for (ssize_t i = 0; i < n; ++i) {
                check(buffer[i] < 2, "resized pipe contents");
                ++state.counts[buffer[i]];
            }
        }
    };
    const auto resize = [](void* context) -> void* {
        int fd = *static_cast<int*>(context);
        for (int i = 0; i < 128; ++i) {
            const int size = i % 2 ? 8192 : 16384;
            int actual = fcntl(fd, F_SETPIPE_SZ, size);
            check(actual == size || (actual == -1 && errno == EBUSY), "concurrent pipe capacity");
        }
        return nullptr;
    };
    pthread_t threads[3]{};
    check(!pthread_create(&threads[0], nullptr, drain, &readers[0]) &&
              !pthread_create(&threads[1], nullptr, drain, &readers[1]) &&
              !pthread_create(&threads[2], nullptr, resize, &fds[0]),
          "concurrent pipe consumers");
    unsigned char block[4096];
    for (unsigned i = 0; i < 128; ++i) {
        memset(block, i % 2, sizeof(block));
        check(write(fds[1], block, sizeof(block)) == sizeof(block), "concurrent pipe producer");
    }
    close(fds[1]);
    for (auto& thread : threads)
        check(!pthread_join(thread, nullptr), "drained pipe consumers");
    for (unsigned i = 0; i < 2; ++i)
        check(readers[0].counts[i] + readers[1].counts[i] == 64 * sizeof(block),
              "competing readers receive every byte once");
    close(fds[0]);
}

uint64_t pipe_limit(const char* name, uint64_t value) {
    tunix_sysctl_request control{};
    control.version = TUNIX_SYSCTL_VERSION;
    control.bytes = sizeof(control);
    control.operation = TU_SYSCTL_READ;
    strcpy(control.name, name);
    check(!tunix_sysctl(&control), "read pipe page policy");
    const auto previous = control.value;
    control.operation = TU_SYSCTL_WRITE;
    control.flags = 0;
    control.value = value;
    check(!tunix_sysctl(&control), "write pipe page policy");
    return previous;
}

void pipe_account_checks() {
    const auto soft = pipe_limit("fs.pipe-user-pages-soft", 16);
    const auto hard = pipe_limit("fs.pipe-user-pages-hard", 18);
    const auto child = fork();
    check(child >= 0, "pipe limit client fork");
    if (!child) {
        check(!setgid(24000) && !setuid(24000), "ordinary pipe owner");
        int first[2], fallback[2], refused[2];
        check(!pipe(first) && fcntl(first[0], F_GETPIPE_SZ) == 65536,
              "full default capacity under soft budget");
        check(!pipe(fallback) && fcntl(fallback[0], F_GETPIPE_SZ) == 8192,
              "new pipe uses two pages above soft budget");
        check(pipe(refused) == -1 && errno == ENFILE, "hard page budget rejects new pipe");
        check(fcntl(fallback[1], F_SETPIPE_SZ, 16384) == -1 && errno == EPERM,
              "growth respects soft and hard budgets");
        close(first[0]);
        close(first[1]);
        check(fcntl(fallback[1], F_SETPIPE_SZ, 16384) == 16384, "retirement returns page credits");
        close(fallback[0]);
        close(fallback[1]);
        _exit(0);
    }
    collect(child);

    const auto max_size = pipe_limit("fs.pipe-max-size", 4096);
    pipe_limit("fs.pipe-user-pages-soft", 1);
    const auto constrained = fork();
    check(constrained >= 0, "one-page pipe policy fork");
    if (!constrained) {
        check(!setgid(24000) && !setuid(24000), "ordinary pipe owner with one-page limit");
        int first[2], fallback[2];
        check(!pipe(first) && fcntl(first[0], F_GETPIPE_SZ) == 4096,
              "one-page configured capacity below soft budget");
        check(!pipe(fallback) && fcntl(fallback[0], F_GETPIPE_SZ) == 8192,
              "Linux soft fallback still supplies two slots under a one-page maximum");
        _exit(0);
    }
    collect(constrained);
    pipe_limit("fs.pipe-max-size", max_size);
    pipe_limit("fs.pipe-user-pages-hard", hard);
    pipe_limit("fs.pipe-user-pages-soft", soft);
}

struct Writer {
    int fd;
    uint8_t pattern;
};

void* writer(void* pointer) {
    auto& writer = *static_cast<Writer*>(pointer);
    uint8_t bytes[4096];
    for (auto& byte : bytes)
        byte = writer.pattern;
    for (unsigned i = 0; i < 32; ++i) {
        iovec vectors[16];
        for (unsigned j = 0; j < 16; ++j)
            vectors[j] = {bytes + j * 256, 256};
        const auto sent = writer.pattern == 0x5a ? writev(writer.fd, vectors, 16)
                                                 : write(writer.fd, bytes, sizeof(bytes));
        check(sent == sizeof(bytes), "atomic scalar/vector pipe write");
    }
    return nullptr;
}

void handler(int) {}

struct LocalReceive {
    int fd;
    int result = 0;
    int error = 0;
    char byte = 0;
};

void* blocked_receive(void* p) {
    auto& r = *static_cast<LocalReceive*>(p);
    r.result = recv(r.fd, &r.byte, 1, 0);
    r.error = errno;
    return nullptr;
}

// Wait for a real subscription rather than timing the arrival of a signal.
void parked_stream() {
    namespace wire = tunix::local;
    int pair[2];
    check(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair), "local blocking pair");
    tunix_service_binding record{};
    for (int fd : pair) {
        record = {1, sizeof(record), TU_INTERFACE_UNIX, 0, fd, 0, 0, 0, 0, 0};
        check(!tunix_service_binding_control(TU_BINDING_ENROLL, &record), "bind blocking pair");
    }
    const auto& view = *reinterpret_cast<const wire::View*>(record.control);
    const auto& signals = *reinterpret_cast<const wire::Signals*>(view.signals);
    const auto& readers = signals.end[view.side].readers;
    const auto& cursor = reinterpret_cast<wire::Progress*>(view.local)->consumed;
    struct sigaction action{}, saved{};
    static uint32_t signals_seen;
    action.sa_handler = [](int) { __atomic_add_fetch(&signals_seen, 1u, __ATOMIC_RELEASE); };
    check(!sigaction(SIGUSR1, &action, &saved), "stream signal setup");

    enum { interrupt, cancel, restart, eof };

    for (unsigned kind = interrupt; kind <= eof; ++kind) {
        LocalReceive r{pair[1]};
        pthread_t reader;
        check(!pthread_create(&reader, nullptr, blocked_receive, &r), "stream reader");
        for (unsigned n = 0; !wire::load(readers) && n < 2000; ++n)
            usleep(1000);
        check(wire::load(readers) && !(wire::load(cursor.position) & wire::busy),
              "stream waits without a claim");
        if (kind == cancel)
            check(!pthread_cancel(reader), "cancel parked stream read");
        else if (kind == eof)
            check(!shutdown(pair[0], SHUT_WR), "close parked stream");
        else {
            const auto before = wire::load(signals_seen);
            check(!pthread_kill(reader, SIGUSR1), "interrupt parked stream");
            if (kind == restart) {
                for (unsigned n = 0;
                     n < 2000 && (wire::load(signals_seen) == before || !wire::load(readers)); ++n)
                    usleep(1000);
                check(wire::load(signals_seen) != before && wire::load(readers),
                      "stream read armed again after handler");
                check(write(pair[0], "r", 1) == 1, "publish after signal");
            }
        }
        void* result;
        check(!pthread_join(reader, &result) && !wire::load(readers), "retire stream waiter");
        if (kind == cancel)
            check(result == PTHREAD_CANCELED, "stream cancellation");
        else if (kind == interrupt) {
            check(r.result == -1 && r.error == EINTR, "stream interruption");
            action.sa_flags = SA_RESTART;
            check(!sigaction(SIGUSR1, &action, nullptr), "stream restart setup");
        } else if (kind == restart) {
            check(r.result == 1 && r.byte == 'r' && wire::load(cursor.bytes) == 1,
                  "resume shared receive after signal");
        } else
            check(!r.result, "stream fallback to EOF");
    }
    check(!sigaction(SIGUSR1, &saved, nullptr), "restore stream signal");

    // The reverse lane can still transfer. Replacing its reader must
    // wake the old waiter without consuming bytes from the successor.
    int replacement[2];
    check(!socketpair(AF_UNIX, SOCK_STREAM, 0, replacement) && write(replacement[0], "n", 1) == 1,
          "prime replacement pair");
    LocalReceive old{pair[0]};
    pthread_t thread;
    const auto& armed = signals.end[1 - view.side].readers;
    check(!pthread_create(&thread, nullptr, blocked_receive, &old), "reader before replacement");
    for (unsigned n = 0; !wire::load(armed) && n < 2000; ++n)
        usleep(1000);
    check(wire::load(armed) && dup2(replacement[1], pair[0]) == pair[0], "replace waiting FD");
    check(!pthread_join(thread, nullptr) && old.result == -1 && old.error == EBADF,
          "read cannot move to replacement descriptor");
    char byte;
    check(read(pair[0], &byte, 1) == 1 && byte == 'n', "replacement still readable");
    check(!close(replacement[1]) && !close(replacement[0]), "close replacement pair");
    check(!close(pair[1]) && !close(pair[0]), "close blocking pair");
}

struct Signal {
    pid_t target;
    int fd;
    bool send_data;
};

void* interrupt(void* pointer) {
    auto& signal = *static_cast<Signal*>(pointer);
    timespec pause{0, 10000000};
    nanosleep(&pause, nullptr);
    check(!tgkill(getpid(), signal.target, SIGUSR1), "interrupt IPC waiter");
    if (signal.send_data) {
        nanosleep(&pause, nullptr);
        uint32_t value = 73;
        check(write(signal.fd, &value, sizeof(value)) == sizeof(value), "restart completion");
    }
    return nullptr;
}
}

extern "C" void ipc_tests() {
    parked_stream();
    int pair[2];
    uint32_t value = 19, received = 0;
    for (unsigned i = 0; i < 24; ++i)
        check(tunix_channel_pair(reinterpret_cast<int*>(1), 0) == -1 && errno == EFAULT,
              "pair copyout rollback");
    check(!tunix_channel_pair(pair, O_NONBLOCK | O_CLOEXEC), "channel pair");
    check(fcntl(pair[0], F_GETFD) == FD_CLOEXEC && (fcntl(pair[1], F_GETFL) & O_NONBLOCK),
          "channel flags");
    pollfd events[2] = {{pair[0], POLLIN | POLLOUT, 0}, {-1, POLLIN, 0}};
    check(poll(events, 2, 0) == 1 && events[0].revents == POLLOUT && !events[1].revents,
          "initial readiness");
    check(read(pair[0], &received, sizeof(received)) == -1 && errno == EAGAIN, "empty channel");
    check(write(pair[1], &value, sizeof(value)) == sizeof(value), "channel send");
    check(read(pair[0], &received, 1) == -1 && errno == EMSGSIZE, "record boundary");
    check(read(pair[0], reinterpret_cast<void*>(1), sizeof(value)) == -1 && errno == EFAULT,
          "receive copyout rollback");
    check(read(pair[0], &received, sizeof(received)) == sizeof(received) && received == value,
          "record retained");
    static uint8_t large_record[32000], received_record[sizeof(large_record)];
    for (unsigned i = 0; i < sizeof(large_record); ++i)
        large_record[i] = uint8_t(i ^ (i >> 8));
    check(write(pair[1], large_record, sizeof(large_record)) == sizeof(large_record),
          "native channel carries a multi-page record");
    check(read(pair[0], &received, sizeof(received)) == -1 && errno == EMSGSIZE,
          "short native channel read preserves large record");
    check(read(pair[0], received_record, sizeof(received_record)) == sizeof(received_record) &&
              !memcmp(large_record, received_record, sizeof(large_record)),
          "native channel reads the complete large record");
    unsigned messages = 0;
    while (write(pair[1], &value, sizeof(value)) == sizeof(value)) {
        ++messages;
        check(messages < 1u << 20, "channel eventually applies byte backpressure");
    }
    check(messages > 64 && errno == EAGAIN, "channel capacity follows queued bytes");
    close(pair[1]);
    events[0].events = POLLIN;
    check(poll(events, 1, 1000) == 1 &&
              (events[0].revents & (POLLIN | POLLHUP)) == (POLLIN | POLLHUP),
          "queued data plus peer hangup");
    for (unsigned i = 0; i < messages; ++i)
        check(read(pair[0], &received, sizeof(received)) == sizeof(received), "drain closed peer");
    check(!read(pair[0], &received, sizeof(received)), "channel EOF");

    struct sigaction ignored{}, old;

    ignored.sa_handler = SIG_IGN;
    check(!sigaction(SIGPIPE, &ignored, &old), "ignore SIGPIPE");
    check(write(pair[0], &value, sizeof(value)) == -1 && errno == EPIPE, "broken channel");
    check(!sigaction(SIGPIPE, &old, nullptr), "restore SIGPIPE");
    close(pair[0]);

    check(!tunix_channel_pair(pair, 0), "process channel");
    const auto child = fork();
    check(child >= 0, "channel fork");
    if (!child) {
        close(pair[0]);
        for (uint32_t i = 0; i < 256; ++i) {
            check(read(pair[1], &received, sizeof(received)) == sizeof(received) && received == i,
                  "cross-process request");
            check(write(pair[1], &received, sizeof(received)) == sizeof(received),
                  "cross-process reply");
        }
        close(pair[1]);
        _exit(0);
    }
    close(pair[1]);
    for (uint32_t i = 0; i < 256; ++i) {
        check(write(pair[0], &i, sizeof(i)) == sizeof(i), "request");
        events[0] = {pair[0], POLLIN, 0};
        check(poll(events, 1, 2000) == 1 && (events[0].revents & POLLIN), "reply notification");
        check(read(pair[0], &received, sizeof(received)) == sizeof(received) && received == i,
              "reply");
    }
    collect(child);
    close(pair[0]);

    check(!pipe(pair), "pipe creation");
    pthread_t threads[2];
    Writer writers[2] = {{pair[1], 0x5a}, {pair[1], 0xa5}};
    for (unsigned i = 0; i < 2; ++i)
        check(!pthread_create(threads + i, nullptr, writer, writers + i), "pipe writer");
    uint8_t bytes[4096];
    for (unsigned i = 0; i < 64; ++i) {
        check(read(pair[0], bytes, sizeof(bytes)) == sizeof(bytes), "atomic pipe record read");
        check(bytes[0] == 0x5a || bytes[0] == 0xa5, "pipe payload");
        for (auto byte : bytes)
            check(byte == bytes[0], "PIPE_BUF atomicity");
    }
    for (auto thread : threads)
        check(!pthread_join(thread, nullptr), "pipe join");
    close(pair[1]);
    check(!read(pair[0], bytes, sizeof(bytes)), "pipe EOF");
    close(pair[0]);

    check(!pipe2(pair, O_NONBLOCK), "nonblocking pipe");
    unsigned write_count = 0;
    while (write(pair[1], bytes, sizeof(bytes)) == sizeof(bytes))
        ++write_count;
    check(write_count == unsigned(fcntl(pair[0], F_GETPIPE_SZ)) / sizeof(bytes) && errno == EAGAIN,
          "pipe capacity");
    check(read(pair[0], bytes, 1) == 1, "make partial space");
    check(write(pair[1], bytes, 2) == -1 && errno == EAGAIN, "small nonblocking write atomicity");
    uint8_t large[4097]{};
    check(write(pair[1], large, sizeof(large)) == -1 && errno == EAGAIN,
          "partially drained page still owns its ring slot");
    check(read(pair[0], bytes, sizeof(bytes) - 1) == sizeof(bytes) - 1,
          "release a complete page slot");
    check(write(pair[1], large, sizeof(large)) == sizeof(bytes), "large nonblocking partial write");
    close(pair[0]);
    close(pair[1]);

    check(!pipe(pair), "signal pipe");

    struct sigaction action{};

    action.sa_handler = handler;
    action.sa_flags = SA_RESTART;
    check(!sigaction(SIGUSR1, &action, &old), "signal handler");
    Signal signal{gettid(), pair[1], false};
    check(!pthread_create(&threads[0], nullptr, interrupt, &signal), "poll interrupter");
    events[0] = {pair[0], POLLIN, 0};
    check(poll(events, 1, 2000) == -1 && errno == EINTR,
          "poll remains interruptible with SA_RESTART");
    check(!pthread_join(threads[0], nullptr), "poll interrupter join");
    signal.send_data = true;
    check(!pthread_create(&threads[0], nullptr, interrupt, &signal), "read interrupter");
    check(read(pair[0], &received, sizeof(received)) == sizeof(received) && received == 73,
          "read syscall restart");
    check(!pthread_join(threads[0], nullptr), "read interrupter join");
    check(!sigaction(SIGUSR1, &old, nullptr), "restore handler");
    check(poll(nullptr, 0, 1) == 0, "empty poll timeout");
    events[0] = {255, POLLIN, 0};
    check(poll(events, 1, -1) == 1 && events[0].revents == POLLNVAL, "invalid poll descriptor");
    close(pair[0]);
    close(pair[1]);

    check(!tunix_channel_pair(pair, 0), "select pair");
    fd_set reads, writes, exceptions;
    FD_ZERO(&reads);
    FD_ZERO(&writes);
    FD_ZERO(&exceptions);
    FD_SET(pair[0], &reads);
    FD_SET(pair[0], &writes);
    timeval immediate{0, 0};
    check(select(pair[0] + 1, &reads, &writes, nullptr, &immediate) == 1 &&
              !FD_ISSET(pair[0], &reads) && FD_ISSET(pair[0], &writes),
          "select writable");
    check(write(pair[1], &received, sizeof(received)) == sizeof(received), "select payload");
    FD_SET(pair[0], &reads);
    check(select(pair[0] + 1, &reads, &writes, nullptr, &immediate) == 2 &&
              FD_ISSET(pair[0], &reads) && FD_ISSET(pair[0], &writes),
          "select counts set bits");
    check(read(pair[0], &received, sizeof(received)) == sizeof(received), "select drain");
    close(pair[1]);
    FD_SET(pair[0], &reads);
    check(select(pair[0] + 1, &reads, nullptr, nullptr, &immediate) == 1 &&
              FD_ISSET(pair[0], &reads),
          "select EOF readable");
    FD_SET(pair[0], &exceptions);
    timeval brief{0, 500};
    timespec begin{}, end{};
    clock_gettime(CLOCK_MONOTONIC, &begin);
    check(select(pair[0] + 1, nullptr, nullptr, &exceptions, &brief) == 0 &&
              !FD_ISSET(pair[0], &exceptions),
          "select HUP is not exceptional data");
    clock_gettime(CLOCK_MONOTONIC, &end);
    check((end.tv_sec - begin.tv_sec) * 1000000000 + end.tv_nsec - begin.tv_nsec >= 500000,
          "select microsecond timeout");
    close(pair[0]);
    FD_SET(pair[0], &reads);
    check(select(pair[0] + 1, &reads, nullptr, nullptr, &immediate) == -1 && errno == EBADF,
          "select invalid fd");
    check(select(TU_OPEN_MAX + 1, nullptr, nullptr, nullptr, &immediate) == -1 && errno == EINVAL,
          "select descriptor bound");
    brief.tv_usec = 1000000;
    check(select(0, nullptr, nullptr, nullptr, &brief) == -1 && errno == EINVAL,
          "select timeval validation");

    check(!pipe(pair), "poll authority pipe");
    check(!tunix_fd_rights_limit(pair[0], TU_RIGHT_READ), "remove poll authority");
    events[0] = {pair[0], POLLIN, 0};
    check(poll(events, 1, 0) == -1 && errno == EPERM, "poll checks descriptor authority");
    close(pair[0]);
    close(pair[1]);

    // Termination must wake the registered queue and release the syscall's pin.
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        check(!pipe(pair), "termination pipe");
        const auto blocked = fork();
        check(blocked >= 0, "termination fork");
        if (!blocked) {
            close(pair[1]);
            if (attempt & 1) {
                pollfd waiting{pair[0], POLLIN, 0};
                poll(&waiting, 1, -1);
            } else {
                read(pair[0], &received, sizeof(received));
            }
            _exit(88);
        }
        close(pair[0]);
        timespec settle{0, 10000000};
        nanosleep(&settle, nullptr);
        check(!kill(blocked, SIGKILL), "terminate IPC waiter");
        int status;
        check(waitpid(blocked, &status, 0) == blocked && WIFSIGNALED(status) &&
                  WTERMSIG(status) == SIGKILL,
              "blocked IPC retirement");
        close(pair[1]);
    }

    check(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair), "UNIX stream pair");
    // An ordered stream read can span multiple atomic-write units.
    static uint8_t bulk[12288], received_bulk[sizeof(bulk)];
    for (unsigned i = 0; i < sizeof(bulk); ++i)
        bulk[i] = uint8_t(i ^ (i >> 8));
    check(write(pair[1], bulk, sizeof(bulk)) == sizeof(bulk) &&
              read(pair[0], received_bulk, sizeof(bulk)) == sizeof(bulk) &&
              !memcmp(bulk, received_bulk, sizeof(bulk)),
          "bulk local stream read");
    ucred peer{};
    socklen_t peer_size = sizeof(peer);
    check(!getsockopt(pair[0], SOL_SOCKET, SO_PEERCRED, &peer, &peer_size) &&
              peer_size == sizeof(peer) && peer.pid == getpid() && peer.uid == geteuid() &&
              peer.gid == getegid(),
          "authenticated socket pair creator");
    check(recv(pair[0], &received, sizeof(received), MSG_DONTWAIT) == -1 && errno == EAGAIN,
          "per-call nonblocking receive");
    check(!(fcntl(pair[0], F_GETFL) & O_NONBLOCK), "per-call flags do not mutate description");
    check(send(pair[1], &value, sizeof(value), 0) == sizeof(value), "socket send");
    check(recv(pair[0], &received, sizeof(received), MSG_PEEK) == sizeof(received) &&
              received == value,
          "socket peek");
    check(recv(pair[0], &received, sizeof(received), 0) == sizeof(received) && received == value,
          "peek retains bytes");
    const auto socket_child = fork();
    check(socket_child >= 0, "socket fork");
    if (!socket_child) {
        close(pair[0]);
        ucred inherited{};
        socklen_t size = sizeof(inherited);
        check(!getsockopt(pair[1], SOL_SOCKET, SO_PEERCRED, &inherited, &size) &&
                  inherited.pid == peer.pid,
              "peer snapshot survives fork");
        uint8_t input[2];
        check(read(pair[1], input, 1) == 1 && input[0] == 11, "stream partial receive");
        check(read(pair[1], input, 2) == 1 && input[0] == 12, "stream remainder");
        check(read(pair[1], input, 1) == 0, "stream half-close EOF");
        input[0] = 42;
        check(write(pair[1], input, 1) == 1, "reply after peer half-close");
        close(pair[1]);
        _exit(0);
    }
    close(pair[1]);
    const uint8_t request[2]{11, 12};
    check(write(pair[0], request, sizeof(request)) == sizeof(request), "stream request");
    check(!shutdown(pair[0], SHUT_WR), "stream half-close");
    uint8_t reply;
    check(read(pair[0], &reply, 1) == 1 && reply == 42, "half-close response");
    check(read(pair[0], &reply, 1) == 0, "peer stream EOF");
    collect(socket_child);
    check(send(pair[0], &reply, 1, MSG_NOSIGNAL) == -1 && errno == EPIPE,
          "per-call SIGPIPE suppression");
    check(!tunix_fd_rights_limit(pair[0], TU_RIGHT_READ), "remove socket control");
    check(shutdown(pair[0], SHUT_RDWR) == -1 && errno == EPERM, "shutdown authority");
    close(pair[0]);
    check(socketpair(99, SOCK_STREAM, 0, pair) == -1 && errno == EAFNOSUPPORT,
          "socket family validation");
    check(socketpair(AF_UNIX, 99, 0, pair) == -1 && errno == EPROTONOSUPPORT,
          "unimplemented socket kind rejection");
    check(shutdown(1, SHUT_WR) == -1 && errno == ENOTSOCK, "socket backend validation");

    check(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, pair), "packet socket pair");
    int type = 0;
    socklen_t type_size = sizeof(type);
    check(!getsockopt(pair[0], SOL_SOCKET, SO_TYPE, &type, &type_size) && type == SOCK_SEQPACKET,
          "packet socket type");
    check(send(pair[0], &value, sizeof(value), 0) == sizeof(value), "packet send");
    uint8_t prefix;
    check(recv(pair[1], &prefix, 1, MSG_PEEK | MSG_TRUNC) == sizeof(value), "packet peek length");
    check(recv(pair[1], &prefix, 1, 0) == 1, "packet short receive truncates");
    check(recv(pair[1], &prefix, 1, 0) == -1 && errno == EAGAIN, "packet suffix discarded");
    check(send(pair[0], nullptr, 0, 0) == 0, "empty packet send");
    events[0] = {pair[1], POLLIN, 0};
    check(poll(events, 1, 0) == 1 && (events[0].revents & POLLIN), "empty packet readiness");
    check(recv(pair[1], nullptr, 0, 0) == 0, "empty packet receive");
    check(poll(events, 1, 0) == 0, "empty packet consumed");
    check(write(pair[0], nullptr, 0) == 0 && poll(events, 1, 0) == 1,
          "zero-byte socket write enqueues record");
    check(recv(pair[1], &prefix, 1, 0) == 0, "read empty record");
    uint8_t record[257], output[257];
    for (unsigned round = 0; round < 140; ++round) {
        for (unsigned i = 0; i < sizeof(record); ++i)
            record[i] = uint8_t(round + i);
        check(send(pair[0], record, sizeof(record), 0) == sizeof(record), "wrapping packet send");
        check(recv(pair[1], reinterpret_cast<void*>(1), sizeof(output), 0) == -1 && errno == EFAULT,
              "packet fault retains record");
        check(recv(pair[1], output, sizeof(output), 0) == sizeof(output),
              "wrapping packet receive");
        for (unsigned i = 0; i < sizeof(record); ++i)
            check(record[i] == output[i], "wrapping packet bytes");
    }
    close(pair[0]);
    check(recv(pair[1], &prefix, 1, 0) == 0, "packet peer EOF");
    close(pair[1]);

    check(!socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0, pair), "datagram pair");
    type_size = sizeof(type);
    check(!getsockopt(pair[0], SOL_SOCKET, SO_TYPE, &type, &type_size) && type == SOCK_DGRAM,
          "datagram type");
    check(send(pair[0], large_record, sizeof(large_record), 0) == sizeof(large_record) &&
              recv(pair[1], received_record, sizeof(received_record), 0) ==
                  sizeof(received_record) &&
              !memcmp(large_record, received_record, sizeof(large_record)),
          "datagram pair carries one multi-page record");
    check(send(pair[0], nullptr, 0, 0) == 0 && recv(pair[1], nullptr, 0, 0) == 0, "empty datagram");
    check(send(pair[0], &value, sizeof(value), 0) == sizeof(value) &&
              recv(pair[1], &prefix, 1, MSG_TRUNC) == sizeof(value),
          "datagram truncation");
    close(pair[0]);
    check(recv(pair[1], &prefix, 1, 0) == -1 && errno == EAGAIN,
          "datagram peer close is not stream EOF");
    check(send(pair[1], &prefix, 1, 0) == -1 && errno == ECONNREFUSED,
          "datagram peer loss does not raise SIGPIPE");
    close(pair[1]);

    int occupied[TU_OPEN_MAX];
    unsigned occupied_count = 0;
    for (;;) {
        const int fd = open("/dev/null", O_RDONLY);
        if (fd < 0)
            break;
        check(occupied_count < TU_OPEN_MAX, "descriptor ceiling");
        occupied[occupied_count++] = fd;
    }
    check(errno == EMFILE && occupied_count, "fill descriptor table");
    close(occupied[--occupied_count]);
    pair[0] = -123;
    pair[1] = -456;
    check(pipe(pair) == -1 && errno == EMFILE && pair[0] == -123 && pair[1] == -456,
          "pair requires two free slots without partial publication");
    for (unsigned i = 0; i < occupied_count; ++i)
        close(occupied[i]);

    pipe_resize_checks();
    pipe_competition();
    pipe_account_checks();

    // Both native channels and socket pairs used the same fixed pool.
    // Repeat above its old system ceiling, then exercise both directions.
    for (unsigned round = 0; round < 2; ++round) {
        int peers[224][2];
        for (unsigned i = 0; i < sizeof(peers) / sizeof(*peers); ++i) {
            const auto result = i % 2
                                    ? socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, peers[i])
                                    : tunix_channel_pair(peers[i], O_NONBLOCK);
            check(!result, "copied pair admission follows available resources");
        }
        for (unsigned i = 0; i < sizeof(peers) / sizeof(*peers); ++i) {
            auto& descriptors = peers[i];
            for (unsigned direction = 0; direction < 2; ++direction) {
                const unsigned data = i + direction + round;
                unsigned result = 0;
                check(write(descriptors[direction], &data, sizeof(data)) == sizeof(data) &&
                          read(descriptors[1 - direction], &result, sizeof(result)) ==
                              sizeof(result) &&
                          result == data,
                      "on-demand copied pair backing in both directions");
            }
        }
        for (auto& descriptors : peers) {
            close(descriptors[0]);
            close(descriptors[1]);
        }
    }
    const char message[] = "userspace: channels/pipes/poll passed\n";
    write(1, message, sizeof(message) - 1);
}
#endif
