// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/system_settings.h>

namespace service::users {
/** Snapshot the time configuration. Status distinguishes the boot policy from
 * the observed runit process state. Caller serializes readers and writers. */
int read_time_settings(tunix_time_settings&, uint32_t& status);

/** Commit one already authorized edit against the exact settings reviewed at
 * unlock. Called by a worker without account/dispatcher locks. A command to
 * runit can fail after publication, in which case the client must reread. */
int apply_time_settings(const tunix_time_settings& original, const tunix_settings_request&,
                        uint32_t& status);
}
