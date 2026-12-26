// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// A normal Linux ABI program. Neither this executable nor its DSOs include
// any Tunix headers. Observe actual shadow-stack execution across dlopen.
#include <cerrno>
#include <csetjmp>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <poll.h>
#include <linux/futex.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <x86gprintrin.h>
#include <zlib.h>

namespace {
thread_local volatile unsigned calls;
std::jmp_buf jump;

void check() {
    unsigned long features = 0;
    if (!_get_ssp() || syscall(SYS_arch_prctl, 0x5005, &features) || features != 1)
        _exit(71);
    calls = calls + 1;
}

[[gnu::noinline]] void unwind() {
    std::longjmp(jump, 1);
}

// Require real CALL depth, both on the main thread and a pthread. At
// each end check actual SSP movement instead of relying on compiler options.
[[gnu::noinline]] uintptr_t deep(unsigned depth) {
    if (!depth)
        return _get_ssp();
    auto bottom = deep(depth - 1);
    asm volatile("" : "+r"(bottom));
    return bottom;
}

void grow() {
    const auto start = _get_ssp();
    const auto bottom = deep(4096);
    if (!bottom || start < bottom + 4096 * sizeof(uintptr_t) || _get_ssp() != start)
        _exit(117);
}

int cancellation() {
    struct State {
        int pipe[2];
        bool cleaned = false;
    } state;

    // Wait for the child to establish its C++ scope, then cancel at a
    // bounded poll. glibc must unwind through the SIGCANCEL frame with
    // a live shadow stack. No new cancellation point occurs in cleanup.
    auto blocked = [](void* arg) -> void* {
        auto& s = *static_cast<State*>(arg);
        struct Cleanup {
            bool& cleaned;

            ~Cleanup() {
                check();
                cleaned = true;
            }
        } cleanup{s.cleaned};
        if (write(s.pipe[1], "!", 1) == 1)
            poll(nullptr, 0, 3000);
        return nullptr;
    };
    char ready;
    pthread_t worker;
    void* result;
    if (pipe(state.pipe) || pthread_create(&worker, nullptr, blocked, &state) ||
        read(state.pipe[0], &ready, 1) != 1 || ready != '!')
        return 115;
    usleep(2000);
    if (pthread_cancel(worker) || pthread_join(worker, &result) || result != PTHREAD_CANCELED ||
        !state.cleaned || close(state.pipe[0]) || close(state.pipe[1]))
        return 116;
    return 0;
}

int compression() {
    // A distribution DSO which was never linked to this test program.
    // Check ABI calls, data and release across repeated late loads.
    void* image = dlopen("libz.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!image)
        return 90;
    const auto pack = reinterpret_cast<decltype(&compress)>(dlsym(image, "compress"));
    const auto unpack = reinterpret_cast<decltype(&uncompress)>(dlsym(image, "uncompress"));
    constexpr Bytef input[] = "Tunix Linux worker round trip";
    Bytef encoded[128], decoded[sizeof(input)];
    uLongf bytes = sizeof(encoded), length = sizeof(decoded);
    if (!pack || !unpack || pack(encoded, &bytes, input, sizeof(input)) != Z_OK ||
        unpack(decoded, &length, encoded, bytes) != Z_OK || length != sizeof(input) ||
        memcmp(decoded, input, sizeof(input)))
        return 91;
    auto* page = reinterpret_cast<void*>(uintptr_t(pack) & ~uintptr_t(4095));
    unsigned char resident;
    if (dlclose(image) || mincore(page, 4096, &resident) != -1 || errno != ENOMEM)
        return 92;
    return 0;
}

int exercise() {
    if (const int error = compression())
        return error;
    void* handle = dlopen("/lib/test.so", RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        dprintf(2, "Linux plugin: %s\n", dlerror());
        return 72;
    }
    auto invoke = reinterpret_cast<void (*)(void (*)())>(dlsym(handle, "invoke"));
    auto track = reinterpret_cast<bool (*)(bool*)>(dlsym(handle, "track"));
    bool retired = false;
    if (!invoke || !track || !track(&retired) || retired)
        return 73;
    auto* page = reinterpret_cast<void*>(uintptr_t(invoke) & ~uintptr_t(4095));
    unsigned char resident;
    if (mincore(page, 4096, &resident))
        return 74;
    for (unsigned i = 1; i <= 2; ++i) {
        try {
            invoke(check);
            return 75;
        } catch (unsigned count) {
            if (i != count)
                return 76;
        }
    }
    if (dlclose(handle) || !retired || mincore(page, 4096, &resident) != -1 || errno != ENOMEM)
        return 77;
    check();
    return 0;
}

thread_local volatile sig_atomic_t handled;
alignas(16) thread_local char alternate[64 * 1024];

void handle(int signo, siginfo_t* info, void* context) {
    const auto here = uintptr_t(&signo);
    auto* state = static_cast<ucontext_t*>(context);
    if (!_get_ssp() || here < uintptr_t(alternate) ||
        here >= uintptr_t(alternate + sizeof(alternate)) || info->si_signo != signo ||
        info->si_code != SI_TKILL || info->si_pid != getpid() || info->si_uid != getuid() ||
        state->uc_stack.ss_sp != alternate || !state->uc_mcontext.gregs[REG_RIP] ||
        !state->uc_mcontext.gregs[REG_RSP])
        _exit(83);
    if (signo == SIGUSR1 && raise(SIGUSR2))
        _exit(84);
    handled = handled + 1;
}

thread_local sigjmp_buf outer;
thread_local volatile sig_atomic_t escaped;

void escape(int signo) {
    if (signo == SIGUSR2)
        siglongjmp(outer, 1);
    // A nested Linux handler can leave via INCSSP, with no rt_sigreturn
    // for that frame. The outer signal must still return to its own caller.
    const auto before = _get_ssp();
    if (!sigsetjmp(outer, 1)) {
        raise(SIGUSR2);
        _exit(118);
    }
    sigset_t mask;
    if (sigprocmask(SIG_SETMASK, nullptr, &mask) || !sigismember(&mask, SIGUSR1) ||
        sigismember(&mask, SIGUSR2) || _get_ssp() != before)
        _exit(119);
    escaped = escaped + 1;
}

void signals() {
    stack_t stack{alternate, 0, sizeof(alternate)};
    struct sigaction action{};
    action.sa_flags = SA_ONSTACK | SA_SIGINFO;
    action.sa_sigaction = handle;
    if (sigaltstack(&stack, nullptr) || sigemptyset(&action.sa_mask) ||
        sigaction(SIGUSR1, &action, nullptr) || sigaction(SIGUSR2, &action, nullptr) ||
        raise(SIGUSR1) || handled != 2)
        _exit(85);
    action.sa_flags = SA_ONSTACK;
    action.sa_handler = escape;
    if (sigaction(SIGUSR1, &action, nullptr) || sigaction(SIGUSR2, &action, nullptr))
        _exit(120);
    for (int i = 1; i <= 4; ++i)
        if (raise(SIGUSR1) || escaped != i)
            _exit(121);
    stack.ss_flags = SS_DISABLE;
    if (sigaltstack(&stack, nullptr))
        _exit(86);
}

struct Rendezvous {
    pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t condition = PTHREAD_COND_INITIALIZER;
    uintptr_t main_ssp = _get_ssp();
    bool ready = false;
};

void* thread(void* argument) {
    auto& state = *static_cast<Rendezvous*>(argument);
    if (calls || handled || (_get_ssp() >> 12) == (state.main_ssp >> 12))
        _exit(87);
    if (pthread_mutex_lock(&state.mutex))
        _exit(94);
    state.ready = true;
    if (pthread_cond_signal(&state.condition) || pthread_mutex_unlock(&state.mutex))
        _exit(95);
    signals();
    grow();
    check();
    if (const int error = exercise())
        _exit(error);
    return calls == 4 ? alternate : nullptr;
}

// Exercise the libc data structures directly. In particular the robust list
// lives in the exiting thread's TLS, which the joiner may reuse immediately.
int lifecycle() {
    pthread_t worker;
    pthread_mutexattr_t attr;
    pthread_mutex_t mutex;
    if (pthread_mutexattr_init(&attr) || pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST) ||
        pthread_mutex_init(&mutex, &attr) || pthread_mutexattr_destroy(&attr))
        return 101;
    auto abandon = [](void* ptr) -> void* {
        if (pthread_mutex_lock(static_cast<pthread_mutex_t*>(ptr)))
            _exit(102);
        return nullptr;
    };
    if (pthread_create(&worker, nullptr, abandon, &mutex) || pthread_join(worker, nullptr) ||
        pthread_mutex_trylock(&mutex) != EOWNERDEAD || pthread_mutex_consistent(&mutex) ||
        pthread_mutex_unlock(&mutex) || pthread_mutex_destroy(&mutex))
        return 103;

    auto reader = [](void* ptr) -> void* {
        const auto fd = static_cast<int*>(ptr);
        check();
        char byte;
        if (write(fd[1], "r", 1) != 1)
            _exit(104);
        // Use a second pipe so the reader never consumes the ready marker.
        if (read(fd[2], &byte, 1) == -1 && errno == EINTR)
            pthread_testcancel();
        return nullptr;
    };
    int fds[4];
    char byte;
    if (pipe(fds) || pipe(fds + 2))
        return 105;
    void* result = nullptr;
    if (pthread_create(&worker, nullptr, reader, fds) || read(fds[0], &byte, 1) != 1 ||
        pthread_cancel(worker) || pthread_join(worker, &result) || result != PTHREAD_CANCELED)
        return 106;
    for (auto fd : fds)
        close(fd);
    return 0;
}

// QSemaphore uses paired wakes on adjacent 32-bit halves. Exercise both
// operand signs, a shifted argument, a false comparison and both key orders.
int paired_wakes() {
    alignas(8) uint32_t words[] = {13, 47};
    auto update = [](uint32_t* a, uint32_t* b, uint32_t op) {
        return syscall(SYS_futex, a, FUTEX_WAKE_OP_PRIVATE, 1, 1, b, op);
    };
    if (update(words, words + 1, FUTEX_OP(FUTEX_OP_ADD, -2, FUTEX_OP_CMP_EQ, -1)) ||
        words[0] != 13 || words[1] != 45 ||
        update(words + 1, words,
               FUTEX_OP(FUTEX_OP_XOR | FUTEX_OP_OPARG_SHIFT, 3, FUTEX_OP_CMP_NE, 0)) ||
        words[0] != 5 || words[1] != 45 ||
        update(words, words, FUTEX_OP(FUTEX_OP_SET, 0, FUTEX_OP_CMP_EQ, 5)) || words[0] != 0)
        return 107;
    auto* read_only =
        static_cast<uint32_t*>(mmap(nullptr, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    if (read_only == MAP_FAILED ||
        update(words, read_only, FUTEX_OP(FUTEX_OP_SET, 1, FUTEX_OP_CMP_EQ, 0)) >= 0 ||
        errno != EFAULT || *read_only || munmap(read_only, 4096))
        return 108;

    auto sleep = [](void* word) -> void* {
        const timespec limit{3, 0};
        auto* p = static_cast<uint32_t*>(word);
        return syscall(SYS_futex, p, FUTEX_WAIT_PRIVATE, *p, &limit) == 0 ? p : nullptr;
    };
    pthread_t waiting[2];
    for (unsigned i = 0; i < 2; ++i)
        if (pthread_create(&waiting[i], nullptr, sleep, words + i))
            return 109;
    // Registration races are legal. OR zero preserves the predicate for a
    // late joiner. Catch duplicate wakes by checking the kernel's total.
    long woken = 0;
    for (unsigned i = 0; woken < 2 && i < 2000; ++i) {
        long count = update(words, words + 1, FUTEX_OP(FUTEX_OP_OR, 0, FUTEX_OP_CMP_GE, 45));
        if (count < 0)
            return 110;
        woken += count;
        if (woken != 2)
            usleep(1000);
    }
    for (unsigned i = 0; i < 2; ++i) {
        void* result;
        if (pthread_join(waiting[i], &result) || result != words + i)
            return 111;
    }
    return woken == 2 ? 0 : 112;
}
} // namespace

int main() {
    grow();
    check();
    if (!setjmp(jump))
        unwind();

    // Independent opens share the immutable bytes but never the cursor.
    const int first = open("/lib/test.so", O_RDONLY | O_CLOEXEC);
    const int second = open("/lib/test.so", O_RDONLY | O_CLOEXEC);
    struct statx extended{};
    struct stat basic{};
    if (statx(first, "", AT_EMPTY_PATH | AT_NO_AUTOMOUNT, STATX_BASIC_STATS, &extended) ||
        syscall(SYS_newfstatat, first, "", &basic, AT_EMPTY_PATH | AT_NO_AUTOMOUNT) ||
        (extended.stx_mask & STATX_BASIC_STATS) != STATX_BASIC_STATS ||
        extended.stx_size != uint64_t(basic.st_size) || extended.stx_ino != basic.st_ino ||
        extended.stx_mode != basic.st_mode || !extended.stx_size)
        return 113;
    auto* metadata = mmap(nullptr, 4096, PROT_READ, MAP_SHARED, first, 0);
    if (metadata == MAP_FAILED || memcmp(metadata, "\177ELF", 4) ||
        mprotect(metadata, 4096, PROT_READ | PROT_WRITE) == 0 ||
        mprotect(metadata, 4096, PROT_READ | PROT_EXEC) == 0 || munmap(metadata, 4096))
        return 114;
    if (const int error = paired_wakes())
        return error;
    char magic[4];
    if (first < 0 || second < 0 || read(first, magic, sizeof(magic)) != sizeof(magic) ||
        memcmp(magic, "\177ELF", 4) || lseek(second, 0, SEEK_CUR) != 0 ||
        lseek(first, 0, SEEK_CUR) != 4 || close(first) || close(second))
        return 93;

    // A supervisor can supply an unmarked negative fixture for inspection.
    // Neither the loader nor an ordinary mmap can publish its code.
    int fd = open("/lib/unmarked.so", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 78;
    if (mmap(nullptr, 4096, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, 0) != MAP_FAILED ||
        errno != EACCES || close(fd))
        return 79;
    if (dlopen("/lib/unmarked.so", RTLD_NOW) || !dlerror() || dlopen("/mnt/libdisk.so", RTLD_NOW) ||
        !dlerror())
        return 80;
    for (unsigned i = 0; i < 2; ++i)
        if (const int error = exercise())
            return error;
    if (calls != 7)
        return 81;
    signals();
    Rendezvous state;
    timespec deadline;
    if (clock_gettime(CLOCK_MONOTONIC, &deadline) || pthread_mutex_lock(&state.mutex))
        return 96;
    // An already-expired absolute wait must not turn into a relative wait.
    if (pthread_cond_clockwait(&state.condition, &state.mutex, CLOCK_MONOTONIC, &deadline) !=
        ETIMEDOUT)
        return 97;
    deadline.tv_sec += 10;
    pthread_t worker;
    void* result = nullptr;
    if (const int error = pthread_create(&worker, nullptr, thread, &state)) {
        dprintf(2, "pthread_create error %d\n", error);
        return 88;
    }
    while (!state.ready)
        if (pthread_cond_clockwait(&state.condition, &state.mutex, CLOCK_MONOTONIC, &deadline))
            return 98;
    if (pthread_mutex_unlock(&state.mutex))
        return 99;
    if (pthread_join(worker, &result) || !result || calls != 7 || handled != 2)
        return 89;
    if (const int error = cancellation())
        return error;
    if (const int error = lifecycle())
        return error;
    return write(1, "linux-glibc", 11) == 11 ? 0 : 82;
}
