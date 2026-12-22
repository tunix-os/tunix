// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix.h>
#include <tunix/hardware_info.h>
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include "../compat/include/sys/sysctl.h"
#include "../compat/include/sys/sysinfo.h"

namespace {
void check(bool okay, const char* message) {
    if (!okay) {
        dprintf(2, "compatibility: FAILED %s\n", message);
        _exit(110);
    }
}
}

extern "C" void compatibility_tests() {
    auto* library = dlopen("libtunix-observe.so", RTLD_NOW);
    check(library, "load optional adapter");
    auto count = reinterpret_cast<decltype(&get_nprocs)>(dlsym(library, "get_nprocs"));
    auto query = reinterpret_cast<decltype(&sysctlbyname)>(dlsym(library, "sysctlbyname"));
    check(count && query, "source-port entry points");
    struct tunix_hardware_query native{};
    native.version = TU_HARDWARE_VERSION;
    native.bytes = sizeof(native);
    native.kind = TU_HARDWARE_CPU;
    check(!tunix_hardware_query(&native), "native source");
    check(count() == int(native.total), "GNU count matches native inventory");
    int cpus = 0;
    size_t bytes = sizeof(cpus);
    check(!query("hw.ncpu", &cpus, &bytes, nullptr, 0) && cpus == int(native.total),
          "BSD count matches native inventory");
    bytes = 0;
    check(!query("hw.machine", nullptr, &bytes, nullptr, 0) && bytes == 6, "BSD size query");
    char machine[8]{};
    bytes = 3;
    check(query("hw.machine", machine, &bytes, nullptr, 0) == -1 && errno == ENOMEM && bytes == 3 &&
              !memcmp(machine, "amd", 3),
          "BSD short prefix");
    bytes = sizeof(cpus);
    check(query("hw.ncpu", reinterpret_cast<void*>(1), &bytes, nullptr, 0) == -1 && errno == EFAULT,
          "recoverable invalid output");
    check(query(reinterpret_cast<const char*>(1), nullptr, &bytes, nullptr, 0) == -1 &&
              errno == EFAULT,
          "recoverable invalid name");
    const auto child = fork();
    check(child >= 0, "authority fork");
    if (!child) {
        check(!tunix_syscall6(TU_CAP_ENTER, 0, 0, 0, 0, 0, 0), "enter confinement");
        check(count() == -1 && errno == EPERM, "loaded adapter does not grant authority");
        check(query("hw.machine", nullptr, &bytes, nullptr, 0) == -1 && errno == EPERM,
              "fixed response retains authority boundary");
        _exit(0);
    }
    int status;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
          "authority result");
    check(!dlclose(library), "quiesced adapter close");
    puts("userspace: optional GNU/BSD observation adapters passed");
}
