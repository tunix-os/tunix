// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../reference/client.hpp"
#include <tunix/ipc.h>
#include <tunix/sync.h>
#include <tunix/sysctl.h>
#include <tunix/capability.h>
#include <sys/socket.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef TUNIX_DEPENDENCY_WARM
#define TUNIX_DEPENDENCY_WARM 0
#endif
#ifndef TUNIX_DEPENDENCY_COMPETITORS
#define TUNIX_DEPENDENCY_COMPETITORS 0
#endif
#ifndef TUNIX_DEPENDENCY_REQUEST_NS
#define TUNIX_DEPENDENCY_REQUEST_NS 0
#endif
namespace {
using namespace service_reference;
constexpr unsigned warmup = TUNIX_PERF_TESTS && TUNIX_DEPENDENCY_WARM ? 32 : 0;
constexpr unsigned measured = warmup ? 128 : 16;
constexpr unsigned transforms = warmup + measured;

bool check(bool ok, const char* reason) {
    if (!ok) {
        printf("service-demo: FAILED %s (errno=%d)\n", reason, errno);
    }
    return ok;
}

[[noreturn]] void child_fail(const char* reason) {
    check(false, reason);
    _exit(1);
}

bool ready(int fd) {
    const uint64_t deadline = monotonic_ns() + 5000000000;
    for (;;) {
        const uint64_t now = monotonic_ns();
        if (now >= deadline) {
            errno = ETIMEDOUT;
            return false;
        }
        pollfd event{fd, POLLIN, 0};
        const int result = poll(&event, 1, int((deadline - now + 999999) / 1000000));
        if (result > 0) {
            return true;
        }
        if (result < 0 && errno != EINTR) {
            return false;
        }
    }
}

int reap(pid_t pid) {
    int status;
    pid_t result;
    do {
        result = waitpid(pid, &status, 0);
    } while (result < 0 && errno == EINTR);
    return result == pid && WIFEXITED(status) && !WEXITSTATUS(status) ? 0 : -1;
}

void close_fd(int& fd) {
    if (fd >= 0) {
        close(fd);
        fd = -1;
    }
}

#if TUNIX_PERF_TESTS
// Spawn before creating either service so competitors inherit no service endpoints.
struct Competitors {
    static constexpr unsigned count = TUNIX_DEPENDENCY_COMPETITORS;
    static_assert(count <= 6);
    pid_t children[6]{};

    bool start() {
        for (unsigned i = 0; i < count; ++i) {
            const pid_t child = fork();
            if (child < 0)
                return false;
            if (!child)
                for (;;)
                    __asm__ volatile("" ::: "memory");
            children[i] = child;
        }
        return true;
    }

    ~Competitors() {
        for (auto child : children)
            if (child > 0)
                kill(child, SIGKILL);
        for (auto child : children)
            if (child > 0)
                reap(child);
    }
};
#endif

struct Launcher {
    int scope{-1}, stop[2]{-1, -1}, published[2]{-1, -1}, report[2]{-1, -1};
    pid_t server{-1}, clients[2]{-1, -1};

    ~Launcher() {
        // Parent-only cleanup. Children use _exit after closing unused inherited
        // endpoints, so parent death/cleanup cannot leave a stop writer behind.
        close_fd(stop[1]);
        for (auto& child : clients) {
            if (child > 0) {
                kill(child, SIGKILL);
                reap(child);
            }
        }
        if (server > 0) {
            reap(server);
        }
        close_fd(scope);
        for (unsigned i = 0; i < 3; ++i) {
            int* pair = i == 0 ? stop : i == 1 ? published : report;
            close_fd(pair[0]);
            close_fd(pair[1]);
        }
    }
};

bool client_run(int scope, pid_t server, bool shared) {
    ServiceClient client;
    const int connected = shared ? client.connect_shared(scope, "reference", 1, server)
                                 : client.connect(scope, "reference", 1, server);
    if (!check(!connected, "authenticated connection")) {
        return false;
    }
    const unsigned bytes = shared ? max_slot_bytes : max_inline;
    auto* input = static_cast<uint8_t*>(malloc(bytes));
    if (!check(input != nullptr, "bounded input scratch")) {
        return false;
    }
    bool ok = true;
    for (unsigned round = 0; ok && round < transforms / max_slots; ++round) {
        RequestToken tokens[max_slots];
        for (unsigned slot = 0; ok && slot < max_slots; ++slot) {
            memset(input, round * max_slots + slot, bytes);
            ok = check(!client.submit(Operation::transform, input, bytes, bytes, tokens[slot]),
                       "submit transform");
        }
        for (unsigned slot = 0; ok && slot < max_slots; ++slot) {
            RequestResult result{};
            ok = check(!client.wait(tokens[slot], result, monotonic_ns() + 5000000000) &&
                           result.state == RequestState::terminal &&
                           result.outcome == Outcome::done && result.accepted &&
                           result.size == bytes,
                       "collect transform");
            for (unsigned i = 0; ok && i < bytes; ++i) {
                ok = check(result.data[i] == ((round * max_slots + slot) ^ 0x5a),
                           "transform contents");
            }
            if (ok) {
                ok = check(!client.release(tokens[slot]), "release transform");
            }
        }
    }
    free(input);
    if (!ok) {
        return false;
    }
    RequestToken counter;
    RequestResult result{};
    if (!check(!client.submit(Operation::counter, nullptr, 0, 8, counter) &&
                   !client.wait(counter, result, monotonic_ns() + 5000000000) &&
                   result.state == RequestState::terminal && result.outcome == Outcome::done &&
                   result.size == 8,
               "service counter")) {
        return false;
    }
    uint64_t value = 0;
    for (unsigned i = 0; i < 8; ++i) {
        value |= uint64_t(result.data[i]) << (8 * i);
    }
    if (!check(value >= 1 && value <= 2 && !client.release(counter), "counter result/release")) {
        return false;
    }
    printf("service-demo: %s passed requests=%u payload=%u\n", shared ? "shared" : "copied",
           transforms + 1, bytes);
    return true;
}

// Start the leaf before the frontend. Each service owns a separate scope and
// no client receives the leaf capability. The launcher records the known chain.
bool start_leaf(Launcher& h) {
    h.scope = tunix_service_scope(O_CLOEXEC);
    if (!check(h.scope >= 0 && !pipe2(h.stop, O_CLOEXEC) && !pipe2(h.published, O_CLOEXEC) &&
                   !pipe2(h.report, O_CLOEXEC),
               "leaf resources"))
        return false;
    h.server = fork();
    if (!check(h.server >= 0, "leaf fork"))
        return false;
    if (!h.server) {
        close_fd(h.stop[1]);
        close_fd(h.published[0]);
        close_fd(h.report[0]);
        close(0);
        const int listener =
            tunix_service_listen(h.scope, "leaf", SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 1);
        close_fd(h.scope);
        for (int fd = 1; fd <= 2; ++fd) {
            uint64_t rights;
            if (!tunix_fd_rights_get(fd, &rights) &&
                tunix_fd_rights_limit(fd, rights & (TU_RIGHT_WRITE | TU_RIGHT_STAT)))
                child_fail("leaf diagnostic rights");
        }
        if (listener < 0 || tunix_device_rights_limit(0) || tunix_cap_enter())
            child_fail("leaf confinement");
        Config config{};
        config.allowed_uid = geteuid();
#if TUNIX_PERF_TESTS
        config.profile_worker_queue = true;
#endif
        const uint8_t byte = 1;
        if (write(h.published[1], &byte, 1) != 1)
            child_fail("leaf ready");
        close_fd(h.published[1]);
        Statistics statistics{};
        if (run_service(listener, h.stop[0], config, statistics) ||
            write(h.report[1], &statistics, sizeof(statistics)) != sizeof(statistics))
            child_fail("leaf shutdown");
        _exit(0);
    }
    close_fd(h.stop[0]);
    close_fd(h.published[1]);
    close_fd(h.report[1]);
    uint8_t byte;
    const bool ok = check(ready(h.published[0]) && read(h.published[0], &byte, 1) == 1 && byte == 1,
                          "leaf readiness");
    close_fd(h.published[0]);
    return ok;
}

bool run(bool copied, bool shared) {
    Launcher leaf;
    if (!start_leaf(leaf))
        return false;
    Launcher launcher;
    auto& h = launcher;
    h.scope = tunix_service_scope(O_CLOEXEC);
    if (!check(h.scope >= 0 && !pipe2(h.stop, O_CLOEXEC) && !pipe2(h.published, O_CLOEXEC) &&
                   !pipe2(h.report, O_CLOEXEC),
               "launcher resources")) {
        return false;
    }
    h.server = fork();
    if (!check(h.server >= 0, "service fork")) {
        return false;
    }
    if (!h.server) {
        close_fd(leaf.stop[1]);
        close_fd(leaf.report[0]);
        ServiceClient dependency;
        if (dependency.connect_shared(leaf.scope, "leaf", 1, leaf.server))
            child_fail("connect leaf dependency");
        close_fd(leaf.scope);
        close_fd(h.stop[1]);
        close_fd(h.published[0]);
        close_fd(h.report[0]);
        const int listener = tunix_service_listen(h.scope, "reference",
                                                  SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 4);
        close_fd(h.scope);
        close(0);
        // Only diagnostic writes survive alongside listener/stop/report handles.
        for (int descriptor = 1; descriptor <= 2; ++descriptor) {
            uint64_t rights;
            if (!tunix_fd_rights_get(descriptor, &rights)) {
                if (tunix_fd_rights_limit(descriptor, rights & (TU_RIGHT_WRITE | TU_RIGHT_STAT))) {
                    child_fail("diagnostic descriptor attenuation");
                }
            }
        }
        if (listener < 0 || tunix_device_rights_limit(0) || tunix_cap_enter()) {
            child_fail("service admission/confinement");
        }
        Config config{};
        // Exactly one instance in this freshly created scope; no restart/replay.
        config.instance = 1;
        config.allowed_uid = geteuid();
        config.transform_dependency = &dependency;
#if TUNIX_PERF_TESTS
        config.timing_skip_requests = warmup;
#endif
        config.dependency_path = {2, {{getpid(), config.instance}, {leaf.server, 1}}};
        const uint8_t byte = 1;
        if (write(h.published[1], &byte, 1) != 1) {
            child_fail("publish ready");
        }
        close_fd(h.published[1]);
        Statistics statistics{};
        if (run_service(listener, h.stop[0], config, statistics) ||
            write(h.report[1], &statistics, sizeof(statistics)) != sizeof(statistics)) {
            child_fail("service shutdown/report");
        }
        _exit(0);
    }
    close_fd(h.stop[0]);
    close_fd(h.published[1]);
    close_fd(h.report[1]);
    uint8_t byte;
    if (!check(ready(h.published[0]) && read(h.published[0], &byte, 1) == 1 && byte == 1,
               "service ready")) {
        return false;
    }
    close_fd(h.published[0]);
    unsigned count = 0;
    for (unsigned mode = 0; mode < 2; ++mode) {
        if (!(mode ? shared : copied)) {
            continue;
        }
        const pid_t child = fork();
        if (!check(child >= 0, "client fork")) {
            return false;
        }
        if (!child) {
            close_fd(leaf.scope);
            close_fd(leaf.stop[1]);
            close_fd(leaf.report[0]);
            close_fd(h.stop[1]);
            close_fd(h.report[0]);
            const bool ok = client_run(h.scope, h.server, mode != 0);
            close_fd(h.scope);
            _exit(ok ? 0 : 1);
        }
        h.clients[count++] = child;
    }
    for (unsigned i = 0; i < count; ++i) {
        const int result = reap(h.clients[i]);
        h.clients[i] = -1;
        if (!check(!result, "client retirement")) {
            return false;
        }
    }
    close_fd(h.stop[1]); // EOF requests clean shutdown after every client quiesces.
    Statistics statistics{};
    if (!check(ready(h.report[0]) &&
                   read(h.report[0], &statistics, sizeof(statistics)) == sizeof(statistics),
               "service accounting")) {
        return false;
    }
    const int status = reap(h.server);
    h.server = -1;
    if (!check(!status && statistics.workers_started == 2 &&
                   statistics.accepted == count * (transforms + 1) &&
                   statistics.completed == count * (transforms + 1) &&
                   statistics.counter == count && !statistics.remaining.requests &&
                   !statistics.remaining.bytes && !statistics.remaining.responses,
               "worker join and logical credit reclamation")) {
        return false;
    }
    if (!check(statistics.dependency_submitted == count * transforms &&
                   !statistics.dependency_unknown && statistics.peak_dependencies &&
                   statistics.peak_dependencies <= max_slots,
               "bounded frontend continuations"))
        return false;
    close_fd(leaf.stop[1]);
    Statistics leaf_statistics{};
    if (!check(ready(leaf.report[0]) && read(leaf.report[0], &leaf_statistics,
                                             sizeof(leaf_statistics)) == sizeof(leaf_statistics),
               "leaf accounting"))
        return false;
    const int leaf_status = reap(leaf.server);
    leaf.server = -1;
    if (!check(!leaf_status && leaf_statistics.accepted == count * transforms &&
                   leaf_statistics.completed == count * transforms &&
                   !leaf_statistics.remaining.requests && !leaf_statistics.remaining.bytes &&
                   !leaf_statistics.remaining.responses,
               "leaf retirement and credits"))
        return false;
#if TUNIX_PERF_TESTS
    if (!check(statistics.dependency_queue_samples == count * measured &&
                   statistics.dependency_queue_ns >= statistics.dependency_queue_max_ns &&
                   statistics.dependency_publish_ns >= statistics.dependency_publish_max_ns &&
                   statistics.dependency_samples == count * measured &&
                   statistics.dependency_wait_ns >= statistics.dependency_wait_max_ns &&
                   statistics.dependency_retire_ns >= statistics.dependency_retire_max_ns,
               "dependency phase sample accounting"))
        return false;
    if (!check(leaf_statistics.worker_claims == count * transforms &&
                   leaf_statistics.worker_wake_overlap_ns <= leaf_statistics.worker_queue_ns &&
                   leaf_statistics.workers_busy_at_accept <= leaf_statistics.worker_claims,
               "leaf request timing coverage"))
        return false;
    printf(
        "dependency-worker claims=%llu queue_ns=%llu last_wake_overlap_ns=%llu busy_at_accept=%llu\n",
        (unsigned long long)leaf_statistics.worker_claims,
        (unsigned long long)leaf_statistics.worker_queue_ns,
        (unsigned long long)leaf_statistics.worker_wake_overlap_ns,
        (unsigned long long)leaf_statistics.workers_busy_at_accept);
    const tunix_wake_stats wakes[]{statistics.worker_wakes, statistics.dispatcher_wakes,
                                   leaf_statistics.worker_wakes, leaf_statistics.dispatcher_wakes};
    for (unsigned i = 0; i < 4; ++i) {
        const auto& w = wakes[i];
        if (!check(w.version == 1 && !w.clock_regressions && w.wake_samples <= w.runnable_samples &&
                       w.wake_max_ns <= w.wake_ns,
                   "scheduler wake attribution"))
            return false;
        printf(
            "dependency-wake participant=%u samples=%llu ns=%llu max_ns=%llu runnable_samples=%llu\n",
            i, (unsigned long long)w.wake_samples, (unsigned long long)w.wake_ns,
            (unsigned long long)w.wake_max_ns, (unsigned long long)w.runnable_samples);
    }
    printf("dependency-bench-execution front_hardware=%llu leaf_hardware=%llu pauses=%llu\n",
           (unsigned long long)statistics.worker_waits.hardware_attempts,
           (unsigned long long)leaf_statistics.worker_waits.hardware_attempts,
           (unsigned long long)(statistics.worker_waits.pauses +
                                statistics.dispatcher_waits.pauses +
                                leaf_statistics.worker_waits.pauses +
                                leaf_statistics.dispatcher_waits.pauses));
    printf("service-demo: dependency queue samples=%llu queue_ns=%llu queue_max_ns=%llu "
           "publish_ns=%llu publish_max_ns=%llu\n",
           (unsigned long long)statistics.dependency_queue_samples,
           (unsigned long long)statistics.dependency_queue_ns,
           (unsigned long long)statistics.dependency_queue_max_ns,
           (unsigned long long)statistics.dependency_publish_ns,
           (unsigned long long)statistics.dependency_publish_max_ns);
    printf("service-demo: dependency timing samples=%llu wait_ns=%llu wait_max_ns=%llu "
           "retire_ns=%llu retire_max_ns=%llu\n",
           (unsigned long long)statistics.dependency_samples,
           (unsigned long long)statistics.dependency_wait_ns,
           (unsigned long long)statistics.dependency_wait_max_ns,
           (unsigned long long)statistics.dependency_retire_ns,
           (unsigned long long)statistics.dependency_retire_max_ns);
#endif
    printf("service-demo: dependency chain passed requests=%u peak=%llu\n", count * transforms,
           (unsigned long long)statistics.peak_dependencies);
    printf("service-demo: clean shutdown workers=2 requests=%u\n", count * (transforms + 1));
    return true;
}
}

extern "C" int main(int argc, char** argv, char**) {
    // This demo needs only the standard descriptors from its caller.
    if (close_range(3, UINT32_MAX, 0))
        return 1;
    bool copied = true, shared = true;
    if (argc == 2 && !strcmp(argv[1], "copied")) {
        shared = false;
    } else if (argc == 2 && !strcmp(argv[1], "shared")) {
        copied = false;
    } else if (argc != 1 && !(argc == 2 && !strcmp(argv[1], "both"))) {
        printf("usage: service-demo [copied|shared|both]\n");
        return 2;
    }
#if TUNIX_PERF_TESTS
    tunix_wake_stats wake_before{}, wake_after{};
    if (!check(tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_WAKE_STATS, 1, 0, 0, 0, 0) == -TU_EFAULT &&
                   !tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_WAKE_STATS, uintptr_t(&wake_before), 0, 0,
                                   0, 0),
               "wake diagnostic copyout"))
        return 1;
    const timespec wake_delay{0, 1000000};
    if (!check(!nanosleep(&wake_delay, nullptr) &&
                   !tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_WAKE_STATS, uintptr_t(&wake_after), 0, 0,
                                   0, 0) &&
                   wake_after.wake_samples > wake_before.wake_samples &&
                   !wake_after.clock_regressions,
               "actual parked wake attribution"))
        return 1;
    printf("dependency-bench: placement checkpoint\n");
    const timespec delay{1, 0};
    nanosleep(&delay, nullptr);
    tunix_wait_info info{};
    if (!check(!tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_WAIT_INFO, uintptr_t(&info), 0, 0, 0, 0),
               "wait qualification query"))
        return 1;
    tunix_sysctl_request quantum{};
    quantum.version = TUNIX_SYSCTL_VERSION;
    quantum.bytes = sizeof(quantum);
    quantum.operation = TUNIX_DEPENDENCY_REQUEST_NS ? TU_SYSCTL_WRITE : TU_SYSCTL_READ;
    quantum.value = TUNIX_DEPENDENCY_REQUEST_NS;
    strcpy(quantum.name, "kern.sched.request_ns");
    if (!check(!tunix_sysctl(&quantum), "dependency request length"))
        return 1;
    printf(
        "dependency-bench-config cpus=%u tsc_hz=%llu features=%llu usable=%llu warmup=%u measured=%u competitors=%u request_ns=%llu\n",
        info.cpus, (unsigned long long)info.tsc_hz, (unsigned long long)info.features,
        (unsigned long long)tunix_sync_usable_waits(), warmup, measured, Competitors::count,
        (unsigned long long)quantum.value);
    Competitors load;
    if (!check(load.start(), "start CPU competitors"))
        return 1;
#endif
    printf("service-demo: starting wait=AUTO self-tests=%d\n", TUNIX_SELF_TESTS);
    if (!run(copied, shared)) {
        return 1;
    }
    printf("service-demo: passed\n");
    return 0;
}
