#include <unistd.h>
#include <sys/time.h>
#include <sys/wait.h>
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

unsigned delivered() { return unsigned(__atomic_load_n(&alarms, __ATOMIC_ACQUIRE)); }
void reset() { __atomic_store_n(&alarms, 0, __ATOMIC_RELEASE); }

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
          (signal ? WIFSIGNALED(status) && WTERMSIG(status) == signal :
                    WIFEXITED(status) && !WEXITSTATUS(status)), "child result");
}

void* thread_timer(void*) {
    itimerval value;
    check(!getitimer(ITIMER_REAL, &value) && value.it_value.tv_sec > 0,
          "threads share timer");
    check(alarm(0) == 2, "sibling cancellation");
    set(20000);
    await(1);
    check(__atomic_load_n(&recipient, __ATOMIC_ACQUIRE) == gettid(), "unmasked sibling receives process signal");
    return nullptr;
}

void* replace_timer(void*) {
    for (unsigned i = 0; i < 40; ++i) {
        set(1, 1000);
        set(0);
    }
    return nullptr;
}
}

extern "C" void libc_itimer_tests() {
    struct sigaction action{}, saved;
    action.sa_handler = handler;
    check(!sigaction(SIGALRM, &action, &saved), "install handler");
    check(!alarm(0), "initially disarmed");
    itimerval value;
    check(!getitimer(ITIMER_REAL, &value) && !value.it_value.tv_sec &&
          !value.it_value.tv_usec && !value.it_interval.tv_sec, "initial snapshot");
    check(getitimer(ITIMER_VIRTUAL, &value) == -1 && errno == ENOTSUP &&
          getitimer(ITIMER_PROF, &value) == -1 && errno == ENOTSUP &&
          getitimer(3, &value) == -1 && errno == EINVAL, "unsupported selectors");
    check(getitimer(ITIMER_REAL, nullptr) == -1 && errno == EFAULT &&
          setitimer(ITIMER_REAL, nullptr, nullptr) == -1 && errno == EFAULT,
          "checked pointer boundaries");
    const itimerval bad[] = {{{0, 0}, {-1, 0}}, {{0, 0}, {0, -1}},
        {{0, 1000000}, {0, 1}}, {{-1, 0}, {0, 1}}, {{0, 0}, {INT64_MAX, 0}}};
    for (const auto& input : bad)
        check(setitimer(ITIMER_REAL, &input, nullptr) == -1 && errno == EINVAL,
              "invalid duration");
    check(!alarm(2) && !getitimer(ITIMER_REAL, &value) && value.it_value.tv_sec == 1 &&
          value.it_value.tv_usec > 0, "alarm shares interval timer");
    const itimerval off{};
    check(setitimer(ITIMER_REAL, &off, reinterpret_cast<itimerval*>(1)) == -1 &&
          errno == EFAULT && alarm(0) == 2, "failed old copy preserves timer");
    set(0, 12345);
    check(!getitimer(ITIMER_REAL, &value) && !value.it_value.tv_usec &&
          value.it_interval.tv_usec == 12345, "disarmed interval retained");
    itimerval old;
    check(!setitimer(ITIMER_REAL, &off, &old) && old.it_interval.tv_usec == 12345,
          "old interval returned before replacement");

    reset();
    const auto start = now();
    set(20000);
    await(1);
    check(now() >= start + 20000000 && !getitimer(ITIMER_REAL, &value) &&
          !value.it_value.tv_sec && !value.it_value.tv_usec, "one-shot never early");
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
    check(!pthread_create(&accepting, nullptr, accept_alarm, &mask) &&
          !nanosleep(&park, nullptr) && !pthread_kill(accepting, SIGALRM),
          "pthread_kill publishes to a blocked thread's synchronous waiter");
    void* accepted = nullptr;
    check(!pthread_join(accepting, &accepted) && uintptr_t(accepted) == 1 &&
          pthread_kill(accepting, 0) == ESRCH, "pthread_kill lifetime and target");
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
        check(!tunix_syscall6(TU_THREAD_AFFINITY, TU_AFFINITY_SET, uintptr_t(&placement), 0, 0, 0, 0),
              "select timer owner CPU");
        check(!alarm(2), "arm before migration");
        placement.mask = rest & -rest;
        check(!tunix_syscall6(TU_THREAD_AFFINITY, TU_AFFINITY_SET, uintptr_t(&placement), 0, 0, 0, 0) &&
              alarm(0) == 2, "remote owner cancellation after migration");
        placement.mask = original.mask;
        check(!tunix_syscall6(TU_THREAD_AFFINITY, TU_AFFINITY_SET, uintptr_t(&placement), 0, 0, 0, 0),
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
            for (;;) pause();
        }
        child_status(child, SIGALRM);
    }
    // Rapid expiry/cancel races exercise queued and executing ownership; exit
    // leaves a long timer enrolled so the reaper must synchronously retire it.
    for (unsigned i = 0; i < 12; ++i) {
        child = fork();
        check(child >= 0, "retirement child");
        if (!child) {
            check(!pthread_create(&worker, nullptr, replace_timer, nullptr), "racing replace worker");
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
