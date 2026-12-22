// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix.h>
#include <tunix/internal/device_control.h>
#include <errno.h>

namespace tunix::devices {
inline int request(tunix_device_control& r) {
    r.version = TUNIX_DEVICE_MANAGER_VERSION;
    r.bytes = sizeof(r);
    const auto result = tunix_syscall6(TU_DEVICE_MANAGER, uintptr_t(&r), 0, 0, 0, 0, 0);
    if (result >= 0)
        return int(result);
    errno = int(-result);
    return -1;
}
}
