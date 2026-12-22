// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#if TUNIX_NETWORK_BENCHMARK
#include <tunix/sync.h>
#include <stdio.h>

namespace network_benchmark {
// Diagnostic image only. Selection cannot enable an unqualified instruction.
// Call before creating workers; each worker's counters remain thread-local.
inline void configure_wait(const char* role) {
    tunix_wait_info info{};
    const auto required =
        TUNIX_NETWORK_BENCH_WAIT == TUNIX_SYNC_MWAITX ? TU_WAIT_MWAITX : TU_WAIT_WAITPKG;
    const auto usable = tunix_sync_usable_waits();
    if (tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_WAIT_INFO, uintptr_t(&info), 0, 0, 0, 0) ||
        info.version != 1 || info.bytes != sizeof(info) || info.cpus != 2 || !info.tsc_hz ||
        !(info.features & required) || !(usable & required) ||
        tunix_sync_set_wait(TUNIX_NETWORK_BENCH_WAIT)) {
        dprintf(2, "network-bench: FAILED %s wait qualification\n", role);
        _exit(1);
    }
    dprintf(2, "network-bench-wait role=%s mode=%u cpus=%u features=%llu usable=%llu tsc_hz=%llu\n",
            role, TUNIX_NETWORK_BENCH_WAIT, info.cpus, (unsigned long long)info.features,
            (unsigned long long)usable, (unsigned long long)info.tsc_hz);
}

inline void counters(const char* role, unsigned owner) {
    tunix_sync_stats stats{};
    tunix_sync_get_stats(&stats, 0);
    dprintf(2, "network-bench-waits role=%s owner=%u hardware=%llu pauses=%llu waits=%llu\n", role,
            owner, (unsigned long long)stats.hardware_attempts, (unsigned long long)stats.pauses,
            (unsigned long long)stats.waits);
}
}
#endif
