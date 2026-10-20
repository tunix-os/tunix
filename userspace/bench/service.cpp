#include "../services/reference/client.hpp"
#include <tunix/ipc.h>
#include <tunix/capability.h>
#include <tunix/sync.h>
#include <sys/socket.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>

#if TUNIX_PERF_TESTS && TUNIX_SERVICE_BENCHMARK
namespace {
using namespace service_reference;
constexpr unsigned iterations = 128, warmup = 32, samples = 5;
constexpr const char* modes[]{"auto", "park", "pause", "mwaitx", "waitpkg"};

void check(bool ok) {
    if (!ok) {
        printf("service-bench: FAILED errno=%d\n", errno);
        _exit(87);
    }
}

void receive(int fd, void* buffer, size_t bytes) {
    pollfd event{fd, POLLIN, 0};
    check(poll(&event, 1, 10000) == 1);
    check(read(fd, buffer, bytes) == ssize_t(bytes));
}

tunix_thread_stats execution() {
    tunix_thread_stats stats{};
    check(!tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_THREAD_STATS, uintptr_t(&stats), 0, 0, 0, 0));
    return stats;
}

void sort(uint64_t* values, unsigned count) {
    for (unsigned i = 1; i < count; ++i) {
        const uint64_t value = values[i];
        unsigned j = i;
        while (j && values[j - 1] > value) {
            values[j] = values[j - 1];
            --j;
        }
        values[j] = value;
    }
}

struct Load {
    int scope;
    pid_t server;
    bool shared;
    unsigned stop{}, ready{}, requests{}, compute{};
    tunix_sync_stats waits{};
    TransportStatistics transport{};
    uint64_t cpu_ns{}, compute_cpu_ns{};
};

void* busy_client(void* pointer) {
    auto& load = *static_cast<Load*>(pointer);
    ServiceClient client;
    check(!(load.shared ? client.connect_shared(load.scope, "benchmark", 1, load.server, 1024)
                        : client.connect(load.scope, "benchmark", 1, load.server)));
    uint8_t input[1024];
    memset(input, 0x39, sizeof(input));
    const auto before = execution();
    tunix_sync_get_stats(&load.waits, 1);
    __atomic_store_n(&load.ready, 1u, __ATOMIC_RELEASE);
    do {
        RequestToken tokens[max_slots];
        for (auto& token : tokens) {
            check(!client.submit(Operation::transform, input, sizeof(input), sizeof(input), token));
        }
        for (auto token : tokens) {
            RequestResult result{};
            check(!client.wait(token, result, monotonic_ns() + 5000000000) &&
                  result.state == RequestState::terminal && result.outcome == Outcome::done &&
                  result.size == sizeof(input));
            for (unsigned i = 0; i < result.size; ++i) {
                check(result.data[i] == (0x39 ^ 0x5a));
            }
            check(!client.release(token));
        }
        __atomic_add_fetch(&load.requests, max_slots, __ATOMIC_RELEASE);
    } while (!__atomic_load_n(&load.stop, __ATOMIC_ACQUIRE));
    tunix_sync_get_stats(&load.waits, 0);
    load.transport = client.transport_statistics();
    load.cpu_ns = execution().scheduled_ns - before.scheduled_ns;
    return nullptr;
}

void* compute_client(void* pointer) {
    auto& load = *static_cast<Load*>(pointer);
    const auto before = execution();
    uint64_t value = 1;
    while (!__atomic_load_n(&load.stop, __ATOMIC_ACQUIRE)) {
        for (unsigned i = 0; i < 4096; ++i) {
            asm volatile("" : "+r"(value));
            value = value * 6364136223846793005ULL + 1;
        }
        __atomic_add_fetch(&load.compute, 1u, __ATOMIC_RELEASE);
    }
    load.compute_cpu_ns = execution().scheduled_ns - before.scheduled_ns;
    return nullptr;
}

void run(bool shared, unsigned bytes, unsigned depth, int mode, unsigned sample,
         bool mixed = false) {
    check(!tunix_sync_set_wait(mode));
    const uint64_t launch_begin = monotonic_ns();
    const int scope = tunix_service_scope(O_CLOEXEC);
    int stop[2], ready[2], report[2];
    check(scope >= 0 && !pipe2(stop, O_CLOEXEC) && !pipe2(ready, O_CLOEXEC) &&
          !pipe2(report, O_CLOEXEC));
    const pid_t pid = fork();
    check(pid >= 0);
    if (!pid) {
        close(stop[1]);
        close(ready[0]);
        close(report[0]);
        const int listener = tunix_service_listen(scope, "benchmark",
                                                  SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 4);
        close(scope);
        check(listener >= 0 && !tunix_device_rights_limit(0) && !tunix_cap_enter());
        Config config{};
        config.allowed_uid = geteuid();
        const uint8_t byte = 1;
        check(write(ready[1], &byte, 1) == 1);
        close(ready[1]);
        Statistics stats{};
        check(!run_service(listener, stop[0], config, stats));
        check(write(report[1], &stats, sizeof(stats)) == sizeof(stats));
        _exit(0);
    }
    close(stop[0]);
    close(ready[1]);
    close(report[1]);
    uint8_t ready_byte;
    receive(ready[0], &ready_byte, 1);
    check(ready_byte == 1);
    close(ready[0]);
    const uint64_t launch_ns = monotonic_ns() - launch_begin;
    uint64_t setup_ns, elapsed, teardown_begin, latency[iterations];
    tunix_thread_stats before{}, after{};
    tunix_sync_stats waits{};
    TransportStatistics transport_before{}, transport_after{};
    Load load{scope, pid, shared};
    pthread_t busy{}, compute{};
    unsigned busy_begin = 0, busy_end = 0, compute_begin = 0, compute_end = 0;
    {
        ServiceClient client;
        const uint64_t setup_begin = monotonic_ns();
        check(!(shared ? client.connect_shared(scope, "benchmark", 1, pid, bytes)
                       : client.connect(scope, "benchmark", 1, pid)));
        setup_ns = monotonic_ns() - setup_begin;
        auto* input = static_cast<uint8_t*>(malloc(bytes));
        check(input != nullptr);
        memset(input, 0x63, bytes);
        if (mixed) {
            check(!pthread_create(&busy, nullptr, busy_client, &load) &&
                  !pthread_create(&compute, nullptr, compute_client, &load));
            const uint64_t deadline = monotonic_ns() + 5000000000;
            while (!__atomic_load_n(&load.ready, __ATOMIC_ACQUIRE)) {
                check(monotonic_ns() < deadline);
                const timespec delay{0, 1000000};
                check(!nanosleep(&delay, nullptr));
            }
        }
        uint64_t begin = 0;
        for (unsigned offset = 0; offset < warmup + iterations; offset += depth) {
            if (offset == warmup) {
                tunix_sync_get_stats(&waits, 1);
                busy_begin = __atomic_load_n(&load.requests, __ATOMIC_ACQUIRE);
                compute_begin = __atomic_load_n(&load.compute, __ATOMIC_ACQUIRE);
                transport_before = client.transport_statistics();
                before = execution();
                begin = monotonic_ns();
            }
            RequestToken tokens[max_slots];
            uint64_t starts[max_slots];
            for (unsigned i = 0; i < depth; ++i) {
                starts[i] = monotonic_ns();
                check(!client.submit(Operation::transform, input, bytes, bytes, tokens[i]));
            }
            for (unsigned i = 0; i < depth; ++i) {
                RequestResult result{};
                check(!client.wait(tokens[i], result, monotonic_ns() + 5000000000) &&
                      result.state == RequestState::terminal && result.outcome == Outcome::done &&
                      result.accepted && result.size == bytes);
                if (offset >= warmup) {
                    latency[offset - warmup + i] = monotonic_ns() - starts[i];
                }
                for (unsigned j = 0; j < bytes; ++j) {
                    check(result.data[j] == (0x63 ^ 0x5a));
                }
                check(!client.release(tokens[i]));
            }
        }
        elapsed = monotonic_ns() - begin;
        transport_after = client.transport_statistics();
        after = execution();
        busy_end = __atomic_load_n(&load.requests, __ATOMIC_ACQUIRE);
        compute_end = __atomic_load_n(&load.compute, __ATOMIC_ACQUIRE);
        tunix_sync_get_stats(&waits, 0);
        teardown_begin = monotonic_ns();
        if (mixed) {
            __atomic_store_n(&load.stop, 1u, __ATOMIC_RELEASE);
            check(!pthread_join(busy, nullptr) && !pthread_join(compute, nullptr));
            check(busy_end > busy_begin && compute_end > compute_begin);
        }
        free(input);
    }
    close(stop[1]);
    Statistics stats{};
    receive(report[0], &stats, sizeof(stats));
    int status;
    check(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    close(report[0]);
    close(scope);
    const uint64_t teardown_ns = monotonic_ns() - teardown_begin;
    check(stats.workers_started == 2 && stats.accepted == warmup + iterations + load.requests &&
          stats.completed == warmup + iterations + load.requests && !stats.remaining.requests &&
          !stats.remaining.bytes && !stats.remaining.responses &&
          stats.peak_requests <= depth + (mixed ? max_slots : 0));
    if (mode == TUNIX_SYNC_WAITPKG || mode == TUNIX_SYNC_MWAITX) {
        check(stats.worker_waits.hardware_attempts && !stats.worker_waits.pauses &&
              !stats.dispatcher_waits.pauses && !waits.pauses && !load.waits.pauses);
    }
    const uint64_t client_bytes = uint64_t(iterations) * (2 * wire_size + (shared ? 0 : bytes));
    check(transport_after.sent_bytes - transport_before.sent_bytes == client_bytes &&
          transport_after.received_bytes - transport_before.received_bytes == client_bytes);
    sort(latency, iterations);
    // Latency ends when the event-loop owner observes the result, not when a
    // worker publishes it. Depth-eight collection order is deliberately visible.
    printf(
        "service-bench mode=%s case=%s transport=%s bytes=%u depth=%u sample=%u requests=%u "
        "launch_ns=%llu setup_ns=%llu ns=%llu teardown_ns=%llu p50_ns=%llu p95_ns=%llu "
        "p99_ns=%llu max_ns=%llu client_cpu_ns=%llu client_parks=%llu client_waits=%llu "
        "client_wakes=%llu client_hardware=%llu client_pauses=%llu worker_cpu_ns=%llu "
        "worker_parks=%llu worker_waits=%llu worker_wakes=%llu worker_hardware=%llu "
        "worker_pauses=%llu dispatcher_cpu_ns=%llu dispatcher_parks=%llu "
        "dispatcher_waits=%llu dispatcher_wakes=%llu dispatcher_hardware=%llu "
        "dispatcher_pauses=%llu peak_requests=%llu pool_bytes=%u snapshot_bytes=%u "
        "busy_requests=%u busy_measured_requests=%u compute_batches=%u busy_cpu_ns=%llu "
        "compute_cpu_ns=%llu busy_waits=%llu busy_wakes=%llu busy_hardware=%llu busy_pauses=%llu "
        "client_send_calls=%llu client_recv_calls=%llu client_poll_calls=%llu client_tx_bytes=%llu "
        "client_rx_bytes=%llu server_send_calls=%llu server_recv_calls=%llu server_poll_calls=%llu "
        "server_tx_bytes=%llu server_rx_bytes=%llu busy_send_calls=%llu busy_recv_calls=%llu "
        "busy_poll_calls=%llu busy_tx_bytes=%llu busy_rx_bytes=%llu\n",
        modes[mode], mixed ? "mixed" : "isolated", shared ? "shared" : "copied", bytes, depth,
        sample, iterations, (unsigned long long)launch_ns, (unsigned long long)setup_ns,
        (unsigned long long)elapsed, (unsigned long long)teardown_ns,
        (unsigned long long)latency[63], (unsigned long long)latency[121],
        (unsigned long long)latency[126], (unsigned long long)latency[127],
        (unsigned long long)(after.scheduled_ns - before.scheduled_ns),
        (unsigned long long)(after.parks - before.parks), (unsigned long long)waits.waits,
        (unsigned long long)waits.wakes, (unsigned long long)waits.hardware_attempts,
        (unsigned long long)waits.pauses, (unsigned long long)stats.worker_execution.scheduled_ns,
        (unsigned long long)stats.worker_execution.parks,
        (unsigned long long)stats.worker_waits.waits, (unsigned long long)stats.worker_waits.wakes,
        (unsigned long long)stats.worker_waits.hardware_attempts,
        (unsigned long long)stats.worker_waits.pauses,
        (unsigned long long)stats.dispatcher_execution.scheduled_ns,
        (unsigned long long)stats.dispatcher_execution.parks,
        (unsigned long long)stats.dispatcher_waits.waits,
        (unsigned long long)stats.dispatcher_waits.wakes,
        (unsigned long long)stats.dispatcher_waits.hardware_attempts,
        (unsigned long long)stats.dispatcher_waits.pauses, (unsigned long long)stats.peak_requests,
        shared ? 2 * max_slots * ((bytes + 4095) & ~4095u) * (mixed ? 2 : 1) : 0,
        shared ? max_slots * bytes * (mixed ? 2 : 1) : 0, load.requests, busy_end - busy_begin,
        compute_end - compute_begin, (unsigned long long)load.cpu_ns,
        (unsigned long long)load.compute_cpu_ns, (unsigned long long)load.waits.waits,
        (unsigned long long)load.waits.wakes, (unsigned long long)load.waits.hardware_attempts,
        (unsigned long long)load.waits.pauses,
        (unsigned long long)(transport_after.sends - transport_before.sends),
        (unsigned long long)(transport_after.receives - transport_before.receives),
        (unsigned long long)(transport_after.polls - transport_before.polls),
        (unsigned long long)(transport_after.sent_bytes - transport_before.sent_bytes),
        (unsigned long long)(transport_after.received_bytes - transport_before.received_bytes),
        (unsigned long long)stats.transport.sends, (unsigned long long)stats.transport.receives,
        (unsigned long long)stats.transport.polls, (unsigned long long)stats.transport.sent_bytes,
        (unsigned long long)stats.transport.received_bytes,
        (unsigned long long)load.transport.sends, (unsigned long long)load.transport.receives,
        (unsigned long long)load.transport.polls, (unsigned long long)load.transport.sent_bytes,
        (unsigned long long)load.transport.received_bytes);
}
}

extern "C" void service_benchmarks() {
    printf("service-bench: placement checkpoint\n");
    const timespec delay{1, 0};
    check(!nanosleep(&delay, nullptr));
    tunix_wait_info info{};
    check(!tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_WAIT_INFO, uintptr_t(&info), 0, 0, 0, 0));
    const uint64_t usable = tunix_sync_usable_waits();
    check(info.version == 1 && info.bytes == sizeof(info) && info.cpus == 2 && info.tsc_hz);
    const int hardware = usable & TU_WAIT_MWAITX    ? TUNIX_SYNC_MWAITX
                         : usable & TU_WAIT_WAITPKG ? TUNIX_SYNC_WAITPKG
                                                    : -1;
    check(hardware >= 0);
    printf("service-bench-config cpus=%u tsc_hz=%llu features=%llu usable=%llu hardware=%s "
           "samples=%u warmup=%u iterations=%u workers=2 batch=4 header_bytes=80\n",
           info.cpus, (unsigned long long)info.tsc_hz, (unsigned long long)info.features,
           (unsigned long long)usable, modes[hardware], samples, warmup, iterations);
    // Alternate transport/backend order across samples to expose drift rather
    // than running all hardware observations after all fallback observations.
    const int backends[]{TUNIX_SYNC_AUTO, TUNIX_SYNC_PARK, hardware};
    const unsigned depths[]{1, 8}, sizes[]{64, 1024, 65536};
    for (unsigned sample = 0; sample < samples; ++sample) {
        for (unsigned depth : depths) {
            for (unsigned size : sizes) {
                for (unsigned which = 0; which < 3; ++which) {
                    const int mode = backends[(which + sample) % 3];
                    for (unsigned transport = 0; transport < 2; ++transport) {
                        const bool shared = (transport + sample) % 2;
                        if (shared || size <= max_inline) {
                            run(shared, size, depth, mode, sample);
                        }
                    }
                }
            }
        }
        for (unsigned which = 0; which < 3; ++which) {
            for (unsigned transport = 0; transport < 2; ++transport) {
                run((transport + sample) % 2, 1024, 1, backends[(which + sample) % 3], sample,
                    true);
            }
        }
    }
    check(!tunix_sync_set_wait(TUNIX_SYNC_AUTO));
    printf("userspace: service benchmarks passed\n");
}
#endif
