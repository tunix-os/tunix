// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/vfs.hpp>

namespace kernel::vfs::inotify {
/// Default watches per UID for managed_bytes bytes of RAM, measured in Tunix mark and inode sizes.
uint64_t watch_default(uint64_t managed_bytes);
/// Thread context. Return a notification FD charged to the effective UID or negative errno.
long create(Files&, unsigned flags, uint32_t uid);
/// Check descriptor type and input flags before a pathname lookup. Zero or -EINVAL.
long validate(File&, uint32_t mask);
/// Caller pins a resolved path under the topology lease. Recheck read access
/// and return the instance-local watch number or negative errno.
long watch(File&, const Path&, uint32_t mask, const security::Credentials&);
/// Remove an instance-local watch descriptor or return -EINVAL.
long remove(File&, int wd);
}
