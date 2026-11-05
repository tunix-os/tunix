#include <sys/resource.h>
#include <pthread.h>
#include <stdio.h>
#if TUNIX_SELF_TESTS
extern "C" size_t __tunix_thread_storage(int);

namespace {
void check(bool ok, const char* message) {
    if (!ok) {
        write(2, "pthread: FAILED ", 16);
        write(2, message, strlen(message));
        write(2, "\n", 1);
        _exit(99);
    }
}

#include "thread_affinity.hpp"

alignas(64) __thread uint64_t initialized = 0x123456789abcdef0ull;
alignas(64) __thread uint8_t zeroed[137];
pthread_key_t key;
uint32_t destructor_calls;
uint32_t gate;

void destructor(void* value) {
    check(pthread_getspecific(key) == nullptr, "key cleared before destructor");
    __atomic_add_fetch(&destructor_calls, 1u, __ATOMIC_RELAXED);
    if (uintptr_t(value) < 9)
        check(!pthread_setspecific(key, reinterpret_cast<void*>(uintptr_t(value) + 1)),
              "destructor repopulation");
}

void* run(void* value) {
    check(initialized == 0x123456789abcdef0ull, "fresh initialized TLS");
    check(!(uintptr_t(&initialized) & 63), "TLS alignment");
    for (auto b : zeroed)
        check(b == 0, "fresh tbss");
    check(errno == 0, "fresh errno");
    sigset_t mask;
    check(!pthread_sigmask(SIG_SETMASK, nullptr, &mask) && sigismember(&mask, SIGUSR1),
          "inherited signal mask");
    uint16_t control;
    uint32_t mxcsr;
    asm volatile("fnstcw %0; stmxcsr %1" : "=m"(control), "=m"(mxcsr));
    check(control == 0x077f && mxcsr == 0x3f80, "inherited FP environment");
    uint32_t pkru, unused;
    asm volatile("rdpkru" : "=a"(pkru), "=d"(unused) : "c"(0));
    check(pkru == 0xc, "inherited PKRU");
    check(pthread_self() && pthread_equal(pthread_self(), pthread_self()), "thread identity");
    check(pthread_join(pthread_self(), nullptr) == EDEADLK, "self join");
    initialized = uintptr_t(value);
    zeroed[13] = 1;
    errno = 73;
    check(!pthread_setspecific(key, reinterpret_cast<void*>(1)), "key set");
    for (unsigned i = 0; i < 8; ++i)
        sched_yield();
    check(initialized == uintptr_t(value) && errno == 73 && zeroed[13] == 1, "TLS isolation");
    return value;
}

void* blocked(void* value) {
    while (!__atomic_load_n(&gate, __ATOMIC_ACQUIRE))
        futex(&gate, TU_FUTEX_WAIT | TU_FUTEX_PRIVATE, 0, nullptr);
    return value;
}

void open_gate() {
    __atomic_store_n(&gate, 1u, __ATOMIC_RELEASE);
    futex(&gate, TU_FUTEX_WAKE | TU_FUTEX_PRIVATE, INT32_MAX, nullptr);
}

struct Race {
    pthread_t victim;
    bool detach;
    int result;
};

void* compete(void* p) {
    auto& r = *static_cast<Race*>(p);
    r.result = r.detach ? pthread_detach(r.victim) : pthread_join(r.victim, nullptr);
    return nullptr;
}

void* fork_in_thread(void*) {
    const auto identity = pthread_self();
    const auto pid = fork();
    check(pid >= 0, "pthread fork");
    if (!pid) {
        check(pthread_self() == identity, "fork preserves pthread identity");
        pthread_t t;
        check(!pthread_create(&t, nullptr, blocked, nullptr) && !pthread_join(t, nullptr),
              "fork child recreates reaper and registry");
        _exit(0);
    }
    int status;
    check(waitpid(pid, &status, 0) == pid && !status, "pthread fork child");
    return nullptr;
}

void process_finalizer() {
    _exit(17); // Parent requires this status: last pthread_exit must run atexit.
}

__attribute__((noinline)) uintptr_t exhaust_stack(unsigned depth) {
    volatile uint8_t bytes[4096];
    bytes[0] = depth;
    const auto nested = depth ? exhaust_stack(depth - 1) : 0;
    return bytes[0] + nested;
}

void* overflow(void*) {
    return reinterpret_cast<void*>(exhaust_stack(32));
}

void* exit_initial(void* p) {
    void* result = nullptr;
    check(!pthread_join(uintptr_t(p), &result) && result == reinterpret_cast<void*>(0xabcdef01),
          "join initial thread");
    return nullptr;
}
}

extern "C" void pthread_tests() {
    const auto process = fork();
    check(process >= 0, "test fork");
    if (!process) {
        check(pthread_self() != 0, "fork survivor registration");
        affinity_test::run();
        // Exercise every failing step before the first worker is published.
        for (int fail = 0; fail < 8; ++fail) {
            const auto pid = fork();
            check(pid >= 0, "failure test fork");
            if (!pid) {
                const auto baseline = __tunix_thread_storage(fail);
                pthread_t rejected = 0;
                check(pthread_create(&rejected, nullptr, blocked, nullptr) == EAGAIN,
                      "injected create failure");
                check(__tunix_thread_storage(-1) == baseline, "creation rollback storage");
                _exit(0);
            }
            int status;
            check(waitpid(pid, &status, 0) == pid && !status, "rollback process");
        }
        const auto guard_child = fork();
        check(guard_child >= 0, "guard test fork");
        if (!guard_child) {
            pthread_attr_t guard;
            pthread_t t;
            check(!pthread_attr_init(&guard) &&
                      !pthread_attr_setstacksize(&guard, PTHREAD_STACK_MIN),
                  "guard attributes");
            check(!pthread_create(&t, &guard, overflow, nullptr), "guard thread");
            pthread_join(t, nullptr);
            _exit(98);
        }
        int guard_status;
        check(waitpid(guard_child, &guard_status, 0) == guard_child && WIFSIGNALED(guard_status) &&
                  WTERMSIG(guard_status) == SIGSEGV,
              "ordinary stack guard fault");
        sigset_t mask;
        sigemptyset(&mask);
        sigaddset(&mask, SIGUSR1);
        check(!pthread_sigmask(SIG_BLOCK, &mask, nullptr), "creator mask");
        const uint16_t control = 0x077f;
        const uint32_t mxcsr = 0x3f80;
        asm volatile("fldcw %0; ldmxcsr %1" : : "m"(control), "m"(mxcsr));
        asm volatile("wrpkru" : : "a"(0xcu), "c"(0), "d"(0) : "memory");
        initialized = 9;
        zeroed[0] = 7;
        errno = 61;
        check(!pthread_key_create(&key, destructor), "key create");
        for (unsigned round = 0; round < 32; ++round) {
            pthread_t threads[4];
            for (unsigned i = 0; i < 4; ++i)
                check(!pthread_create(&threads[i], nullptr, run,
                                      reinterpret_cast<void*>(0xfedcba9800000000ull + i)),
                      "create");
            for (unsigned i = 0; i < 4; ++i) {
                void* result = nullptr;
                check(!pthread_join(threads[i], &result) &&
                          uintptr_t(result) == 0xfedcba9800000000ull + i,
                      "pointer result/join");
                check(pthread_join(threads[i], nullptr) == ESRCH, "stale identity");
            }
        }
        check(destructor_calls == 128 * PTHREAD_DESTRUCTOR_ITERATIONS, "destructor bound");
        check(initialized == 9 && zeroed[0] == 7 && errno == 61, "creator TLS unchanged");
        check(!pthread_key_delete(key), "key delete");
        pthread_key_t replacement;
        check(!pthread_key_create(&replacement, nullptr) && replacement != key, "key generation");
        check(pthread_setspecific(key, nullptr) == EINVAL && !pthread_getspecific(key),
              "stale key");
        check(!pthread_key_delete(replacement), "replacement delete");

        pthread_attr_t a;
        check(!pthread_attr_init(&a), "attributes init");
        check(pthread_attr_setstacksize(&a, 1) == EINVAL, "small stack rejection");
        check(pthread_attr_setguardsize(&a, SIZE_MAX) == EINVAL, "guard overflow rejection");
        void* stack =
            mmap(nullptr, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        check(stack != MAP_FAILED && !pthread_attr_setstack(&a, stack, 65536), "caller stack");
        pthread_t t;
        gate = 1;
        check(!pthread_create(&t, &a, blocked, stack), "caller stack create");
        void* result;
        check(!pthread_join(t, &result) && result == stack, "caller stack join");
        *static_cast<volatile uint8_t*>(stack) = 42;
        check(!munmap(stack, 65536), "caller retains stack ownership");
        check(!pthread_attr_destroy(&a), "attributes destroy");

        const size_t settled_storage = __tunix_thread_storage(-1);
        for (unsigned round = 0; round < 32; ++round) {
            gate = 0;
            check(!pthread_create(&t, nullptr, blocked, nullptr), "race target");
            Race races[2] = {{t, false, -1}, {t, true, -1}};
            pthread_t contenders[2];
            for (unsigned i = 0; i < 2; ++i)
                check(!pthread_create(&contenders[i], nullptr, compete, &races[i]), "contender");
            open_gate();
            for (auto contender : contenders)
                check(!pthread_join(contender, nullptr), "contender join");
            check((races[0].result == 0) != (races[1].result == 0), "exclusive reclamation");
        }
        // Join/detach competitors can finish before the detached victim's reaper.
        // Wait for that cleanup before taking a stable accounting baseline.
        gate = 1;
        check(!pthread_create(&t, nullptr, fork_in_thread, nullptr) && !pthread_join(t, nullptr),
              "fork from managed thread");
        const auto exec_child = fork();
        check(exec_child >= 0, "pthread exec fork");
        if (!exec_child) {
            gate = 0;
            check(!pthread_create(&t, nullptr, blocked, nullptr), "exec blocked sibling");
            char name[] = "/bin/child", argument[] = "test", environment[] = "TUNIX_TEST=1";
            char* argv[] = {name, argument, nullptr};
            char* envp[] = {environment, nullptr};
            execve(name, argv, envp);
            _exit(97);
        }
        int exec_status;
        check(waitpid(exec_child, &exec_status, 0) == exec_child && WIFEXITED(exec_status) &&
                  WEXITSTATUS(exec_status) == 42,
              "exec retires runtime and blocked siblings");
        for (unsigned attempt = 0; __tunix_thread_storage(-1) != settled_storage && attempt < 1000;
             ++attempt) {
            const timespec pause{0, 1000000};
            nanosleep(&pause, nullptr);
        }
        check(__tunix_thread_storage(-1) == settled_storage, "race victims reclaimed");
        const size_t baseline = __tunix_thread_storage(-1);
        for (int fail = 0; fail < 4; ++fail) {
            __tunix_thread_storage(fail);
            check(pthread_create(&t, nullptr, blocked, nullptr) == EAGAIN, "warm create failure");
            check(__tunix_thread_storage(-1) == baseline, "warm rollback storage");
        }
        check(!pthread_attr_init(&a) && !pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED),
              "detached attributes");
        for (unsigned round = 0; round < 32; ++round) {
            // Alternate immediate retirement during creation/scanning with
            // simultaneous bursts after maintenance has had time to park.
            // There is no kernel polling fallback to rescue a missed event.
            __atomic_store_n(&gate, round & 1, __ATOMIC_RELEASE);
            for (unsigned i = 0; i < 12; ++i)
                check(!pthread_create(&t, &a, blocked, nullptr), "detached create");
            if (!(round & 1)) {
                const timespec idle{0, 2000000};
                nanosleep(&idle, nullptr);
                open_gate();
            }
            unsigned attempts = 0;
            while (__tunix_thread_storage(-1) != baseline && attempts++ < 1000) {
                const timespec pause{0, 1000000};
                nanosleep(&pause, nullptr);
            }
            check(__tunix_thread_storage(-1) == baseline, "autonomous detached reclamation");
        }
        check(!pthread_attr_destroy(&a), "detached attributes destroy");
        rlimit saved_limit;
        check(!getrlimit(RLIMIT_TUNIX_THREADS, &saved_limit), "read thread limit");
        const rlimit crowded_limit{96, saved_limit.rlim_max};
        check(!setrlimit(RLIMIT_TUNIX_THREADS, &crowded_limit), "bound admission test");
        gate = 0;
        pthread_t crowded[256];
        unsigned count = 0;
        int exhausted = 0;
        while (count < 256 &&
               !(exhausted = pthread_create(&crowded[count], nullptr, blocked, nullptr)))
            ++count;
        check(count && count < 256 && exhausted == EAGAIN, "thread admission exhaustion");
        open_gate();
        for (unsigned i = 0; i < count; ++i)
            check(!pthread_join(crowded[i], nullptr), "capacity recovery join");
        check(__tunix_thread_storage(-1) == baseline, "capacity recovery storage");
        check(!setrlimit(RLIMIT_TUNIX_THREADS, &saved_limit), "restore thread limit");
        // The initial thread exits while a child joins it, then that child exits.
        // The internal reaper must not prevent the parent from collecting us.
        check(!atexit(process_finalizer), "last thread finalizer registration");
        check(!pthread_create(&t, nullptr, exit_initial, reinterpret_cast<void*>(pthread_self())),
              "initial exit child");
        pthread_exit(reinterpret_cast<void*>(0xabcdef01));
    }
    int status;
    check(waitpid(process, &status, 0) == process && WIFEXITED(status) && WEXITSTATUS(status) == 17,
          "initial thread exit/process completion");
    const char message[] = "userspace: pthread lifecycle/TLS/reclamation passed\n";
    write(1, message, sizeof(message) - 1);
}

#endif
