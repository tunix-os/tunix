// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/ipc.h>
#include <tunix/event_deadline.h>
#include <tunix/capability.h>
#include "../services/shared_event.hpp"
#include <pthread.h>
#include <tunix/sync.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <new>
#if TUNIX_SELF_TESTS
namespace {
void check(bool ok, const char* reason) {
    if (!ok) {
        write(2, "event-wait: FAILED ", 19);
        write(2, reason, strlen(reason));
        write(2, "\n", 1);
        _exit(96);
    }
}

uint64_t monotonic_ns() {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return uint64_t(now.tv_sec) * 1000000000 + now.tv_nsec;
}

uint64_t deadline() {
    return monotonic_ns() + 2000000000;
}

void set_deadlines() {
    const int set = tunix_event_set_create(O_CLOEXEC);
    int fds[2];
    check(set >= 0 && !pipe(fds), "deadline fixtures");
    tunix_ready_event interest{POLLIN, 0, 42}, result{};
    check(!tunix_event_set_control(set, TUNIX_EVENT_ADD, fds[0], &interest), "deadline watch");
    const auto due = monotonic_ns() + 125000;
    check(!tunix_event_set_wait_until(set, &result, 1, due, nullptr) && monotonic_ns() >= due,
          "absolute deadline");
    check(write(fds[1], "x", 1) == 1 &&
              tunix_event_set_wait_until(set, &result, 1, due, nullptr) == 1 &&
              result.token == 42 && result.events == POLLIN,
          "readiness wins over expired deadline");
    close(fds[0]);
    close(fds[1]);
    close(set);
}

// Many independent consumers share a producer and a private completion event.
// Repeated park/enroll races exercise the same fanout pattern as network owners.
void fanout(tunix::service::EventState* state) {
    using namespace tunix::service;
    constexpr unsigned count = 16, rounds = 512;
    static_assert((count + 1) * sizeof(EventState) <= 4096);

    struct Context {
        EventState* state;
        unsigned target[count]{}, done[count]{};
    } context{state};

    struct Worker {
        Context* context;
        unsigned index;
    } workers[count];

    pthread_t threads[count];
    for (unsigned i = 0; i <= count; ++i)
        new (&state[i]) EventState{};
    for (unsigned i = 0; i < count; ++i) {
        workers[i] = {&context, i};
        check(!pthread_create(
                  &threads[i], nullptr,
                  [](void* pointer) -> void* {
                      auto& worker = *static_cast<Worker*>(pointer);
                      auto& c = *worker.context;
                      SharedEvent work{c.state[worker.index]}, completion{c.state[count]};
                      pollfd ignored[2]{{-1, POLLIN, 0}, {-1, POLLIN, 0}};
                      for (unsigned round = 1; round <= rounds; ++round) {
                          for (;;) {
                              const auto observed = work.observe();
                              if (__atomic_load_n(&c.target[worker.index], __ATOMIC_ACQUIRE) ==
                                  round)
                                  break;
                              bool changed;
                              check(work.wait(observed, ignored, 2, deadline(), changed) >= 0 &&
                                        changed,
                                    "fanout command wake");
                          }
                          __atomic_store_n(&c.done[worker.index], round, __ATOMIC_RELEASE);
                          check(!completion.publish(), "fanout completion publish");
                      }
                      return nullptr;
                  },
                  &workers[i]),
              "fanout consumer");
    }
    SharedEvent completion{state[count]};
    for (unsigned round = 1; round <= rounds; ++round) {
        for (unsigned i = 0; i < count; ++i) {
            __atomic_store_n(&context.target[i], round, __ATOMIC_RELEASE);
            check(!SharedEvent{state[i]}.publish(), "fanout command publish");
        }
        for (;;) {
            const auto observed = completion.observe();
            bool done = true;
            for (unsigned i = 0; i < count; ++i)
                done &= __atomic_load_n(&context.done[i], __ATOMIC_ACQUIRE) == round;
            if (done)
                break;
            bool changed;
            check(completion.wait(observed, nullptr, 0, deadline(), changed) >= 0 && changed,
                  "fanout completion wake");
        }
    }
    for (auto thread : threads)
        check(!pthread_join(thread, nullptr), "fanout join");
    puts("userspace: combined event fanout 16 owners passed");
}

// Independent producer words are never placed in the private aggregate's page.
// This tests readonly consumer aliases and real multi-key futex enrollment.
void independent_events(tunix::service::EventState* aggregate) {
    using namespace tunix::service;
    const int object = tunix_shm_create(4096, O_CLOEXEC);
    check(object >= 0, "directional backing");
    auto* own = static_cast<DirectionalState*>(
        mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, object, 0));
    auto* alias =
        static_cast<DirectionalState*>(mmap(nullptr, 4096, PROT_READ, MAP_SHARED, object, 0));
    check(own != MAP_FAILED && alias != MAP_FAILED, "directional readonly alias");
    auto* a = new (&own[0]) DirectionalState{};
    auto* b = new (&own[1]) DirectionalState{};
    DirectionalEvent consumer, producer;
    consumer.bind(a, &alias[1]);
    producer.bind(b, &alias[0]);
    tunix_event_spec specs[TUNIX_EVENT_MAX_WORDS]{{uintptr_t(&aggregate->sequence), 0},
                                                  {uintptr_t(&alias[1].sequence), 0}};
    __atomic_store_n(&b->sequence, uint64_t(1) << 32, __ATOMIC_RELEASE);
    tunix_event_wait_many request{2, sizeof(request), uintptr_t(specs), 2, 0, 0, 0, 0, 0, 0};
    specs[0].expected = SharedEvent{*aggregate}.observe();
    check(!tunix_wait_events_many(&request) && request.event_ready == 2, "multi full-width mask");
    request.flags = TUNIX_EVENT_REPORT_PARK;
    request.event_ready = 0;
    check(!tunix_wait_events_many(&request) && request.flags == TUNIX_EVENT_REPORT_PARK,
          "already-ready event does not park");

    struct {
        tunix_event_wait_many header;
        tunix_event_cost cost;
    } measured{request, {}};

    measured.header.bytes = sizeof(measured);
    measured.header.event_ready = 0;
    check(!tunix_wait_events_many(&measured.header) && measured.header.event_ready == 2 &&
              measured.header.flags == TUNIX_EVENT_REPORT_PARK && measured.cost.samples == 1,
          "sample registration CPU without changing readiness");
    specs[1].expected = uint64_t(1) << 32;
    request.event_ready = 0;
    request.deadline_ns = monotonic_ns() + 20000000;
    check(!tunix_wait_events_many(&request) && (request.flags & TUNIX_EVENT_PARKED),
          "unpublished event parks until timeout");
    specs[1].expected = 0;
    request.flags = 0;
    request.deadline_ns = 0;
    for (unsigned i = 2; i < TUNIX_EVENT_MAX_WORDS; ++i) {
        new (&own[i]) DirectionalState{};
        specs[i] = {uintptr_t(&alias[i].sequence), 0};
    }
    __atomic_store_n(&own[7].sequence, uint64_t(1), __ATOMIC_RELEASE);
    request.event_ready = 0;
    request.event_count = 8;
    check(!tunix_wait_events_many(&request) && request.event_ready == 130,
          "multi maximum ready mask");
    __atomic_store_n(&own[7].sequence, uint64_t(0), __ATOMIC_RELEASE);
    request.event_ready = 0;
    request.event_count = 9;
    check(tunix_wait_events_many(&request) == -1 && errno == EINVAL, "multi count bound");
    request.event_count = 2;
    const uint64_t private_word = 0;
    specs[1].address = uintptr_t(&private_word);
    for (unsigned i = 0; i < 32; ++i)
        check(tunix_wait_events_many(&request) == -1 && errno == EINVAL,
              "multi partial admission cleanup");
    specs[1].address = uintptr_t(&alias[1].sequence);
    auto* read_only = static_cast<tunix_event_wait_many*>(
        mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    check(read_only != MAP_FAILED, "multi copyout fixture");
    *read_only = request;
    check(!mprotect(read_only, 4096, PROT_READ), "multi request protection");
    for (unsigned i = 0; i < 16; ++i)
        check(tunix_wait_events_many(read_only) == -1 && errno == EFAULT, "multi copyout cleanup");
    munmap(read_only, 4096);
    specs[1].expected = uint64_t(1) << 32;
    int control[2];
    check(!pipe2(control, O_NONBLOCK | O_CLOEXEC), "multi control pipe");
    pollfd fd{control[0], POLLIN, 0};
    request.descriptors = uintptr_t(&fd);
    request.count = 1;
    check(write(control[1], "x", 1) == 1 && tunix_wait_events_many(&request) == 1 &&
              !request.event_ready && (fd.revents & POLLIN),
          "multi descriptor readiness");
    char byte;
    check(read(control[0], &byte, 1) == 1, "multi drain control");
    const int limited = dup(control[0]);
    check(limited >= 0 && !tunix_fd_rights_limit(limited, TU_RIGHT_READ), "multi limited FD");
    fd.fd = limited;
    request.event_ready = 0;
    check(tunix_wait_events_many(&request) == -1 && errno == EPERM, "multi FD rights cleanup");
    close(limited);
    fd.fd = control[0];
    __atomic_store_n(&b->sequence, uint64_t(0), __ATOMIC_RELEASE);
    pthread_t thread;
    check(!pthread_create(
              &thread, nullptr,
              [](void* p) -> void* {
                  auto& event = *static_cast<DirectionalEvent*>(p);
                  for (unsigned i = 0; i < 256; ++i) {
                      const timespec delay{0, 100000};
                      nanosleep(&delay, nullptr);
                      check(!event.publish(), "directional publish");
                  }
                  return nullptr;
              },
              &producer),
          "directional producer");
    SharedEvent local{*aggregate};
    auto* peer = &consumer;
    for (;;) {
        const auto observed = local.observe();
        consumer.capture();
        if (consumer.predicate().expected == 256)
            break;
        bool changed;
        check(local.wait_many(observed, &peer, 1, &fd, 1, deadline(), changed) >= 0 && changed,
              "multi directional park race");
    }
    check(!pthread_join(thread, nullptr), "directional join");
    // Reconstruct the state after an older publication saw a fresh arm
    // before kernel enrollment. The consumer has scanned that publication.
    check(!consumer.arm() && !producer.publish(), "pre-enrollment empty wake");
    consumer.capture();
    const pid_t child = fork();
    check(child >= 0, "final notification fork");
    if (!child) {
        const timespec delay{0, 10000000};
        nanosleep(&delay, nullptr);
        const auto attempts = producer.wakes;
        check(!producer.publish() && producer.wakes == attempts + 1,
              "empty wake must not consume ticket");
        _exit(0);
    }
    specs[0].expected = local.observe();
    specs[1] = consumer.predicate();
    request.event_ready = 0;
    request.deadline_ns = deadline();
    check(!tunix_wait_events_many(&request) && request.event_ready == 2 && !fd.revents &&
              monotonic_ns() < request.deadline_ns,
          "final publication wakes parked owner before timeout");
    consumer.disarm();
    int status;
    check(waitpid(child, &status, 0) == child && !status, "final notification child");
    // Fast-rescan is an internal opt-in: a changed predicate may bypass FD
    // inspection. Production NIC loops owe a separate bounded lifetime check.
    consumer.capture();
    check(!producer.publish(), "fast rescan publication");
    pollfd invalid{INT32_MAX, POLLIN, POLLERR};
    bool fast_changed;
    check(
        !local.wait_many(local.observe(), &peer, 1, &invalid, 1, deadline(), fast_changed, true) &&
            fast_changed && !invalid.revents,
        "changed event avoids kernel FD inspection");
    check(local.wait_many(local.observe(), &peer, 1, &invalid, 1, deadline(), fast_changed) == 1 &&
              (invalid.revents & POLLNVAL),
          "ordinary multi wait still inspects FDs");
    close(control[1]);
    consumer.capture();
    bool changed;
    check(local.wait_many(local.observe(), &peer, 1, &fd, 1, deadline(), changed) == 1 &&
              (fd.revents & POLLHUP),
          "multi idle closure");
    close(control[0]);
    munmap(alias, 4096);
    munmap(own, 4096);
    close(object);
    puts("userspace: independent directional events and multi-word waits passed");
}

void wide_event_vector() {
    constexpr unsigned count = TUNIX_EVENT_VECTOR_MAX_WORDS;
    const int object = tunix_shm_create(4096, O_CLOEXEC);
    check(object >= 0, "wide vector backing");
    auto* owner =
        static_cast<uint64_t*>(mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, object, 0));
    auto* alias =
        static_cast<const uint64_t*>(mmap(nullptr, 4096, PROT_READ, MAP_SHARED, object, 0));
    check(owner != MAP_FAILED && alias != MAP_FAILED, "wide vector aliases");
    tunix_event_spec specs[count];
    for (unsigned i = 0; i < count; ++i)
        specs[i] = {uintptr_t(&alias[i]), 0};
    uint64_t bits[2]{};
    tunix_event_wait_vector request{3, sizeof(request), uintptr_t(specs), count, 0, 0, 0,
                                    0, uintptr_t(bits)};
    __atomic_store_n(&owner[8], uint64_t(1), __ATOMIC_RELEASE);
    __atomic_store_n(&owner[64], uint64_t(2), __ATOMIC_RELEASE);
    __atomic_store_n(&owner[127], uint64_t(3), __ATOMIC_RELEASE);
    check(!tunix_wait_events_vector(&request) && bits[0] == (1ull << 8) &&
              bits[1] == (1ull | 1ull << 63),
          "wide vector exact bitmap");
    request.event_count = count + 1;
    check(tunix_wait_events_vector(&request) == -1 && errno == EINVAL, "wide vector count bound");
    request.event_count = count;
    request.ready_words = uintptr_t(alias);
    check(tunix_wait_events_vector(&request) == -1 && errno == EFAULT,
          "wide vector readonly copyout");
    request.ready_words = uintptr_t(bits);
    const auto last = specs[count - 1];
    uint64_t private_word = 0;
    specs[count - 1].address = uintptr_t(&private_word);
    check(tunix_wait_events_vector(&request) == -1 && errno == EINVAL,
          "wide vector late invalid admission");
    specs[count - 1] = last;
    specs[8].expected = 1;
    specs[64].expected = 2;
    specs[count - 1].expected = 3;
    pthread_t producer;
    check(!pthread_create(
              &producer, nullptr,
              [](void* context) -> void* {
                  auto& word = *static_cast<uint64_t*>(context);
                  const timespec delay{0, 10000000};
                  nanosleep(&delay, nullptr);
                  __atomic_store_n(&word, uint64_t(4), __ATOMIC_RELEASE);
                  check(futex(reinterpret_cast<uint32_t*>(&word), TU_FUTEX_WAKE, 1, nullptr) >= 0,
                        "wide vector shared wake");
                  return nullptr;
              },
              &owner[count - 1]),
          "wide vector producer");
    request.deadline_ns = deadline();
    check(!tunix_wait_events_vector(&request) && !bits[0] && bits[1] == (1ull << 63) &&
              monotonic_ns() < request.deadline_ns,
          "wide vector high-slot wake");
    check(!pthread_join(producer, nullptr), "wide vector producer join");
    munmap(const_cast<uint64_t*>(alias), 4096);
    munmap(owner, 4096);
    close(object);
    puts("userspace: 128-predicate event vectors and high-slot wake passed");
}

void handler(int) {}

void* interrupt(void* pointer) {
    const timespec delay{0, 10000000};
    nanosleep(&delay, nullptr);
    check(!tgkill(getpid(), *static_cast<pid_t*>(pointer), SIGUSR1), "interrupt waiter");
    return nullptr;
}
}

extern "C" void event_wait_tests(int mode) {
    using namespace tunix::service;
    set_deadlines();
    const int object = tunix_shm_create(4096, O_CLOEXEC);
    check(object >= 0, "shared allocation");
    auto* state = static_cast<EventState*>(
        mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, object, 0));
    check(state != MAP_FAILED, "shared mapping");
    SharedEvent event{*state};
    tunix_sync_stats stats{};
    tunix_sync_get_stats(&stats, 1);
    bool changed;
    check(!event.wait(0, nullptr, 0, 0, changed) && !changed, "expired wait");
    check(!event.publish() && !event.wait(0, nullptr, 0, 0, changed) && changed,
          "prechanged event");
    tunix_event_wait raw{1, sizeof(raw), uintptr_t(state), 1, 0, 0, 0, 0, 0, 0};
    raw.flags = 1;
    check(tunix_wait_events(&raw) == -1 && errno == EINVAL, "reserved flags");
    raw.flags = 0;
    raw.event_address = 1;
    check(tunix_wait_events(&raw) == -1 && errno == EINVAL, "alignment");
    raw.event_address = 0;
    check(tunix_wait_events(&raw) == -1 && errno == EFAULT, "bad event pointer");
    uint64_t private_word = 0;
    raw.event_address = uintptr_t(&private_word);
    check(tunix_wait_events(&raw) == -1 && errno == EINVAL, "private backing refused");
    // Deterministic delayed-producer ordering: publication preceded capture,
    // but its notification arrives after a NEW arm, before kernel enrollment.
    // It must leave that arm intact for a later publication. Producer-side
    // exchange-to-zero formerly stranded all future work in exactly this gap.
    __atomic_store_n(&state->armed, 1u, __ATOMIC_SEQ_CST);
    check(!event.notify() && __atomic_load_n(&state->armed, __ATOMIC_ACQUIRE) == 1,
          "delayed notification preserves new consumer arm");
    __atomic_store_n(&state->armed, 0u, __ATOMIC_SEQ_CST);
    // The upper half participates in the predicate, even though hardware
    // monitor helpers use the low word only as a bounded polling hint.
    __atomic_store_n(&state->sequence, uint64_t(1) << 32, __ATOMIC_RELEASE);
    raw.event_address = uintptr_t(state);
    raw.expected = 0;
    check(!tunix_wait_events(&raw) && raw.event_ready, "full-width predicate");
    __atomic_store_n(&state->sequence, uint64_t(1), __ATOMIC_RELEASE);
    // A read-only request can be copied in but not completed. Failed copyout
    // must drop every subscription/key pin and leave the shared event intact.
    auto* read_only = static_cast<tunix_event_wait*>(
        mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    check(read_only != MAP_FAILED, "copyout fixture");
    *read_only = {1, sizeof(raw), uintptr_t(state), 0, 0, 0, 0, 0, 0, 0};
    check(!mprotect(read_only, 4096, PROT_READ), "protect request");
    for (unsigned i = 0; i < 32; ++i)
        check(tunix_wait_events(read_only) == -1 && errno == EFAULT, "copyout rollback");
    munmap(read_only, 4096);
    int control[2];
    check(!pipe2(control, O_NONBLOCK | O_CLOEXEC), "control pipe");
    pollfd fd{control[0], POLLIN, 0};
    check(write(control[1], "x", 1) == 1, "publish control");
    check(event.wait(1, &fd, 1, deadline(), changed) == 1 && !changed && (fd.revents & POLLIN),
          "control wins unchanged event");
    char byte;
    check(read(control[0], &byte, 1) == 1, "drain control");
    {
        constexpr unsigned count = 1031;
        rlimit previous{};
        check(!getrlimit(RLIMIT_NOFILE, &previous), "read combined wait descriptor limit");
        const rlimit enlarged{count, previous.rlim_max < count ? count : previous.rlim_max};
        check(!setrlimit(RLIMIT_NOFILE, &enlarged), "admit a poll set beyond 1024");
        auto* descriptors = static_cast<pollfd*>(calloc(count + 1, sizeof(pollfd)));
        check(descriptors, "allocate combined wait descriptor fixture");
        for (unsigned i = 0; i < count; ++i)
            descriptors[i].fd = -1;
        descriptors[count - 1] = {control[0], POLLIN, 0};
        check(write(control[1], "x", 1) == 1, "publish to wide poll set");
        check(event.wait(1, descriptors, count, 0, changed) == 1 && !changed &&
                  (descriptors[count - 1].revents & POLLIN),
              "combined wait reports high-index readiness");
        check(event.wait(1, descriptors, count + 1, 0, changed) == -1 && errno == EINVAL,
              "combined wait enforces RLIMIT_NOFILE");
        check(read(control[0], &byte, 1) == 1, "drain wide poll set");
        free(descriptors);
        check(!setrlimit(RLIMIT_NOFILE, &previous), "restore combined wait descriptor limit");
    }
    const int limited = dup(control[0]);
    check(limited >= 0 && !tunix_fd_rights_limit(limited, TU_RIGHT_READ), "attenuate poll rights");
    fd.fd = limited;
    check(event.wait(1, &fd, 1, 0, changed) == -1 && errno == EPERM,
          "combined wait preserves FD rights");
    close(limited);
    const int duplicate = dup(control[1]);
    check(duplicate >= 0, "duplicate producer endpoint");
    close(control[1]);
    control[1] = duplicate;
    fd.fd = control[0];
    check(!event.wait(event.observe(), &fd, 1, 0, changed) && !fd.revents,
          "retained writer prevents false hangup");
    fd.fd = control[0];

    struct sigaction action{}, old{};
    action.sa_handler = handler;
    action.sa_flags = SA_RESTART;
    check(!sigaction(SIGUSR1, &action, &old), "signal disposition");
    pid_t tid = gettid();
    pthread_t interrupter;
    check(!pthread_create(&interrupter, nullptr, interrupt, &tid), "signal thread");
    check(event.wait(event.observe(), &fd, 1, deadline(), changed) == -1 && errno == EINTR,
          "combined wait interruptible despite SA_RESTART");
    check(!pthread_join(interrupter, nullptr) && !sigaction(SIGUSR1, &old, nullptr),
          "signal cleanup");

    // Child remaps the same object at a different VA and publishes while the
    // parent races hardware waiting and kernel enrollment. No periodic polling.
    const pid_t child = fork();
    check(child >= 0, "producer fork");
    if (!child) {
        close(control[0]);
        auto* alias = static_cast<EventState*>(
            mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, object, 0));
        check(alias != MAP_FAILED && alias != state, "independent alias");
        check(!munmap(state, 4096), "retire original alias");
        SharedEvent producer{*alias};
        for (unsigned i = 0; i < 256; ++i) {
            const timespec delay{0, 100000};
            nanosleep(&delay, nullptr);
            check(!producer.publish(), "publish from alias");
        }
        munmap(alias, 4096);
        close(control[1]);
        close(object);
        _exit(0);
    }
    close(control[1]);
    for (;;) {
        const auto expected = event.observe();
        if (expected == 257)
            break;
        const auto result = event.wait(expected, &fd, 1, deadline(), changed);
        check(result >= 0 && (changed || fd.revents), "event/control race progresses");
    }
    int status;
    check(waitpid(child, &status, 0) == child && status == 0, "producer collected");
    check(event.wait(event.observe(), &fd, 1, deadline(), changed) == 1 && (fd.revents & POLLHUP),
          "idle control closure");
    close(control[0]);
    independent_events(state);
    wide_event_vector();
    fanout(state);
    munmap(state, 4096);
    close(object);
    tunix_sync_get_stats(&stats, 0);
    check((mode != TUNIX_SYNC_MWAITX && mode != TUNIX_SYNC_WAITPKG) ||
              (stats.hardware_attempts && !stats.pauses),
          "required event hardware execution");
    printf("event-wait: mode=%d hardware=%llu pauses=%llu\n", mode,
           (unsigned long long)stats.hardware_attempts, (unsigned long long)stats.pauses);
    const char done[] = "userspace: combined event/FD wait, aliases and retirement passed\n";
    write(1, done, sizeof(done) - 1);
}
#endif
