// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/confinement.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

namespace {
constexpr struct {
    const char* flag;
    uint64_t drop;
    const char* operation;
} rules[]{
    {"--no-network", TU_ALLOW_NETWORK | TU_ALLOW_RESOLVE, "Internet socket creation and DNS"},
    {"--read-only-paths", TU_ALLOW_MUTATE_PATHS, "writes through ambient paths"},
    {"--no-local-names", TU_ALLOW_LOCAL_NAMES, "Unix socket pathname lookup and binding"},
    {"--no-named-ipc", TU_ALLOW_NAMED_IPC, "named shared memory, queues and System V IPC"},
    {"--no-services", TU_ALLOW_SERVICES, "service discovery and private scopes"},
    {"--no-audio", TU_ALLOW_PLAYBACK, "new playback streams"},
    {"--no-render", TU_ALLOW_RENDER, "new render connections"},
    {"--no-children", TU_ALLOW_CHILDREN, "child processes (threads still work)"},
    {"--no-child-signals", TU_ALLOW_SIGNAL_CHILDREN, "signals to direct children"},
    {"--no-domain-info", TU_ALLOW_DOMAIN_INFO, "listing other domain members"},
    {"--no-jit", TU_ALLOW_JIT, "executable code publication"},
    {"--no-fd-passing", TU_ALLOW_SEND_FDS | TU_ALLOW_RECEIVE_FDS, "descriptor passing"},
};

int usage(FILE* out) {
    fputs("usage: confine [OPTION ...] -- PROGRAM [ARG ...]\n"
          "Keep standard streams, close other FDs and permanently drop privileges.\n"
          "Each option removes additional authority:\n",
          out);
    for (const auto& rule : rules)
        fprintf(out, "  %-20s %s\n", rule.flag, rule.operation);
    return out == stdout ? 0 : 2;
}
}

int confine_main(int argc, char** argv) {
    if (argc == 2 && !strcmp(argv[1], "--help"))
        return usage(stdout);
    int i = 1;
    uint64_t denied = 0;
    for (; i < argc && strcmp(argv[i], "--"); ++i) {
        bool matched = false;
        for (const auto& rule : rules)
            if (!strcmp(argv[i], rule.flag)) {
                denied |= rule.drop;
                matched = true;
                break;
            }
        if (!matched)
            return usage(stderr);
    }
    if (++i >= argc)
        return usage(stderr);

    // Intersect with the current ceiling so a nested invocation can only
    // narrow it. No inherited directory or control FD above stderr remains.
    tunix_confinement state{};
    if (tunix_confinement_get(&state) || close_range(3, UINT32_MAX, 0) ||
        tunix_confine(state.allowed & ~denied)) {
        perror("confine");
        return 1;
    }
    execvp(argv[i], argv + i);
    const int status = errno == ENOENT ? 127 : 126;
    perror(argv[i]);
    return status;
}
