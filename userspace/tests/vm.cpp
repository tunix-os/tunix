// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <tunix/workload.h>
#include <malloc.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <stdio.h>
#include <unistd.h>
#include <errno.h>
#include "vm_layout.hpp"

#if TUNIX_SELF_TESTS
namespace {
void check(bool condition, unsigned line = __builtin_LINE()) {
    if (!condition) {
        printf("userspace VM test failed at %u errno=%d\n", line, errno);
        _exit(96);
    }
}

constexpr size_t page = 4096, span = 512 * page;

void layouts() {
    ExecLayout initial{};
    bool changed[ExecLayout::count]{};
    for (unsigned i = 0; i < 6; ++i) {
        int stream[2];
        check(pipe(stream) == 0);
        const auto child = fork();
        check(child >= 0);
        if (!child) {
            close(stream[0]);
            if (dup2(stream[1], 3) != 3 || prctl(PR_SET_THP_DISABLE, 1ul, 2ul, 0ul, 0ul))
                _exit(91);
            char* args[]{const_cast<char*>("child"), const_cast<char*>("--vm-layout"), nullptr};
            execv("/bin/child", args);
            _exit(90);
        }
        close(stream[1]);
        ExecLayout current{};
        auto bytes = read(stream[0], &current, sizeof(current));
        close(stream[0]);
        int status = 0;
        check(waitpid(child, &status, 0) == child && !status && bytes == sizeof(current));
        if (!i)
            initial = current;
        for (unsigned j = 0; j < ExecLayout::count; ++j) {
            check(current.address[j]);
            changed[j] |= (current.address[j] >> 12) != (initial.address[j] >> 12);
        }
    }
    for (auto varied : changed)
        check(varied == bool(TUNIX_USER_ASLR));
    check(prctl(PR_GET_THP_DISABLE) == 0);
    puts("userspace: exec address placement and inherited THP controls passed");
}

void mappings() {
    constexpr unsigned anon = MAP_PRIVATE | MAP_ANONYMOUS;
    constexpr unsigned rw = PROT_READ | PROT_WRITE, moving = MREMAP_MAYMOVE | MREMAP_FIXED;
    auto* a = static_cast<unsigned char*>(mmap(nullptr, 3 * span, rw, anon | MAP_NORESERVE, -1, 0));
    check(a != MAP_FAILED);
    unsigned char vec[3]{};
    check(!mincore(a, 3 * page, vec) && !vec[0] && !vec[1] && !vec[2]);
    check(mincore(a + 1, 1, vec) == -1 && errno == EINVAL);
    check(mmap(a + page, page, rw, anon | MAP_FIXED_NOREPLACE, -1, 0) == MAP_FAILED &&
          errno == EEXIST);
    check(mmap(a + 1, page, rw, anon | MAP_FIXED, -1, 0) == MAP_FAILED && errno == EINVAL);
    check(mmap(a + span, page, rw, anon | MAP_FIXED | MAP_POPULATE, -1, 0) == a + span);
    check(!mincore(a + span - page, 2 * page + 1, vec) && !vec[0] && vec[1] && !vec[2]);
    a[span] = 113;
    check(mremap(a, span, 2 * span, 0) == MAP_FAILED && errno == ENOMEM);
    check(mremap(a, span, span, moving, a + page) == MAP_FAILED && errno == EINVAL);
    const auto text = reinterpret_cast<uintptr_t>(&mappings) & ~uintptr_t(page - 1);
    check(mmap((void*)text, page, rw, anon | MAP_FIXED, -1, 0) == MAP_FAILED && errno == EPERM);
    check(mremap(a, span, span, moving, (void*)text) == MAP_FAILED && errno == EPERM);
    check(a[span] == 113);
    for (size_t i = 0; i < span; i += page)
        a[i] = (i / page) % 251;
    auto child = fork();
    check(child >= 0);
    if (!child) {
        auto* b = a + span;
        check(mremap(a, span, 2 * span, moving, b) == b);
        check(mincore(a, 1, vec) == -1 && errno == ENOMEM);
        check(mmap(a, span, rw, anon | MAP_FIXED_NOREPLACE, -1, 0) == a);
        for (size_t i = 0; i < span; i += page)
            check(b[i] == (i / page) % 251);
        b[page] = 99;
        check(!a[0] && !b[span] && b[page] == 99);
        check(mremap(b, span * 2, page, 0) == b);
        check(mremap(b, page, 3 * page, 0) == b);
        check(!b[page]);
        _exit(0);
    }
    int status;
    check(waitpid(child, &status, 0) == child && !status);
    check(a[page] == 1 && a[span] == 113);
    check(!madvise(a, page * 3, MADV_PAGEOUT));
    check(!mprotect(a, 3 * page, PROT_NONE));
    check(mremap(a, page * 3, page * 2, moving, a + span) == a + span);
    check(!mprotect(a + span, page * 2, rw) && a[span + page] == 1);
    check(!munmap(a, span * 3));
    auto* p = static_cast<unsigned char*>(malloc(span));
    check(p && malloc_usable_size(p) >= span && !malloc_usable_size(nullptr));
    p[span - 1] = 42;
    auto* q = static_cast<unsigned char*>(realloc(p, 8 * span));
    check(q && q[span - 1] == 42 && malloc_usable_size(q) >= 8 * span);
    free(q);
    errno = ESRCH;
    check(malloc_trim(0) >= 0 && errno == ESRCH);
    puts("userspace: exact mappings, relocation, mincore and mallocng resize passed");
}

struct tunix_workload_resources usage() {
    struct tunix_workload_resources row{};
    row.version = TUNIX_WORKLOAD_VERSION;
    row.size = sizeof(row);
    check(!tunix_workload_resources(&row));
    return row;
}

void budgeted_ipc() {
    for (unsigned deny = 0; deny < 2; ++deny) {
        const auto child = fork();
        check(child >= 0);
        if (!child) {
            tunix_workload_limits limits{};
            limits.version = TUNIX_WORKLOAD_VERSION;
            limits.size = sizeof(limits);
            limits.ipc_max = deny ? 1 : span;
            check(!tunix_workload_enter_limited(&limits));
            int pipes[2], sockets[2];
            const auto start = usage().ipc;
            if (deny) {
                check(pipe(pipes) == -1 && errno == ENOMEM);
                check(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == -1 && errno == ENOMEM);
                check(usage().ipc_denied >= 2 && usage().ipc == start);
            } else {
                check(!pipe(pipes) && !socketpair(AF_UNIX, SOCK_STREAM, 0, sockets));
                const auto idle = usage().ipc;
                check(idle > start && write(pipes[1], "xyz", 3) == 3);
                const auto live = usage();
                check(live.ipc >= idle + page && live.wired >= live.ipc);
                check(write(sockets[0], "xyz", 3) == 3);
                char buffer[4];
                check(read(sockets[1], buffer, 3) == 3 && buffer[0] == 'x');
                check(!close(sockets[1]) && !close(sockets[0]) && !close(pipes[1]) &&
                      !close(pipes[0]));
                check(usage().ipc == start);
            }
            _exit(0);
        }
        int status;
        check(waitpid(child, &status, 0) == child && !status);
    }
    puts("userspace: application IPC backing, refusal and retirement passed");
}

void budgeted_memory() {
    const auto child = fork();
    check(child >= 0);
    if (!child) {
        tunix_workload_limits limits{};
        limits.version = TUNIX_WORKLOAD_VERSION;
        limits.size = sizeof(limits);
        limits.ipc_max = span + 8 * page;
        limits.memory_max = 3 * span;
        limits.memory_high = 2 * span;
        check(!tunix_workload_enter_limited(&limits));
        constexpr auto rw = PROT_READ | PROT_WRITE;
        const auto fd = memfd_create("budgeted", MFD_CLOEXEC);
        check(fd >= 0 && !ftruncate(fd, span * 2));
        auto* a = static_cast<unsigned char*>(mmap(nullptr, span, rw, MAP_SHARED, fd, 0));
        auto* b = static_cast<unsigned char*>(mmap(nullptr, span, rw, MAP_SHARED, fd, 0));
        check(a != MAP_FAILED && b != MAP_FAILED);
        check(!madvise(a, span, MADV_HUGEPAGE) && !madvise(b, span, MADV_HUGEPAGE));
        for (unsigned i = 0; i < span; i += page)
            a[i] = 43;
        const auto first_alias = usage().ipc;
        for (unsigned i = 0; i < span; i += page)
            check(b[i] == 43);
        const auto filled = usage(); // The second mapping may add its own page tables.
        check(filled.ipc >= span && first_alias == filled.ipc);
        check(!mlock(a, page) && !mlock(b, page));
        check(usage().wired == filled.wired + page);
        check(!munlock(a, page) && usage().wired == filled.wired + page);
        check(!munlock(b, page) && usage().wired == filled.wired);
        check(!madvise(a, page, MADV_PAGEOUT));
        const auto packed = usage();
        check(packed.compressed && packed.ipc < filled.ipc &&
              packed.memory < filled.memory + page * 3);
        check(*b == 43 && usage().ipc == filled.ipc);
        for (unsigned i = 0; i < 8; ++i) {
            if (pwrite(fd, a, 1, span + i * page) < 0)
                break;
        }
        check(pwrite(fd, a, 1, span + 8 * page) == -1 && errno == ENOMEM);
        check(usage().ipc_denied && !ftruncate(fd, span));
        auto* area = static_cast<unsigned char*>(
            mmap(nullptr, 2 * span, rw, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        check(area != MAP_FAILED);
        auto* aligned =
            reinterpret_cast<unsigned char*>((uintptr_t(area) + span - 1) & ~(span - 1));
        check(!madvise(aligned, span, MADV_NOHUGEPAGE));
        for (unsigned i = 0; i < span; i += page)
            aligned[i] = 14;
        check(!madvise(aligned, span, MADV_NORMAL));
        check(!madvise(aligned, span, MADV_HUGEPAGE));
        check(!madvise(aligned, span, MADV_COLLAPSE));
        check(usage().high_events && usage().peak <= limits.memory_max && aligned[page] == 14);
        check(!munmap(area, 2 * span) && !munmap(a, span) && !munmap(b, span) && !close(fd));
        check(usage().ipc < page && usage().memory < span);
        _exit(0);
    }
    int status;
    check(waitpid(child, &status, 0) == child && !status);
    puts("userspace: application memory, shared charge, compression and collapse passed");
}

void shared_folios() {
    const auto fd = memfd_create("shared-folios", MFD_CLOEXEC);
    check(fd >= 0 && !ftruncate(fd, span * 2));
    constexpr auto rw = PROT_READ | PROT_WRITE;
    auto* a = static_cast<unsigned char*>(mmap(nullptr, span * 2, rw, MAP_SHARED, fd, 0));
    auto* b = static_cast<unsigned char*>(mmap(nullptr, span * 2, rw, MAP_SHARED, fd, 0));
    check(a != MAP_FAILED && b != MAP_FAILED && a != b);
    check(!madvise(a, span * 2, MADV_HUGEPAGE) && !madvise(b, span * 2, MADV_HUGEPAGE));
    a[0] = 24;
    a[span - 1] = 70;
    a[span] = 41;
    check(b[0] == 24 && b[span - 1] == 70 && b[span] == 41);

    // Move one alias before fork. Child writes, object-wide truncation and
    // subsequent pageout must all follow the moved pages at their new VA.
    auto* dest = static_cast<unsigned char*>(
        mmap(nullptr, 2 * span, PROT_NONE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0));
    check(dest != MAP_FAILED);
    check(mremap(b, 2 * span, 2 * span, MREMAP_MAYMOVE | MREMAP_FIXED, dest) == dest);
    unsigned char sample;
    check(mincore(b, page, &sample) == -1 && errno == ENOMEM);
    b = dest;
    check(b[0] == 24 && b[span - 1] == 70 && b[span] == 41);
    auto child = fork();
    check(child >= 0);
    if (!child) {
        b[2 * page] = 33;
        check(a[2 * page] == 33 && !ftruncate(fd, span - 1));
        _exit(0);
    }
    int status;
    check(waitpid(child, &status, 0) == child && !status);
    check(a[2 * page] == 33 && !ftruncate(fd, span * 2));
    check(!a[span - 1] && !b[span] && !a[span]);
    check(!madvise(a + 2 * page, page, MADV_PAGEOUT));
    b[2 * page] = 44;
    check(a[2 * page] == 44);
    check(!munmap(a, 2 * span) && !munmap(b, 2 * span) && !close(fd));

    auto* shared =
        static_cast<unsigned char*>(mmap(nullptr, page, rw, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
    check(shared != MAP_FAILED);
    child = fork();
    check(child >= 0);
    if (!child) {
        *shared = 37;
        _exit(0);
    }
    check(waitpid(child, &status, 0) == child && !status && *shared == 37);
    check(!munmap(shared, page));
    puts("userspace: shared folio aliases, fork, truncate and restore passed");
}

// Exercise both page-table representations while another CPU continually
// acquires and retires futex keys in the last constituent of the same PMD.
void futex_transitions() {
    const auto child = fork();
    check(child >= 0);
    if (!child) {
        auto* base = static_cast<char*>(
            mmap(nullptr, span, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        check(base != MAP_FAILED && !madvise(base, span, MADV_HUGEPAGE));
        auto* word = reinterpret_cast<uint32_t*>(base + span - page);
        *word = 42;
        check(!madvise(base, span, MADV_COLLAPSE));

        struct Probe {
            uint32_t* word;
            unsigned completed = 0;
            bool stop = false;
        } probe{word};

        pthread_t reader;
        const auto lookup = [](void* arg) -> void* {
            auto& state = *static_cast<Probe*>(arg);
            do {
                check(futex(state.word, TU_FUTEX_WAIT | TU_FUTEX_PRIVATE, 0, nullptr) == -1 &&
                      errno == EAGAIN);
                __atomic_add_fetch(&state.completed, 1, __ATOMIC_RELEASE);
            } while (!__atomic_load_n(&state.stop, __ATOMIC_ACQUIRE));
            return nullptr;
        };
        check(!pthread_create(&reader, nullptr, lookup, &probe));
        for (unsigned attempt = 0; attempt < 128; ++attempt) {
            while (__atomic_load_n(&probe.completed, __ATOMIC_ACQUIRE) <= attempt)
                sched_yield();
            check(!madvise(base, span, MADV_NOHUGEPAGE));
            check(!madvise(base, span, MADV_HUGEPAGE));
            check(!madvise(base, span, MADV_COLLAPSE));
        }
        __atomic_store_n(&probe.stop, true, __ATOMIC_RELEASE);
        check(!pthread_join(reader, nullptr) && *word == 42 && !munmap(base, span));
        _exit(0);
    }
    int status;
    check(waitpid(child, &status, 0) == child && !status);
    puts("userspace: concurrent futex keying across PMD splits passed");
}

void advice() {
    auto* base = static_cast<unsigned char*>(
        mmap(nullptr, 2 * span, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    check(base != MAP_FAILED && !(uintptr_t(base) % span));
    check(madvise(base + 1, page, MADV_NORMAL) == -1 && errno == EINVAL);
    check(madvise(base, page, 12345) == -1 && errno == EINVAL);
    check(!madvise(base, span, MADV_RANDOM));
    check(!madvise(base, span, MADV_SEQUENTIAL));
    check(!madvise(base, span, MADV_NORMAL));
    check(!madvise(base, span, MADV_WILLNEED));
    check(!madvise(base, span, MADV_HUGEPAGE));
    base[7] = 42;
    check(!madvise(base, span, MADV_COLLAPSE) && base[7] == 42);
    check(!madvise(base, span, MADV_NOHUGEPAGE));
    check(madvise(base, span, MADV_COLLAPSE) == -1 && errno == EINVAL);
    check(!posix_madvise(base, page, POSIX_MADV_DONTNEED) && base[7] == 42);
    check(!madvise(base, 1, MADV_DONTNEED) && !base[7]);
    base[7] = 37;
    check(!madvise(base, page, MADV_COLD));
    check(!madvise(base, page, MADV_PAGEOUT) && base[7] == 37);
    check(!madvise(base, page, MADV_FREE));
    base[7] = 17;
    check(!madvise(base, page, MADV_PAGEOUT) && base[7] == 17);
    check(!madvise(base, page, MADV_FREE));
    check(!madvise(base, page, MADV_PAGEOUT) && !base[7]);
    check(!madvise(base, page, MADV_POPULATE_READ));
    check(!madvise(base + page, page, MADV_POPULATE_WRITE));
    check(!mprotect(base, page, PROT_READ));
    check(madvise(base, page, MADV_POPULATE_WRITE) == -1 && errno == EINVAL);
    check(!mprotect(base, page, PROT_READ | PROT_WRITE));
    check(!mlock(base, page));
    check(madvise(base, page, MADV_DONTNEED) == -1 && errno == EINVAL);
    check(!munlock(base, page));

    base[0] = 11;
    base[page] = 22;
    base[page * 2] = 33;
    check(!madvise(base, page, MADV_DONTFORK));
    check(!madvise(base + page, page, MADV_WIPEONFORK));
    check(!madvise(base + page, page, MADV_PAGEOUT));
    check(!prctl(PR_SET_THP_DISABLE, 1ul, 0ul, 0ul, 0ul));
    check(prctl(PR_GET_THP_DISABLE) == 1);
    check(madvise(base + span, span, MADV_COLLAPSE) == -1 && errno == EINVAL);
    auto child = fork();
    check(child >= 0);
    if (!child) {
        check(prctl(PR_GET_THP_DISABLE) == 1);
        check(mprotect(base, page, PROT_READ) == -1 && errno == ENOMEM);
        check(!base[page] && base[page * 2] == 33);
        base[page] = 1;
        _exit(0);
    }
    int status;
    check(waitpid(child, &status, 0) == child && !status);
    check(base[0] == 11 && base[page] == 22 && base[page * 2] == 33);
    check(!madvise(base, page, MADV_DOFORK));
    check(!madvise(base + page, page, MADV_KEEPONFORK));
    check(!prctl(PR_SET_THP_DISABLE, 1ul, 2ul, 0ul, 0ul));
    check(prctl(PR_GET_THP_DISABLE) == 3);
    check(!prctl(PR_SET_THP_DISABLE, 0ul, 0ul, 0ul, 0ul));
    check(!munmap(base, span * 2));
}
}
#endif

extern "C" void vm_tests() {
#if TUNIX_SELF_TESTS
    mappings();
    shared_folios();
    budgeted_ipc();
    budgeted_memory();
    advice();
    futex_transitions();
    layouts();
    puts("userspace: native VM advice, folios and fork policies passed");
#endif
}
