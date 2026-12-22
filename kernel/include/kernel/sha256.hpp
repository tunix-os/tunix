// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

namespace kernel::crypto {
/// BSP only, after SMP admission and installation of CPU-local GS and xstate.
/// Earlier callers use scalar SHA-256 without touching CPU-local state.
void enable_sha256();
}
