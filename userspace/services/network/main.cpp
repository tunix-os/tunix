#include "../build_version.hpp"
#include "../benchmark_wait.hpp"
#include "control.hpp"
#include "runtime/service.hpp"
#include "nic_client.hpp"
#include "qualification.hpp"
#include "internet/qualification.hpp"
#include <pthread.h>
#include "../nic/protocol.hpp"
#include <tunix/network_service.h>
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
    // Each failed export prepares two writer-separated backing objects. More
    // than the signed role's 512-object UID budget would accumulate even if
    // rollback leaked only one object per attempt. Nothing is published.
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
    check(client.open(scope, tokens, index, 0, network::nic::min_entries), "protected queue enrollment");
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

void* probe_thread(void* scope) {
    auto& request = *static_cast<Probe*>(scope);
    probe(request.scope, request.tokens, request.index);
    return nullptr;
}

struct ControlWorker {
    int fd = -1, completion = -1;
    pthread_t thread{};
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
        if (request.descriptor != 6 && request.descriptor != 7)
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
    check(argc == 3 && !strcmp(argv[1], "--service-provider") && env && !*env && geteuid() == 7 &&
              strtoull(argv[2], nullptr, 10),
          "controlled context");
    // Snapshot the inherited layout before opening anything that can reuse FD 7.
    const unsigned inherited = fcntl(6, F_GETFD) < 0 ? 0u : (fcntl(7, F_GETFD) < 0 ? 1u : 2u);
    const int listener = tunix_service_listen(3, "network", SOCK_SEQPACKET | SOCK_NONBLOCK, 2);
    check(listener >= 0, "supervisor control listener");
    close(3);
    check(!tunix_cap_enter(), "confinement");
#if TUNIX_NIC_MULTI_TEST
    check(fork() == -1 && errno == EPERM, "no inherited delegated transports");
    check(fcntl(6, F_SETFD, 0) == -1, "mandatory CLOEXEC delegation");
    tunix_service_launch forbidden{};
    check(tunix_service_start_device(TU_ROLE_NIC, &forbidden) == -1 && errno == EPERM,
          "no hardware launch authority");
#endif
    unsigned count = 0;
    Probe probes[2]{{6, nullptr, 0}, {7, nullptr, 1}};
#if TUNIX_NIC_MULTI_TEST
    uint64_t tokens[2]{};
    if (inherited == 2)
        probes[0].tokens = probes[1].tokens = tokens;
#endif
    pthread_t workers[2]{};
    for (int fd = 6; fd < int(6 + inherited); ++fd) {
        if (fcntl(fd, F_GETFD) < 0) {
            check(fd == 7 && errno == EBADF, "delegated directory set");
            break;
        }
        check(!pthread_create(&workers[count], nullptr, probe_thread, &probes[count]),
              "NIC owner thread");
        ++count;
    }
    for (unsigned i = 0; i < count; ++i)
        check(!pthread_join(workers[i], nullptr), "NIC owner join");
#if TUNIX_NIC_MULTI_TEST
    {
        // Reserve the full advertised lane budget without attaching a device
        // worker. The next enrollment must fail before publishing any aliases.
        network::nic::Mappings lanes[64];
        for (unsigned i = 0; i < 64; ++i)
            check(!lanes[i].create(6 + (i % count), 1 + (i & 1)), "NIC lane capacity");
        network::nic::Mappings excess;
        check(excess.create(6, 1) == -1 && errno == ENOSPC && !excess.value.identity,
              "NIC lane capacity refusal");
        for (auto& lane : lanes) lane.release();
        check(!excess.create(6, 1), "NIC lane capacity recovery");
        excess.release();
        dprintf(2, "network-srv: 64-lane admission, refusal and recovery passed\n");
    }
#endif
#if TUNIX_NIC_MULTI_TEST
    // The signed network UID has a bounded 96-object copied-transport allowance;
    // ordinary callers keep 16. Allocate backing through production socketpair,
    // reject the next object, then release and prove new admission works again.
    int pairs[96][2];
    for (auto& pair : pairs)
        check(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair), "network transport quota admission");
    int excess[2];
    check(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, excess) == -1 && errno == ENFILE,
          "network transport quota refusal");
    for (auto& pair : pairs) { close(pair[0]); close(pair[1]); }
    check(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, excess), "network transport quota recovery");
    close(excess[0]); close(excess[1]);
    dprintf(2, "network-srv: 96-transport quota, refusal and recovery passed\n");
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
        pollfd events[]{{4, POLLIN, 0}, {listener, POLLIN, 0}, {completion[0], POLLIN, 0}};
        const auto result = poll(events, 3, -1);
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
        slot->done = false;
        check(!pthread_create(&slot->thread, nullptr, control_worker, slot), "supervisor worker");
    }
}
