#include <kernel/vfs_nodes.hpp>
#include <kernel/debug.hpp>

namespace kernel::vfs {
namespace {
void increment(unsigned& count) {
    auto old = __atomic_load_n(&count, __ATOMIC_RELAXED);
    do {
        if (!old || old == UINT32_MAX)
            debug::panic("vfs", "invalid path reference acquisition");
    } while (!__atomic_compare_exchange_n(&count, &old, old + 1, false, __ATOMIC_RELAXED,
                                          __ATOMIC_RELAXED));
}

bool decrement(unsigned& count) {
    const auto old = __atomic_fetch_sub(&count, 1u, __ATOMIC_ACQ_REL);
    if (!old)
        debug::panic("vfs", "path reference underflow");
    return old == 1;
}
}

void retain(Mount& mount) {
    increment(mount.references);
}

void retain(Node& node) {
    increment(node.references);
}

void retain(Dentry& entry) {
    increment(entry.references);
}

void release(Mount* mount) {
    if (!mount || !decrement(mount->references))
        return;
    if (!mount->destroy)
        debug::panic("vfs", "bootstrap mount lost its owner");
    auto* covered = mount->covered;
    mount->destroy(mount);
    release(covered);
}

void release(Node* node) {
    if (!node || !decrement(node->references))
        return;
    if (!node->destroy)
        debug::panic("vfs", "bootstrap inode lost its owner");
    auto* mount = node->mount;
    node->destroy(node);
    release(mount);
}

void release(Dentry* entry) {
    // A detached deep directory chain may die with its last cwd reference.
    // Iterative ancestry retirement avoids consuming one stack frame per name.
    while (entry && decrement(entry->references)) {
        if (!entry->destroy)
            debug::panic("vfs", "bootstrap dentry lost its owner");
        auto* parent = entry->parent == entry ? nullptr : entry->parent;
        auto* node = entry->node;
        entry->destroy(entry);
        release(node);
        entry = parent;
    }
}

Path::Path(Dentry* entry) : entry_(entry) {
    if (entry_)
        retain(*entry_);
}

Path::Path(const Path& other) : Path(other.entry_) {}

Path::Path(Path&& other) {
    swap(other);
}

Path::~Path() {
    release(entry_);
}

Path& Path::operator=(const Path& other) {
    Path replacement(other);
    swap(replacement);
    return *this;
}

Path& Path::operator=(Path&& other) {
    Path replacement(static_cast<Path&&>(other));
    swap(replacement);
    return *this;
}

void Path::swap(Path& other) {
    auto* old = entry_;
    entry_ = other.entry_;
    other.entry_ = old;
}

void Path::reset() {
    Path old;
    swap(old);
}

Path Path::adopt(Dentry* entry) {
    Path result;
    result.entry_ = entry;
    return result;
}
}
