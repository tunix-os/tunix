// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/epoll.h>

static volatile sig_atomic_t tcp_pipe_signals;

/** Keep peers connected without accepting until past the former 32-child cap. */
static void tcp_backlog_live() {
    constexpr unsigned depth = 80;
    const int listener = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t size = sizeof(local);
    check(listener >= 0 && !bind(listener, reinterpret_cast<sockaddr*>(&local), size) &&
              !listen(listener, depth) &&
              !getsockname(listener, reinterpret_cast<sockaddr*>(&local), &size),
          "TCP large backlog listener");
    int clients[depth];
    in_port_t ports[depth];
    for (unsigned i = 0; i < depth; ++i) {
        const int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        check(fd >= 0 && (connect(fd, reinterpret_cast<sockaddr*>(&local), size) == 0 ||
                          errno == EINPROGRESS),
              "TCP enqueue large backlog peer");
        pollfd event{fd, POLLOUT, 0};
        int error = -1;
        socklen_t bytes = sizeof(error);
        sockaddr_in address{};
        socklen_t address_bytes = sizeof(address);
        check(poll(&event, 1, 5000) == 1 && (event.revents & POLLOUT) &&
                  !getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &bytes) && !error &&
                  !getsockname(fd, reinterpret_cast<sockaddr*>(&address), &address_bytes) &&
                  address.sin_port,
              "TCP queued peer connected");
        clients[i] = fd;
        ports[i] = address.sin_port;
    }
    for (unsigned remaining = depth; remaining; --remaining) {
        pollfd event{listener, POLLIN, 0};
        sockaddr_in peer{};
        socklen_t bytes = sizeof(peer);
        check(poll(&event, 1, 5000) == 1 && (event.revents & POLLIN), "TCP queued peer ready");
        const int fd = accept(listener, reinterpret_cast<sockaddr*>(&peer), &bytes);
        check(fd >= 0 && peer.sin_port, "TCP accept large backlog peer");
        unsigned i = 0;
        while (i < depth && ports[i] != peer.sin_port)
            ++i;
        check(i < depth, "TCP queued peer accepted exactly once");
        ports[i] = 0;
        close(fd);
        close(clients[i]);
    }
    close(listener);
    puts("network TCP: 80 queued loopback connections passed");
}

/** Public syscall/libc TCP qualification in the isolated two-owner NIC fixture. */
static void tcp_live(unsigned interfaces) {
    const int listener = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_TCP);
    const int client = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    check(listener >= 0 && client >= 0, "TCP socket descriptions");
    int receive_target = 98304;
    check(!setsockopt(listener, SOL_SOCKET, SO_RCVBUF, &receive_target, sizeof(receive_target)),
          "TCP listener receive target");
    int enabled = 1;
    check(!setsockopt(listener, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled)) &&
              !setsockopt(listener, SOL_SOCKET, SO_KEEPALIVE, &enabled, sizeof(enabled)),
          "TCP listener option inheritance");
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    check(!bind(listener, reinterpret_cast<sockaddr*>(&local), sizeof(local)) &&
              !listen(listener, 8),
          "TCP bind and listen");
    socklen_t size = sizeof(local);
    check(!getsockname(listener, reinterpret_cast<sockaddr*>(&local), &size), "TCP local address");
    check(accept(listener, nullptr, nullptr) == -1 && errno == EAGAIN,
          "TCP empty nonblocking accept");
    check(connect(client, reinterpret_cast<sockaddr*>(&local), sizeof(local)) == -1 &&
              errno == EINPROGRESS,
          "TCP asynchronous connect");
    pollfd connected{client, POLLOUT, 0};
    check(poll(&connected, 1, 5000) == 1 && (connected.revents & POLLOUT), "TCP connect readiness");
    int error = -1;
    size = sizeof(error);
    check(!getsockopt(client, SOL_SOCKET, SO_ERROR, &error, &size) && !error,
          "TCP connect SO_ERROR");
    pollfd incoming{listener, POLLIN, 0};
    check(poll(&incoming, 1, 5000) == 1 && (incoming.revents & POLLIN), "TCP accept readiness");
    auto* bad = mmap(nullptr, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(bad != MAP_FAILED, "TCP failed copy fixture");
    sockaddr_in peer{};
    size = sizeof(peer);
    check(accept(listener, static_cast<sockaddr*>(bad), &size) == -1 && errno == EFAULT,
          "TCP failed accept copy cancels offer");
    int aliases[TU_OPEN_MAX];
    unsigned alias_count = 0;
    while (alias_count < TU_OPEN_MAX) {
        const int alias = dup(listener);
        if (alias < 0) {
            check(errno == EMFILE, "TCP FD table pressure");
            break;
        }
        aliases[alias_count++] = alias;
    }
    check(alias_count && alias_count < TU_OPEN_MAX, "TCP FD capacity reached");
    check(accept(listener, nullptr, nullptr) == -1 && errno == EMFILE,
          "TCP accept FD publication failure cancels offer");
    for (unsigned i = 0; i < alias_count; ++i)
        close(aliases[i]);
    const int accepted =
        accept4(listener, reinterpret_cast<sockaddr*>(&peer), &size, SOCK_CLOEXEC | SOCK_NONBLOCK);
    check(accepted >= 0 && peer.sin_family == AF_INET &&
              peer.sin_addr.s_addr == htonl(INADDR_LOOPBACK),
          "TCP accept and peer address");
    check(fcntl(accepted, F_GETFD) & FD_CLOEXEC, "TCP accept4 cloexec");
    close(listener); // Accepted child retains its tuple and connection.
    int type = 0;
    size = sizeof(type);
    check(!getsockopt(accepted, SOL_SOCKET, SO_TYPE, &type, &size) && type == SOCK_STREAM,
          "TCP socket type");
    int option = 0;
    size = sizeof(option);
    check(!getsockopt(accepted, IPPROTO_TCP, TCP_NODELAY, &option, &size) && option == 1 &&
              !getsockopt(accepted, SOL_SOCKET, SO_KEEPALIVE, &option, &size) && option == 1,
          "TCP accepted options");
    int receive_actual = 0;
    size = sizeof(receive_actual);
    check(!getsockopt(accepted, SOL_SOCKET, SO_RCVBUF, &receive_actual, &size) &&
              receive_actual == receive_target,
          "TCP inherited explicit receive target");
    char bytes[32]{};
    // A reactor drains the readable side to EAGAIN before it writes. Replaying
    // the unrelated writable edge on that read can keep the drain loop alive.
    const int set = epoll_create1(EPOLL_CLOEXEC);
    epoll_event watch{}, ready{};
    watch.events = EPOLLIN | EPOLLRDHUP | EPOLLOUT | EPOLLET;
    check(set >= 0 && !epoll_ctl(set, EPOLL_CTL_ADD, accepted, &watch) &&
              epoll_wait(set, &ready, 1, 5000) == 1 && ready.events == EPOLLOUT &&
              recv(accepted, bytes, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN &&
              !epoll_wait(set, &ready, 1, 0),
          "TCP EAGAIN leaves unrelated edge drained");
    auto* direct_control = network_enroll(client);
    auto* direct_response =
        reinterpret_cast<const network::direct::Response*>(direct_control->response_address);
    const auto direct_sequence = direct_response->sequence;
    check(send(client, "hello", 5, MSG_NOSIGNAL) == 5, "TCP stream write");
    check(direct_control->protocol == 1 && direct_response->sequence > direct_sequence,
          "TCP libc uses shared socket binding");
    pollfd data{accepted, POLLIN, 0};
    check(poll(&data, 1, 5000) == 1 && (data.revents & POLLIN), "TCP data readiness");
    check(epoll_wait(set, &ready, 1, 5000) == 1 && (ready.events & EPOLLIN) && !close(set),
          "TCP data rearms the readable edge");
    check(recv(accepted, bad, 5, 0) == -1 && errno == EFAULT,
          "TCP failed receive copy cancels offer");
    check(recv(accepted, bytes, 2, MSG_PEEK) == 2 && !memcmp(bytes, "he", 2), "TCP receive peek");
    check(recv(accepted, bytes, 5, 0) == 5 && !memcmp(bytes, "hello", 5),
          "TCP cancelled bytes retained");
    check(recv(accepted, bytes, 0, 0) == 0, "TCP zero read does not wait");
    // Fill the peer's receive window and our retained send buffer without
    // reading. Backpressure must preserve accepted bytes and recover on reads.
    unsigned char pressure[9000];
    memset(pressure, 0x5a, sizeof(pressure));
    size_t pressure_sent = 0;
    bool full = false;
    for (unsigned attempt = 0; attempt < 40; ++attempt) {
        const auto requested = attempt ? sizeof(pressure) : network::direct::capacity;
        const auto sequence = direct_response->sequence;
        const auto n = send(client, pressure, requested, MSG_NOSIGNAL);
        if (!attempt)
            check(n == network::direct::capacity && direct_response->completed == 4,
                  "TCP four-chunk batch completes without per-chunk kernel calls");
        if (attempt == 1)
            check(n == long(requested) && direct_response->sequence == sequence + 1 &&
                      !direct_response->completed,
                  "TCP bulk window accepts a single validated prefix");
        if (n < 0) {
            check(errno == EAGAIN, "TCP bounded send backpressure");
            full = true;
            break;
        }
        check(n > 0 && size_t(n) <= requested, "TCP bounded partial stream write");
        pressure_sent += n;
    }
    check(full && pressure_sent >= 32768, "TCP retained send window filled");
    auto* reader = network_enroll(accepted);
    tunix_service_binding window{
        1, sizeof(window), TU_INTERFACE_NETWORK, 0, -1, 0, reader->identity, 0, sizeof(pressure),
        0};
    check(!tunix_service_binding_control(TU_BINDING_RECEIVE_WINDOW, &window) &&
              reader->receive_data,
          "TCP receive window funded for enrolled reader");
    auto* cursor = reinterpret_cast<const network::receive::Cursor*>(reader->receive_cursor);
    const auto start = clock();
    while (__atomic_load_n(&cursor->position, __ATOMIC_ACQUIRE) == network::receive::closed &&
           clock() - start < CLOCKS_PER_SEC)
        sched_yield();
    const auto pos = __atomic_load_n(&cursor->position, __ATOMIC_ACQUIRE);
    check(pos != network::receive::closed && recv(accepted, bad, 1, 0) == -1 && errno == EFAULT &&
              recv(accepted, pressure, 1, MSG_PEEK) == 1 && pressure[0] == 0x5a &&
              __atomic_load_n(&cursor->position, __ATOMIC_ACQUIRE) == pos &&
              recv(accepted, pressure, 1, 0) == 1 &&
              __atomic_load_n(&cursor->position, __ATOMIC_ACQUIRE) == pos + 1,
          "TCP local read cursor commits after copy, keeps peek and faults unconsumed");
    const auto competing = fork();
    check(competing >= 0, "TCP window fork");
    if (!competing) {
        // A child can read the inherited descriptor, but its copies of the
        // parent's mappings are inert. Its read must pass the owning cursor.
        const bool inert = !reader->open && !cursor->position;
        const auto n = recv(accepted, pressure, 1, 0);
        _exit(inert && n == 1 && pressure[0] == 0x5a ? 0 : 1);
    }
    int competing_status = 0;
    check(waitpid(competing, &competing_status, 0) == competing && WIFEXITED(competing_status) &&
              !WEXITSTATUS(competing_status),
          "TCP competing fork reader reconciles committed prefix");
    size_t pressure_read = 2;
    while (pressure_read < pressure_sent) {
        check(poll(&data, 1, 5000) == 1, "TCP window reopening progress");
        const auto n = recv(accepted, pressure, sizeof(pressure), 0);
        check(n > 0, "TCP pressure receive");
        for (long i = 0; i < n; ++i)
            check(pressure[i] == 0x5a, "TCP pressure bytes preserved");
        pressure_read += n;
    }
    check(pressure_read == pressure_sent, "TCP accepted byte accounting");
    check(!shutdown(client, SHUT_WR), "TCP outgoing half-close");
    check(send(client, "x", 1, MSG_NOSIGNAL) == -1 && errno == EPIPE, "TCP write after half-close");
    struct sigaction action{}, old_action{};
    action.sa_handler = [](int) { tcp_pipe_signals = tcp_pipe_signals + 1; };
    sigemptyset(&action.sa_mask);
    tcp_pipe_signals = 0;
    check(!sigaction(SIGPIPE, &action, &old_action), "TCP SIGPIPE handler");
    check(send(client, "x", 1, 0) == -1 && errno == EPIPE && tcp_pipe_signals == 1,
          "TCP syscall delivers SIGPIPE");
    check(!sigaction(SIGPIPE, &old_action, nullptr), "TCP restore SIGPIPE handler");
    data.events |= POLLRDHUP;
    check(poll(&data, 1, 5000) == 1 && (data.revents & POLLRDHUP) && !(data.revents & POLLHUP) &&
              recv(accepted, bytes, 1, 0) == 0,
          "TCP peer FIN leaves reverse stream open");
    msghdr eof_message{};
    eof_message.msg_flags = MSG_TRUNC;
    check(recvmsg(accepted, &eof_message, 0) == 0 && !eof_message.msg_flags,
          "TCP EOF receive metadata");
    check(send(accepted, "reply", 5, MSG_NOSIGNAL) == 5, "TCP response after peer half-close");
    data = {client, POLLIN, 0};
    check(poll(&data, 1, 5000) == 1 && recv(client, bytes, 5, 0) == 5 && !memcmp(bytes, "reply", 5),
          "TCP half-close keeps reverse stream");
    check(!shutdown(accepted, SHUT_WR), "TCP second half-close");
    check(poll(&data, 1, 5000) == 1 && recv(client, bytes, 1, 0) == 0, "TCP final EOF");
    close(accepted);
    close(client);
    munmap(bad, 4096);

    const int refused = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    check(refused >= 0, "TCP refused fixture socket");
    local.sin_port = htons(39999);
    check(connect(refused, reinterpret_cast<sockaddr*>(&local), sizeof(local)) == -1 &&
              errno == EINPROGRESS,
          "TCP refused asynchronous attempt");
    connected = {refused, POLLOUT, 0};
    check(poll(&connected, 1, 5000) == 1, "TCP refused wake");
    size = sizeof(error);
    check(getsockopt(refused, SOL_SOCKET, SO_ERROR, nullptr, &size) == -1 && errno == EFAULT,
          "TCP failed SO_ERROR copy preserves error");
    check(!getsockopt(refused, SOL_SOCKET, SO_ERROR, &error, &size) && error == ECONNREFUSED,
          "TCP refused SO_ERROR");
    check(!getsockopt(refused, SOL_SOCKET, SO_ERROR, &error, &size) && !error,
          "TCP SO_ERROR consumed once");
    close(refused);

    struct BlockedAccept {
        int fd, error;
        bool entered;
    } blocked{};

    blocked.fd = socket(AF_INET, SOCK_STREAM, 0);
    check(blocked.fd >= 0 && !listen(blocked.fd, 1), "TCP blocking close fixture");
    pthread_t waiter;
    check(!pthread_create(
              &waiter, nullptr,
              [](void* pointer) -> void* {
                  auto& state = *static_cast<BlockedAccept*>(pointer);
                  __atomic_store_n(&state.entered, true, __ATOMIC_RELEASE);
                  const int result = accept(state.fd, nullptr, nullptr);
                  state.error = result < 0 ? errno : 0;
                  if (result >= 0)
                      close(result);
                  return nullptr;
              },
              &blocked),
          "TCP accept waiter");
    while (!__atomic_load_n(&blocked.entered, __ATOMIC_ACQUIRE)) {
        const timespec pause{0, 1000000};
        nanosleep(&pause, nullptr);
    }
    const timespec settle{0, 50000000};
    nanosleep(&settle, nullptr);
    close(blocked.fd);
    check(!pthread_join(waiter, nullptr) && blocked.error == EIO,
          "TCP last descriptor close releases blocked accept pin");
    tcp_backlog_live();
    for (unsigned i = 0; i < interfaces; ++i) {
        const int wire = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        check(wire >= 0, "TCP wire socket");
        timeval timeout{10, 0};
        check(!setsockopt(wire, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) &&
                  !setsockopt(wire, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)),
              "TCP wire deadlines");
        sockaddr_in target{};
        target.sin_family = AF_INET;
        target.sin_addr.s_addr = htonl(0x0a000b02 + i * 256);
        target.sin_port = htons(9001);
        check(!connect(wire, reinterpret_cast<sockaddr*>(&target), sizeof(target)),
              "TCP wire connect after lost SYN");
        unsigned char payload[6000], reply[6000];
        for (unsigned j = 0; j < sizeof(payload); ++j)
            payload[j] = j % 251;
        size_t sent = 0;
        while (sent < sizeof(payload)) {
            const auto n = send(wire, payload + sent, sizeof(payload) - sent, MSG_NOSIGNAL);
            check(n > 0, "TCP wire send progress");
            sent += n;
        }
        check(!shutdown(wire, SHUT_WR), "TCP wire FIN queued after data");
        size_t received = 0;
        while (received < sizeof(reply)) {
            const auto n = recv(wire, reply + received, sizeof(reply) - received, 0);
            check(n > 0, "TCP wire receive after loss/reorder");
            received += n;
        }
        check(!memcmp(payload, reply, sizeof(payload)) && recv(wire, bytes, 1, 0) == 0,
              "TCP wire wrapping reordered stream and FIN");
        close(wire);
    }
    puts("network TCP: live stream, transactional accept/read, half-close and refusal passed");
}
