// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <unistd.h>
#include <sys/time.h>
#include <sys/signalfd.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <signal.h>
#include <time.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <tunix/affinity.h>

#if TUNIX_SELF_TESTS
namespace {
sig_atomic_t alarms, recipient;
static_assert(__atomic_always_lock_free(sizeof(sig_atomic_t), nullptr));

void* accept_alarm(void* raw) {
    const auto& mask = *static_cast<const sigset_t*>(raw);
    const timespec limit{1, 0};
    siginfo_t info{};
    const int result = sigtimedwait(&mask, &info, &limit);
    return reinterpret_cast<void*>(uintptr_t(result == SIGALRM && info.si_pid == getpid()));
}

unsigned delivered() {
    return unsigned(__atomic_load_n(&alarms, __ATOMIC_ACQUIRE));
}

void reset() {
    __atomic_store_n(&alarms, 0, __ATOMIC_RELEASE);
}

void check(bool okay, const char* label) {
    if (!okay) {
        dprintf(2, "process-timer: FAILED %s errno=%d\n", label, errno);
        _exit(104);
    }
}

uint64_t now() {
    timespec value;
    check(!clock_gettime(CLOCK_MONOTONIC, &value), "clock");
    return uint64_t(value.tv_sec) * 1000000000 + value.tv_nsec;
}

void handler(int) {
    // A process signal can select different threads during the cancellation
    // races below. Lock-free atomics cover both asynchronous and thread access.
    __atomic_store_n(&recipient, gettid(), __ATOMIC_RELAXED);
    __atomic_fetch_add(&alarms, 1, __ATOMIC_RELEASE);
}

void set(unsigned us, unsigned period = 0) {
    itimerval value{{0, period}, {0, us}};
    check(!setitimer(ITIMER_REAL, &value, nullptr), "set timer");
}

void settle(unsigned us) {
    timespec value{0, long(us) * 1000};
    while (nanosleep(&value, &value) == -1)
        check(errno == EINTR, "settle interrupted sleep");
}

void await(unsigned count) {
    const auto limit = now() + 2000000000;
    while (delivered() < count && now() < limit)
        settle(1000);
    check(delivered() >= count, "bounded signal delivery");
}

void child_status(pid_t child, int signal = 0) {
    int status;
    check(waitpid(child, &status, 0) == child &&
              (signal ? WIFSIGNALED(status) && WTERMSIG(status) == signal
                      : WIFEXITED(status) && !WEXITSTATUS(status)),
          "child result");
}

int limit_report;

void cpu_limit_warning(int signo, siginfo_t* info, void*) {
    const char outcome = signo == SIGXCPU && info->si_code == SI_KERNEL ? 'w' : '?';
    if (write(limit_report, &outcome, 1) != 1)
        _exit(104);
}

void* burn_cpu(void*) {
    for (;;)
        asm volatile("pause");
}

void cpu_limits() {
    rlimit unlimited;
    check(!getrlimit(RLIMIT_CPU, &unlimited) && unlimited.rlim_cur == RLIM_INFINITY &&
              unlimited.rlim_max == RLIM_INFINITY,
          "initial CPU limits");

    int reports[2];
    check(!pipe(reports), "CPU limit report pipe");
    auto child = fork();
    check(child >= 0, "fork CPU limit fixture");
    if (!child) {
        close(reports[0]);
        limit_report = reports[1];
        const rlimit bad{4, 3}, finite{1, 3};
        check(setrlimit(RLIMIT_CPU, &bad) == -1 && errno == EINVAL &&
                  setrlimit(RLIMIT_CPU, nullptr) == -1 && errno == EFAULT &&
                  !setrlimit(RLIMIT_CPU, &finite),
              "checked CPU limit mutation");
        const auto inherited = fork();
        check(inherited >= 0, "fork with active CPU limit");
        if (!inherited) {
            rlimit value;
            check(!getrlimit(RLIMIT_CPU, &value) && value.rlim_cur == 1 && value.rlim_max == 3 &&
                      !setrlimit(RLIMIT_CPU, &unlimited),
                  "fork CPU limit inheritance and disarm");
            _exit(0);
        }
        child_status(inherited);

        check(!setuid(1234) && setrlimit(RLIMIT_CPU, &unlimited) == -1 && errno == EPERM,
              "unprivileged cannot raise CPU hard limit");
        struct sigaction action{};
        action.sa_sigaction = cpu_limit_warning;
        action.sa_flags = SA_SIGINFO;
        check(!sigaction(SIGXCPU, &action, nullptr), "catch CPU warning");
        const timespec sleep{1, 100000000};
        check(!nanosleep(&sleep, nullptr), "parked process does not spend CPU budget");
        check(write(limit_report, "p", 1) == 1, "report CPU limit after sleep");
        alarm(8);
        pthread_t worker;
        check(!pthread_create(&worker, nullptr, burn_cpu, nullptr), "second CPU consumer");
        burn_cpu(nullptr);
    }
    close(reports[1]);
    char outcome;
    check(read(reports[0], &outcome, 1) == 1 && outcome == 'p', "no warning during idle time");
    unsigned warnings = 0;
    while (read(reports[0], &outcome, 1) == 1) {
        check(outcome == 'w', "SIGXCPU reports a kernel-generated warning");
        ++warnings;
    }
    close(reports[0]);
    child_status(child, SIGKILL);
    check(warnings > 0, "warning before hard CPU limit killed the group");

    child = fork();
    check(child >= 0, "fork CPU limit exec fixture");
    if (!child) {
        const rlimit finite{1, RLIM_INFINITY};
        check(!setrlimit(RLIMIT_CPU, &finite), "set CPU limit before exec");
        const auto inherited = fork();
        check(inherited >= 0, "fork finite CPU budget");
        if (!inherited) {
            while (clock() < CLOCKS_PER_SEC / 8)
                asm volatile("pause");
            execl("/bin/child", "child", "cpu-limit", static_cast<char*>(nullptr));
            _exit(104);
        }
        child_status(inherited, SIGXCPU);
        _exit(0);
    }
    child_status(child);

    child = fork();
    check(child >= 0, "fork already exhausted CPU budget");
    if (!child) {
        alarm(8);
        const rlimit zero{0, 0};
        check(!setrlimit(RLIMIT_CPU, &zero), "set zero CPU budget");
        burn_cpu(nullptr);
    }
    child_status(child, SIGKILL);
    puts("userspace: CPU limits, inheritance, idle accounting and signals passed");
}

void* thread_timer(void*) {
    itimerval value;
    check(!getitimer(ITIMER_REAL, &value) && value.it_value.tv_sec > 0, "threads share timer");
    check(alarm(0) == 2, "sibling cancellation");
    set(20000);
    await(1);
    check(__atomic_load_n(&recipient, __ATOMIC_ACQUIRE) == gettid(),
          "unmasked sibling receives process signal");
    return nullptr;
}

void* replace_timer(void*) {
    for (unsigned i = 0; i < 40; ++i) {
        set(1, 1000);
        set(0);
    }
    return nullptr;
}

unsigned callbacks;
alignas(16) uint8_t callback_stack[32768];

void callback_body(union sigval payload) {
    check(pthread_self() && payload.sival_int == 58, "callback pthread and payload");
    __atomic_fetch_add(&callbacks, 1, __ATOMIC_RELEASE);
}

void await_callbacks(unsigned expected) {
    const auto limit = now() + 3000000000;
    while (__atomic_load_n(&callbacks, __ATOMIC_ACQUIRE) < expected && now() < limit)
        settle(1000);
    check(__atomic_load_n(&callbacks, __ATOMIC_ACQUIRE) == expected, "callback count");
}

void thread_notifications() {
    const itimerspec shot{{0, 0}, {0, 1000000}};
    sigevent event{};
    event.sigev_notify = SIGEV_THREAD;
    event.sigev_notify_function = callback_body;
    event.sigev_value.sival_int = 58;
    timer_t timers[64];
    for (auto& timer : timers)
        check(!timer_create(CLOCK_MONOTONIC, &event, &timer), "grow callback registry");

    const pid_t child = fork();
    check(child >= 0, "fork callback receiver");
    if (!child) {
        itimerspec state;
        check(timer_gettime(timers[0], &state) == -1 && errno == EINVAL,
              "callback timer absent in fork child");
        // With no libc receiver, leave the kernel notification pending across
        // several expirations, then consume it and the retirement marker.
        tunix_sigevent native{1, TU_SIGEV_THREAD, 0};
        timer_t raw;
        check(!tunix_syscall6(TU_POSIX_TIMER, TU_TIMER_CREATE, CLOCK_MONOTONIC, 0,
                              uintptr_t(&native), uintptr_t(&raw), 0),
              "native callback timer");
        const itimerspec periodic{shot.it_value, shot.it_value};
        const itimerspec inactive{};
        check(!timer_settime(raw, 0, &periodic, nullptr), "arm callback with overruns");
        settle(15000);
        check(!timer_settime(raw, 0, &inactive, nullptr), "disarm native callback timer");
        check(tunix_syscall6(TU_CALLBACK_EVENT, TU_CALLBACK_WAIT, 0, 0, 0, 0, 0) == 1 &&
                  timer_getoverrun(raw) > 0 && !timer_delete(raw) &&
                  tunix_syscall6(TU_CALLBACK_EVENT, TU_CALLBACK_WAIT, 0, 0, 0, 0, 0) ==
                      long(1 | TU_CALLBACK_WITHDRAWN),
              "coalesced token and ordered retirement");
        timer_t own;
        check(!timer_create(CLOCK_MONOTONIC, &event, &own) &&
                  !timer_settime(own, 0, &shot, nullptr),
              "child enrolls fresh callback");
        await_callbacks(1);
        // The disarmed timer still owns a registered receiver. It must not
        // keep the process alive after the last application thread exits.
        pthread_exit(nullptr);
    }
    child_status(child);
    const pid_t replacing = fork();
    check(replacing >= 0, "fork callback exec test");
    if (!replacing) {
        timer_t pending;
        check(!timer_create(CLOCK_MONOTONIC, &event, &pending) && pending == 1,
              "start receiver before exec");
        settle(5000);
        execl("/bin/child", "child", "callback-exec", static_cast<char*>(nullptr));
        _exit(99);
    }
    child_status(replacing);
    for (unsigned i = 0; i < 10; ++i)
        check(!timer_settime(timers[6 * i], 0, &shot, nullptr), "arm timer among many sources");
    await_callbacks(10);
    for (auto timer : timers)
        check(!timer_delete(timer), "withdraw callback token");

    pthread_attr_t attributes;
    check(!pthread_attr_init(&attributes) &&
              !pthread_attr_setstack(&attributes, callback_stack, sizeof(callback_stack)),
          "prepare notification attributes");
    event.sigev_notify_attributes = &attributes;
    event.sigev_notify_function = [](union sigval payload) {
        volatile uint8_t local = 0;
        const auto address = uintptr_t(&local), base = uintptr_t(callback_stack);
        check(address >= base && address - base < sizeof(callback_stack), "copied callback stack");
        sigset_t mask;
        check(!pthread_sigmask(SIG_SETMASK, nullptr, &mask) && sigismember(&mask, SIGUSR2) == 1,
              "callback signal mask inherited at registration");
        callback_body(payload);
    };
    sigset_t mask, previous;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR2);
    timer_t wall;
    check(!pthread_sigmask(SIG_BLOCK, &mask, &previous) &&
              !timer_create(CLOCK_REALTIME, &event, &wall) && !pthread_attr_destroy(&attributes) &&
              !pthread_sigmask(SIG_SETMASK, &previous, nullptr),
          "snapshot callback attributes");
    itimerspec absolute{};
    check(!clock_gettime(CLOCK_REALTIME, &absolute.it_value) &&
              !timer_settime(wall, TIMER_ABSTIME, &absolute, nullptr),
          "arm wall callback");
    await_callbacks(11);
    check(!timer_delete(wall), "delete delivered wall timer");
    puts("userspace: SIGEV_THREAD timer delivery, attributes, growth and fork passed");
}
}

// Exercise the same descriptor paths used by event-driven native clients.
// Verify readiness without a handler and consume a backlog in one read.
static void event_files() {
    sigset_t selected{}, previous{};
    sigemptyset(&selected);
    sigaddset(&selected, SIGRTMIN);
    check(!pthread_sigmask(SIG_BLOCK, &selected, &previous), "block descriptor signals");
    const int signals = signalfd(-1, &selected, SFD_CLOEXEC | SFD_NONBLOCK);
    signalfd_siginfo records[2]{};
    check(signals >= 0 && (fcntl(signals, F_GETFD) & FD_CLOEXEC) &&
              read(signals, records, sizeof(records)) == -1 && errno == EAGAIN,
          "empty nonblocking signal descriptor");
    union sigval value{};
    value.sival_int = 38;
    check(!sigqueue(getpid(), SIGRTMIN, value), "queue descriptor payload");
    value.sival_int = 52;
    check(!sigqueue(getpid(), SIGRTMIN, value), "queue second descriptor payload");
    pollfd watch{signals, POLLIN, 0};
    sigset_t empty{};
    sigemptyset(&empty);
    check(signalfd(signals, &empty, 0) == signals && !poll(&watch, 1, 0) &&
              signalfd(signals, &selected, 0) == signals && poll(&watch, 1, 0) == 1 &&
              (watch.revents & POLLIN),
          "descriptor mask updates readiness");
    check(read(signals, records, 1) == -1 && errno == EINVAL &&
              read(signals, records, sizeof(records)) == sizeof(records) &&
              records[0].ssi_signo == unsigned(SIGRTMIN) && records[0].ssi_int == 38 &&
              records[0].ssi_pid == unsigned(getpid()) && records[1].ssi_int == 52 &&
              !poll(&watch, 1, 0),
          "read whole pending records exactly once");
    check(!close(signals) && !pthread_sigmask(SIG_SETMASK, &previous, nullptr),
          "close signal descriptor");

    const int fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    uint64_t ticks{};
    itimerspec prior{}, state{};
    const itimerspec periodic{{0, 1000000}, {0, 2000000}}, off{};
    watch = {fd, POLLIN, 0};
    check(fd >= 0 && read(fd, &ticks, sizeof(ticks)) == -1 && errno == EAGAIN &&
              !timerfd_settime(fd, 0, &periodic, &prior) && !prior.it_value.tv_sec &&
              !prior.it_value.tv_nsec && poll(&watch, 1, 1000) == 1 && (watch.revents & POLLIN),
          "arm and wait for a timer descriptor");
    const timespec wait{0, 8000000};
    check(!nanosleep(&wait, nullptr) && !timerfd_gettime(fd, &state) &&
              state.it_interval.tv_nsec == periodic.it_interval.tv_nsec &&
              read(fd, &ticks, sizeof(ticks)) == sizeof(ticks) && ticks > 1 &&
              !timerfd_settime(fd, 0, &off, &prior) &&
              prior.it_interval.tv_nsec == periodic.it_interval.tv_nsec && !poll(&watch, 1, 0) &&
              !close(fd),
          "catch up and disarm periodic descriptor");
}

static void object_timers() {
    sigset_t mask, previous;
    sigemptyset(&mask);
    sigaddset(&mask, SIGALRM);
    sigaddset(&mask, SIGRTMIN);
    check(!pthread_sigmask(SIG_BLOCK, &mask, &previous), "block object timer signals");

    sigevent event{};
    event.sigev_notify = SIGEV_SIGNAL;
    event.sigev_signo = SIGRTMIN;
    event.sigev_value.sival_int = 71;
    timer_t timer = 0;
    check(!timer_create(CLOCK_MONOTONIC, &event, &timer) && timer,
          "create demand-funded monotonic timer");
    itimerspec state, periodic{{0, 1000000}, {0, 3000000}};
    check(timer_settime(timer, 0, &periodic, reinterpret_cast<itimerspec*>(1)) == -1 &&
              errno == EFAULT && !timer_gettime(timer, &state) && !state.it_value.tv_sec &&
              !state.it_value.tv_nsec,
          "bad old-value pointer preserves disarmed timer");
    check(!timer_settime(timer, 0, &periodic, &state) && !state.it_value.tv_sec &&
              !state.it_value.tv_nsec,
          "arm periodic timer and return previous state");
    const timespec elapsed{0, 25000000};
    const itimerspec disarmed{};
    check(!nanosleep(&elapsed, nullptr) && !timer_settime(timer, 0, &disarmed, nullptr),
          "allow blocked notifications to accumulate overruns");
    siginfo_t info{};
    const timespec limit{0, 500000000};
    check(sigtimedwait(&mask, &info, &limit) == SIGRTMIN && info.si_code == SI_TIMER &&
              info.si_value.sival_int == 71 && info.si_overrun > 0 &&
              timer_getoverrun(timer) == info.si_overrun,
          "one pending event captures periodic expirations");
    const timespec expired{};
    check(sigtimedwait(&mask, &info, &expired) == -1 && errno == EAGAIN,
          "periodic timer retains one signal record");
    const auto child = fork();
    check(child >= 0, "fork timer owner");
    if (!child) {
        check(timer_gettime(timer, &state) == -1 && errno == EINVAL,
              "fork child does not inherit timer IDs");
        _exit(0);
    }
    int status;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status) &&
              !timer_delete(timer) && timer_getoverrun(timer) == -1 && errno == EINVAL,
          "timer ID retires exactly once");

    check(!timer_create(CLOCK_MONOTONIC, nullptr, &timer), "default SIGALRM timer");
    const itimerspec one_shot{{0, 0}, {0, 2000000}};
    check(!timer_settime(timer, 0, &one_shot, nullptr) &&
              sigtimedwait(&mask, &info, &limit) == SIGALRM && info.si_code == SI_TIMER &&
              !timer_gettime(timer, &state) && !state.it_value.tv_nsec && !timer_delete(timer),
          "ordinary timer notification and one-shot expiry");

    timespec original, before, after;
    check(!clock_gettime(CLOCK_REALTIME, &original) && !clock_gettime(CLOCK_MONOTONIC, &before) &&
              !timer_create(CLOCK_REALTIME, &event, &timer),
          "create absolute UTC timer");
    itimerspec wall{{0, 0}, {original.tv_sec + 10, original.tv_nsec}};
    check(!timer_settime(timer, TIMER_ABSTIME, &wall, nullptr), "arm adjustable wall deadline");
    const int cancel = timerfd_create(CLOCK_REALTIME, TFD_NONBLOCK | TFD_CLOEXEC);
    check(cancel >= 0 &&
              !timerfd_settime(cancel, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &wall, nullptr),
          "arm cancelable wall descriptor");
    const timespec forward{original.tv_sec + 20, original.tv_nsec};
    check(!clock_settime(CLOCK_REALTIME, &forward) && !clock_gettime(CLOCK_MONOTONIC, &after),
          "step across absolute timer deadline");
    timespec restored{original.tv_sec + after.tv_sec - before.tv_sec,
                      original.tv_nsec + after.tv_nsec - before.tv_nsec};
    if (restored.tv_nsec < 0) {
        --restored.tv_sec;
        restored.tv_nsec += 1000000000;
    } else if (restored.tv_nsec >= 1000000000) {
        ++restored.tv_sec;
        restored.tv_nsec -= 1000000000;
    }
    check(!clock_settime(CLOCK_REALTIME, &restored) &&
              sigtimedwait(&mask, &info, &limit) == SIGRTMIN && info.si_code == SI_TIMER &&
              !timer_delete(timer) && !pthread_sigmask(SIG_SETMASK, &previous, nullptr),
          "forward step remains observable after a backward step");
    uint64_t ticks;
    check(read(cancel, &ticks, sizeof(ticks)) == -1 && errno == ECANCELED &&
              read(cancel, &ticks, sizeof(ticks)) == -1 && errno == EAGAIN && !close(cancel),
          "clock step cancels the absolute descriptor once");
    puts("userspace: native signal and timer descriptors passed");
    puts("userspace: POSIX timer objects, overruns, fork and UTC steps passed");
}

static uint64_t cpu_now(clockid_t clock) {
    timespec time;
    check(!clock_gettime(clock, &time), "read CPU clock");
    return uint64_t(time.tv_sec) * 1000000000 + time.tv_nsec;
}

static void cpu_timers() {
    constexpr int signal = SIGRTMIN + 2;
    sigset_t requested, previous;
    sigemptyset(&requested);
    sigaddset(&requested, signal);
    check(!pthread_sigmask(SIG_BLOCK, &requested, &previous), "block CPU timer signal");
    sigevent event{};
    event.sigev_notify = SIGEV_SIGNAL;
    event.sigev_signo = signal;
    event.sigev_value.sival_int = 123;
    constexpr uint64_t budget = 20000000;
    const itimerspec shot{{0, 0}, {0, budget}};
    const timespec empty{}, delivery_limit{2, 0};
    siginfo_t received;
    constexpr clockid_t clocks[]{CLOCK_THREAD_CPUTIME_ID, CLOCK_PROCESS_CPUTIME_ID};
    for (const auto clock : clocks) {
        timer_t timer;
        check(!timer_create(clock, &event, &timer) && !timer_settime(timer, 0, &shot, nullptr),
              "create and arm CPU timer");
        settle(60000); // Wall time exceeds the timer's entire CPU allowance.
        itimerspec remaining;
        check(!timer_gettime(timer, &remaining) && remaining.it_value.tv_nsec > 0 &&
                  sigtimedwait(&requested, &received, &empty) == -1 && errno == EAGAIN,
              "CPU timer remains armed across sleep");
        const auto start = cpu_now(clock);
        while (cpu_now(clock) - start < 2 * budget)
            asm volatile("pause");
        check(sigtimedwait(&requested, &received, &delivery_limit) == signal &&
                  received.si_code == SI_TIMER && received.si_value.sival_int == 123 &&
                  !timer_gettime(timer, &remaining) && !remaining.it_value.tv_nsec &&
                  !timer_delete(timer),
              "measured CPU use expires the one-shot");
    }

    unsigned running = 0;
    auto spinner = [](void* context) -> void* {
        auto* running = static_cast<unsigned*>(context);
        while (!__atomic_load_n(running, __ATOMIC_ACQUIRE))
            asm volatile("pause");
        return nullptr;
    };
    pthread_t sibling;
    clockid_t clock;
    check(!pthread_create(&sibling, nullptr, spinner, &running) &&
              !pthread_getcpuclockid(sibling, &clock),
          "resolve sibling's CPU clock");
    timer_t timer;
    check(!timer_create(clock, &event, &timer), "create sibling CPU timer");
    const auto absolute = cpu_now(clock) + budget;
    const itimerspec deadline{{0, 0}, {long(absolute / 1000000000), long(absolute % 1000000000)}};
    check(!timer_settime(timer, TIMER_ABSTIME, &deadline, nullptr) &&
              sigtimedwait(&requested, &received, &delivery_limit) == signal &&
              cpu_now(clock) >= absolute,
          "CPU-bound sibling expires absolute CPU deadline");
    check(!timer_settime(timer, 0, &shot, nullptr), "rearm sibling CPU timer");
    __atomic_store_n(&running, 1u, __ATOMIC_RELEASE);
    check(!pthread_join(sibling, nullptr), "retire watched sibling");
    itimerspec remaining;
    check(!timer_gettime(timer, &remaining) && !remaining.it_value.tv_nsec &&
              timer_settime(timer, 0, &shot, nullptr) == -1 && errno == ESRCH &&
              !timer_delete(timer),
          "dead CPU-clock owner disarms retained timer IDs");

    running = 0;
    pthread_t spinners[2];
    for (auto& worker : spinners)
        check(!pthread_create(&worker, nullptr, spinner, &running), "start aggregate clock worker");
    const itimerspec periodic{{0, 2000000}, {0, 2000000}}, disarmed{};
    check(!clock_getcpuclockid(0, &clock) && !timer_create(clock, &event, &timer),
          "resolve process CPU clock for a timer");
    const auto aggregate = cpu_now(clock);
    check(timer_settime(timer, 0, &periodic, reinterpret_cast<itimerspec*>(1)) == -1 &&
              errno == EFAULT && !timer_gettime(timer, &remaining) && !remaining.it_value.tv_nsec &&
              !timer_settime(timer, 0, &periodic, nullptr),
          "CPU timer leaves the old arm intact on failed copyout");
    while (cpu_now(clock) - aggregate < 3 * budget)
        settle(1000);
    check(!timer_settime(timer, 0, &disarmed, nullptr), "disarm periodic CPU timer");
    __atomic_store_n(&running, 1u, __ATOMIC_RELEASE);
    for (auto worker : spinners)
        check(!pthread_join(worker, nullptr), "join aggregate clock worker");
    check(sigtimedwait(&requested, &received, &delivery_limit) == signal &&
              received.si_overrun > 0 && timer_getoverrun(timer) == received.si_overrun &&
              sigtimedwait(&requested, &received, &empty) == -1 && errno == EAGAIN &&
              !timer_delete(timer) && !pthread_sigmask(SIG_SETMASK, &previous, nullptr),
          "parallel CPU use drives a single periodic notice with overruns");

    event.sigev_notify = SIGEV_NONE;
    timer_t shared_deadline[64];
    const auto due = cpu_now(clock) + budget;
    const itimerspec same{{0, 0}, {long(due / 1000000000), long(due % 1000000000)}};
    for (auto& item : shared_deadline)
        check(!timer_create(clock, &event, &item) &&
                  !timer_settime(item, TIMER_ABSTIME, &same, nullptr),
              "grow the ordered queue for a single CPU clock");
    while (cpu_now(clock) < due + budget)
        asm volatile("pause");
    for (auto item : shared_deadline) {
        const auto limit = now() + 2000000000;
        do {
            check(!timer_gettime(item, &remaining), "sample a shared-deadline timer");
            if (!remaining.it_value.tv_sec && !remaining.it_value.tv_nsec)
                break;
            sched_yield();
        } while (now() < limit);
        check(!remaining.it_value.tv_sec && !remaining.it_value.tv_nsec && !timer_delete(item),
              "drain and remove each timer at a shared CPU deadline");
    }
    puts("userspace: execution CPU timers, parked clocks and sibling retirement passed");
}

extern "C" void libc_itimer_tests() {
    event_files();
    object_timers();
    thread_notifications();
    cpu_timers();
    cpu_limits();
    struct sigaction action{}, saved;
    action.sa_handler = handler;
    check(!sigaction(SIGALRM, &action, &saved), "install handler");
    check(!alarm(0), "initially disarmed");
    itimerval value;
    check(!getitimer(ITIMER_REAL, &value) && !value.it_value.tv_sec && !value.it_value.tv_usec &&
              !value.it_interval.tv_sec,
          "initial snapshot");
    check(getitimer(ITIMER_VIRTUAL, &value) == -1 && errno == ENOTSUP &&
              getitimer(ITIMER_PROF, &value) == -1 && errno == ENOTSUP &&
              getitimer(3, &value) == -1 && errno == EINVAL,
          "unsupported selectors");
    check(getitimer(ITIMER_REAL, nullptr) == -1 && errno == EFAULT &&
              setitimer(ITIMER_REAL, nullptr, nullptr) == -1 && errno == EFAULT,
          "checked pointer boundaries");
    const itimerval bad[] = {{{0, 0}, {-1, 0}},
                             {{0, 0}, {0, -1}},
                             {{0, 1000000}, {0, 1}},
                             {{-1, 0}, {0, 1}},
                             {{0, 0}, {INT64_MAX, 0}}};
    for (const auto& input : bad)
        check(setitimer(ITIMER_REAL, &input, nullptr) == -1 && errno == EINVAL, "invalid duration");
    // An immediate observation can still round up to the full two seconds.
    check(
        !alarm(2) && !getitimer(ITIMER_REAL, &value) &&
            (value.it_value.tv_sec || value.it_value.tv_usec) &&
            (value.it_value.tv_sec < 2 || (value.it_value.tv_sec == 2 && !value.it_value.tv_usec)),
        "alarm shares interval timer");
    const itimerval off{};
    check(setitimer(ITIMER_REAL, &off, reinterpret_cast<itimerval*>(1)) == -1 && errno == EFAULT &&
              alarm(0) == 2,
          "failed old copy preserves timer");
    set(0, 12345);
    check(!getitimer(ITIMER_REAL, &value) && !value.it_value.tv_usec &&
              value.it_interval.tv_usec == 12345,
          "disarmed interval retained");
    itimerval old;
    check(!setitimer(ITIMER_REAL, &off, &old) && old.it_interval.tv_usec == 12345,
          "old interval returned before replacement");

    reset();
    const auto start = now();
    set(20000);
    await(1);
    check(now() >= start + 20000000 && !getitimer(ITIMER_REAL, &value) && !value.it_value.tv_sec &&
              !value.it_value.tv_usec,
          "one-shot never early");
    set(10000, 10000);
    await(4);
    set(0);

    sigset_t mask, previous, pending;
    sigemptyset(&mask);
    sigaddset(&mask, SIGALRM);
    check(!sigprocmask(SIG_BLOCK, &mask, &previous), "block alarms");
    reset();
    set(1000, 1000);
    settle(20000);
    check(!sigpending(&pending) && sigismember(&pending, SIGALRM) && !delivered(),
          "blocked periodic signal coalesces");
    set(0);
    check(!sigprocmask(SIG_SETMASK, &previous, nullptr) && delivered() == 1,
          "cancel preserves one pending signal");
    check(!pthread_sigmask(SIG_BLOCK, &mask, nullptr), "block for synchronous acceptance");
    const timespec immediate{};
    check(sigtimedwait(&mask, nullptr, &immediate) == -1 && errno == EAGAIN,
          "synchronous signal poll");
    set(10000);
    const timespec limit{1, 0};
    siginfo_t info{};
    check(sigtimedwait(&mask, &info, &limit) == SIGALRM && info.si_signo == SIGALRM &&
              delivered() == 1,
          "timer wakes synchronous signal waiter without a handler");
    int signo = 0;
    check(!raise(SIGALRM), "queue thread-directed signal");
    errno = EDOM;
    check(!sigwait(&mask, &signo) && signo == SIGALRM && errno == EDOM,
          "sigwait accepts thread-directed signal and preserves errno");
    pthread_t accepting;
    const timespec park{0, 5000000};
    check(!pthread_create(&accepting, nullptr, accept_alarm, &mask) && !nanosleep(&park, nullptr) &&
              !pthread_kill(accepting, SIGALRM),
          "pthread_kill publishes to a blocked thread's synchronous waiter");
    void* accepted = nullptr;
    check(!pthread_join(accepting, &accepted) && uintptr_t(accepted) == 1 &&
              pthread_kill(accepting, 0) == ESRCH,
          "pthread_kill lifetime and target");
    check(!pthread_sigmask(SIG_SETMASK, &previous, nullptr), "restore signal mask");
    action.sa_handler = SIG_IGN;
    check(!sigaction(SIGALRM, &action, nullptr), "ignore alarm");
    set(1000);
    settle(5000);
    check(!sigpending(&pending) && !sigismember(&pending, SIGALRM) && delivered() == 1,
          "ignored alarm discarded");
    action.sa_handler = handler;
    check(!sigaction(SIGALRM, &action, nullptr), "restore handler");

    // All calls below block rather than actively polling the timer deadline.
    for (unsigned operation = 0; operation < 4; ++operation) {
        int pipes[2];
        check(!pipe(pipes), "interruption pipe");
        uint32_t word = 0;
        char byte;
        pollfd descriptor{pipes[0], POLLIN, 0};
        timespec delay{2, 0};
        set(20000);
        int result;
        if (!operation)
            result = nanosleep(&delay, nullptr);
        else if (operation == 1)
            result = read(pipes[0], &byte, 1);
        else if (operation == 2)
            result = poll(&descriptor, 1, 2000);
        else
            result = futex(&word, TU_FUTEX_WAIT | TU_FUTEX_PRIVATE, 0, &delay);
        check(result == -1 && errno == EINTR, "alarm interrupts registered wait");
        check(!close(pipes[0]) && !close(pipes[1]), "close interruption pipe");
        set(0);
    }

    char terminal_byte;
    set(20000);
    check(read(STDIN_FILENO, &terminal_byte, 1) == -1 && errno == EINTR,
          "alarm interrupts terminal read");
    set(0);

    check(!sigprocmask(SIG_BLOCK, &mask, &previous), "block parent for thread delivery");
    reset();
    check(!alarm(2), "thread shared arm");
    // New threads inherit the mask; the worker must opt into receiving SIGALRM.
    pthread_t worker;
    auto entry = [](void* argument) -> void* {
        sigset_t mask;
        sigemptyset(&mask);
        sigaddset(&mask, SIGALRM);
        check(!sigprocmask(SIG_UNBLOCK, &mask, nullptr), "unblock worker");
        return thread_timer(argument);
    };
    check(!pthread_create(&worker, nullptr, entry, nullptr) && !pthread_join(worker, nullptr),
          "timer thread join");
    check(!sigprocmask(SIG_SETMASK, &previous, nullptr), "restore parent mask");
    set(0);

    tunix_thread_affinity original{};
    check(!tunix_syscall6(TU_THREAD_AFFINITY, TU_AFFINITY_GET, uintptr_t(&original), 0, 0, 0, 0),
          "migration mask");
    const auto first = original.mask & -original.mask;
    const auto rest = original.mask & ~first;
    if (rest) {
        tunix_thread_affinity placement{};
        placement.mask = first;
        check(
            !tunix_syscall6(TU_THREAD_AFFINITY, TU_AFFINITY_SET, uintptr_t(&placement), 0, 0, 0, 0),
            "select timer owner CPU");
        check(!alarm(2), "arm before migration");
        placement.mask = rest & -rest;
        check(!tunix_syscall6(TU_THREAD_AFFINITY, TU_AFFINITY_SET, uintptr_t(&placement), 0, 0, 0,
                              0) &&
                  alarm(0) == 2,
              "remote owner cancellation after migration");
        placement.mask = original.mask;
        check(
            !tunix_syscall6(TU_THREAD_AFFINITY, TU_AFFINITY_SET, uintptr_t(&placement), 0, 0, 0, 0),
            "restore scheduler-managed placement");
    }

    check(!alarm(2), "parent fork timer");
    auto child = fork();
    check(child >= 0, "fork timer child");
    if (!child) {
        check(!alarm(0), "fork child starts disarmed");
        _exit(0);
    }
    child_status(child);
    check(alarm(0) == 2, "child cancellation leaves parent armed");
    child = fork();
    check(child >= 0, "exec timer child");
    if (!child) {
        check(!alarm(2), "arm across exec");
        execl("/bin/child", "child", "interval-timer", static_cast<char*>(nullptr));
        _exit(99);
    }
    child_status(child);
    for (unsigned mode = 0; mode < 2; ++mode) {
        child = fork();
        check(child >= 0, "default signal child");
        if (!child) {
            action.sa_handler = mode ? handler : SIG_DFL;
            action.sa_flags = mode ? int(SA_RESETHAND) : 0;
            check(!sigaction(SIGALRM, &action, nullptr), "default or reset action");
            set(1000, mode ? 1000 : 0);
            for (;;)
                pause();
        }
        child_status(child, SIGALRM);
    }
    // Rapid expiry/cancel races exercise queued and executing ownership; exit
    // leaves a long timer enrolled so the reaper must synchronously retire it.
    for (unsigned i = 0; i < 12; ++i) {
        child = fork();
        check(child >= 0, "retirement child");
        if (!child) {
            check(!pthread_create(&worker, nullptr, replace_timer, nullptr),
                  "racing replace worker");
            replace_timer(nullptr);
            check(!pthread_join(worker, nullptr), "racing replace join");
            alarm(3600);
            _exit(0);
        }
        child_status(child);
    }
    set(0);
    check(!sigaction(SIGALRM, &saved, nullptr), "restore original disposition");
    puts("userspace: process timers, signals, waits, threads and fork/exec retirement passed");
}
#endif
