// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/device_manager.h>

/* Private syscall envelopes. The public library owns retry and snapshot storage.
 * A signed device manager is the only caller allowed to reconcile the tree. */
enum {
    TU_DEVM_WATCH,
    TU_DEVM_SNAPSHOT,
    TU_DEVM_FROM_FD,
    TU_DEVM_SETTINGS,
    TU_DEVM_RELOAD,
    TU_DEVM_SETTLE,
    TU_DEVM_APPLY,
    TU_DEVM_SCAN,
    TU_DEVM_FAILED,
    TU_DEVM_LOOKUP
};

/* Ready with the last known decisions, denying new automatic selections.
 * Init can surface this on its bootstrap console before terminal-srv runs. */
enum { TU_DEVM_READY_RESTRICTED = 2 };

struct tunix_device_control {
    uint32_t version, bytes, operation, flags;
    int32_t fd;
    uint32_t kinds;
    uint64_t sequence, count, data, reload;
};
