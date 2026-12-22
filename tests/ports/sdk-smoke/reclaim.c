// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/* Exercise real image faults while other CPUs execute, fork and use the loader. */
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <tunix/sysctl.h>
#include <unistd.h>

static int (*page)(unsigned);
static int (*bss)(int);
static unsigned stop, failed, scans, calls;

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            printf("SDK reclaim failure at %d\n", __LINE__);                                       \
            return 70;                                                                             \
        }                                                                                          \
    } while (0)

static uint64_t metric(const char* name) {
    struct tunix_sysctl_request r = {
        .version = TUNIX_SYSCTL_VERSION,
        .bytes = sizeof(r),
        .operation = TU_SYSCTL_READ,
    };
    strcpy(r.name, name);
    return tunix_sysctl(&r) ? UINT64_MAX : r.value;
}

static int setting(const char* name, uint64_t value) {
    struct tunix_sysctl_request r = {
        .version = TUNIX_SYSCTL_VERSION,
        .bytes = sizeof(r),
        .operation = TU_SYSCTL_WRITE,
        .value = value,
    };
    strcpy(r.name, name);
    return tunix_sysctl(&r);
}

static void* execute(void* unused) {
    (void)unused;
    while (!__atomic_load_n(&stop, __ATOMIC_ACQUIRE)) {
        if (page(0) != 0x12 || page(255) != 0x34 || bss(-1) != 7)
            __atomic_store_n(&failed, 1u, __ATOMIC_RELEASE);
        __atomic_add_fetch(&calls, 1u, __ATOMIC_RELAXED);
    }
    return NULL;
}

static void* pressure(void* unused) {
    (void)unused;
    for (unsigned i = 0; i < 8; ++i) {
        if (setting("vm.reclaim_pages", 32768))
            __atomic_store_n(&failed, 1u, __ATOMIC_RELEASE);
        __atomic_add_fetch(&scans, 1u, __ATOMIC_RELEASE);
    }
    return NULL;
}

int main(void) {
    void* module = dlopen("/usr/lib/sdk-test/plugin.so", RTLD_NOW);
    CHECK(module);
    page = (int (*)(unsigned))dlsym(module, "plugin_page");
    bss = (int (*)(int))dlsym(module, "plugin_bss");
    CHECK(page && bss && page(0) == 0x12 && page(255) == 0x34 && bss(7) == 7);
    static int exit_count;
    int (*register_exit)(int*) = dlsym(module, "plugin_register_exit");
    CHECK(register_exit && !register_exit(&exit_count));
    CHECK(!setting("vm.image_reclaim", 1) && !setting("vm.image_reclaim_age", 1));
    uint64_t evictions = metric("vm.image_reclaim_ptes"), faults = metric("vm.image_refaults");
    CHECK(evictions != UINT64_MAX && faults != UINT64_MAX);
    pthread_t workers[2], collector;
    CHECK(!pthread_create(&workers[0], NULL, execute, NULL));
    CHECK(!pthread_create(&workers[1], NULL, execute, NULL));
    CHECK(!pthread_create(&collector, NULL, pressure, NULL));
    for (unsigned i = 0; i < 8; ++i) {
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            if (page(0) != 0x12 || page(255) != 0x34 || bss(-1) != 7 || bss(99) != 99)
                _exit(80);
            _exit(0);
        }
        int status;
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
        CHECK(bss(-1) == 7);
        void* extra = dlopen("/usr/lib/sdk-test/plugin.so", RTLD_NOW);
        CHECK(extra && !dlclose(extra));
        CHECK(exit_count == 0);
    }
    CHECK(!pthread_join(collector, NULL));
    __atomic_store_n(&stop, 1u, __ATOMIC_RELEASE);
    CHECK(!pthread_join(workers[0], NULL) && !pthread_join(workers[1], NULL));
    CHECK(!__atomic_load_n(&failed, __ATOMIC_ACQUIRE) && scans == 8 && calls);
    CHECK(metric("vm.image_reclaim_ptes") > evictions && metric("vm.image_refaults") > faults);
    CHECK(!dlclose(module)); /* All callers quiesced before removing their code. */
    CHECK(exit_count == 1);
    module = dlopen("/usr/lib/sdk-test/plugin.so", RTLD_NOW);
    CHECK(module);
    bss = (int (*)(int))dlsym(module, "plugin_bss");
    register_exit = dlsym(module, "plugin_register_exit");
    CHECK(register_exit && !register_exit(&exit_count));
    CHECK(bss && bss(-1) == 0 && !dlclose(module));
    CHECK(exit_count == 2);
    printf(
        "SDK image reclaim execution fork pins reload passed: evicted=%llu refaults=%llu calls=%u\n",
        (unsigned long long)(metric("vm.image_reclaim_ptes") - evictions),
        (unsigned long long)(metric("vm.image_refaults") - faults), calls);
    return 0;
}
