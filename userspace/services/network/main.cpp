// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/internal/doh.h>
#include "../build_version.hpp"
#include "../supervisor.hpp"
#include "../benchmark_wait.hpp"
#include "control.hpp"
#include "runtime/service.hpp"
#include "nic_client.hpp"
#include "qualification.hpp"
#include "internet/qualification.hpp"
#include <pthread.h>
#include "../nic/protocol.hpp"
#include <tunix/network_service.h>
#include <tunix/internal/account_ids.hpp>
#include <tunix/ipc.h>
#include <tunix/capability.h>
#include <sys/socket.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

namespace {
network::Runtime* network_runtime{};

void check(bool okay, const char* why) {
    if (!okay) {
        dprintf(2, "network-srv: FAILED %s errno=%d\n", why, errno);
        _exit(1);
    }
}

void probe(int scope, uint64_t* tokens = nullptr, unsigned index = 0) {
#if TUNIX_NIC_MULTI_TEST
    // Repeatedly exercise rollback after creating the two writer-separated
    // backing objects but before the bundle can be published to this peer.
    for (unsigned attempt = 0; attempt < 513; ++attempt) {
        auto* output = static_cast<tunix_nic_queue*>(
            mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        check(output != MAP_FAILED, "queue rollback result page");
        *output = {TUNIX_NIC_QUEUE_VERSION, sizeof(*output), scope, 1, 16, 0, 0, 0, {}};
        check(!mprotect(output, 4096, PROT_READ), "queue rollback readonly result");
        check(tunix_nic_queue_control(TU_NIC_QUEUE_CREATE, output) == -1 && errno == EFAULT,
              "queue mapping export rollback");
        check(!munmap(output, 4096), "queue rollback result release");
    }
#endif
    network::nic::Client client;
    // The qualification probe deliberately fills a 16-slot ring. Production
    // protocol owners negotiate their own depths after this enrollment probe.
    check(client.open(scope, tokens, index, 0, 16), "protected queue enrollment");
#if TUNIX_NIC_MULTI_TEST
    network::nic::qualify(client);
#endif
    check(client.close_clean(), "shared queue retirement");
#if TUNIX_NIC_MULTI_TEST
    network::nic::Client internet;
    check(internet.open(scope, nullptr, 0, 0, 128), "Internet queue enrollment");
    network::internet::qualify(internet);
    check(internet.close_clean(), "Internet queue retirement");
    if (internet.groups > 1)
        for (unsigned group = 0; group < internet.groups; ++group)
            network::nic::qualify_group(scope, group);
#endif
}

struct Probe {
    int scope;
    uint64_t* tokens;
    unsigned index;
};

[[maybe_unused]] void* probe_thread(void* scope) {
    auto& request = *static_cast<Probe*>(scope);
    probe(request.scope, request.tokens, request.index);
    return nullptr;
}

struct ControlWorker {
    int fd = -1, completion = -1;
    pthread_t thread{};
    unsigned startup_scopes = 0;
    bool done = false;
};

void* control_worker(void* argument) {
    auto& worker = *static_cast<ControlWorker*>(argument);
    pollfd ready{worker.fd, POLLIN, 0};
    network::ControlRequest request{};
    check(poll(&ready, 1, 5000) == 1 &&
              recv(worker.fd, &request, sizeof(request), 0) == sizeof(request) &&
              request.version == 1 && !request.reserved && request.descriptor >= 0,
          "supervisor request");
    if (request.operation == 4) {
        network_runtime->stop();
    } else if (request.operation == 1) {
        probe(request.descriptor);
        if (request.descriptor < 6 || unsigned(request.descriptor - 6) >= worker.startup_scopes)
            close(request.descriptor);
#if TUNIX_NIC_MULTI_TEST
    } else if (request.operation == 2) {
        tunix_service_endpoint old{};
        check(tunix_service_query(request.descriptor, &old) == -1, "old scope stays retired");
    } else if (request.operation == 3) {
        network::nic::Client client;
        check(client.open(request.descriptor), "loss fixture enrollment");
        const int object = tunix_shm_create(4096, O_CLOEXEC);
        check(object >= 0, "loss fixture buffer");
        network::nic::RegisterBuffer buffer{1, 2, 0, 4096, 0};
        check(!client.rpc(1, network::nic::ControlOperation::register_buffer, &buffer,
                          sizeof(buffer), object),
              "loss fixture registration");
        close(object);
        auto& rx = client.lanes[1];
        rx.submissions()[0] = {1, 1, 1, 1, 0, 1514, network::nic::Operation::receive_post, 0, {}};
        __atomic_store_n(&rx.cursor(1)->sequence, uint64_t(1), __ATOMIC_RELEASE);
        check(client.kick(), "loss fixture post");
        const auto deadline = network::nic::Client::now() + 10000000000;
        while (!__atomic_load_n(&rx.cursor(2)->sequence, __ATOMIC_ACQUIRE)) {
            check(network::nic::Client::now() < deadline, "loss fixture admission");
            const timespec delay{0, 1000000};
            nanosleep(&delay, nullptr);
        }
        const char armed = 2;
        check(send(worker.fd, &armed, 1, MSG_NOSIGNAL) == 1, "loss fixture armed");
        uint8_t wire[sizeof(network::nic::Control)];
        for (;;) {
            const auto result = recv(client.fd, wire, sizeof(wire), MSG_DONTWAIT);
            if (!result)
                break;
            if (result == 1 && !wire[0])
                continue;
            check(result < 0 && (errno == EAGAIN || errno == EINTR) &&
                      client.wait(POLLIN, deadline),
                  "loss fixture peer closure");
        }
        // The old cursor is still backed despite peer death; no new queue can
        // reuse this object. No CQE is invented for the uncompleted RX request.
        check(__atomic_load_n(&rx.cursor(4)->sequence, __ATOMIC_ACQUIRE) == 0,
              "loss does not fabricate completion");
        client.abandon();
        dprintf(2, "network-srv: peer loss retained backing without fabricated completion\n");
#endif
    } else
        check(false, "supervisor operation");
    const char done = 1;
    check(send(worker.fd, &done, 1, MSG_NOSIGNAL) == 1, "supervisor completion");
    close(worker.fd);
    __atomic_store_n(&worker.done, true, __ATOMIC_RELEASE);
    check(write(worker.completion, &done, 1) == 1, "worker completion wake");
    return nullptr;
}

}

extern "C" int main(int argc, char** argv, char** env) {
    if (tunix::service::report_version(argc, argv, "network-srv"))
        return 0;
    if (tunix_service_role() != TU_ROLE_NETWORK)
        return 77;
#if TUNIX_NETWORK_BENCHMARK
    network_benchmark::configure_wait("stack");
#endif
    if (argc == 2 && !strcmp(argv[1], "--service-bootstrap")) {
        for (;;)
            pause();
    }
    check(argc == 3 && !strcmp(argv[1], "--service-provider") && env && !*env &&
              geteuid() == tunix::accounts::core::network && strtoull(argv[2], nullptr, 10),
          "controlled context");
    // No other descriptors have been opened since the controlled launch.
    unsigned inherited = 0;
    while (inherited < INT32_MAX - 6 && fcntl(6 + inherited, F_GETFD) >= 0)
        ++inherited;
    check(inherited < INT32_MAX - 6 && errno == EBADF, "delegated directory set");
    const int listener = tunix_service_listen(3, "network", SOCK_SEQPACKET | SOCK_NONBLOCK, 2);
    check(listener >= 0, "supervisor control listener");
    close(3);
#if TUNIX_DNS_SECURITY
    service::Supervisor doh(TU_ROLE_DOH);
    service::Retry retry;
    if (doh.start())
        dprintf(2, "network-srv: HTTPS resolver transport unavailable errno=%d\n", errno);
    network::resolver::start_protection(doh.scope(), doh.instance());
#endif
    check(!tunix_cap_enter(), "confinement");
#if TUNIX_NIC_MULTI_TEST
    check(fork() == -1 && errno == EPERM, "no inherited delegated transports");
    check(fcntl(6, F_SETFD, 0) == -1, "mandatory CLOEXEC delegation");
    tunix_service_launch forbidden{};
    check(tunix_service_start_device(TU_ROLE_NIC, &forbidden) == -1 && errno == EPERM,
          "no hardware launch authority");
#endif
    const unsigned count = inherited;
#if TUNIX_NIC_MULTI_TEST
    // The paired traffic fixture drives its first two explicit peers. Larger
    // topologies exercise the same runtime enrollment below without fixture traffic.
    if (count == 2) {
        uint64_t tokens[2]{};
        Probe probes[]{{6, tokens, 0}, {7, tokens, 1}};
        pthread_t workers[2]{};
        for (unsigned i = 0; i < 2; ++i)
            check(!pthread_create(&workers[i], nullptr, probe_thread, &probes[i]),
                  "NIC owner thread");
        for (auto worker : workers)
            check(!pthread_join(worker, nullptr), "NIC owner join");
    } else if (count == 1) {
        probe(6);
    }
#else
    for (unsigned i = 0; i < count; ++i)
        probe(6 + i);
#endif
#if TUNIX_NIC_MULTI_TEST
    if (count) {
        // Keep more bundles live than the former global and per-owner ceilings.
        network::nic::Mappings lanes[144];
        for (unsigned i = 0; i < sizeof(lanes) / sizeof(*lanes); ++i)
            check(!lanes[i].create(6 + (i % count), 1 + (i & 1)), "NIC bundle growth");
        auto stale = lanes[0].value;
        const auto retired_id = stale.identity;
        for (auto& lane : lanes)
            lane.release();
        network::nic::Mappings fresh;
        check(!fresh.create(6, 1) && fresh.value.identity > retired_id,
              "fresh NIC bundle identity");
        check(tunix_nic_queue_control(TU_NIC_QUEUE_RELEASE, &stale) == -1 && errno == ENOENT,
              "old NIC bundle identity stays retired");
        fresh.release();
        dprintf(2, "network-srv: 144 live bundles and stale identity recovery passed\n");

        using namespace network::nic;
        check(fresh.create(6, 1, max_entries * 2) == -1 && errno == EINVAL && !fresh.value.identity,
              "NIC depth beyond the v1 wire format refused");
        Client shallow;
        check(shallow.open(6, nullptr, 0, 0, min_entries) && shallow.close_clean(),
              "minimum NIC ring enrollment and retirement");
        Client deep;
        check(deep.open(6, nullptr, 0, 0, max_entries) &&
                  deep.lanes[1].value.entries == max_entries &&
                  !deep.lanes[1].submissions()[max_entries - 1].cookie,
              "maximum NIC ring enrollment and tail mapping");
        const int object = tunix_shm_create(128 * 1024, O_CLOEXEC);
        check(object >= 0, "wide packet backing");
        const RegisterBuffer region{1, 2, 96 * 1024, 4096, 0};
        check(!deep.rpc(1, ControlOperation::register_buffer, &region, sizeof(region), object),
              "packet region beyond the former 64 KiB ceiling");
        close(object);
        const RegisterBuffer remove{1, 0, 0, 0, 0};
        check(!deep.rpc(1, ControlOperation::unregister_buffer, &remove, sizeof(remove)) &&
                  deep.close_clean(),
              "wide packet backing and ring retirement");
        dprintf(2, "network-srv: v1 NIC depth range and wide packet backing passed\n");
    }
#endif
#if TUNIX_NIC_MULTI_TEST
    // Cross the old per-role and system counts in the signed service process.
    int pairs[224][2];
    for (auto& pair : pairs)
        check(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair),
              "network copied transport growth");
    for (auto& pair : pairs) {
        close(pair[0]);
        close(pair[1]);
    }
    int reopened[2];
    check(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, reopened),
          "network copied transport reuse");
    close(reopened[0]);
    close(reopened[1]);
    dprintf(2, "network-srv: copied transport growth and reuse passed\n");
#endif
    dprintf(2, "network-srv: %u delegated NIC probes passed; starting protocol owners\n", count);
    network_runtime = network::allocate<network::Runtime>(count, TUNIX_NETWORK_OWNERS);
    check(network_runtime != nullptr, "network runtime allocation");
    network_runtime->start();
    const char ready = 1;
    check(write(5, &ready, 1) == 1, "ready publication");
    close(5);
    int completion[2];
    check(!pipe2(completion, O_CLOEXEC | O_NONBLOCK), "supervisor completion pipe");
    ControlWorker controls[2];
    for (;;) {
        for (auto& worker : controls)
            if (worker.fd >= 0 && __atomic_load_n(&worker.done, __ATOMIC_ACQUIRE)) {
                check(!pthread_join(worker.thread, nullptr), "supervisor worker join");
                worker.fd = -1;
                worker.done = false;
            }
        int timeout = -1;
#if TUNIX_DNS_SECURITY
        // The first launch is the only one which can acquire a directory.
        // In capability mode the supervisor can replace its retired child
        // through that directory, never start an unrelated provider.
        if (doh.scope() >= 0) {
            if (retry.due(doh)) {
                if (doh.start())
                    dprintf(2, "network-srv: HTTPS provider restart failed errno=%d\n", errno);
                else {
                    network::resolver::publish_helper(doh.instance());
                    dprintf(2, "network-srv: HTTPS provider restarted instance=%llu\n",
                            static_cast<unsigned long long>(doh.instance()));
                }
            }
            timeout = retry.timeout(doh);
        }
#endif
        pollfd events[]{
            {4, POLLIN, 0},
            {listener, POLLIN, 0},
            {completion[0], POLLIN, 0},
#if TUNIX_DNS_SECURITY
            {doh.monitor(), 0, 0},
#endif
        };
        const auto result = poll(events, sizeof(events) / sizeof(events[0]), timeout);
        if (!result)
            continue;
        if (result < 0 && errno == EINTR)
            continue;
        check(result > 0, "supervisor wait");
        if (events[0].revents) {
            for (auto& worker : controls)
                if (worker.fd >= 0)
                    pthread_join(worker.thread, nullptr);
            network::dispose(network_runtime);
            return 0;
        }
#if TUNIX_DNS_SECURITY
        if (events[3].revents) {
            dprintf(2, "network-srv: HTTPS provider lost instance=%llu\n",
                    static_cast<unsigned long long>(doh.instance()));
            network::resolver::publish_helper(0);
            if (doh.stop())
                dprintf(2, "network-srv: HTTPS provider retirement failed errno=%d\n", errno);
        }
#endif
        if (events[2].revents) {
            char bytes[2];
            (void)read(completion[0], bytes, sizeof(bytes));
        }
        if (!(events[1].revents & POLLIN))
            continue;
        const int control = tunix_service_accept(listener, SOCK_NONBLOCK);
        if (control < 0 && errno == EAGAIN)
            continue;
        check(control >= 0, "supervisor accept");
        tunix_service_peer peer{};
        socklen_t bytes = sizeof(peer);
        if (getsockopt(control, SOL_SOCKET, TUNIX_SO_SERVICE_PEER, &peer, &bytes) ||
            bytes != sizeof(peer) || peer.role != TU_ROLE_INIT ||
            peer.flags != TUNIX_SERVICE_PEER_SUPERVISOR ||
            peer.provider != strtoull(argv[2], nullptr, 10)) {
            close(control);
            continue;
        }
        ControlWorker* slot = nullptr;
        for (auto& worker : controls)
            if (worker.fd < 0) {
                slot = &worker;
                break;
            }
        if (!slot) {
            close(control);
            continue;
        }
        slot->fd = control;
        slot->completion = completion[1];
        slot->startup_scopes = inherited;
        slot->done = false;
        check(!pthread_create(&slot->thread, nullptr, control_worker, slot), "supervisor worker");
    }
}
