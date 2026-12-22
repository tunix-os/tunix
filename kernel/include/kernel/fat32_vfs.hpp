// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/partition_view.hpp>
#include <kernel/vfs_namespace.hpp>

namespace kernel::fat32 {
// Trusted kernel mount owner. Final inode/dentry pins retain media
// after detach. New lookups stop on reset; already open file data remains usable.
struct State;

struct Policy {
    uint32_t uid = 0, gid = 0;
    unsigned file_mask = 0022, directory_mask = 0022;
};

class Filesystem {
public:
    Filesystem() = default;
    ~Filesystem();
    Filesystem(const Filesystem&) = delete;
    Filesystem& operator=(const Filesystem&) = delete;
    long open(const partition::ReadOnlyView&, const partition::Entry&);
    long open_readonly(const block::Device&, unsigned partition);
    long open_writable(const block::Device&, unsigned partition, const Policy& = {});
    long attach(const vfs::Path& covered);

    vfs::Path root() const {
        return root_;
    }

    long close(); // Ordinary clean unmount: EBUSY preserves the mount.
    void reset();

private:
    State* state_ = nullptr;
    vfs::Path root_;
    vfs::MountBinding binding_;
};

void boot_test();
}
