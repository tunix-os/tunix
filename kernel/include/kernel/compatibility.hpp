// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::user {
struct Process;
struct FsContext;
}

namespace kernel::vfs {
class Path;
}
namespace kernel::compatibility {
/// Only a previously authorized live compatibility subtree may be reused.
bool published_root(const vfs::Path&);
uint64_t incarnation();
long populate(int scope, user::FsContext&, uint64_t& transaction);
void cancel(uint64_t transaction);
void retire(user::Process&);
long control(unsigned operation, uintptr_t request);
}
