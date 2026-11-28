#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>

namespace tunix::loader {
/**
 * Caller supplies synchronization. This ledger owns no mappings and never calls
 * application code; mapping/constructor transactions use its explicit phases.
 */
/** Module and handle ledger; external synchronization owns all transactions.
 *
 * Mapping-independent module and handle lifetime ledger for the native loader.
 * Reserve and stage dependencies before ready publication; keep constructors and
 * finalizers outside the external lock. Only unreachable modules can retire.
 * A raw dlsym pointer is not a reference counted by this ledger.
 * @see [Subsystem contract](runtime-loader.md)
 */
class Registry {
public:
    static constexpr unsigned capacity = 64;
    enum class Phase : uint8_t { empty, staging, initializing, ready, finalizing };

    struct Module {
        Phase phase = Phase::empty;
        bool permanent = false;
        uint64_t identity = 0, dependencies = 0, owner = 0, initialized = 0;
        unsigned references = 0, tls_destructors = 0;
    };

    struct Handle {
        uint64_t identity = 0;
        unsigned slot = 0;
    };

    Registry() = default;
    Registry(const Registry&) = delete;
    Registry& operator=(const Registry&) = delete;

    int reserve(uint64_t owner, bool permanent = false) {
        if (next_module_ == UINT64_MAX)
            return -1;
        for (unsigned i = 0; i < capacity; ++i)
            if (modules_[i].phase == Phase::empty) {
                modules_[i] = {Phase::staging, permanent, ++next_module_, 0, owner, 0, 0, 0};
                return int(i);
            }
        return -1;
    }

    Module& module(unsigned slot) {
        return modules_[slot];
    }

    const Module& module(unsigned slot) const {
        return modules_[slot];
    }

    bool depend(unsigned from, unsigned on) {
        if (from >= capacity || on >= capacity || modules_[from].phase != Phase::staging ||
            modules_[on].phase == Phase::empty || modules_[on].phase == Phase::finalizing)
            return false;
        modules_[from].dependencies |= uint64_t(1) << on;
        return true;
    }

    /// Compute transitive dependency reachability; each bit names a module slot.
    uint64_t closure(uint64_t roots) const {
        for (;;) {
            auto next = roots;
            for (unsigned i = 0; i < capacity; ++i)
                if (roots & (uint64_t(1) << i))
                    next |= modules_[i].dependencies;
            if (next == roots)
                return roots;
            roots = next;
        }
    }

    // Initial implementation preserves the startup loader's acyclic DT_NEEDED
    // contract. Relocation-provider pins may be added separately after ordering.
    bool acyclic() const {
        uint64_t remaining = 0;
        for (unsigned i = 0; i < capacity; ++i)
            if (modules_[i].phase != Phase::empty)
                remaining |= uint64_t(1) << i;
        while (remaining) {
            auto previous = remaining;
            for (unsigned i = 0; i < capacity; ++i)
                if ((remaining & (uint64_t(1) << i)) && !(modules_[i].dependencies & remaining))
                    remaining &= ~(uint64_t(1) << i);
            if (previous == remaining)
                return false;
        }
        return true;
    }

    uint64_t open(unsigned slot, uint64_t caller) {
        if (slot >= capacity || next_handle_ == UINT64_MAX)
            return 0;
        auto& m = modules_[slot];
        if (m.phase != Phase::ready && !(m.phase == Phase::initializing && m.owner == caller))
            return 0;
        if (m.references == UINT32_MAX ||
            (live_handles_ == handle_buckets_ / 2 &&
             (handle_buckets_ > SIZE_MAX / (2 * sizeof(Handle)) ||
              !resize_handles(handle_buckets_ ? handle_buckets_ * 2 : initial_buckets))))
            return 0;
        const auto identity = ++next_handle_;
        handles_[find_handle(handles_, handle_buckets_, identity)] = {identity, slot};
        ++m.references;
        ++live_handles_;
        return identity;
    }

    /// Resolve a live handle incarnation; return -1 for a stale or unknown token.
    int lookup(uint64_t identity) const {
        if (!identity || !live_handles_)
            return -1;
        const auto& handle = handles_[find_handle(handles_, handle_buckets_, identity)];
        return handle.identity ? int(handle.slot) : -1;
    }

    bool close(uint64_t identity) {
        if (!identity || !live_handles_)
            return false;
        auto position = find_handle(handles_, handle_buckets_, identity);
        if (!handles_[position].identity)
            return false;
        --modules_[handles_[position].slot].references;
        handles_[position] = {};
        // Reinsert the rest of the probe cluster so a lookup never sees a
        // hole before its key. Tokens are never recycled.
        const auto mask = handle_buckets_ - 1;
        for (position = (position + 1) & mask; handles_[position].identity;
             position = (position + 1) & mask) {
            const auto moved = handles_[position];
            handles_[position] = {};
            handles_[find_handle(handles_, handle_buckets_, moved.identity)] = moved;
        }
        if (!--live_handles_) {
            free(handles_);
            handles_ = nullptr;
            handle_buckets_ = 0;
        } else if (handle_buckets_ > initial_buckets && live_handles_ <= handle_buckets_ / 8) {
            resize_handles(handle_buckets_ / 2);
        }
        return true;
    }

    bool pin_tls(unsigned slot) {
        if (slot >= capacity)
            return false;
        auto& m = modules_[slot];
        if ((m.phase != Phase::ready && m.phase != Phase::initializing) ||
            m.tls_destructors == UINT32_MAX)
            return false;
        ++m.tls_destructors;
        return true;
    }

    bool unpin_tls(unsigned slot, uint64_t identity) {
        if (slot >= capacity || modules_[slot].identity != identity ||
            !modules_[slot].tls_destructors)
            return false;
        --modules_[slot].tls_destructors;
        return true;
    }

    bool ready(unsigned slot) {
        auto& m = modules_[slot];
        if (m.phase != Phase::initializing || next_initialized_ == UINT64_MAX)
            return false;
        m.phase = Phase::ready;
        m.owner = 0;
        m.initialized = ++next_initialized_;
        return true;
    }

    /// Include permanent, referenced, TLS-pinned and transitioning modules as roots.
    uint64_t reachable() const {
        uint64_t roots = 0;
        for (unsigned i = 0; i < capacity; ++i) {
            const auto& m = modules_[i];
            if (m.phase != Phase::empty &&
                (m.permanent || m.references || m.tls_destructors || m.phase != Phase::ready))
                roots |= uint64_t(1) << i;
        }
        return closure(roots);
    }

    int begin_finalize(uint64_t owner) {
        const auto live = reachable();
        int selected = -1;
        for (unsigned i = 0; i < capacity; ++i)
            if (modules_[i].phase == Phase::ready && !(live & (uint64_t(1) << i)) &&
                (selected < 0 || modules_[i].initialized > modules_[selected].initialized))
                selected = int(i);
        if (selected >= 0) {
            modules_[selected].phase = Phase::finalizing;
            modules_[selected].owner = owner;
        }
        return selected;
    }

    bool retire(unsigned slot, uint64_t identity) {
        if (slot >= capacity)
            return false;
        auto& m = modules_[slot];
        if (m.identity != identity || (m.phase != Phase::staging && m.phase != Phase::finalizing) ||
            m.references || m.tls_destructors || m.permanent)
            return false;
        ///< A rollback caller retires its complete staging transaction together;
        // a finalizer's dependencies remain pinned until this exact retirement.
        m = {};
        return true;
    }

private:
    static constexpr size_t initial_buckets = 16;
    Module modules_[capacity]{};
    // Process-lifetime ledger. Release the index when the last handle closes.
    Handle* handles_{};
    size_t handle_buckets_{}, live_handles_{};
    uint64_t next_module_ = 0, next_handle_ = 0, next_initialized_ = 0;

    static size_t find_handle(const Handle* records, size_t count, uint64_t identity) {
        auto hash = (identity ^ (identity >> 33)) * 0xff51afd7ed558ccdULL;
        const auto mask = count - 1;
        auto position = (hash ^ (hash >> 33)) & mask;
        while (records[position].identity && records[position].identity != identity)
            position = (position + 1) & mask;
        return position;
    }

    bool resize_handles(size_t count) {
        auto* records = static_cast<Handle*>(calloc(count, sizeof(Handle)));
        if (!records)
            return false;
        for (size_t i = 0; i < handle_buckets_; ++i)
            if (const auto& h = handles_[i]; h.identity)
                records[find_handle(records, count, h.identity)] = h;
        free(handles_);
        handles_ = records;
        handle_buckets_ = count;
        return true;
    }
};
}
