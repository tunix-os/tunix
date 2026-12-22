// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace service::users::home {
/** Prepare a still-private root-owned home with descriptor-relative traversal.
 * Callers retain the parent and pending-home record. Publish top-directory
 * ownership last. Copies accept regular files, directories and literal symlinks.
 */
int populate(int destination, int skeleton, uint32_t owner);
int transfer(int destination, uint32_t owner, uint32_t uid, uint32_t gid);
int discard(int destination, uint32_t owner);
}
