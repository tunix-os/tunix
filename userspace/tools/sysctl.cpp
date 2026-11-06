#include <unistd.h>
#include <tunix.h>
#include <tunix/sysctl.h>
#include <tunix/network_management.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
        if (!equal && single && !describe && strncmp(r.name, "vm.", 3) &&
            strncmp(r.name, "kern.sched.", 11) && strncmp(r.name, "net.", 4))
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
