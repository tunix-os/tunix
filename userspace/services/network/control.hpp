// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace network {
// Private supervisor protocol, not the Internet socket API. The accepted
// transport must carry kernel-authenticated original-supervisor identity.
struct ControlRequest {
    uint32_t version = 1, operation = 1; // 1 probe; 2 stale / 3 peer-loss are test-only.
    int32_t descriptor = -1;
    uint32_t reserved = 0;
};
}
