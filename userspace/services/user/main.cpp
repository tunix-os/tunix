// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../build_version.hpp"
#include "runtime.hpp"
#include <tunix/service.h>
#if TUNIX_USER_TEST
#include <tunix/mount.h>
#include <tunix/network_management.h>
#include <tunix/storage.h>
#endif
#include <tunix.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern "C" int main(int argc, char** argv, char** environment) {
    if (tunix::service::report_version(argc, argv, "user-srv"))
        return 0;
    if (tunix_service_role() != TU_ROLE_USER || argc != 3 ||
        strcmp(argv[1], "--service-provider") || !environment || *environment || getuid() != 0 ||
        geteuid() != 0 || getgid() != 0)
        return 77;
    char* end = nullptr;
    const uint64_t incarnation = strtoull(argv[2], &end, 10);
    if (!incarnation || !end || *end)
        return 77;
#if TUNIX_USER_TEST
    // Invalid selectors are harmless even in a regression. EPERM must precede
    // power dispatch and pathname lookup for the live root account provider.
    tunix_mount_request mount{};
    mount.version = TU_MOUNT_VERSION;
    mount.bytes = sizeof(mount);
    mount.operation = TU_MOUNT_OPEN;
    mount.handle = -1;
    tunix_storage_request disk{};
    disk.version = TUNIX_STORAGE_VERSION;
    disk.size = sizeof(disk);
    disk.operation = TU_STORAGE_OPEN;
    disk.handle = -1;
    tunix_sysctl_request tuning{};
    tuning.version = TUNIX_SYSCTL_VERSION;
    tuning.bytes = sizeof(tuning);
    tuning.operation = TU_SYSCTL_WRITE;
    strcpy(tuning.name, "test.nonexistent");

    if (tunix_mount_control(&mount) != -1 || errno != EPERM || tunix_storage_control(&disk) != -1 ||
        errno != EPERM || tunix_sysctl(&tuning) != -1 || errno != EPERM ||
        tunix_network_management_open(TUNIX_NET_INSPECT | TUNIX_NET_CONFIGURE) != -1 ||
        errno != EPERM || tunix_syscall6(TU_POWER_CONTROL, UINT32_MAX, 0, 0, 0, 0, 0) != -EPERM ||
        execve("/missing-account-test-image", argv, environment) != -1 || errno != EPERM)
        return 77;
#endif
    const int error = service::users::run(incarnation);
    if (error)
        dprintf(2, "user-srv: stopped with error=%d\n", error);
    return error ? 1 : 0;
}
