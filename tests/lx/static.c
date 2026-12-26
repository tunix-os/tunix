// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Built by the host's regular Linux toolchain without any Tunix headers.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <x86gprintrin.h>

static _Thread_local volatile int local = 57;
static jmp_buf resume;

__attribute__((noinline)) static void escape(void) {
    ++local;
    longjmp(resume, 1);
}

int main(int argc, char** argv) {
    if (argc == 2 && !strcmp(argv[1], "standalone"))
        return !getauxval(AT_BASE) && _get_ssp() && access("/tmp", F_OK) < 0 &&
                       write(1, "standalone", 10) == 10
                   ? 0
                   : 48;
    // A static application can use a runtime's private scratch and exec a
    // dynamic program from the same catalog. Only the latter gets AT_BASE.
    if (argc == 2 && !strcmp(argv[1], "mixed")) {
        const int fd = open("/tmp/out", O_CREAT | O_EXCL | O_WRONLY, 0600);
        if (getauxval(AT_BASE) || !_get_ssp() || fd < 0 || write(fd, "mixed catalog", 13) != 13 ||
            close(fd))
            return 46;
        execl("/usr/bin/cat", "cat", "/tmp/out", (char*)NULL);
        return 47;
    }
    if (argc != 2 || strcmp(argv[0], "lx-static") || strcmp(argv[1], "disk-test") ||
        !getenv("LX_TEST") || strcmp(getenv("LX_TEST"), "1") || getenv("DISK") ||
        getauxval(AT_PAGESZ) != 4096 || !getauxval(AT_PHDR) || !getauxval(AT_RANDOM) ||
        getauxval(AT_BASE) || getauxval(AT_CLKTCK) != 100)
        return 31;
    if (getuid() != 1001 || geteuid() != 1001 || getgid() != 1001 || getegid() != 1001 ||
        getpid() <= 0 || gettid() <= 0)
        return 32;
    unsigned long status = 0;
    if (!_get_ssp() || syscall(SYS_arch_prctl, 0x5005, &status) || status != 1 ||
        syscall(SYS_arch_prctl, 0x5001, 1UL) || syscall(SYS_arch_prctl, 0x5003, ~0UL))
        return 33;
    if (syscall(SYS_arch_prctl, 0x5002, 1UL) != -1 || errno != EPERM ||
        syscall(SYS_arch_prctl, 0x5004, 1UL) != -1 || errno != EPERM || !_get_ssp())
        return 34;
    if (local != 57)
        return 35;
    if (!setjmp(resume))
        escape();
    if (local != 58)
        return 36;
    // Native confinement control and x32's version of getpid must not alias
    // a Tunix operation. Neither new processes nor pathname access were delegated.
    if (syscall(595, 0, 0, 0, 0, 0, 0) != -1 || errno != ENOSYS ||
        syscall(SYS_getpid | 0x40000000) != -1 || errno != ENOSYS ||
        syscall(SYS_getpid | (1UL << 32)) != -1 || errno != ENOSYS || syscall(SYS_fork) != -1 ||
        errno != EPERM || syscall(SYS_kill, getppid(), 0) != -1 || errno != EPERM ||
        syscall(SYS_openat, -100, "/mnt/hello", 0) != -1 || errno != EPERM)
        return 37;
    char byte;
    if (read(200, &byte, 1) != -1 || errno != EBADF || read(0, &byte, 1) != -1 || errno != EBADF)
        return 38;
    // dup3 selects a particular slot and sets close-on-exec atomically.
    // A negative target must not request an arbitrary free descriptor.
    if (dup3(1, -1, O_CLOEXEC) != -1 || errno != EBADF || dup3(1, 1, 0) != -1 || errno != EINVAL ||
        dup3(1, 3, O_CLOEXEC) != 3 || fcntl(3, F_GETFD) != FD_CLOEXEC || read(3, &byte, 1) != -1 ||
        (errno != EBADF && errno != EPERM) || close(3))
        return 45;
    struct timespec ts;
    struct rlimit limit;
    unsigned char noise[32];
    if (getrandom(noise, sizeof(noise), 0) != sizeof(noise) ||
        clock_gettime(CLOCK_MONOTONIC, &ts) || getrlimit(RLIMIT_STACK, &limit) || !limit.rlim_cur)
        return 39;
    unsigned char* pages =
        mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (pages == MAP_FAILED)
        return 40;
    pages[4096] = noise[0];
    if (mprotect(pages, 4096, PROT_READ | PROT_EXEC) != -1 || errno != EACCES ||
        mprotect(pages, 8192, PROT_READ) || pages[4096] != noise[0] || munmap(pages, 8192))
        return 41;
    const unsigned long end = syscall(SYS_brk, 0);
    if (!end || (unsigned long)syscall(SYS_brk, end + 8193) != end + 8193)
        return 42;
    *(volatile char*)(end + 8192) = 1;
    if ((unsigned long)syscall(SYS_brk, end) != end)
        return 43;
    if (write(1, "linux-glibc", 11) != 11)
        return 44;
    return 0;
}
