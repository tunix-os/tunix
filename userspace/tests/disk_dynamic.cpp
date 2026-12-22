// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix.h>
#include <string.h>
#include <pthread.h>
#include <dlfcn.h>

extern "C" int disk_answer();
extern "C" int disk_tls_72();
alignas(64) __thread int local = 17;
alignas(32768) static __thread volatile unsigned char thread_zero[128 * 1024];

static bool aligned_tls() {
    auto address = reinterpret_cast<uintptr_t>(&thread_zero);
    asm volatile("" : "+r"(address));
    return !(address & (32768u - 1));
}

static void* worker(void*) {
    if (local != 17 || disk_answer() != 42 || disk_tls_72() != 72 || !aligned_tls() ||
        thread_zero[sizeof(thread_zero) - 1])
        _exit(30);
    local = 99;
    thread_zero[sizeof(thread_zero) - 1] = 18;
    return nullptr;
}

extern "C" int main(int argc, char** argv, char** envp) {
    if (argc != 2 || strcmp(argv[1], "disk-test") || !envp[0] || strcmp(envp[0], "DISK=1") ||
        disk_answer() != 43 || disk_tls_72() != 73 || local != 17 || !aligned_tls() ||
        thread_zero[sizeof(thread_zero) - 1])
        return 31;
    // A runtime lookup imports the entire startup graph, including high TLS IDs.
    auto* last = reinterpret_cast<int (*)()>(dlsym(RTLD_DEFAULT, "disk_tls_72"));
    if (!last || last() != 73)
        return 37;
    for (unsigned i = 0; i != 2; ++i) {
        auto* library = dlopen("libdisk-tls-73.so", RTLD_NOW);
        auto* runtime =
            library ? reinterpret_cast<int (*)()>(dlsym(library, "disk_tls_73")) : nullptr;
        if (!runtime || runtime() != 74 || dlclose(library))
            return 38;
    }
    if (fcntl(200, F_GETFD) < 0 || fcntl(201, F_GETFD) != -1 || errno != EBADF)
        return 32;
    pthread_t thread;
    if (pthread_create(&thread, nullptr, worker, nullptr) || pthread_join(thread, nullptr) ||
        local != 17 || thread_zero[sizeof(thread_zero) - 1])
        return 33;
    const auto child = fork();
    if (child < 0)
        return 34;
    if (!child)
        _exit(disk_answer() == 43 && local == 17 ? 0 : 35);
    int status;
    return waitpid(child, &status, 0) == child && !status ? 0 : 36;
}
