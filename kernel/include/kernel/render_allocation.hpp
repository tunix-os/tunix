// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/vfs.hpp>

namespace kernel::user {
struct Process;
}

namespace kernel::device::render_allocation {
struct Allocation;
void retire(Allocation*&);
long reserve(Allocation*&, user::Process&, vfs::Transfer&);
long create(Allocation*&, user::Process&, uint64_t grant, vfs::Transfer&, bool versioned);
/// Holds the active grant control mutex. Only leaf-free private snapshots can be reissued.
long reissue(user::Process&, uint64_t grant, vfs::Transfer&);
long derive(vfs::File&, vfs::Transfer&, uint64_t descriptor_rights);
long import(user::Process&, uint64_t grant, vfs::Transfer&, bool versioned);
}
