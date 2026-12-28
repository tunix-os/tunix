// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/memory.hpp>

namespace kernel::x86 {
bool initialize_paging(const memory::BootInfo& boot, memory::Range info);
/// Install per-CPU page attribute types after switching off the firmware tables.
void initialize_page_attributes();
bool paging_self_test();
uint64_t prepare_ap_trampoline(); // Returns a temporary CR3 below 4 GiB.
uint64_t ap_trampoline_address(); // Selected low page, parameters at offset 0xe00.
void finish_ap_trampoline(uint64_t temporary_root);
}
