// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/fsnotify.hpp>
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

uint64_t new_filesystem_identity() {
    static uint64_t next = uint64_t(1) << 32;
    auto value = __atomic_load_n(&next, __ATOMIC_RELAXED);
    do {
        if (value == UINT64_MAX)
            return 0;
    } while (!__atomic_compare_exchange_n(&next, &value, value + 1, false, __ATOMIC_RELAXED,
                                          __ATOMIC_RELAXED));
    return value;
}

void retain(Mount& mount) {
    increment(mount.references);
}

void retain(MountView& view) {
    increment(view.references);
}

void release(MountView* view) {
    // Detaching a nested mount tree can leave one last cwd/open-file pin. Drain
    // its covered-view chain iteratively, just like detached dentry ancestry.
    while (view && decrement(view->references)) {
        if (!view->destroy)
            debug::panic("vfs", "mount view lost its owner");
        auto* root = view->root;
        auto* covered_entry = view->covered.entry_;
        auto* covered_view = view->covered.view_;
        view->covered.entry_ = nullptr;
        view->covered.view_ = nullptr;
        const auto notify = view->backing->view_retired;
        auto& mount = *view->backing;
        const auto previous = __atomic_fetch_sub(&mount.retained_views, 1u, __ATOMIC_ACQ_REL);
        if (!previous)
            debug::panic("vfs", "mount view accounting underflow");
        if (previous == 1 && mount.drain)
            mount.drain(mount);
        view->destroy(view);
        release(root);
        release(covered_entry);
        if (notify)
            notify();
        view = covered_view;
    }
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
    if (mount->ancestry)
        mount->ancestry->destroy(mount->ancestry);
    mount->destroy(mount);
    release(covered);
}

void release(Node* node) {
    if (!node || !decrement(node->references))
        return;
    if (!node->destroy)
        debug::panic("vfs", "bootstrap inode lost its owner");
    auto* mount = node->mount;
#if !__STDC_HOSTED__
    if (fsnotify::interested(*node, UINT32_MAX))
        fsnotify::evict(*node);
#endif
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

Path::Path(MountView& view, Dentry* entry) {
    if (!entry)
        return;
    if (!view.root || !view.backing || entry->node->mount != view.backing ||
        view.root->node->mount != view.backing)
        debug::panic("vfs", "path crosses mount view backing");
    retain(view);
    retain(*entry);
    entry_ = entry;
    view_ = &view;
}

Path::Path(const Path& other) : entry_(other.entry_), view_(other.view_) {
    if (view_)
        retain(*view_);
    if (entry_)
        retain(*entry_);
}

Path::Path(Path&& other) {
    swap(other);
}

Path::~Path() {
    release(entry_);
    release(view_);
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
    auto* old_view = view_;
    view_ = other.view_;
    other.view_ = old_view;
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

Path Path::adopt(MountView& view, Dentry* entry) {
    Path result(view, entry);
    // The constructor validates and pins both objects. Transfer the caller's
    // entry pin while retaining the independent attachment reference.
    release(entry);
    return result;
}

Path Path::within(Dentry* entry) const {
    return view_ ? Path(*view_, entry) : Path(entry);
}

}
