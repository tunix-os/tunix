#include <setjmp.h>
#include <signal.h>
#include <pthread.h>
#include <unistd.h>
#include <string.h>
#include <sys/resource.h>

#if TUNIX_SELF_TESTS
extern "C" long user_shadow_frontier_signal(int pid, int signo, long number);

namespace {
void check(bool value, const char* label) {
    if (!value) {
        constexpr char prefix[] = "libc jump: FAILED ";
        write(2, prefix, sizeof(prefix) - 1);
        write(2, label, strlen(label));
        write(2, "\n", 1);
        _exit(101);
    }
}

__attribute__((noinline)) void descend(jmp_buf point, unsigned depth, int result) {
    // Prevent tail recursion so the shadow-stack distance exceeds INCSSP's
    // single-instruction range. The kernel operation has constant unwind cost.
    volatile unsigned live = depth;
    if (depth) {
        descend(point, depth - 1, result);
    }
    if (live == 0) {
        longjmp(point, result);
    }
}

void basic() {
    jmp_buf point;
    volatile unsigned calls = 0;
    switch (setjmp(point)) {
    case 0:
        calls = calls + 1;
        descend(point, 300, 42);
        break;
    case 42:
        check(calls == 1, "deep return");
        break;
    default:
        check(false, "return value");
    }
    switch (_setjmp(point)) {
    case 0:
        _longjmp(point, 0);
    case 1:
        break;
    default:
        check(false, "zero normalized to one");
    }
    // A valid target is reusable while its caller frame remains live.
    volatile int round = 0;
    const int result = setjmp(point);
    if (round < 8) {
        round = round + 1;
        longjmp(point, -7);
    }
    check(result == -7, "repeated negative return");
}

sigjmp_buf escape, inner;
volatile sig_atomic_t count, nested_done;

void escape_handler(int) {
    count = count + 1;
    siglongjmp(escape, 9);
}

uint32_t handler_mxcsr;

void floating_handler(int) {
    asm volatile("ldmxcsr %0" : : "m"(handler_mxcsr));
    siglongjmp(escape, 1);
}

void ordinary_handler(int) {
    count = count + 1;
}

void inner_handler(int) {
    siglongjmp(inner, 5);
}

void outer_handler(int) {
    if (!sigsetjmp(inner, 1)) {
        raise(SIGUSR2);
        _exit(102);
    }
    nested_done = 1;
    // Normal sigreturn must still find the retained outer kernel frame.
}

void* worker(void* foreign) {
    check(tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_JUMP, uintptr_t(foreign), 1, 0, 0, 0) == -EINVAL,
          "cross-thread target rejected");
    for (unsigned i = 0; i < 16; ++i) {
        basic();
        sched_yield();
    }
    return nullptr;
}

void reject_invalid() {
    jmp_buf point;
    check(!setjmp(point), "invalid-test capture");
    auto saved = point[0];
    point[0].ssp = 0;
    check(tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_JUMP, uintptr_t(point), 1, 0, 0, 0) == -EINVAL,
          "foreign shadow reservation");
    point[0] = saved;
    point[0].rip = 0;
    check(tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_JUMP, uintptr_t(point), 1, 0, 0, 0) == -EINVAL,
          "invalid instruction address");
    point[0] = saved;
    point[0].flags = 2;
    check(tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_JUMP, uintptr_t(point), 1, 0, 0, 0) == -EINVAL,
          "unknown flags");
    check(tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_JUMP, 0, 1, 0, 0, 0) == -EFAULT, "bad buffer");
}
}

extern "C" void libc_jump_tests() {
    // Exercise both admission and refusal in private children. The parent keeps
    // its original backing, so later short-stack pthread fixtures stay independent.
    for (unsigned limited = 0; limited < 2; ++limited) {
        const auto pid = fork();
        check(pid >= 0, "shadow growth fork");
        if (!pid) {
            tunix_task_usage before{}, after{};
            check(!tunix_get_task_usage(&before), "initial shadow charge");
            if (limited) {
                struct rlimit cap{before.process_bytes, before.process_bytes};
                check(!setrlimit(RLIMIT_TUNIX_TASK_BYTES, &cap), "cap shadow growth");
            }
            if (!limited) {
                struct sigaction action {};
                action.sa_handler = ordinary_handler;
                check(!sigaction(SIGUSR1, &action, nullptr) &&
                          !user_shadow_frontier_signal(getpid(), SIGUSR1, TU_KILL) && count == 1,
                      "signal push at unmapped shadow leaf");
            }
            jmp_buf deep;
            if (!setjmp(deep))
                descend(deep, 10000, 1);
            check(!tunix_get_task_usage(&after) && after.process_bytes > before.process_bytes,
                  "grown shadow charge");
            const auto inherited = fork();
            check(inherited >= 0, "grown shadow fork");
            if (!inherited) {
                check(!tunix_get_task_usage(&before) && before.process_bytes == after.process_bytes,
                      "inherited resident shadow charge");
                _exit(0);
            }
            int status;
            check(waitpid(inherited, &status, 0) == inherited && !status, "grown shadow child");
            _exit(0);
        }
        int status;
        check(waitpid(pid, &status, 0) == pid &&
                  (limited ? WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV : !status),
              "shadow growth or quota refusal");
    }
    basic();
    reject_invalid();
    sigset_t original, mask;
    check(!sigprocmask(SIG_SETMASK, nullptr, &original), "original mask");

    struct sigaction action {};

    action.sa_handler = escape_handler;
    check(!sigaction(SIGUSR1, &action, nullptr), "install escape handler");
    while (count < 12) {
        const int result = sigsetjmp(escape, 1);
        if (!result) {
            raise(SIGUSR1);
            check(false, "handler must jump");
        }
        check(result == 9, "signal jump value");
        check(!sigprocmask(SIG_SETMASK, nullptr, &mask) && mask == original, "saved mask restored");
    }
    check(count == 12, "signal frames reclaimed");
    if (!sigsetjmp(escape, 0)) {
        raise(SIGUSR1);
    }
    check(!sigprocmask(SIG_SETMASK, nullptr, &mask) && sigismember(&mask, SIGUSR1),
          "unsaved mask retained");
    check(!sigprocmask(SIG_SETMASK, &original, nullptr), "reset mask");

    action.sa_handler = outer_handler;
    check(!sigaction(SIGUSR1, &action, nullptr), "outer handler");
    action.sa_handler = inner_handler;
    check(!sigaction(SIGUSR2, &action, nullptr), "inner handler");
    check(!raise(SIGUSR1) && nested_done, "partial nested unwind and sigreturn");
    action.sa_handler = ordinary_handler;
    check(!sigaction(SIGUSR1, &action, nullptr) && !raise(SIGUSR1),
          "normal return after abandoned handlers");
    uint32_t initial_mxcsr, actual_mxcsr;
    asm volatile("stmxcsr %0" : "=m"(initial_mxcsr));
    handler_mxcsr = (initial_mxcsr & ~0x6000u) | 0x2000u;
    action.sa_handler = floating_handler;
    check(!sigaction(SIGUSR1, &action, nullptr), "floating handler");
    if (!sigsetjmp(escape, 1)) {
        raise(SIGUSR1);
        check(false, "floating handler jump");
    }
    asm volatile("stmxcsr %0" : "=m"(actual_mxcsr));
    asm volatile("ldmxcsr %0" : : "m"(initial_mxcsr));
    check(actual_mxcsr == handler_mxcsr, "jump retains invocation FP environment");
    action.sa_handler = SIG_DFL;
    check(!sigaction(SIGUSR1, &action, nullptr) && !sigaction(SIGUSR2, &action, nullptr),
          "reset dispositions");

    jmp_buf owner;
    check(!setjmp(owner), "owner capture");
    pthread_t threads[4];
    for (auto& thread : threads) {
        check(!pthread_create(&thread, nullptr, worker, owner), "jump worker");
    }
    for (auto thread : threads) {
        check(!pthread_join(thread, nullptr), "jump join");
    }

    jmp_buf inherited;
    if (!setjmp(inherited)) {
        const auto child = fork();
        check(child >= 0, "fork saved continuation");
        if (!child) {
            longjmp(inherited, 1);
        }
        int status;
        check(waitpid(child, &status, 0) == child && !status, "child continuation");
    } else {
        _exit(0);
    }
    constexpr char marker[] = "userspace: libc CET nonlocal jumps/signals passed\n";
    write(1, marker, sizeof(marker) - 1);
}
#endif
