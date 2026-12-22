// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/workload.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

namespace {
const char* name(unsigned kind) {
    switch (kind) {
    case TU_WORKLOAD_SYSTEM:
        return "system";
    case TU_WORKLOAD_USER:
        return "user";
    case TU_WORKLOAD_LOGIN:
        return "login";
    case TU_WORKLOAD_SERVICE:
        return "service";
    case TU_WORKLOAD_JOB:
        return "job";
    case TU_WORKLOAD_APP:
        return "application";
    default:
        return "unknown";
    }
}

using Count = unsigned long long;

int resources(int pid, uint64_t process) {
    struct tunix_workload_resources row{};
    row.version = TUNIX_WORKLOAD_VERSION;
    row.size = sizeof(row);
    row.pid = pid;
    row.process = process;
    if (tunix_workload_resources(&row)) {
        if (errno == ENOENT)
            return 0;
        perror("workload resources");
        return 1;
    }
    const auto& policy = row.limits;
    printf("app=%llu tasks.current=%llu tasks.max=%llu tasks.denied=%llu\n"
           "cpu.weight=%u cpu.quota_us=%llu cpu.period_us=%llu cpu.ns=%llu "
           "cpu.throttles=%llu cpu.throttled_ns=%llu\n"
           "memory.current=%llu memory.peak=%llu memory.low=%llu memory.high=%llu "
           "memory.max=%llu memory.high_events=%llu memory.denied=%llu\n"
           "memory.compressed=%llu memory.wired=%llu memory.cached=%llu\n"
           "ipc.current=%llu ipc.max=%llu ipc.denied=%llu\n"
           "io.weight=%u io.read=%llu io.written=%llu\n",
           Count(row.identity), Count(row.tasks), Count(policy.tasks_max), Count(row.tasks_denied),
           policy.cpu_weight, Count(policy.cpu_quota_us), Count(policy.cpu_period_us),
           Count(row.cpu_ns), Count(row.throttles), Count(row.throttled_ns), Count(row.memory),
           Count(row.peak), Count(policy.memory_low), Count(policy.memory_high),
           Count(policy.memory_max), Count(row.high_events), Count(row.memory_denied),
           Count(row.compressed), Count(row.wired), Count(row.cached), Count(row.ipc),
           Count(policy.ipc_max), Count(row.ipc_denied), policy.io_weight, Count(row.io_read),
           Count(row.io_written));
    return 0;
}

bool option(tunix_workload_limits& policy, const char* name, const char* argument) {
    if (*argument < '0' || *argument > '9')
        return false;
    char* end;
    errno = 0;
    uint64_t value = strtoull(argument, &end, 10);
    if (errno || !value)
        return false;
    if (*end) {
        if (end[1] || (strncmp(name, "--memory-", 9) && strcmp(name, "--ipc-max")))
            return false;
        const unsigned shift = *end == 'K' ? 10 : *end == 'M' ? 20 : *end == 'G' ? 30 : 0;
        if (!shift || value > (UINT64_MAX >> shift))
            return false;
        value <<= shift;
    }
    if (!strcmp(name, "--cpu-weight") && value <= 10000)
        policy.cpu_weight = value;
    else if (!strcmp(name, "--io-weight") && value <= 10000)
        policy.io_weight = value;
    else if (!strcmp(name, "--cpu-quota"))
        policy.cpu_quota_us = value;
    else if (!strcmp(name, "--cpu-period"))
        policy.cpu_period_us = value;
    else if (!strcmp(name, "--memory-low"))
        policy.memory_low = value;
    else if (!strcmp(name, "--memory-high"))
        policy.memory_high = value;
    else if (!strcmp(name, "--memory-max"))
        policy.memory_max = value;
    else if (!strcmp(name, "--ipc-max"))
        policy.ipc_max = value;
    else if (!strcmp(name, "--tasks-max") || !strcmp(name, "--pids-max"))
        policy.tasks_max = value;
    else
        return false;
    return true;
}

int usage() {
    fputs("usage: workload show [PID] | workload run [OPTIONS] [--] PROGRAM [ARG ...]\n"
          "  --account --cpu-weight N --io-weight N --cpu-quota US [--cpu-period US]\n"
          "  --memory-low SIZE --memory-high SIZE --memory-max SIZE\n"
          "  --ipc-max SIZE --tasks-max N  (sizes in bytes or K/M/G)\n",
          stderr);
    return 2;
}

int observe(int pid) {
    // A busy group can revise its membership during a paged read. A retry
    // starts from the new group without reusing partial CPU totals.
    for (unsigned attempt = 0; attempt < 4; ++attempt) {
        struct tunix_workload_sample row{};
        row.version = TUNIX_WORKLOAD_VERSION;
        row.size = sizeof(row);
        row.pid = pid;
        uint64_t user = 0, kernel = 0;
        for (;;) {
            if (tunix_workload_sample(&row))
                break;
            if (UINT64_MAX - user < row.user_ns || UINT64_MAX - kernel < row.kernel_ns) {
                errno = EOVERFLOW;
                break;
            }
            user += row.user_ns;
            kernel += row.kernel_ns;
            if (!row.more) {
                printf(
                    "id=%llu parent=%llu kind=%s uid=%u role=%u members=%llu user_ns=%llu kernel_ns=%llu\n",
                    (unsigned long long)row.identity, (unsigned long long)row.parent,
                    name(row.kind), row.uid, row.service_role, (unsigned long long)row.members,
                    (unsigned long long)user, (unsigned long long)kernel);
                return resources(pid, row.process);
            }
        }
        if (errno != EAGAIN)
            break;
    }
    perror("workload show");
    return 1;
}
}

int workload_main(int argc, char** argv) {
    if (argc >= 3 && !strcmp(argv[1], "run")) {
        tunix_workload_limits policy{};
        policy.version = TUNIX_WORKLOAD_VERSION;
        policy.size = sizeof(policy);
        int at = 2;
        while (at < argc && !strncmp(argv[at], "--", 2) && argv[at][2]) {
            if (!strcmp(argv[at], "--account")) {
                ++at;
                continue;
            }
            if (at + 1 == argc || !option(policy, argv[at], argv[at + 1]))
                return usage();
            at += 2;
        }
        const bool limited = at > 2;
        if (at < argc && !strcmp(argv[at], "--"))
            ++at;
        if (at == argc)
            return usage();
        if (limited ? tunix_workload_enter_limited(&policy) : tunix_workload_enter_app()) {
            perror("workload run");
            return 1;
        }
        execvp(argv[at], argv + at);
        const int status = errno == ENOENT ? 127 : 126;
        perror(argv[at]);
        return status;
    }
    if (argc == 2 && !strcmp(argv[1], "show"))
        return observe(0);
    if (argc == 3 && !strcmp(argv[1], "show")) {
        char* end;
        errno = 0;
        const long pid = strtol(argv[2], &end, 10);
        if (!errno && !*end && pid > 0 && pid <= INT32_MAX)
            return observe(int(pid));
    }
    return usage();
}
