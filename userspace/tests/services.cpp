// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/ipc.h>
#include <tunix/capability.h>
#include <tunix/sysctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#if TUNIX_SELF_TESTS
namespace {
void check(bool ok, const char* text) {
    if (!ok) {
        write(2, "service: FAILED ", 16);
        write(2, text, strlen(text));
        write(2, "\n", 1);
        _exit(90);
    }
}

void discovery_growth() {
    int scopes[80];
    for (auto& fd : scopes) {
        fd = tunix_service_scope(O_CLOEXEC);
        check(fd >= 0, "scope beyond former count limits");
    }
    const int scope = scopes[0];

    int listeners[96];
    for (unsigned i = 0; i < sizeof(listeners) / sizeof(*listeners); ++i) {
        char name[16];
        snprintf(name, sizeof(name), "endpoint-%u", i);
        listeners[i] = tunix_service_listen(scope, name, SOCK_SEQPACKET, 1);
        check(listeners[i] >= 0, "listener beyond former count limits");
    }
    const int last = tunix_service_connect(scope, "endpoint-95", SOCK_NONBLOCK);
    const int peer = tunix_service_accept(listeners[95], 0);
    check(last >= 0 && peer >= 0, "lookup high-index listener");
    close(peer);
    close(last);

    // Use the Linux single-component name limit and exercise removal and reuse.
    char name[257];
    memset(name, 'x', sizeof(name));
    name[256] = 0;
    check(tunix_service_listen(scope, name, SOCK_SEQPACKET, 1) == -1 && errno == ENAMETOOLONG,
          "oversized service name refused");
    name[255] = 0;

    tunix_sysctl_request limit{};
    limit.version = TUNIX_SYSCTL_VERSION;
    limit.bytes = sizeof(limit);
    limit.operation = TU_SYSCTL_READ;
    strcpy(limit.name, "net.core.somaxconn");
    check(!tunix_sysctl(&limit) && limit.value == 4096, "read Linux backlog default");
    const auto saved = limit.value;
    constexpr unsigned backlog = 48;
    limit.operation = TU_SYSCTL_WRITE;
    limit.flags = 0;
    limit.value = backlog;
    check(!tunix_sysctl(&limit), "set backlog ceiling");
    const int listener =
        tunix_service_listen(scope, name, SOCK_SEQPACKET | SOCK_NONBLOCK, backlog + 1);
    check(listener >= 0, "post large FIFO under long service name");
    limit.flags = 0;
    limit.value = saved;
    check(!tunix_sysctl(&limit), "restore backlog ceiling");
    int queued[backlog];
    for (unsigned i = 0; i < backlog; ++i) {
        queued[i] = tunix_service_connect(scope, name, SOCK_NONBLOCK);
        const uint8_t byte = uint8_t(i);
        check(queued[i] >= 0 && send(queued[i], &byte, 1, 0) == 1, "queue service peer");
    }
    check(tunix_service_connect(scope, name, SOCK_NONBLOCK) == -1 && errno == EAGAIN,
          "full listener follows captured backlog limit");
    rlimit saved_files;
    check(!getrlimit(RLIMIT_NOFILE, &saved_files), "get descriptors for failed accept test");
    const rlimit no_new_files{0, saved_files.rlim_max};
    check(!setrlimit(RLIMIT_NOFILE, &no_new_files), "refuse new descriptors during accept");
    check(tunix_service_accept(listener, SOCK_NONBLOCK) == -1 && errno == EMFILE,
          "accept without a descriptor leaves the head queued");
    check(!setrlimit(RLIMIT_NOFILE, &saved_files), "restore descriptor limit");
    for (unsigned i = 0; i < backlog / 2; ++i) {
        const int accepted = tunix_service_accept(listener, SOCK_NONBLOCK);
        uint8_t byte;
        check(accepted >= 0 && recv(accepted, &byte, 1, 0) == 1 && byte == i,
              "large listener preserves arrival order");
        close(accepted);
        close(queued[i]);
    }
    close(listener);
    for (unsigned i = backlog / 2; i < backlog; ++i) {
        uint8_t byte;
        check(recv(queued[i], &byte, 1, 0) == 0, "close retires large pending queue");
        close(queued[i]);
    }
    const int reused = tunix_service_listen(scope, name, SOCK_SEQPACKET, 1);
    check(reused >= 0, "reuse long name");
    close(reused);
    for (auto fd : listeners)
        close(fd);
    for (auto fd : scopes)
        close(fd);
}

struct Request {
    uint32_t version, generation, id, value;
};

struct Server {
    int listener;
    unsigned generation;
    pid_t client;
};

void* serve(void* pointer) {
    auto& server = *static_cast<Server*>(pointer);
    const int connection = tunix_service_accept(server.listener, SOCK_CLOEXEC);
    check(connection >= 0, "worker accept");
    ucred peer{};
    socklen_t size = sizeof(peer);
    check(!getsockopt(connection, SOL_SOCKET, SO_PEERCRED, &peer, &size) &&
              peer.pid == server.client,
          "authenticate connecting process");
    for (;;) {
        Request request;
        const auto bytes = recv(connection, &request, sizeof(request), 0);
        if (!bytes)
            break;
        check(bytes == sizeof(request) && request.version == 1 &&
                  request.generation == server.generation,
              "version and generation");
        request.value = request.id == 999 ? 0 : request.value + 1;
        check(send(connection, &request, sizeof(request), MSG_NOSIGNAL) == sizeof(request),
              "service reply");
        if (request.id == 999)
            for (;;)
                pause(); // Accepted request deliberately remains incomplete at crash.
    }
    close(connection);
    return nullptr;
}

pid_t start_server(int scope, unsigned generation) {
    int ready[2];
    check(!pipe(ready), "server readiness pipe");
    const pid_t client = getpid();
    const pid_t child = fork();
    check(child >= 0, "server fork");
    if (!child) {
        close(ready[0]);
        const int listener = tunix_service_listen(scope, "echo", SOCK_SEQPACKET | SOCK_CLOEXEC, 8);
        check(listener >= 0, "publish service");
        close(scope);
        check(!tunix_device_rights_limit(0) && !tunix_cap_enter(), "confine server");
        Server server{listener, generation, client};
        pthread_t workers[4];
        for (auto& worker : workers)
            check(!pthread_create(&worker, nullptr, serve, &server), "server worker");
        const char byte = 1;
        check(write(ready[1], &byte, 1) == 1, "publish readiness");
        close(ready[1]);
        for (auto worker : workers)
            check(!pthread_join(worker, nullptr), "server join");
        close(listener);
        _exit(0);
    }
    close(ready[1]);
    char byte;
    check(read(ready[0], &byte, 1) == 1 && byte == 1, "server ready");
    close(ready[0]);
    return child;
}

struct Client {
    int scope, connection = -1;
    pid_t server;
    unsigned generation, index;
};

void* client(void* pointer) {
    auto& client = *static_cast<Client*>(pointer);
    client.connection = tunix_service_connect(client.scope, "echo", SOCK_CLOEXEC);
    check(client.connection >= 0, "service connect");
    ucred peer{};
    socklen_t size = sizeof(peer);
    check(!getsockopt(client.connection, SOL_SOCKET, SO_PEERCRED, &peer, &size) &&
              peer.pid == client.server,
          "authenticate listener creator");
    for (unsigned i = 0; i < 16; ++i) {
        Request request{1, client.generation, client.index * 16 + i, i};
        check(send(client.connection, &request, sizeof(request), MSG_NOSIGNAL) == sizeof(request),
              "request send");
        Request response;
        check(recv(client.connection, &response, sizeof(response), 0) == sizeof(response) &&
                  response.version == 1 && response.generation == request.generation &&
                  response.id == request.id && response.value == request.value + 1,
              "correlated service response");
    }
    return nullptr;
}

void crash(pid_t server) {
    check(!kill(server, SIGKILL), "crash server");
    int status;
    check(waitpid(server, &status, 0) == server && WIFSIGNALED(status) &&
              WTERMSIG(status) == SIGKILL,
          "server retirement");
}
}

extern "C" void service_tests() {
    const int scope = tunix_service_scope(O_CLOEXEC);
    const int other = tunix_service_scope(0);
    check(scope >= 0 && other >= 0, "isolated scopes");
    const int listener = tunix_service_listen(scope, "bounded", SOCK_SEQPACKET | SOCK_NONBLOCK, 1);
    check(listener >= 0, "bounded listener");
    check(tunix_service_listen(scope, "bounded", SOCK_SEQPACKET, 1) == -1 && errno == EADDRINUSE,
          "duplicate name");
    check(tunix_service_connect(other, "bounded", 0) == -1 && errno == ENOENT, "scope isolation");
    check(tunix_service_accept(listener, 0) == -1 && errno == EAGAIN, "empty nonblocking accept");
    int connection = tunix_service_connect(scope, "bounded", 0);
    check(connection >= 0, "first pending connection");
    check(tunix_service_connect(scope, "bounded", SOCK_NONBLOCK) == -1 && errno == EAGAIN,
          "backlog bound");
    pollfd event{listener, POLLIN, 0};
    check(poll(&event, 1, 0) == 1 && (event.revents & POLLIN), "listener readiness");
    const int accepted = tunix_service_accept(listener, SOCK_NONBLOCK | SOCK_CLOEXEC);
    check(accepted >= 0 && fcntl(accepted, F_GETFD) == FD_CLOEXEC &&
              (fcntl(accepted, F_GETFL) & O_NONBLOCK),
          "accepted descriptor flags");
    close(connection);
    close(accepted);
    connection = tunix_service_connect(scope, "bounded", 0);
    check(connection >= 0, "backlog reclaimed");
    close(listener);
    uint8_t byte;
    check(recv(connection, &byte, 1, 0) == 0, "listener close retires pending connections");
    close(connection);
    check(tunix_service_connect(scope, "bounded", 0) == -1 && errno == ENOENT,
          "close removes name");
    const int limited = dup(scope);
    check(limited >= 0 && !tunix_fd_rights_limit(limited, TU_RIGHT_LOOKUP), "connect-only scope");
    check(tunix_service_listen(limited, "forbidden", SOCK_STREAM, 1) == -1 && errno == EPERM,
          "publishing needs write authority");
    close(limited);
    close(other);

    const pid_t server = start_server(scope, 1);
    Client clients[4];
    pthread_t workers[4];
    for (unsigned i = 0; i < 4; ++i) {
        clients[i] = {scope, -1, server, 1, i};
        check(!pthread_create(&workers[i], nullptr, client, &clients[i]), "client worker");
    }
    for (auto worker : workers)
        check(!pthread_join(worker, nullptr), "client join");
    Request pending{1, 1, 999, 7};
    check(send(clients[0].connection, &pending, sizeof(pending), 0) == sizeof(pending) &&
              recv(clients[0].connection, &pending, sizeof(pending), 0) == sizeof(pending) &&
              pending.value == 0,
          "request accepted before crash");
    crash(server);
    for (auto& connection : clients) {
        check(recv(connection.connection, &byte, 1, 0) == 0, "crash reports peer death");
        close(connection.connection);
    }
    check(tunix_service_connect(scope, "echo", 0) == -1 && errno == ENOENT,
          "dead service removed from scope");
    const pid_t replacement = start_server(scope, 2);
    Client resumed{scope, -1, replacement, 2, 0};
    client(&resumed);
    crash(replacement); // Also wakes three workers blocked in accept.
    check(recv(resumed.connection, &byte, 1, 0) == 0, "replacement retirement");
    close(resumed.connection);
    close(scope);
    discovery_growth();
    const char done[] = "userspace: scoped services/recovery passed\n";
    write(1, done, sizeof(done) - 1);
}
#endif
