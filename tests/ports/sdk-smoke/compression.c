// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/* Real CPL3 faults while another CPU repeatedly withdraws anonymous mappings. */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <tunix/sysctl.h>
#include <unistd.h>

#define PAGES 1024u
static unsigned char* data;
static unsigned stop, failed, calls;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            printf("SDK compression failure at %d\n", __LINE__);                                   \
            return 72;                                                                             \
        }                                                                                          \
    } while (0)

static uint64_t metric(const char* name) {
    struct tunix_sysctl_request r = {
        .version = TUNIX_SYSCTL_VERSION, .bytes = sizeof(r), .operation = TU_SYSCTL_READ};
    unsigned i = 0;
    do {
        r.name[i] = name[i];
    } while (name[i++]);
    return tunix_sysctl(&r) ? UINT64_MAX : r.value;
}

static int set(const char* name, uint64_t value) {
    struct tunix_sysctl_request r = {.version = TUNIX_SYSCTL_VERSION,
                                     .bytes = sizeof(r),
                                     .operation = TU_SYSCTL_WRITE,
                                     .value = value};
    unsigned i = 0;
    do {
        r.name[i] = name[i];
    } while (name[i++]);
    return tunix_sysctl(&r);
}

static unsigned char expected(unsigned page, unsigned byte) {
    uint32_t value = (page + 1) * 747796405u + byte * 2891336453u;
    value ^= value >> 16;
    value *= 2246822519u;
    value ^= value >> 13;
    return byte < 1024 ? (unsigned char)value : (unsigned char)((byte + page) % 13);
}

static void* read_hot(void* unused) {
    (void)unused;
    while (!__atomic_load_n(&stop, __ATOMIC_ACQUIRE)) {
        for (unsigned p = 0; p < 16; p++)
            for (unsigned b = 0; b < 4096; b += 511)
                if (data[p * 4096 + b] != expected(p, b))
                    __atomic_store_n(&failed, 1u, __ATOMIC_RELEASE);
        __atomic_add_fetch(&calls, 1u, __ATOMIC_RELAXED);
    }
    return NULL;
}

int main(void) {
    uint64_t cap = metric("vm.compress.pool_bytes");
    uint64_t before = metric("vm.compress.pageouts"), restored = metric("vm.compress.restores");
    CHECK(cap != UINT64_MAX && before != UINT64_MAX && restored != UINT64_MAX);
    CHECK(!set("vm.compress.pool_bytes", 64u << 20));
    data = malloc(PAGES * 4096);
    CHECK(data);
    for (unsigned p = 0; p < PAGES; p++)
        for (unsigned b = 0; b < 4096; b++)
            data[p * 4096 + b] = expected(p, b);
    pthread_t workers[2];
    CHECK(!pthread_create(&workers[0], NULL, read_hot, NULL));
    CHECK(!pthread_create(&workers[1], NULL, read_hot, NULL));
    for (unsigned round = 0; round < 8; round++) {
        CHECK(!set("vm.compress.reclaim_pages", 16384));
        if (round == 3) {
            pid_t child = fork();
            CHECK(child >= 0);
            if (!child) {
                for (unsigned p = 32; p < PAGES; p += 17)
                    for (unsigned b = 0; b < 4096; b += 127)
                        if (data[p * 4096 + b] != expected(p, b))
                            _exit(81);
                data[33 * 4096 + 2048] ^= 0xff;
                if (data[33 * 4096 + 2048] == expected(33, 2048))
                    _exit(82);
                _exit(0);
            }
            int status;
            CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
        }
    }
    __atomic_store_n(&stop, 1u, __ATOMIC_RELEASE);
    CHECK(!pthread_join(workers[0], NULL) && !pthread_join(workers[1], NULL));
    CHECK(!__atomic_load_n(&failed, __ATOMIC_ACQUIRE) && calls);
    for (unsigned p = 0; p < PAGES; p++)
        for (unsigned b = 0; b < 4096; b++)
            CHECK(data[p * 4096 + b] == expected(p, b));
    CHECK(metric("vm.compress.pageouts") > before && metric("vm.compress.restores") > restored);
    printf(
        "SDK compressed paging execution fork roundtrip passed: pageouts=%llu restores=%llu calls=%u\n",
        (unsigned long long)(metric("vm.compress.pageouts") - before),
        (unsigned long long)(metric("vm.compress.restores") - restored), calls);
    free(data);
    CHECK(!set("vm.compress.pool_bytes", cap));
    return 0;
}
