#pragma once
#include <kernel/partition_view.hpp>
#include <kernel/vfs_namespace.hpp>

namespace kernel::ext2 {
struct State;

// Trusted read-only mount owner. Externally serialize lifecycle operations;
// existing open files retain media admission after reset detaches the mount.
class Filesystem {
public:
    Filesystem() = default;
    ~Filesystem();
    Filesystem(const Filesystem&) = delete;
    Filesystem& operator=(const Filesystem&) = delete;
    long open(const partition::ReadOnlyView&, const partition::Entry&);
    long attach(const vfs::Path&);
    void reset();

private:
    State* state_ = nullptr;
    vfs::Path root_;
    vfs::MountBinding binding_;
};

void boot_test();
}
