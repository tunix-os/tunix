#pragma once
#include <stdint.h>

namespace kernel::vfs {
struct Dentry;
struct Node;
struct Mount;

// A pin is acquired only from an existing owner or under the lock protecting
// publication. Atomic reference counts do not make an unpinned pointer safe.
void retain(Dentry&);
void release(Dentry*);
void retain(Node&);
void release(Node*);
void retain(Mount&);
void release(Mount*);

// A path owns its dentry, which pins its inode, ancestry and filesystem mount.
// Copy under the publisher's lock; drop displaced paths after unlocking because
// the final release can reclaim backend storage. No bind mounts are supported.
class Path {
public:
    constexpr Path() = default;
    explicit Path(Dentry* entry);
    Path(const Path&);
    Path(Path&&);
    ~Path();
    Path& operator=(const Path&);
    Path& operator=(Path&&);
    void swap(Path&);
    void reset();
    static Path adopt(Dentry*);

    Dentry* get() const {
        return entry_;
    }

    Dentry* operator->() const {
        return entry_;
    }

    Dentry& operator*() const {
        return *entry_;
    }

    explicit operator bool() const {
        return entry_ != nullptr;
    }

private:
    Dentry* entry_ = nullptr;
};
}
