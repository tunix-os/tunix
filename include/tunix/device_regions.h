// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/device.h>

/** Query one reviewed MMIO mapping on a prepared operating grant. Start at
 * argument zero. sequence returns the count, mapping[0] the process-local
 * address, bytes the extent, and flags bit zero the write permission.
 * Index equal to count returns an empty end record. Addresses become usable
 * at activation and cease to be usable on revocation. */
#define TUNIX_DEVICE_REGION_INFO 14u
