// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix.h>
#include <string.h>
#include <tunix/service.h>
#ifdef TUNIX_LX_WORKER_TEST
#include "linux_worker.hpp"
#endif

// This ELF is installed only in the ext2 fixture, never in the kernel image.
namespace {
__thread int local = 73;
alignas(32768) __thread volatile unsigned char tls_template[96 * 1024] = {19};
alignas(1u << 22) volatile unsigned char zero[128 * 1024];
const unsigned char initialized[64 * 1024] = {19, 27, 42};
}

extern "C" int main(int argc, char** argv, char** envp) {
    if (argc != 2 || strcmp(argv[1], "disk-test") || !envp[0] || strcmp(envp[0], "DISK=1"))
        return 10;
    if (tunix_service_role() != TU_ROLE_NONE)
        return 18;
    auto zero_address = reinterpret_cast<uintptr_t>(&zero);
    asm volatile("" : "+r"(zero_address));
    if (zero_address & ((1u << 22) - 1))
        return 19;
    auto tls_address = reinterpret_cast<uintptr_t>(&tls_template);
    asm volatile("" : "+r"(tls_address));
    if (tls_address & (32768u - 1))
        return 20;
    uid_t real, effective, saved;
    if (getresuid(&real, &effective, &saved) || real != effective || real != saved ||
        getgid() != getegid() || local != 73 || tls_template[0] != 19 ||
        tls_template[sizeof(tls_template) - 1])
        return 11; // Set-ID transitions remain deferred even for valid disk ELFs.
    if (fcntl(200, F_GETFD) < 0 || fcntl(201, F_GETFD) != -1 || errno != EBADF)
        return 12;
#ifdef TUNIX_LX_WORKER_TEST
    if (!strcmp(argv[0], "/mnt/disk-static")) {
        if (const auto result = linux_worker_test::run()) {
            dprintf(1, "Linux worker: check %d failed (errno %d)\n", result, errno);
            return result;
        }
        dprintf(1, "Linux worker: static, dynamic, CET, retirement and confinement passed\n");
    }
#endif
    const auto child = fork();
    if (child < 0)
        return 13;
    if (!child) {
        for (unsigned i = 0; i < sizeof(zero); i += 4096) {
            if (zero[i] || initialized[i % sizeof(initialized)] != (i == 0 || i == 65536 ? 19 : 0))
                _exit(14);
            zero[i] = 57;
        }
        local = 29;
        tls_template[sizeof(tls_template) - 1] = 61;
        _exit(0);
    }
    int status;
    if (waitpid(child, &status, 0) != child || status || local != 73 ||
        tls_template[sizeof(tls_template) - 1])
        return 15;
    for (unsigned i = 0; i < sizeof(zero); i += 4096)
        if (zero[i])
            return 16;
    return 0;
}
