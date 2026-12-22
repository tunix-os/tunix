// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#if TUNIX_NETWORK_BENCHMARK
#include "../services/benchmark_wait.hpp"
#include "../services/supervisor.hpp"
#include <tunix/network_service.h>
#include <tunix/network_context.h>
#include <tunix/network_management.h>
#include <tunix/network_direct.hpp>
#include <tunix/process_info.h>
#include <tunix/service.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

extern "C" uint64_t tunix_network_bench_direct(bool reset);

namespace {
constexpr unsigned clients = TUNIX_NETWORK_OWNERS < 2 ? 2 : TUNIX_NETWORK_OWNERS;
constexpr unsigned iterations = 128, warmup = 16, samples = 5;

void check(bool okay, const char* why) {
    if (!okay) {
        dprintf(2, "network-bench: FAILED %s errno=%d\n", why, errno);
        const timespec diagnostic_grace{0, 100000000};
        nanosleep(&diagnostic_grace, nullptr);
        _exit(1);
    }
}

uint64_t now() {
    timespec time{};
    check(!clock_gettime(CLOCK_MONOTONIC, &time), "clock");
    return uint64_t(time.tv_sec) * 1000000000 + time.tv_nsec;
}

struct ProcessSample {
    uint64_t user, kernel, irq, resident;
};

ProcessSample process_sample(pid_t pid) {
    const auto deadline = now() + 1000000000;
    for (;;) {
        struct tunix_process_query_v2 query{};
        query.version = 2;
        query.bytes = sizeof(query);
        query.pid = pid;
        check(!tunix_process_query_v2(&query) && query.count == 1, "process accounting");
        const auto& r = query.records[0];
        // Publication contention explicitly clears validity. Retry outside the
        // measured interval instead of treating an unavailable sample as zero.
        if ((r.base.valid & (TU_PROCESS_CPU_VALID | TU_PROCESS_RSS_VALID)) ==
            (TU_PROCESS_CPU_VALID | TU_PROCESS_RSS_VALID))
            return {r.user_ns, r.kernel_ns, r.irq_ns, r.resident_bytes};
        check(now() < deadline, "accounting validity deadline");
        sched_yield();
    }
}

void accounting(const char* role, unsigned sample, unsigned workload, unsigned mode, unsigned bytes,
                unsigned depth, const ProcessSample& before, const ProcessSample& after) {
    check(after.user >= before.user && after.kernel >= before.kernel && after.irq >= before.irq,
          "monotonic accounting");
    printf(
        "network-bench-cpu role=%s sample=%u workload=%u mode=%u bytes=%u depth=%u user_ns=%llu kernel_ns=%llu irq_ns=%llu rss_before=%llu rss_after=%llu\n",
        role, sample, workload, mode, bytes, depth, (unsigned long long)(after.user - before.user),
        (unsigned long long)(after.kernel - before.kernel),
        (unsigned long long)(after.irq - before.irq), (unsigned long long)before.resident,
        (unsigned long long)after.resident);
}

uint32_t start_gate{}, ready_count{};

struct Client {
    unsigned index{}, workload{}, mode{}, bytes{}, depth{};
    uint64_t latencies[iterations]{}, elapsed{}, accepted{}, hardware{}, pauses{}, direct{};
    unsigned actual_cpu{};

    struct Address {
        sockaddr_in v4{};
        sockaddr_in6 v6{};

        sockaddr* pointer() {
            return TUNIX_NETWORK_BENCH_FAMILY == 6 ? reinterpret_cast<sockaddr*>(&v6)
                                                   : reinterpret_cast<sockaddr*>(&v4);
        }

        socklen_t size() const {
            return TUNIX_NETWORK_BENCH_FAMILY == 6 ? sizeof(v6) : sizeof(v4);
        }
    };

    Address address() const {
        Address result;
        const auto port = htons(workload == 2 ? 9001 : workload == 3 ? 9002 : 9000);
        result.v4.sin_family = AF_INET;
        result.v4.sin_addr.s_addr =
            htonl(workload == 0 ? INADDR_LOOPBACK : 0x0a000b02 + (index % 2) * 256);
        result.v4.sin_port = port;
        result.v6.sin6_family = AF_INET6;
        result.v6.sin6_port = port;
        if (workload == 0)
            result.v6.sin6_addr.s6_addr[15] = 1;
        else {
            result.v6.sin6_addr.s6_addr[0] = 0xfe;
            result.v6.sin6_addr.s6_addr[1] = 0x80;
            result.v6.sin6_addr.s6_addr[15] = 2;
            result.v6.sin6_scope_id = index % 2 + 2;
        }
        return result;
    }

    int open_socket() const {
        const bool stream = workload >= 2;
        const int family = TUNIX_NETWORK_BENCH_FAMILY == 6 ? AF_INET6 : AF_INET;
        const int fd = socket(family, stream ? SOCK_STREAM : SOCK_DGRAM, 0);
        check(fd >= 0, "socket admission");
        const timeval timeout{5, 0};
        check(!setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) &&
                  !setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)),
              "socket deadline");
        auto remote = address();
        if (workload == 0) {
            remote.v4.sin_port = remote.v6.sin6_port = 0;
            check(!bind(fd, remote.pointer(), remote.size()), "loopback bind");
            socklen_t size = remote.size();
            check(!getsockname(fd, remote.pointer(), &size), "loopback port");
        }
        check(!connect(fd, remote.pointer(), remote.size()), "connect");
        if (stream) {
            const int enabled = 1;
            check(!setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled)), "nodelay");
        }
        return fd;
    }

    ssize_t transfer(int fd, void* data, size_t count, bool sending) const {
        if (mode)
            return sending ? send(fd, data, count, MSG_NOSIGNAL) : recv(fd, data, count, 0);
        const auto result = tunix_syscall6(sending ? TU_SENDTO : TU_RECVFROM, fd, uintptr_t(data),
                                           count, sending ? MSG_NOSIGNAL : 0, 0, 0);
        if (result < 0) {
            errno = -result;
            return -1;
        }
        return result;
    }

    void exact(int fd, void* data, bool sending) const {
        size_t done = 0;
        do {
            const auto result =
                transfer(fd, static_cast<char*>(data) + done, bytes - done, sending);
            if (result < 0 && errno == EINTR)
                continue;
            if (result <= 0)
                dprintf(
                    2,
                    "network-bench-transfer client=%u workload=%u mode=%u sending=%u result=%lld errno=%d\n",
                    index, workload, mode, unsigned(sending), (long long)result, errno);
            check(result > 0 && size_t(result) <= bytes - done, "bounded data transfer");
            done += size_t(result);
            check(workload >= 2 || done == bytes, "atomic datagram");
        } while (done < bytes);
    }

    static void sequence(uint8_t* bytes, unsigned value) {
        for (unsigned i = 0; i < 4; ++i)
            bytes[i] = uint8_t(value >> (8 * i));
    }

    void run() {
        cpu_set_t allowed{}, selected{};
        check(!pthread_getaffinity_np(pthread_self(), sizeof(allowed), &allowed), "client ceiling");
        unsigned wanted = index % 2, found = 0;
        CPU_ZERO(&selected);
        for (unsigned cpu = 0; cpu < CPU_SETSIZE; ++cpu)
            if (CPU_ISSET(cpu, &allowed) && found++ == wanted) {
                CPU_SET(cpu, &selected);
                actual_cpu = cpu;
                break;
            }
        check(CPU_COUNT(&selected) == 1 &&
                  !pthread_setaffinity_np(pthread_self(), sizeof(selected), &selected),
              "client placement");
        unsigned observed;
        for (unsigned attempt = 0;; ++attempt) {
            asm volatile("rdtscp" : "=c"(observed) : : "rax", "rdx");
            if (observed == actual_cpu)
                break;
            check(attempt < 1000, "client actual placement");
            sched_yield();
        }
        const int fd = workload == 3 ? -1 : open_socket();
        uint8_t payload[1024], returned[1024];
        for (unsigned i = 0; i < bytes; ++i)
            payload[i] = uint8_t(i + index * 13);
        // Warm each route, ARP entry, socket and direct enrollment before the gate.
        if (workload != 3)
            for (unsigned i = 0; i < warmup; ++i) {
                exact(fd, payload, true);
                exact(fd, returned, false);
                check(!memcmp(payload, returned, bytes), "warmup payload");
            }
        __atomic_add_fetch(&ready_count, 1u, __ATOMIC_RELEASE);
        futex(&ready_count, TU_FUTEX_WAKE | TU_FUTEX_PRIVATE, INT32_MAX, nullptr);
        while (!__atomic_load_n(&start_gate, __ATOMIC_ACQUIRE))
            futex(&start_gate, TU_FUTEX_WAIT | TU_FUTEX_PRIVATE, 0, nullptr);
        tunix_sync_stats stats{};
        tunix_sync_get_stats(&stats, 1);
        tunix_network_bench_direct(true);
        const auto begin = now();
        for (unsigned base = 0; base < iterations; base += depth) {
            uint64_t sent[8]{};
            if (workload == 3) {
                const auto start = now();
                sequence(payload, base);
                const int connection = open_socket();
                exact(connection, payload, true);
                exact(connection, returned, false);
                uint8_t eof;
                check(transfer(connection, &eof, 1, false) == 0, "peer-first close");
                check(!close(connection), "churn close");
                check(!memcmp(payload, returned, bytes), "churn payload");
                latencies[base] = now() - start;
                ++accepted;
                continue;
            }
            for (unsigned n = 0; n < depth; ++n) {
                sent[n] = now();
                sequence(payload, base + n);
                exact(fd, payload, true);
                ++accepted;
            }
            for (unsigned n = 0; n < depth; ++n) {
                exact(fd, returned, false);
                sequence(payload, base + n);
                check(!memcmp(payload, returned, bytes), "measured payload/sequence");
                latencies[base + n] = now() - sent[n];
            }
        }
        elapsed = now() - begin;
        tunix_sync_get_stats(&stats, 0);
        direct = tunix_network_bench_direct(false);
        hardware = stats.hardware_attempts;
        pauses = stats.pauses;
        if (fd >= 0)
            check(!close(fd), "client close");
    }
};

int compare(const void* a, const void* b) {
    const auto x = *static_cast<const uint64_t*>(a), y = *static_cast<const uint64_t*>(b);
    return (x > y) - (x < y);
}
}

extern "C" void network_benchmarks() {
    network_benchmark::configure_wait("app");
    service::Supervisor first(TU_ROLE_NIC), second(TU_ROLE_NIC);
    check(!first.start(10000) && !second.start(10000), "two protected NICs");
    tunix_network_launch input{
        TUNIX_NETWORK_LAUNCH_VERSION, sizeof(input), 2, 0, {first.scope(), second.scope()}, 0};
    tunix_service_launch network{};
    check(!tunix_service_start_network(&input, &network), "network launch");
    pollfd ready{network.ready, POLLIN, 0};
    char byte;
    check(poll(&ready, 1, 15000) == 1 && read(network.ready, &byte, 1) == 1 && byte == 1 &&
              !tunix_network_context(network.scope),
          "network readiness/context");
    close(network.ready);
    // Keep real production recovery policy. Exclude its one-time quiet interval
    // from samples rather than weakening IPv4 ID reuse for a benchmark build.
    const int administration = tunix_network_management_open(TUNIX_NET_INSPECT);
    check(administration >= 0, "recovery inspection");
    bool waiting_for_recovery = false;
    for (;;) {
        tunix_net_message snapshot{};
        snapshot.version = TUNIX_NET_VERSION;
        snapshot.size = sizeof(snapshot);
        snapshot.operation = TU_NET_SNAPSHOT;
        check(!tunix_network_management(administration, &snapshot), "recovery snapshot");
        if (!snapshot.quiet_remaining_ns)
            break;
        if (!waiting_for_recovery) {
            printf(
                "network-bench: waiting for IPv4 recovery (%llu ms remaining)\n",
                static_cast<unsigned long long>((snapshot.quiet_remaining_ns + 999999) / 1000000));
            waiting_for_recovery = true;
        }
        const timespec delay{time_t(snapshot.quiet_remaining_ns / 1000000000),
                             long(snapshot.quiet_remaining_ns % 1000000000)};
        while (nanosleep(&delay, nullptr) && errno == EINTR) {
        }
    }
    close(administration);
    puts("network-bench: production IPv4 recovery interval completed");
    // Retain the group while short-lived sample FDs come and go. Otherwise each
    // sample consumes permanently inert VM regions, measuring enrollment quota
    // exhaustion instead of steady-state dispatch. This socket carries no data.
    const int anchor = socket(TUNIX_NETWORK_BENCH_FAMILY == 6 ? AF_INET6 : AF_INET, SOCK_DGRAM, 0);
    check(anchor >= 0, "group anchor");
    tunix_service_binding enrollment{
        1, sizeof(enrollment), TU_INTERFACE_NETWORK, 0, anchor, 0, 0, 0, 0, 0};
    check(!tunix_service_binding_control(TU_BINDING_ENROLL, &enrollment), "anchor enrollment");
    printf("network-bench-family value=%u\n", TUNIX_NETWORK_BENCH_FAMILY);
    printf("network-bench-config owners=%u clients=%u iterations=%u warmup=%u samples=%u\n",
           TUNIX_NETWORK_OWNERS, clients, iterations, warmup, samples);
    printf("network-bench-tuning spins=%u nic_batch=%u checksum_avx2=%u\n",
           TUNIX_NETWORK_DIRECT_SPINS, TUNIX_NIC_BATCH, TUNIX_NETWORK_CHECKSUM_AVX2);
    // Host runner stops the VM during this grace interval, rehomes late KVM
    // helpers and verifies all affinity masks before any measured work starts.
    const timespec affinity_grace{2, 0};
    nanosleep(&affinity_grace, nullptr);
    static Client work[clients];
    static uint64_t latency[clients * iterations];
    pthread_t threads[clients];
    const pid_t pids[]{getpid(), network.pid, first.pid(), second.pid()};
    const char* names[]{"app", "stack", "nic0", "nic1"};
    for (unsigned workload = 0; workload < 4; ++workload)
        for (unsigned geometry = 0; geometry < (workload == 3 ? 1u : 2u); ++geometry)
            for (unsigned sample = 0; sample < samples; ++sample)
                // Alternate copied/direct order to reduce systematic warm-host bias.
                for (unsigned order = 0; order < (workload == 3 ? 1u : 2u); ++order) {
                    const unsigned mode = workload == 3 ? 0 : order ^ (sample & 1);
                    start_gate = ready_count = 0;
                    for (unsigned i = 0; i < clients; ++i) {
                        work[i] = {};
                        work[i].index = i;
                        work[i].workload = workload;
                        work[i].mode = mode;
                        work[i].bytes = geometry ? 1024 : 64;
                        work[i].depth = workload == 3 ? 1 : geometry ? 8 : 1;
                        check(!pthread_create(
                                  &threads[i], nullptr,
                                  [](void* p) -> void* {
                                      static_cast<Client*>(p)->run();
                                      return nullptr;
                                  },
                                  &work[i]),
                              "client creation");
                    }
                    while (__atomic_load_n(&ready_count, __ATOMIC_ACQUIRE) != clients) {
                        const auto observed = __atomic_load_n(&ready_count, __ATOMIC_ACQUIRE);
                        if (observed == clients)
                            break;
                        futex(&ready_count, TU_FUTEX_WAIT | TU_FUTEX_PRIVATE, observed, nullptr);
                    }
                    ProcessSample before[4];
                    for (unsigned i = 0; i < 4; ++i)
                        before[i] = process_sample(pids[i]);
                    const auto start = now();
                    __atomic_store_n(&start_gate, 1u, __ATOMIC_RELEASE);
                    futex(&start_gate, TU_FUTEX_WAKE | TU_FUTEX_PRIVATE, INT32_MAX, nullptr);
                    for (auto thread : threads)
                        check(!pthread_join(thread, nullptr), "client join");
                    const auto elapsed = now() - start;
                    ProcessSample after[4];
                    for (unsigned i = 0; i < 4; ++i)
                        after[i] = process_sample(pids[i]);
                    uint64_t hardware = 0, pauses = 0, completed = 0, direct = 0;
                    for (unsigned i = 0; i < clients; ++i) {
                        memcpy(latency + i * iterations, work[i].latencies,
                               sizeof(work[i].latencies));
                        completed += work[i].accepted;
                        hardware += work[i].hardware;
                        pauses += work[i].pauses;
                        direct += work[i].direct;
                        check(work[i].actual_cpu == i % 2, "client placement report");
                    }
                    qsort(latency, clients * iterations, sizeof(uint64_t), compare);
                    printf(
                        "network-bench sample=%u workload=%u mode=%u bytes=%u depth=%u operations=%llu ns=%llu p50_ns=%llu p99_ns=%llu hardware=%llu pauses=%llu direct=%llu client_cpus=3\n",
                        sample, workload, mode, work[0].bytes, work[0].depth,
                        (unsigned long long)completed, (unsigned long long)elapsed,
                        (unsigned long long)latency[clients * iterations / 2],
                        (unsigned long long)latency[(clients * iterations * 99) / 100],
                        (unsigned long long)hardware, (unsigned long long)pauses,
                        (unsigned long long)direct);
                    for (unsigned i = 0; i < 4; ++i)
                        accounting(names[i], sample, workload, mode, work[0].bytes, work[0].depth,
                                   before[i], after[i]);
                }
    check(!close(anchor), "anchor close");
    close(network.stop); // Service joins all owners before role/backing retirement.
    int status;
    check(waitpid(network.pid, &status, 0) == network.pid && WIFEXITED(status) &&
              !WEXITSTATUS(status),
          "network stop");
    close(network.scope);
    check(!first.stop(10000) && !second.stop(10000), "NIC retirement");
    puts("network-bench: passed");
    for (;;)
        pause(); // Keep PID 1 alive until the evidence runner terminates QEMU.
}
#endif
