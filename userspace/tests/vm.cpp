#include <sys/mman.h>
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
    advice();
    layouts();
    puts("userspace: native VM advice, folios and fork policies passed");
#endif
}
