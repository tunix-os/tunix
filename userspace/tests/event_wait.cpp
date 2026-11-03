#include <tunix/ipc.h>
#include <tunix/capability.h>
#include "../services/shared_event.hpp"
#include <pthread.h>
#include <tunix/sync.h>
#include <stdio.h>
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
uint64_t deadline() {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return uint64_t(now.tv_sec) * 1000000000 + now.tv_nsec + 2000000000;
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
    const int object = tunix_shm_create(4096, O_CLOEXEC);
    check(object >= 0, "shared allocation");
    auto* state = static_cast<EventState*>(mmap(nullptr, 4096, PROT_READ | PROT_WRITE,
                                                MAP_SHARED, object, 0));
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
    // The upper half participates in the predicate, even though hardware
    // monitor helpers use the low word only as a bounded polling hint.
    __atomic_store_n(&state->sequence, uint64_t(1) << 32, __ATOMIC_RELEASE);
    raw.event_address = uintptr_t(state);
    raw.expected = 0;
    check(!tunix_wait_events(&raw) && raw.event_ready, "full-width predicate");
    __atomic_store_n(&state->sequence, uint64_t(1), __ATOMIC_RELEASE);
    // A read-only request can be copied in but not completed. Failed copyout
    // must drop every subscription/key pin and leave the shared event intact.
    auto* read_only = static_cast<tunix_event_wait*>(mmap(nullptr, 4096,
        PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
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
        auto* alias = static_cast<EventState*>(mmap(nullptr, 4096, PROT_READ | PROT_WRITE,
                                                    MAP_SHARED, object, 0));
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
        if (expected == 257) break;
        const auto result = event.wait(expected, &fd, 1, deadline(), changed);
        check(result >= 0 && (changed || fd.revents), "event/control race progresses");
    }
    int status;
    check(waitpid(child, &status, 0) == child && status == 0, "producer collected");
    check(event.wait(event.observe(), &fd, 1, deadline(), changed) == 1 &&
              (fd.revents & POLLHUP), "idle control closure");
    close(control[0]);
    munmap(state, 4096);
    close(object);
    tunix_sync_get_stats(&stats, 0);
    check((mode != TUNIX_SYNC_MWAITX && mode != TUNIX_SYNC_WAITPKG) ||
              (stats.hardware_attempts && !stats.pauses), "required event hardware execution");
    printf("event-wait: mode=%d hardware=%llu pauses=%llu\n", mode,
           (unsigned long long)stats.hardware_attempts, (unsigned long long)stats.pauses);
    const char done[] = "userspace: combined event/FD wait, aliases and retirement passed\n";
    write(1, done, sizeof(done) - 1);
}
#endif
