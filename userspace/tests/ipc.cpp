#include <pthread.h>
#include <poll.h>
#include <sys/uio.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <tunix/ipc.h>
#include <tunix/capability.h>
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
    unsigned messages = 0;
    while (write(pair[1], &value, sizeof(value)) == sizeof(value))
        ++messages;
    check(messages == 64 && errno == EAGAIN, "bounded message quota/backpressure");
    close(pair[1]);
    events[0].events = POLLIN;
    check(poll(events, 1, 1000) == 1 &&
              (events[0].revents & (POLLIN | POLLHUP)) == (POLLIN | POLLHUP),
          "queued data plus peer hangup");
    for (unsigned i = 0; i < messages; ++i)
        check(read(pair[0], &received, sizeof(received)) == sizeof(received), "drain closed peer");
    check(!read(pair[0], &received, sizeof(received)), "channel EOF");

    struct sigaction ignored {
    }, old;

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
    check(write_count == 4 && errno == EAGAIN, "pipe capacity");
    check(read(pair[0], bytes, 1) == 1, "make partial space");
    check(write(pair[1], bytes, 2) == -1 && errno == EAGAIN, "small nonblocking write atomicity");
    uint8_t large[4097]{};
    check(write(pair[1], large, sizeof(large)) == 1, "large nonblocking partial write");
    close(pair[0]);
    close(pair[1]);

    check(!pipe(pair), "signal pipe");

    struct sigaction action {};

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
    // Repeated complete object-quota admission below detects leaked endpoints.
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
    for (unsigned i = 0; i < sizeof(bulk); ++i) bulk[i] = uint8_t(i ^ (i >> 8));
    check(write(pair[1], bulk, sizeof(bulk)) == sizeof(bulk) &&
              read(pair[0], received_bulk, sizeof(bulk)) == sizeof(bulk) &&
              !memcmp(bulk, received_bulk, sizeof(bulk)), "bulk local stream read");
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

    int quota[16][2];
    for (auto& descriptors : quota)
        check(!tunix_channel_pair(descriptors, 0), "quota admission");
    check(tunix_channel_pair(pair, 0) == -1 && errno == ENFILE, "per-user object quota");
    int pipeline[32][2];
    for (auto& descriptors : pipeline)
        check(!pipe(descriptors), "parallel pipelines while channel quota is full");
    for (auto& descriptors : pipeline) {
        close(descriptors[0]);
        close(descriptors[1]);
    }
    for (auto& descriptors : quota) {
        close(descriptors[0]);
        close(descriptors[1]);
    }
    check(!tunix_channel_pair(pair, 0), "quota reclamation");
    close(pair[0]);
    close(pair[1]);
    const char message[] = "userspace: channels/pipes/poll passed\n";
    write(1, message, sizeof(message) - 1);
}
#endif
