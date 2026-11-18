#include <kernel/vfs_topology.hpp>
#include <kernel/debug.hpp>

namespace kernel::vfs {
MountTopology::~MountTopology() {
    if (count_)
        debug::panic("vfs", "destroying published mount topology");
}

MountView* MountTopology::borrow(unsigned slot) const {
    return slot < capacity ? slots_[slot].view : nullptr;
}

bool MountTopology::leaf(const MountView& view) const {
    if (!contains(&view))
        return false;
    for (const auto& slot : slots_)
        if (slot.view && slot.view->covered.view() == &view)
            return false;
    return true;
}

bool MountTopology::can_advance(unsigned changes) const {
    return changes <= UINT64_MAX - revision_;
}

long MountTopology::touch() {
    if (!can_advance(1))
        return -TU_ENOSPC;
    ++revision_;
    return 0;
}

TopologySnapshot::~TopologySnapshot() {
    for (unsigned i = 0; i < count; ++i)
        release(views[i]);
}

long MountTopology::capture(TopologySnapshot& snapshot) const {
    if (snapshot.count || snapshot.revision)
        return -TU_EINVAL;
    while (snapshot.count != count_) {
        const auto before = snapshot.count;
        for (const auto& slot : slots_) {
            if (!slot.view)
                continue;
            bool seen = false, parent = !slot.view->covered;
            for (unsigned i = 0; i < snapshot.count; ++i) {
                seen |= snapshot.views[i] == slot.view;
                parent |= snapshot.views[i] == slot.view->covered.view();
            }
            if (seen || !parent)
                continue;
            retain(*slot.view);
            snapshot.views[snapshot.count++] = slot.view;
        }
        if (snapshot.count == before)
            debug::panic("vfs", "cyclic or incomplete mount topology");
    }
    snapshot.revision = revision_;
    return 0;
}

unsigned MountTopology::drain(MountView** retired) {
    // Final namespace destruction cannot fail due to revision exhaustion.
    // No pin is released here; retained Paths keep immutable covered ancestry.
    unsigned count = 0;
    for (auto& slot : slots_) {
        if (!slot.view)
            continue;
        if (slot.view->covered) {
            if (!slot.view->covered->mount_views)
                debug::panic("vfs", "mountpoint drain underflow");
            --slot.view->covered->mount_views;
        }
        --slot.view->backing->published_views;
        slot.view->backing->published_roots -= !slot.view->covered;
        if (auto notify = slot.view->backing->publication_changed)
            notify(*slot.view->backing);
        slot.view->publication = nullptr;
        retired[count++] = slot.view;
        slot = {};
    }
    for (auto& head : heads_)
        head = 0;
    root_ = nullptr;
    count_ = 0;
    revision_ = UINT64_MAX; // Drained topology cannot be reopened.
    return count;
}

unsigned MountTopology::hash(const Path& path) {
    auto a = uintptr_t(path.view()) >> 4;
    auto b = uintptr_t(path.get()) >> 4;
    return unsigned((a ^ (b * 0x9e3779b97f4a7c15ull)) & (buckets - 1));
}

bool MountTopology::contains(const MountView* view) const {
    // The caller already pins the view. Publication is ancestry-lock protected;
    // no namespace pointer is dereferenced through a retained detached path.
    return view && view->publication == this;
}

MountView* MountTopology::covering(const Path& path) const {
    for (int slot = int(heads_[hash(path)]) - 1; slot >= 0; slot = slots_[slot].next)
        if (slots_[slot].view->covered.same_location(path))
            return slots_[slot].view;
    return nullptr;
}

long MountTopology::insert(MountView& view) {
    if ((view.restrictions & ~mount_restriction_mask) || !view.root || !view.backing ||
        !view.identity || view.root->node->mount != view.backing ||
        view.backing->root != view.root || (view.root->node->mode & TU_S_IFMT) != TU_S_IFDIR)
        return -TU_EINVAL;
    if (view.published_once)
        return -TU_EBUSY;
    if (count_ == capacity || revision_ == UINT64_MAX)
        return -TU_ENOSPC;
    for (const auto& slot : slots_)
        if (slot.view && slot.view->identity == view.identity)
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
    unsigned slot = 0;
    while (slots_[slot].view)
        ++slot;
    retain(view);
    view.published_once = true;
    view.publication = this;
    slots_[slot].view = &view;
    if (view.covered) {
        const auto bucket = hash(view.covered);
        slots_[slot].next = int(heads_[bucket]) - 1;
        heads_[bucket] = slot + 1;
        ++view.covered->mount_views;
    } else {
        root_ = &view;
    }
    ++view.backing->published_views;
    view.backing->published_roots += !view.covered;
    if (auto notify = view.backing->publication_changed)
        notify(*view.backing);
    ++count_;
    ++revision_;
    return 0;
}

long MountTopology::remove(MountView& view, MountView*& retired, bool final_retirement) {
    // The output must be empty so success cannot overwrite an owning pin.
    if (retired)
        return -TU_EINVAL;
    unsigned slot = 0;
    while (slot < capacity && slots_[slot].view != &view)
        ++slot;
    if (slot == capacity)
        return -TU_ENOENT;
    if (revision_ == UINT64_MAX && !final_retirement)
        return -TU_ENOSPC;
    for (const auto& child : slots_)
        if (child.view && child.view->covered.view() == &view)
            return -TU_EBUSY;
    if (view.covered) {
        auto& head = heads_[hash(view.covered)];
        int previous = -1;
        for (int at = int(head) - 1; at != int(slot); at = slots_[at].next)
            previous = at;
        if (previous < 0)
            head = unsigned(slots_[slot].next + 1);
        else
            slots_[previous].next = slots_[slot].next;
        if (!view.covered->mount_views)
            debug::panic("vfs", "mountpoint publication underflow");
        --view.covered->mount_views;
    } else {
        root_ = nullptr;
    }
    slots_[slot] = {};
    --count_;
    if (revision_ != UINT64_MAX)
        ++revision_;
    --view.backing->published_views;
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
    for (const auto& slot : slots_) {
        if (!slot.view)
            continue;
        const auto& cover = slot.view->covered;
        if (cover.view() == parent.view() && cover->parent == parent.get() &&
            cover->node->inode == inode)
            return true;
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

Path cross_published(const Path& path) {
    const auto* table = path.view() ? path.view()->publication : nullptr;
    return table ? table->cross(path) : path;
}

Path parent_published(const Path& path) {
    if (!path || !path.view()) return {};
    if (const auto* table = path.view()->publication) return table->parent(path);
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
