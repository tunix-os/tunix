#pragma once
#include <kernel/partition_view.hpp>
#include <kernel/vfs_namespace.hpp>

namespace kernel::fat32 {
// Trusted, read-only kernel mount owner. Final inode/dentry pins retain media
// after detach. New lookups stop on reset; already open file data remains usable.
struct State;

class Filesystem {
public:
    Filesystem() = default;
    ~Filesystem();
    Filesystem(const Filesystem&) = delete;
    Filesystem& operator=(const Filesystem&) = delete;
    long open(const partition::ReadOnlyView&, const partition::Entry&);
    long attach(const vfs::Path& covered);

    vfs::Path root() const {
        return root_;
    }

    void reset();

private:
    State* state_ = nullptr;
    vfs::Path root_;
    vfs::MountBinding binding_;
};

void boot_test();
}
