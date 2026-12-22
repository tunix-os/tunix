// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/service.h>

/** Start the zero-based match in the controlled launcher's role inventory.
 * Restart still requires the prior incarnation's scope descriptor. */
#define TU_SERVICE_START_DEVICE_AT 27u
#ifdef __cplusplus
extern "C" {
#endif
int tunix_service_start_device_at(uint32_t role, unsigned index, struct tunix_service_launch*);
#ifdef __cplusplus
}
#endif
