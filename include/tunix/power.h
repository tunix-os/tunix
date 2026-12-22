// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

enum {
    TU_POWER_REBOOT = 1, TU_POWER_OFF = 2, TU_POWER_TAKE_BUTTON = 3,
    TU_POWER_TAKE_REQUEST = 4, TU_POWER_TERM_USERS = 5, TU_POWER_KILL_USERS = 6,
    TU_POWER_DRAIN_SERVICES = 7, TU_POWER_FINISH = 8
};
#ifdef __cplusplus
extern "C" {
#endif
/** REBOOT/OFF enqueue a machine-admin request. Success acknowledges admission.
 * Other operations are reserved to signed PID 1. TAKE_BUTTON consumes a
 * coalesced press. TAKE_REQUEST claims a request and returns its operation
 * (zero when idle). TERM_USERS signals ordinary processes once and closes
 * process admission when they drain. KILL_USERS closes admission and escalates.
 * DRAIN_SERVICES sends KILL to survivors after init's orderly service stops.
 * Drain calls return remaining process counts. FINISH requires complete
 * process retirement before the ACPI transition. */
int tunix_power(uint32_t operation);
#ifdef __cplusplus
}
#endif
