// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <unistd.h>
#ifndef NETWORK_TUNING_HOST_TEST
#include <tunix.h>
#else
#include <errno.h>
#endif
#include <tunix/sysctl.h>
#include <tunix/network_management.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../services/network/configuration/tuning_file.hpp"

namespace {
int query(tunix_sysctl_request& r) {
    if (strncmp(r.name, "net.", 4))
        return tunix_sysctl(&r);
    const auto fd = tunix_network_management_open(
        TUNIX_NET_INSPECT | (r.operation == TU_SYSCTL_WRITE ? TUNIX_NET_CONFIGURE : 0));
    if (fd < 0)
        return -1;
    tunix_net_message message{};
    message.version = TUNIX_NET_VERSION;
    message.size = sizeof(message);
    message.operation = TU_NET_TUNING;
    message.tuning = r;
    int error = 0;
    if (r.operation == TU_SYSCTL_WRITE) {
        message.tuning.operation = TU_SYSCTL_READ;
        if (tunix_network_management(fd, &message))
            error = errno;
        message.tuning = r;
    }
    if (!error && tunix_network_management(fd, &message))
        error = errno;
    if (!error)
        r = message.tuning;
    close(fd);
    if (error) {
        errno = error;
        return -1;
    }
    return 0;
}

/** Validate the entire file and provider metadata before writing any setting.
 * One retained capability targets one incarnation. A later service/range failure
 * may leave a prefix applied; report it rather than silently retrying/rolling back.
 */
int load_network_file(const char* path) {
    using network::configuration::TuningFile;
    auto* file = fopen(path, "r");
    if (!file) {
        perror(path);
        return 1;
    }
    TuningFile parsed;
    const bool valid = parsed.load(file);
    fclose(file);
    if (!valid) {
        fprintf(stderr, "sysctl: invalid network tuning file %s; no settings applied\n", path);
        return 1;
    }
    const int fd = tunix_network_management_open(TUNIX_NET_INSPECT | TUNIX_NET_CONFIGURE);
    if (fd < 0) {
        perror("sysctl: network tuning capability");
        return 1;
    }
    tunix_net_message m{};
    auto prepare = [&](unsigned operation, const TuningFile::Entry& e) {
        m = {};
        m.version = TUNIX_NET_VERSION;
        m.size = sizeof(m);
        m.operation = TU_NET_TUNING;
        m.tuning.version = TUNIX_SYSCTL_VERSION;
        m.tuning.bytes = sizeof(m.tuning);
        m.tuning.operation = operation;
        strcpy(m.tuning.name, e.name);
        m.tuning.value = e.value;
    };
    bool okay = true;
    for (size_t i = 0; i < parsed.size(); ++i) {
        prepare(TU_SYSCTL_READ, parsed[i]);
        if (tunix_network_management(fd, &m) || !(m.tuning.flags & TU_SYSCTL_WRITABLE) ||
            parsed[i].value < m.tuning.minimum || parsed[i].value > m.tuning.maximum) {
            fprintf(stderr, "sysctl: preflight failed for %s; no settings applied\n",
                    parsed[i].name);
            okay = false;
            break;
        }
    }
    size_t applied = 0;
    while (okay && applied < parsed.size()) {
        const auto& e = parsed[applied];
        prepare(TU_SYSCTL_READ, e);
        if (tunix_network_management(fd, &m)) {
            okay = false;
            break;
        }
        const auto generation = m.generation;
        prepare(TU_SYSCTL_WRITE, e);
        m.generation = generation;
        if (tunix_network_management(fd, &m)) {
            okay = false;
            break;
        }
        ++applied;
    }
    close(fd);
    if (!okay) {
        fprintf(
            stderr,
            "sysctl: network tuning stopped after %zu acknowledged writes; inspect current values\n",
            applied);
        return 1;
    }
    printf("sysctl: applied %zu network settings from %s\n", applied, path);
    return 0;
}

void print(const tunix_sysctl_request& r, bool numeric, bool describe) {
    if (numeric)
        printf("%llu\n", (unsigned long long)r.value);
    else if (describe)
        printf("%s = %llu [%s, %llu..%llu, default=%llu, generation=%llu]\n", r.name,
               (unsigned long long)r.value, r.unit, (unsigned long long)r.minimum,
               (unsigned long long)r.maximum, (unsigned long long)r.initial,
               (unsigned long long)r.generation);
    else
        printf("%s = %llu\n", r.name, (unsigned long long)r.value);
}
}

int sysctl_main(int argc, char** argv) {
    if (argc >= 2 && !strcmp(argv[1], "-p")) {
        if (argc > 3) {
            fputs("usage: sysctl -p [NETWORK_FILE]\n", stderr);
            return 2;
        }
        return load_network_file(argc == 3 ? argv[2] : "/etc/network/network-srv.conf");
    }
    bool numeric = false, describe = false;
    int index = 1;
    for (; index < argc && argv[index][0] == '-'; ++index) {
        if (!strcmp(argv[index], "-n"))
            numeric = true;
        else if (!strcmp(argv[index], "-d"))
            describe = true;
        else if (!strcmp(argv[index], "-w")) {
        } else if (!strcmp(argv[index], "-a") && index + 1 == argc) {
            uint64_t cursor = 0;
            for (;;) {
                tunix_sysctl_request r{};
                r.version = TUNIX_SYSCTL_VERSION;
                r.bytes = sizeof(r);
                r.operation = TU_SYSCTL_NEXT;
                r.cursor = cursor;
                if (tunix_sysctl(&r)) {
                    if (errno == ENOENT)
                        return 0;
                    perror("sysctl");
                    return 1;
                }
                print(r, numeric, describe);
                cursor = r.cursor;
            }
        } else {
            fputs("usage: sysctl [-n|-d] -a | [-w] name[=value] ...\n", stderr);
            return 2;
        }
    }
    if (index == argc) {
        fputs("sysctl: expected setting name\n", stderr);
        return 2;
    }
    const bool single = index + 1 == argc;
    int status = 0;
    for (; index < argc; ++index) {
        tunix_sysctl_request r{};
        r.version = TUNIX_SYSCTL_VERSION;
        r.bytes = sizeof(r);
        r.operation = TU_SYSCTL_READ;
        const auto* equal = strchr(argv[index], '=');
        const auto length = equal ? size_t(equal - argv[index]) : strlen(argv[index]);
        if (!length || length >= sizeof(r.name)) {
            fputs("sysctl: invalid name\n", stderr);
            return 2;
        }
        memcpy(r.name, argv[index], length);
        if (equal) {
            char* end;
            errno = 0;
            r.value = strtoull(equal + 1, &end, 10);
            if (!equal[1] || equal[1] == '-' || *end || errno) {
                fputs("sysctl: expected unsigned decimal value\n", stderr);
                return 2;
            }
            r.operation = TU_SYSCTL_WRITE;
        }
        // Confined compatibility clients have access to this file but no
        // native query rights. Let the native catalog recognize all other
        // settings without maintaining a second list of supported prefixes.
        if (!equal && single && !describe && !strcmp(r.name, "kernel.ostype"))
            execv("/bin/busybox", argv);
        if (query(r)) {
            // Preserve read-only Linux compatibility nodes through BusyBox and
            // the caller's opted-in namespace. Native writes never use files.
            if (!equal && errno == ENOENT && single && !describe) {
                execv("/bin/busybox", argv);
            }
            perror(argv[index]);
            status = 1;
        } else
            print(r, numeric, describe);
    }
    return status;
}
