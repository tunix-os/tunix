// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

namespace storage_boot {
/** Init-only enrollment into a freshly controlled broker. Each admitted device
 * receives a kernel-ceiling grant through the attested supervisor connection.
 * Unsupported media are reported/skipped; a failed exchange is never replayed. */
int enroll(int scope);
}
