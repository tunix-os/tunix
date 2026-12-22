// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/partition_view.hpp>
#include <kernel/ext2.hpp>
#include <kernel/vfs_namespace.hpp>

namespace kernel::ext2 {
struct State;

// Trusted kernel mount owner. Externally serialize lifecycle operations;
// existing open files retain media admission after reset detaches the mount.
class Filesystem {
public:
    Filesystem() = default;
    ~Filesystem();
    Filesystem(const Filesystem&) = delete;
    Filesystem& operator=(const Filesystem&) = delete;
    long open(const partition::ReadOnlyView&, const partition::Entry&, Format = Format::ext2);
    long open_readonly(const block::Device&, unsigned partition, bool nosuid = true,
                       Format = Format::ext2, unsigned options = 0);
    long open_writable(const block::Device&, unsigned partition, bool nosuid = true,
                       Format = Format::ext2, unsigned options = 0);
    long attach(const vfs::Path&);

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
