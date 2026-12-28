// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/vfs.hpp>
#include <tunix/display_surface.h>

namespace kernel::user {
struct Process;
}

namespace kernel::device::display_surface {
struct Offer;
// Grant control serializes offer creation and final DMA retirement. The
// registry serializes receiver image retirement and attachment with both.
long offer(Offer*&, user::Process&, const uint64_t* frames, size_t count, size_t pixel_offset,
           vfs::Transfer&, tunix_display_surface&, size_t frame_offset = 0,
           uintptr_t driver_address = 0);
/** Grant-scoped host-visible windows. Physical extents come exclusively
 * from the retained device claim. The caller holds grant control. */
long window(Offer*&, user::Process&, uint64_t base, uint64_t bytes, vfs::Transfer&,
            tunix_display_surface&);
long withdraw(Offer*&, uint64_t identity);
void retire(Offer*&);
void retire_process(user::Process&);
long attach(user::Process&, uintptr_t request);
}
