// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/network_direct.hpp>
#include <sched.h>
#include <sys/resource.h>
#include <time.h>

static tunix_service_control_page* network_enroll(int fd) {
    tunix_service_binding request{1, sizeof(request), TU_INTERFACE_NETWORK, 0, fd, 0, 0, 0, 0, 0};
    check(!tunix_service_binding_control(TU_BINDING_ENROLL, &request), "network direct enroll");
    return reinterpret_cast<tunix_service_control_page*>(request.control);
}

static void network_wait(tunix_service_control_page* c, uint32_t sequence) {
    tunix_service_binding request{
        1, sizeof(request), TU_INTERFACE_NETWORK, 0, -1, 0, c->identity, 0, sequence, 0};
    const auto waited = tunix_service_binding_control(TU_BINDING_WAIT, &request);
    if (waited) {
        const auto* response =
            reinterpret_cast<const network::direct::Response*>(c->response_address);
        dprintf(
            2,
            "network direct: wait failed member=%llu open=%u expected=%u response=%u member-reply=%llu\n",
            (unsigned long long)c->identity, c->open, sequence, response->sequence,
            (unsigned long long)response->identity);
    }
    check(!waited, "network direct completion");
}

static void network_group_fixture() {
    constexpr unsigned count = 40;
    int sockets[count];
    tunix_service_control_page* controls[count];
    const int receiver = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t length = sizeof(address);
    check(receiver >= 0 && !bind(receiver, reinterpret_cast<sockaddr*>(&address), length) &&
              !getsockname(receiver, reinterpret_cast<sockaddr*>(&address), &length),
          "group receiver");
    // Old libc must fall back before mapping or publishing the retired layout.
    tunix_service_binding legacy{
        1, sizeof(legacy), TU_INTERFACE_NETWORK_V1, 0, receiver, 0, 0, 0, 0, 0};
    errno = 0;
    check(tunix_service_binding_control(TU_BINDING_ENROLL, &legacy) == -1 && errno == ENOTSUP &&
              !legacy.identity && !legacy.control,
          "legacy network wire refused before publication");
    unsigned lanes = 0;
    for (unsigned i = 0; i < count; ++i) {
        sockets[i] = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
        check(sockets[i] >= 0 &&
                  !connect(sockets[i], reinterpret_cast<sockaddr*>(&address), length),
              "group socket");
        controls[i] = network_enroll(sockets[i]);
        bool shared = false;
        for (unsigned j = 0; j < i; ++j) {
            check(controls[i] != controls[j] && controls[i]->identity != controls[j]->identity,
                  "distinct group membership controls");
            if (controls[i]->request_address == controls[j]->request_address) {
                check(controls[i]->response_address == controls[j]->response_address,
                      "matching owner lane");
                shared = true;
            }
        }
        lanes += !shared;
    }
    check(lanes == TUNIX_NETWORK_OWNERS, "one direct lane per logical owner");
    // TLS clients toggle nonblocking mode on a shared description around reads.
    const int watched = sockets[0];
    uint64_t rights = 0;
    check(dup2(watched, watched) == watched && close(-1) == -1 && errno == EBADF &&
              dup2(-1, watched) == -1 && errno == EBADF && !tunix_fd_rights_get(watched, &rights) &&
              !tunix_fd_rights_limit(watched, rights) && controls[0]->open &&
              network_enroll(watched) == controls[0],
          "descriptor probes preserve the original direct membership");
    const int alias = dup(sockets[0]);
    check(alias >= 0, "duplicate socket for flags");
    for (unsigned i = 0; i < 4; ++i) {
        const unsigned flags = i & 1 ? O_NONBLOCK : 0;
        check(!fcntl(alias, F_SETFL, flags) && controls[0]->open &&
                  (__atomic_load_n(&controls[0]->flags, __ATOMIC_ACQUIRE) & O_NONBLOCK) == flags,
              "socket status change preserves enrolled binding");
    }
    close(alias);
    for (unsigned i = 0; i < count; ++i) {
        const char payload[2]{char(i), 'g'};
        char received[2]{};
        auto* response =
            reinterpret_cast<const network::direct::Response*>(controls[i]->response_address);
        const auto before = response->sequence;
        pollfd ready{receiver, POLLIN, 0};
        check(send(sockets[i], payload, 2, 0) == 2 && response->sequence > before &&
                  response->identity == controls[i]->identity && poll(&ready, 1, 5000) == 1 &&
                  recv(receiver, received, sizeof(received), 0) == 2 &&
                  !memcmp(received, payload, 2),
              "multiplexed direct payload identity");
    }
    // More than the old retained-region ceiling: individual retirement burns a
    // control record, not three mappings, while sibling memberships stay live.
    auto* stale = controls[0];
    for (unsigned i = 0; i < 48; ++i) {
        auto* old = controls[0];
        tunix_service_binding release{
            1, sizeof(release), TU_INTERFACE_NETWORK, 0, -1, 0, old->identity, 0, 0, 0};
        check(!tunix_service_binding_control(TU_BINDING_RELEASE, &release) && !old->open &&
                  controls[1]->open,
              "individual group revocation");
        controls[0] = network_enroll(sockets[0]);
        check(controls[0] != old && !old->open && !stale->open, "closed membership never reused");
    }
    for (unsigned i = 0; i < count; ++i)
        check(!close(sockets[i]) && !controls[i]->open, "group member close");
    close(receiver);
    puts("network direct: grouped owner lanes, 40 members and independent revocation passed");
}

static void network_group_growth() {
    const int socket_fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    check(socket_fd >= 0, "direct growth socket");

    int ready[2], release[2];
    check(!pipe(ready) && !pipe(release), "direct group growth gates");
    pid_t children[36];
    for (auto& child : children) {
        child = fork();
        check(child >= 0, "fork direct group tenant");
        if (child == 0) {
            close(ready[0]);
            close(release[1]);
            auto* control = network_enroll(socket_fd);
            char byte;
            check(control->open && write(ready[1], "r", 1) == 1 &&
                      read(release[0], &byte, 1) == 1 && control->open,
                  "retain independent direct group");
            _exit(0);
        }
    }
    close(ready[1]);
    close(release[0]);
    char byte;
    for (size_t i = 0; i < sizeof(children) / sizeof(*children); ++i)
        check(read(ready[0], &byte, 1) == 1, "all direct groups enrolled");
    close(ready[0]);
    char tokens[sizeof(children) / sizeof(*children)]{};
    check(write(release[1], tokens, sizeof(tokens)) == sizeof(tokens),
          "release direct group tenants");
    close(release[1]);
    for (const auto child : children) {
        int status;
        check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
              "collect direct group tenant");
    }

    rlimit original;
    check(!getrlimit(RLIMIT_NOFILE, &original), "read direct fixture descriptor limit");
    const rlimit grown{4096, original.rlim_max < 4096 ? 4096 : original.rlim_max};
    check(!setrlimit(RLIMIT_NOFILE, &grown), "extend direct fixture descriptor limit");
    const int receiver = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t length = sizeof(address);
    check(receiver >= 0 && !bind(receiver, reinterpret_cast<sockaddr*>(&address), length) &&
              !getsockname(receiver, reinterpret_cast<sockaddr*>(&address), &length) &&
              !connect(socket_fd, reinterpret_cast<sockaddr*>(&address), length),
          "connect direct growth socket");
    constexpr unsigned count = 2112;
    int aliases[count];
    tunix_service_control_page* members[count];
    unsigned lanes = 0;
    uintptr_t last_lane = 0;
    for (unsigned i = 0; i < count; ++i) {
        aliases[i] = dup(socket_fd);
        check(aliases[i] >= 0, "duplicate direct socket for large membership ledger");
        members[i] = network_enroll(aliases[i]);
        check(members[i]->open && (!i || members[i]->identity > members[i - 1]->identity),
              "direct controls use fresh identities");
        if (members[i]->request_address != last_lane) {
            ++lanes;
            last_lane = members[i]->request_address;
        }
    }
    check(lanes == 5, "fresh cohorts after full control mappings");
    const unsigned endpoints[]{0, count - 1};
    for (unsigned i : endpoints) {
        auto* response =
            reinterpret_cast<const network::direct::Response*>(members[i]->response_address);
        const auto before = response->sequence;
        pollfd readable{receiver, POLLIN, 0};
        check(send(aliases[i], "d", 1, 0) == 1 && response->sequence > before &&
                  response->identity == members[i]->identity && poll(&readable, 1, 5000) == 1 &&
                  recv(receiver, &byte, 1, 0) == 1 && byte == 'd',
              "old and new cohorts both carry direct data");
    }
    for (unsigned i = 0; i < count; ++i)
        check(!close(aliases[i]) && !members[i]->open,
              "individual retirement in large direct ledger");
    close(socket_fd);
    close(receiver);
    check(!setrlimit(RLIMIT_NOFILE, &original), "restore direct fixture descriptor limit");
    puts("network direct: 36 tenants and 2112 simultaneous memberships passed");
}

static int network_signal_fd;
static volatile sig_atomic_t network_signal_result;

static void network_signal(int) {
    network_signal_result = send(network_signal_fd, "signal", 6, MSG_DONTWAIT);
}

static void network_direct_live(int scope, pid_t provider) {
    check(!tunix_network_context(scope), "direct fixture network context");
    int stopped[2];
    check(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, stopped), "direct stop handshake");
    const auto child = fork();
    check(child >= 0, "direct fixture fork");
    if (!child) {
        close(stopped[0]);
        network_group_growth();
        network_group_fixture();
        const int a = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
        const int b = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
        check(a >= 0 && b >= 0, "direct UDP sockets");
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        check(!bind(b, reinterpret_cast<sockaddr*>(&address), sizeof(address)), "direct bind");
        socklen_t length = sizeof(address);
        check(!getsockname(b, reinterpret_cast<sockaddr*>(&address), &length) &&
                  !connect(a, reinterpret_cast<sockaddr*>(&address), sizeof(address)),
              "direct connect");
        auto* ac = network_enroll(a);
        auto* bc = network_enroll(b);
        check(ac->protocol == 2 && bc->protocol == 2, "kernel socket kind metadata");
        auto* ar = reinterpret_cast<network::direct::Request*>(ac->request_address);
        auto* br = reinterpret_cast<network::direct::Request*>(bc->request_address);
        auto* ap = reinterpret_cast<const network::direct::Response*>(ac->response_address);
        auto* bp = reinterpret_cast<const network::direct::Response*>(bc->response_address);
        char bytes[16]{};
        pollfd readable{b, POLLIN, 0};
        check(send(a, "shared", 6, 0) == 6 && ap->sequence && poll(&readable, 1, 5000) == 1,
              "shared send advances actual response page");
        check(recv(b, bytes, sizeof(bytes), 0) == 6 && bp->sequence >= 2 &&
                  !memcmp(bytes, "shared", 6),
              "shared receive and commit");
        const auto sequence = ap->sequence;
        check(tunix_syscall6(TU_WRITE, a, uintptr_t("copied"), 6, 0, 0, 0) == 6 &&
                  ap->sequence == sequence && poll(&readable, 1, 5000) == 1 &&
                  recv(b, bytes, 16, 0) == 6 && !memcmp(bytes, "copied", 6),
              "copied/direct equivalence");
        char large[4000], returned[4000];
        memset(large, 0x6b, sizeof(large));
        const auto before_large = ap->sequence;
        const auto before_receive = bp->sequence;
        check(send(a, large, sizeof(large), 0) == sizeof(large) && ap->sequence == before_large &&
                  poll(&readable, 1, 5000) == 1 &&
                  recv(b, returned, sizeof(returned), 0) == sizeof(returned) &&
                  bp->sequence == before_receive && !memcmp(large, returned, sizeof(large)),
              "large UDP uses copied path without extra truncation");
        check(send(a, "zero", 4, 0) == 4 && poll(&readable, 1, 5000) == 1 &&
                  readv(b, nullptr, 0) == 0 && recv(b, bytes, 16, 0) == 4,
              "zero-length descriptor read leaves datagram queued");
        // Fault after payload copy but before metadata publication must cancel.
        auto* page = static_cast<msghdr*>(
            mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        check(page != MAP_FAILED, "direct metadata page");
        iovec vector{bytes, sizeof(bytes)};
        *page = {};
        page->msg_iov = &vector;
        page->msg_iovlen = 1;
        check(!mprotect(page, 4096, PROT_READ) && send(a, "fault", 5, 0) == 5 &&
                  poll(&readable, 1, 5000) == 1,
              "direct metadata fixture");
        check(recvmsg(b, page, 0) == -1 && errno == EFAULT && recv(b, bytes, 16, 0) == 5 &&
                  !memcmp(bytes, "fault", 5),
              "metadata fault cancellation preserves datagram");
        check(!munmap(page, 4096), "direct metadata cleanup");
        // A signal cannot wait for the userspace arbitration word it interrupted.
        network_signal_fd = a;
        network_signal_result = 0;
        struct sigaction action{}, old{};
        action.sa_handler = network_signal;
        sigemptyset(&action.sa_mask);
        check(!sigaction(SIGUSR1, &action, &old), "direct signal handler");
        const auto before_signal = ap->sequence;
        ar->busy = 1;
        check(!raise(SIGUSR1) && network_signal_result == 6 && ap->sequence == before_signal,
              "signal reentry takes no userspace lock");
        ar->busy = 0;
        check(!sigaction(SIGUSR1, &old, nullptr) && poll(&readable, 1, 5000) == 1 &&
                  recv(b, bytes, 16, 0) == 6 && !memcmp(bytes, "signal", 6),
              "signal payload once");
        // A published request with a parked provider times out as unknown. Resume
        // the same provider and prove the transport did not replay that datagram.
        // kill() requests a process stop; another CPU may still be finishing
        // userspace work. Only the parent can collect WUNTRACED, which Tunix
        // publishes once every task has actually parked. Do not race send()
        // against an asynchronous stop request.
        char stopped_ack = 1;
        check(write(stopped[1], &stopped_ack, 1) == 1 && read(stopped[1], &stopped_ack, 1) == 1 &&
                  stopped_ack == 1,
              "provider fully stopped before publication");
        close(stopped[1]);
        dprintf(2, "network direct: stopped-provider request begin\n");
        check(send(a, "uncertain", 9, MSG_DONTWAIT) == -1 && errno == EIO,
              "published timeout reports unknown without fallback");
        dprintf(2, "network direct: stopped-provider unknown result confirmed\n");
        check(!kill(provider, SIGCONT), "resume direct provider");
        network_wait(ac, ar->sequence);
        check(ap->result == 9 && ap->completed == 1 && ac->open,
              "unknown request completes once on its original publication");
        // UDP acceptance is not a delivery guarantee: a long stop may age a
        // previously queued packet. If delivered, it must never be duplicated.
        const auto uncertain_poll = poll(&readable, 1, 500);
        check(uncertain_poll >= 0, "uncertain datagram poll");
        if (uncertain_poll)
            check(recv(b, bytes, 16, 0) == 9 && !memcmp(bytes, "uncertain", 9),
                  "uncertain datagram payload");
        check(recv(b, bytes, 16, 0) == -1 && errno == EAGAIN,
              "uncertain published datagram is not replayed");
        // Explicit retirement, not clearing the poisoned credit, permits reenrollment.
        tunix_service_binding release{
            1, sizeof(release), TU_INTERFACE_NETWORK, 0, -1, 0, ac->identity, 0, 0, 0};
        check(!tunix_service_binding_control(TU_BINDING_RELEASE, &release) && !ac->open,
              "retire uncertain direct credit");
        ac = network_enroll(a);
        ar = reinterpret_cast<network::direct::Request*>(ac->request_address);
        ap = reinterpret_cast<const network::direct::Response*>(ac->response_address);
        // Raw fork inherits closed mappings, even without libc cache repair.
        const auto forked = tunix_syscall6(TU_FORK, 0, 0, 0, 0, 0, 0);
        check(forked >= 0, "direct raw fork");
        if (!forked) {
            check(!ac->open && send(a, "fork", 4, 0) == 4, "raw fork fresh enrollment");
            _exit(0);
        }
        int status = 0;
        check(waitpid(forked, &status, 0) == forked && WIFEXITED(status) && !WEXITSTATUS(status) &&
                  ac->open && poll(&readable, 1, 5000) == 1 && recv(b, bytes, 16, 0) == 4,
              "fork isolation and payload");
        // Attenuation is enforced in the provider even for handcrafted requests.
        const int limited = dup(b);
        check(limited >= 0 && !tunix_fd_rights_limit(limited, TU_RIGHT_READ | TU_RIGHT_POLL),
              "direct rights attenuation");
        auto* lc = network_enroll(limited);
        auto* lr = reinterpret_cast<network::direct::Request*>(lc->request_address);
        network::direct::Request denied{};
        denied.identity = lc->identity;
        denied.operation = network::direct::Operation::send;
        denied.count = 1;
        memcpy(reinterpret_cast<char*>(lr) + 8, reinterpret_cast<const char*>(&denied) + 8,
               sizeof(denied) - 8);
        const auto lease_sequence = lr->sequence + 1;
        __atomic_store_n(&lr->sequence, lease_sequence, __ATOMIC_RELEASE);
        network_wait(lc, lease_sequence);
        check(reinterpret_cast<const network::direct::Response*>(lc->response_address)->result ==
                  -EPERM,
              "shared protocol cannot bypass descriptor rights");
        close(limited);
        check(!lc->open, "close retires attenuated mapping");

        // The VM/FD sharing policy applies before a clone child executes.
        struct Shared {
            int fd;
            tunix_service_control_page* control;
        } shared{a, ac};

        auto* stack = static_cast<char*>(
            mmap(nullptr, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        check(stack != MAP_FAILED, "direct clone stack");
        const unsigned share_flags[]{TU_CLONE_VM, TU_CLONE_FILES};
        for (auto flag : share_flags) {
            shared.control = network_enroll(a);
            const auto pid = clone(
                [](void* p) -> int {
                    auto& s = *static_cast<Shared*>(p);
                    tunix_service_binding m{1, sizeof(m), TU_INTERFACE_NETWORK, 0, s.fd, 0, 0, 0,
                                            0, 0};
                    return !s.control->open &&
                                   tunix_service_binding_control(TU_BINDING_ENROLL, &m) == -1 &&
                                   errno == ENOTSUP && send(s.fd, "clone", 5, 0) == 5
                               ? 0
                               : 1;
                },
                stack + 65536, flag | SIGCHLD, &shared, nullptr, nullptr, nullptr);
            check(pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
                      !WEXITSTATUS(status),
                  "shared VM/files use mediated path");
            check(poll(&readable, 1, 5000) == 1 && recv(b, bytes, 16, 0) == 5, "clone payload");
        }
        munmap(stack, 65536);
        bc = network_enroll(b);
        br = reinterpret_cast<network::direct::Request*>(bc->request_address);
        check(send(a, "leased", 6, 0) == 6 && poll(&readable, 1, 5000) == 1, "read lease fixture");
        auto next = br->sequence + 1;
        network::direct::Request prepared{};
        prepared.identity = bc->identity;
        prepared.operation = network::direct::Operation::receive;
        prepared.size = 16;
        memcpy(reinterpret_cast<char*>(br) + 8, reinterpret_cast<char*>(&prepared) + 8,
               sizeof(prepared) - 8);
        __atomic_store_n(&br->sequence, next, __ATOMIC_RELEASE);
        network_wait(bc, next);
        check(tunix_syscall6(TU_READ, b, uintptr_t(bytes), sizeof(bytes), 0, 0, 0) == -EAGAIN,
              "competing copied reader observes EAGAIN rather than internal EBUSY");

        struct Query {
            int fd, result = -1;
            bool started = false, done = false;
        } query{b};

        pthread_t query_thread;
        check(!pthread_create(
                  &query_thread, nullptr,
                  [](void* p) -> void* {
                      auto& q = *static_cast<Query*>(p);
                      sockaddr_in address{};
                      socklen_t size = sizeof(address);
                      __atomic_store_n(&q.started, true, __ATOMIC_RELEASE);
                      q.result = getsockname(q.fd, reinterpret_cast<sockaddr*>(&address), &size);
                      __atomic_store_n(&q.done, true, __ATOMIC_RELEASE);
                      return nullptr;
                  },
                  &query),
              "start control during direct lease");
        while (!__atomic_load_n(&query.started, __ATOMIC_ACQUIRE))
            sched_yield();
        const timespec settle{0, 20000000};
        nanosleep(&settle, nullptr);
        check(!__atomic_load_n(&query.done, __ATOMIC_ACQUIRE),
              "copied control waits for direct lease");
        prepared = {};
        prepared.identity = bc->identity;
        prepared.operation = network::direct::Operation::commit;
        prepared.token =
            reinterpret_cast<const network::direct::Response*>(bc->response_address)->token;
        memcpy(reinterpret_cast<char*>(br) + 8, reinterpret_cast<char*>(&prepared) + 8,
               sizeof(prepared) - 8);
        next = br->sequence + 1;
        __atomic_store_n(&br->sequence, next, __ATOMIC_RELEASE);
        network_wait(bc, next);
        check(!pthread_join(query_thread, nullptr) && !query.result && bc->open,
              "direct commit wakes copied control without revocation");
        check(send(a, "leased", 6, 0) == 6 && poll(&readable, 1, 5000) == 1,
              "second read lease fixture");
        prepared = {};
        prepared.identity = bc->identity;
        prepared.operation = network::direct::Operation::receive;
        prepared.size = 16;
        memcpy(reinterpret_cast<char*>(br) + 8, reinterpret_cast<char*>(&prepared) + 8,
               sizeof(prepared) - 8);
        next = br->sequence + 1;
        __atomic_store_n(&br->sequence, next, __ATOMIC_RELEASE);
        network_wait(bc, next);
        const int alias = dup(b);
        check(alias >= 0 && !close(b) && !bc->open, "close retires an exposed offer");
        check(recv(alias, bytes, 16, 0) == -1 && errno == EAGAIN,
              "abandoned exposed read is not replayed");
        close(alias);
        close(a);
        puts(
            "network direct: shared/copy, metadata faults, signals, fork/clone, rights and retirement passed");
        _exit(0);
    }
    close(stopped[1]);
    char stopped_request = 0;
    pollfd stop_ready{stopped[0], POLLIN, 0};
    check(poll(&stop_ready, 1, 30000) == 1 && read(stopped[0], &stopped_request, 1) == 1 &&
              stopped_request == 1,
          "request provider stop");
    int status = 0;
    const auto stopped_provider = [&] {
        check(!kill(provider, SIGSTOP), "request complete provider stop");
        timespec start{};
        check(!clock_gettime(CLOCK_MONOTONIC, &start), "stop deadline clock");
        for (;;) {
            const auto result = waitpid(provider, &status, WUNTRACED | WNOHANG);
            if (result == provider) {
                check(WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP,
                      "all provider tasks parked");
                return;
            }
            check(result == 0 || (result < 0 && errno == EINTR), "stop wait status");
            timespec current{};
            check(!clock_gettime(CLOCK_MONOTONIC, &current) &&
                      (current.tv_sec - start.tv_sec) * 1000000000ll + current.tv_nsec -
                              start.tv_nsec <
                          5000000000ll,
                  "bounded whole-provider stop");
            const timespec settle{0, 1000000};
            nanosleep(&settle, nullptr);
        }
    };
    // Exercise stop publication against many owners returning from kernel waits.
    // A stale signal-delivery check must not erase the process-stop wake flag.
    for (unsigned round = 0; round < 32; ++round) {
        stopped_provider();
        check(!kill(provider, SIGCONT), "resume all provider tasks");
        const timespec settle{0, 1000000};
        nanosleep(&settle, nullptr);
    }
    puts("network direct: repeated whole-provider stop/resume passed");
    stopped_provider();
    check(write(stopped[0], &stopped_request, 1) == 1, "acknowledged provider task quiescence");
    close(stopped[0]);
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
          "direct fixture child status");
}
