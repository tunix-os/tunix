// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/vfs_nodes.hpp>
#include <tunix/internal/device_names.hpp>

namespace kernel::devtree {
using tunix::devices::Directory;
// Static devfs directory cookies precede this range. Dynamic cookies are
// derived from identities, so removing a neighbor cannot shift a cursor.
constexpr int64_t dynamic_base = int64_t(1) << 32;

/// Invoked only for dynamic members of the devfs mount. Paths carry the
/// original namespace attachment. No device or service I/O from the resolver.
long lookup(Directory, vfs::Dentry&, const char*, vfs::Path&, const vfs::Operations&);
long next(Directory, int64_t cursor, tunix_dirent&);
}

namespace kernel::vfs {
/// Permanent devfs directory for one published name class. Excludes Directory::count.
Node& device_directory_node(tunix::devices::Directory);
}
