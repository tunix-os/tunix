// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "mount_namespace_internal.hpp"
#include <kernel/debug.hpp>
#include <kernel/cpu.hpp>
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
    if (auto* space = table->owner(); space && space->registered)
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

Mount* NamespaceLease::backing_at_boundary(uintptr_t address, bool reverse) const {
    Mount* result = nullptr;
    auto consider = [&](Mount* candidate) {
        if (!candidate)
            return;
        const auto value = uintptr_t(candidate);
        if (reverse ? value <= address && (!result || value > uintptr_t(result))
                    : value >= address && (!result || value < uintptr_t(result)))
            result = candidate;
    };
    for (unsigned i = 0; i < scope_count_; ++i) {
        const auto& topology = scopes_[i]->topology;
        consider(reverse ? topology.backing_at_most(address) : topology.backing_at_least(address));
    }
    for (auto* mount : extra_)
        consider(mount);
    return result;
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
    acquire(space, first, second);
}

void NamespaceLease::acquire(MountNamespace* space, const Path& first, const Path& second) {
    global_ = true;
    const bool writer = writer_;
    for (;;) {
        if (!(writer ? admission.lock() : admission.lock_shared(global_token_)))
            debug::panic("namespace", "invalid ancestry context");
        // Legacy unscoped paths may have no prepared backing lock yet.
        extra_[0] = first ? first->node->mount : nullptr;
        extra_[1] = second ? second->node->mount : nullptr;
        for (auto*& mount : extra_)
            if (mount && !__atomic_load_n(&mount->ancestry, __ATOMIC_ACQUIRE))
                mount = nullptr;
        collect(space, first, second);
        unsigned pinned = 0;
        while (pinned < scope_count_ && mount_detail::try_retain(*scopes_[pinned]))
            ++pinned;
        if (pinned != scope_count_) {
            scope_count_ = pinned;
            release_admission();
            thread::yield();
            continue;
        }
        break;
    }
    for (unsigned i = 0; i < scope_count_; ++i)
        namespace_read_lock(*scopes_[i], scope_tokens_[i]);
    if (!writer) {
        x86::IrqGuard pin;
        // The same stripe is valid for every backing even if the walk migrates.
        backing_token_ = x86::current_cpu().id.value % x86::max_cpus;
    }
    for (auto* mount = backing_at_boundary(0, false); mount;
         mount = backing_at_boundary(uintptr_t(mount) + 1, false)) {
        auto& lock = backing(*mount).lock;
        if (!(writer ? lock.lock() : lock.lock_shared_on(backing_token_)))
            debug::panic("namespace", "invalid backing context");
    }
    if (space && !writer) {
        admission.unlock_shared(global_token_);
        global_ = false;
    }
}

void NamespaceLease::release_admission() {
    if (global_) {
        if (writer_)
            admission.unlock();
        else
            admission.unlock_shared(global_token_);
    }
    // Final releases can take the global writer.
    while (scope_count_)
        release(scopes_[--scope_count_]);
}

NamespaceLease::~NamespaceLease() {
    drop();
}

void NamespaceLease::drop() {
    // The topology leases still freeze the index and the two extra Paths are
    // retained by the caller. Rewalk in reverse rather than saving lock tokens.
    for (auto* mount = backing_at_boundary(UINTPTR_MAX, true); mount;
         mount = backing_at_boundary(uintptr_t(mount) - 1, true)) {
        auto& lock = backing(*mount).lock;
        if (writer_)
            lock.unlock();
        else
            lock.unlock_shared(backing_token_);
    }
    for (unsigned i = scope_count_; i; --i)
        namespace_read_unlock(*scopes_[i - 1], scope_tokens_[i - 1]);
    auto* retired = writer_ ? mount_detail::graph.take_retired() : nullptr;
    release_admission();
    mount_detail::release_groups(retired);
}
}
