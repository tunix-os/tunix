// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <errno.h>

namespace tunix::sync {
enum class WaitKind { event, lock };
// Qualified hardware waits for events; WAITPKG lock acquisition prefers PAUSE.
void brief_wait(uint32_t*, uint32_t, WaitKind = WaitKind::event);
// Monitor a 64-bit publication once, with a bounded timer. Recheck the
// whole word after return. False when no qualified hardware wait exists.
bool wait_publication(const uint64_t* position, uint64_t expected);
} // namespace tunix::sync
