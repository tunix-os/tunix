// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/fsnotify.hpp>
#include <kernel/vfs_topology.hpp>
#include <kernel/debug.hpp>
#include <kernel/mount_namespace.hpp>

namespace kernel::vfs {
void release_publication(MountView* view) {
    if (!view)
        return;
#if !__STDC_HOSTED__
    fsnotify::finish_unmount(*view->backing, view->retired_marks);
#endif
    release(view);
}

MountTopology::~MountTopology() {
    if (count_)
        debug::panic("vfs", "destroying published mount topology");
}

namespace {
using Key = unsigned __int128;

Key key(uint64_t high, uint64_t low = 0) {
    return (Key(high) << 64) | low;
}
}

bool MountTopology::leaf(const MountView& view) const {
    return contains(&view) && !view.published_children;
}

bool MountTopology::can_advance(unsigned changes) const {
    return changes <= UINT64_MAX - revision_;
}

void MountTopology::advance() {
    // Single writer under the topology lease. Pollers can only see a revision,
    // never intermediate rows of a multi-namespace propagation transaction.
    __atomic_store_n(&revision_, revision_ + 1, __ATOMIC_RELEASE);
#if !__STDC_HOSTED__
    if (owner_)
        namespace_changes(*owner_).notify();
#endif
}

long MountTopology::touch() {
    if (!can_advance(1))
        return -TU_ENOSPC;
    advance();
    return 0;
}

MountView* MountTopology::drain() {
    // Withdraw children before parents. Retained Paths keep immutable ancestry.
    MountView* retired = nullptr;
    while (tail_) {
        MountView* removed = nullptr;
        if (remove(*tail_, removed, true))
            debug::panic("vfs", "mount topology cannot drain");
        removed->retirement_next = retired;
        retired = removed;
    }
    __atomic_store_n(&revision_, UINT64_MAX, __ATOMIC_RELEASE);
    return retired;
}

MountView* MountTopology::view_by_backing_at_least(uintptr_t address) const {
    const auto* found = backings_.lower_bound(key(address));
    return found ? static_cast<MountView*>(found->object) : nullptr;
}

Mount* MountTopology::backing_at_least(uintptr_t address) const {
    auto* view = view_by_backing_at_least(address);
    return view ? view->backing : nullptr;
}

Mount* MountTopology::backing_at_most(uintptr_t address) const {
    const auto* found = backings_.floor(key(address, UINT64_MAX));
    return found ? static_cast<MountView*>(found->object)->backing : nullptr;
}

bool MountTopology::contains(const MountView* view) const {
    // The caller already pins the view. Publication is ancestry-lock protected;
    // no namespace pointer is dereferenced through a retained detached path.
    return view && view->publication == this;
}

MountView* MountTopology::covering(const Path& path) const {
    const auto* found = covers_.find(key(uintptr_t(path.view()), uintptr_t(path.get())));
    return found ? static_cast<MountView*>(found->object) : nullptr;
}

long MountTopology::insert(MountView& view) {
    if ((view.restrictions & ~mount_restriction_mask) || !view.root || !view.backing ||
        !view.identity || view.root->node->mount != view.backing ||
        (view.directory_root ? bool(root_ || view.covered) : view.backing->root != view.root) ||
        (view.root->node->mode & TU_S_IFMT) != TU_S_IFDIR)
        return -TU_EINVAL;
    if (view.published_once)
        return -TU_EBUSY;
    if (count_ == UINT32_MAX || revision_ == UINT64_MAX)
        return -TU_ENOSPC;
    if (identities_.find(view.identity))
        return -TU_EEXIST;
    if (!root_) {
        if (view.covered)
            return -TU_EINVAL;
    } else {
        if (!view.covered || !contains(view.covered.view()))
            return -TU_EXDEV;
        if ((view.covered->node->mode & TU_S_IFMT) != TU_S_IFDIR)
            return -TU_ENOTDIR;
        // Mount stacking/root covers and bind subtrees are separate extensions.
        // This also ensures every covered parent is older than the new view.
        if (view.covered.get() == view.covered.view()->root || covering(view.covered) ||
            !__atomic_load_n(&view.covered->linked, __ATOMIC_ACQUIRE))
            return -TU_EBUSY;
        if (view.covered->mount_views == UINT32_MAX)
            return -TU_ENOSPC;
    }
    retain(view);
    view.published_once = true;
    view.publication = this;
    view.published_previous = tail_;
    if (tail_)
        tail_->published_next = &view;
    tail_ = &view;
    if (!identities_.insert(view.identity_index, view.identity, &view) ||
        !backings_.insert(view.backing_index, key(uintptr_t(view.backing), view.identity), &view))
        debug::panic("vfs", "duplicate mount index publication");
    if (view.covered) {
        auto* parent = view.covered.view();
        if (!covers_.insert(view.cover_index, key(uintptr_t(parent), uintptr_t(view.covered.get())),
                            &view) ||
            !covered_inodes_.insert(view.inode_index, key(view.covered->node->inode, view.identity),
                                    &view))
            debug::panic("vfs", "duplicate mount cover publication");
        ++parent->published_children;
        ++view.covered->mount_views;
    } else {
        root_ = &view;
    }
    ++view.backing->published_views;
    view.backing->published_roots += !view.covered;
    if (auto notify = view.backing->publication_changed)
        notify(*view.backing);
    ++count_;
    advance();
    return 0;
}

long MountTopology::remove(MountView& view, MountView*& retired, bool final_retirement) {
    // The output must be empty so success cannot overwrite an owning pin.
    if (retired)
        return -TU_EINVAL;
    if (!contains(&view))
        return -TU_ENOENT;
    if (revision_ == UINT64_MAX && !final_retirement)
        return -TU_ENOSPC;
    if (view.published_children)
        return -TU_EBUSY;
    if (view.covered) {
        if (!covers_.remove(view.cover_index) || !covered_inodes_.remove(view.inode_index) ||
            !view.covered->mount_views || !view.covered.view()->published_children)
            debug::panic("vfs", "mountpoint publication underflow");
        --view.covered.view()->published_children;
        --view.covered->mount_views;
    } else {
        root_ = nullptr;
    }
    if (view.published_previous)
        view.published_previous->published_next = view.published_next;
    if (view.published_next)
        view.published_next->published_previous = view.published_previous;
    else
        tail_ = view.published_previous;
    view.published_previous = view.published_next = nullptr;
    if (!identities_.remove(view.identity_index) || !backings_.remove(view.backing_index))
        debug::panic("vfs", "missing mount index membership");
    --count_;
    if (revision_ != UINT64_MAX)
        advance();
    --view.backing->published_views;
#if !__STDC_HOSTED__
    // Cloned mount namespaces and bind-equivalent views share inode marks.
    if (!view.backing->published_views)
        fsnotify::begin_unmount(*view.backing, view.retired_marks);
#endif
    view.backing->published_roots -= !view.covered;
    if (auto notify = view.backing->publication_changed)
        notify(*view.backing);
    view.publication = nullptr;
    retired = &view;
    return 0;
}

Path MountTopology::root() const {
    return root_ ? Path(*root_, root_->root) : Path{};
}

// Caller holds the directory FD's original topology lease. Hard links can
// conservatively match another name; the normal name lookup resolves those.
bool MountTopology::may_cover_child(const Path& parent, uint64_t inode) const {
    auto* found = covered_inodes_.lower_bound(key(inode));
    while (found && uint64_t(found->key >> 64) == inode) {
        const auto& view = *static_cast<MountView*>(found->object);
        const auto& cover = view.covered;
        if (cover.view() == parent.view() && cover->parent == parent.get())
            return true;
        if (view.identity == UINT64_MAX)
            break;
        found = covered_inodes_.lower_bound(key(inode, view.identity + 1));
    }
    return false;
}

Path MountTopology::cross(const Path& path) const {
    // Foreign/detached directory descriptors keep their own backing but must
    // not discover attachments from their previous namespace through raw nodes.
    if (contains(path.view()))
        if (auto* view = covering(path))
            return Path(*view, view->root);
    return path;
}

Path MountTopology::visible(const Path& path) const {
    if (path && contains(path.view()) && path.get() == path.view()->root && path.view()->covered)
        return path.view()->covered;
    return path;
}

Path MountTopology::parent(const Path& path) const {
    if (!path || !path.view())
        return {};
    if (path.get() == path.view()->root) {
        if (!contains(path.view()) || !path.view()->covered)
            return path; // Namespace root or retained detached/foreign root.
        const auto& cover = path.view()->covered;
        return cover.within(cover->parent);
    }
    return path.within(path->parent);
}

bool MountTopology::beneath(const Path& boundary, const Path& target, bool visible_only) const {
    if (!boundary || !target || !contains(boundary.view()) || !contains(target.view()))
        return false;
    auto* view = target.view();
    auto* entry = target.get();
    // The pinned topology owns each covered path. The backing ancestry leases
    // keep parent links stable, so this walk needs no temporary path pins.
    while (entry) {
        if (visible_only && (!__atomic_load_n(&entry->linked, __ATOMIC_ACQUIRE) ||
                             covers_.find(key(uintptr_t(view), uintptr_t(entry)))))
            return false;
        if (view == boundary.view() && entry == boundary.get())
            return true;
        if (entry == view->root) {
            const auto& covered = view->covered;
            if (view == boundary.view() || !covered)
                return false;
            view = covered.view();
            // Match parent() at an attachment root. A mount that shadows the
            // boundary dentry does not extend a previously delegated handle.
            entry = covered->parent;
        } else {
            if (entry->parent == entry)
                return false;
            entry = entry->parent;
        }
    }
    return false;
}

Path cross_published(const Path& path) {
    const auto* table = path.view() ? path.view()->publication : nullptr;
    return table ? table->cross(path) : path;
}

Path parent_published(const Path& path) {
    if (!path || !path.view())
        return {};
    if (const auto* table = path.view()->publication)
        return table->parent(path);
    return path.get() == path.view()->root ? path : path.within(path->parent);
}

unsigned mount_restrictions(const Path& path) {
    if (!path)
        return 0;
    return (path.view() ? path.view()->restrictions : 0) |
           (path->node->mount->read_only ? unsigned(mount_readonly) : 0u) |
           (path->node->mount->nosuid ? unsigned(mount_nosuid) : 0u);
}

bool mountpoint(const Dentry& entry) {
    return entry.mounted || entry.mount_views;
}
}
