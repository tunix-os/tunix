#include "mount_namespace_internal.hpp"
#include <kernel/debug.hpp>
#include <kernel/heap.hpp>
#include <kernel/thread.hpp>
#include <new>

namespace kernel::vfs {
namespace {
thread::RwLock admission;

struct Backing : MountAncestry {
    thread::RwLock lock;
};

Backing& backing(Mount& mount) {
    auto* state = __atomic_load_n(&mount.ancestry, __ATOMIC_ACQUIRE);
    if (!state)
        debug::panic("namespace", "scoped backing lacks ancestry lease");
    return *static_cast<Backing*>(state);
}

MountNamespace* owner(const Path& path) {
    const auto* table = path.view() ? path.view()->publication : nullptr;
    if (!table)
        return nullptr;
    for (auto* space : mount_detail::spaces)
        if (space && &space->topology == table)
            return space;
    debug::panic("namespace", "foreign scoped path lacks namespace owner");
}
}

bool prepare_mount_ancestry(Mount& mount) {
    if (__atomic_load_n(&mount.ancestry, __ATOMIC_ACQUIRE))
        return true;
    auto* storage = memory::allocate(sizeof(Backing), alignof(Backing));
    if (!storage)
        return false;
    auto* candidate = new (storage) Backing{};
    candidate->destroy = [](MountAncestry* state) {
        auto* value = static_cast<Backing*>(state);
        value->~Backing();
        memory::deallocate(value);
    };
    MountAncestry* expected = nullptr;
    if (!__atomic_compare_exchange_n(&mount.ancestry, &expected,
                                     static_cast<MountAncestry*>(candidate), false,
                                     __ATOMIC_RELEASE, __ATOMIC_ACQUIRE))
        candidate->destroy(candidate);
    return true;
}

void NamespaceLease::add_backing(Mount* mount) {
    if (!mount || !__atomic_load_n(&mount->ancestry, __ATOMIC_ACQUIRE))
        return; // Legacy backing has no scoped readers yet.
    unsigned at = 0;
    while (at < backing_count_ && uintptr_t(backings_[at]) < uintptr_t(mount))
        ++at;
    if (at < backing_count_ && backings_[at] == mount)
        return;
    if (backing_count_ == backing_limit)
        debug::panic("namespace", "backing lease bound");
    for (unsigned i = backing_count_++; i > at; --i)
        backings_[i] = backings_[i - 1];
    backings_[at] = mount;
}

void NamespaceLease::collect(MountNamespace* space, const Path& first, const Path& second) {
    // Capture original-FD namespaces under admission, then pin before dropping
    // it. A zero-reference owner is awaiting final drain: retry, never resurrect.
    MountNamespace* candidates[]{space, space ? owner(first) : nullptr,
                                 space ? owner(second) : nullptr};
    for (auto* candidate : candidates) {
        if (!candidate)
            continue;
        unsigned at = 0;
        while (at < scope_count_ && scopes_[at]->identity < candidate->identity)
            ++at;
        if (at < scope_count_ && scopes_[at] == candidate)
            continue;
        for (unsigned i = scope_count_++; i > at; --i)
            scopes_[i] = scopes_[i - 1];
        scopes_[at] = candidate;
    }
}

NamespaceLease::NamespaceLease(bool writer, MountNamespace* space, const Path& first,
                               const Path& second)
    : writer_(writer) {
    for (;;) {
        if (!(writer ? admission.lock() : admission.lock_shared(global_token_)))
            debug::panic("namespace", "invalid ancestry context");
        collect(space, first, second);
        unsigned pinned = 0;
        while (pinned < scope_count_ && mount_detail::try_retain(*scopes_[pinned]))
            ++pinned;
        if (pinned == scope_count_)
            break;
        if (writer)
            admission.unlock();
        else
            admission.unlock_shared(global_token_);
        // Final releases can take the global writer; no admission lock here.
        while (pinned)
            release(scopes_[--pinned]);
        scope_count_ = 0;
        thread::yield();
    }
    for (unsigned i = 0; i < scope_count_; ++i) {
        namespace_read_lock(*scopes_[i], scope_tokens_[i]);
        for (unsigned j = 0; j < MountTopology::capacity; ++j)
            if (auto* view = scopes_[i]->topology.borrow(j))
                add_backing(view->backing);
    }
    if (first)
        add_backing(first->node->mount);
    if (second)
        add_backing(second->node->mount);
    for (unsigned i = 0; i < backing_count_; ++i) {
        auto& lock = backing(*backings_[i]).lock;
        if (!(writer ? lock.lock() : lock.lock_shared(backing_tokens_[i])))
            debug::panic("namespace", "invalid backing context");
    }
    if (space && !writer) {
        admission.unlock_shared(global_token_);
        global_ = false;
    }
}

NamespaceLease::~NamespaceLease() {
    for (unsigned i = backing_count_; i; --i) {
        auto& lock = backing(*backings_[i - 1]).lock;
        if (writer_)
            lock.unlock();
        else
            lock.unlock_shared(backing_tokens_[i - 1]);
    }
    for (unsigned i = scope_count_; i; --i)
        namespace_read_unlock(*scopes_[i - 1], scope_tokens_[i - 1]);
    if (global_) {
        if (writer_)
            admission.unlock();
        else
            admission.unlock_shared(global_token_);
    }
    for (unsigned i = 0; i < scope_count_; ++i)
        release(scopes_[i]);
}
}
