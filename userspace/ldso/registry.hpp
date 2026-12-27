// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <new>
#include <link.h>
#include <tunix/internal/object_index.hpp>
#include "callbacks.hpp"
#include "symbol_index.hpp"
#include "vector.hpp"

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
    enum class Phase : uint8_t { empty, staging, initializing, ready, finalizing };

    struct Edge {
        unsigned slot;
        bool declared;
    };

    struct Module {
        Phase phase = Phase::empty;
        bool permanent = false, global = false, nodelete = false;
        // The public link_map is observational. Never trust its links for
        // loader ownership or callbacks, even within the calling process.
        link_map link{};
        Module *previous = nullptr, *next = nullptr;
        uint8_t traversal = 0;
        unsigned slot = 0;
        uint64_t identity = 0, owner = 0, initialized = 0;
        unsigned references = 0, tls_destructors = 0;
        // A global private DSO can satisfy a later DT_NEEDED by its declared
        // SONAME. Borrowed from this module's pinned string table only.
        const char* soname = nullptr;
        Object image;
        SymbolTable symbols;
        Callbacks initialize, finalize;
        Storage<Edge> dependencies;
        tunix::internal::ObjectNode index;
        uint64_t mark = 0, lookup = 0;
        Module *work = nullptr, *ready_before = nullptr, *ready_after = nullptr;
        Module* retiring = nullptr;
    };

    struct Handle {
        uint64_t identity = 0;
        unsigned slot = 0;
    };

    struct Mark {
        uint64_t epoch;
        Module* pending = nullptr;
    };

    Registry() = default;
    Registry(const Registry&) = delete;
    Registry& operator=(const Registry&) = delete;

    unsigned size() const {
        return unsigned(modules_.count);
    }

    int reserve(uint64_t owner, bool permanent = false) {
        if (next_module_ == UINT64_MAX / 2)
            return -1;
        Module* module;
        if (auto* reusable = free_slots_.lower_bound(0)) {
            module = static_cast<Module*>(reusable->object);
            free_slots_.remove(*reusable);
        } else {
            if (modules_.count >= INT32_MAX)
                return -1;
            auto* storage = malloc(sizeof(Module));
            if (!storage)
                return -1;
            module = new (storage) Module;
            module->slot = size();
            if (!modules_.push(module)) {
                free(storage);
                return -1;
            }
        }
        module->phase = Phase::staging;
        module->permanent = permanent;
        module->identity = ++next_module_;
        module->owner = owner;
        identities_.insert(module->index, module->identity, module);
        return int(module->slot);
    }

    Module& module(unsigned slot) {
        return *modules_[slot];
    }

    const Module& module(unsigned slot) const {
        return *modules_[slot];
    }

    Module* by_identity(uint64_t id) const {
        auto* node = identities_.find(id);
        return node ? static_cast<Module*>(node->object) : nullptr;
    }

    // The first insertion of each DT_NEEDED edge preserves declaration order.
    bool depend(unsigned from, unsigned on, bool declared = true) {
        if (from >= size() || on >= size())
            return false;
        auto& source = module(from);
        const auto phase = module(on).phase;
        if ((declared && source.phase != Phase::staging) || source.phase == Phase::empty ||
            phase == Phase::empty || phase == Phase::finalizing)
            return false;
        for (auto& edge : source.dependencies)
            if (edge.slot == on) {
                edge.declared |= declared;
                return true;
            }
        return source.dependencies.push({on, declared});
    }

    Mark new_mark() {
        if (++mark_ == 0) {
            for (auto* module : modules_)
                module->mark = module->lookup = 0;
            ++mark_;
        }
        return {mark_};
    }

    bool contains(Mark mark, unsigned slot) const {
        return module(slot).mark == mark.epoch;
    }

    void mark(Mark& set, unsigned slot) {
        auto& item = module(slot);
        if (item.mark != set.epoch) {
            item.mark = set.epoch;
            item.work = set.pending;
            set.pending = &item;
        }
    }

    void expand(Mark& set, bool declared) {
        while (auto* item = set.pending) {
            set.pending = item->work;
            for (const auto& edge : item->dependencies)
                if (!declared || edge.declared)
                    mark(set, edge.slot);
        }
    }

    uint64_t open(unsigned slot, uint64_t caller) {
        if (slot >= size() || next_handle_ == UINT64_MAX)
            return 0;
        auto& m = module(slot);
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
        --module(handles_[position].slot).references;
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
        if (slot >= size())
            return false;
        auto& m = module(slot);
        if ((m.phase != Phase::ready && m.phase != Phase::initializing) ||
            m.tls_destructors == UINT32_MAX)
            return false;
        ++m.tls_destructors;
        return true;
    }

    bool unpin_tls(unsigned slot, uint64_t identity) {
        if (slot >= size() || module(slot).identity != identity || !module(slot).tls_destructors)
            return false;
        --module(slot).tls_destructors;
        return true;
    }

    bool ready(unsigned slot) {
        auto& m = module(slot);
        if (m.phase != Phase::initializing || next_initialized_ == UINT64_MAX)
            return false;
        m.phase = Phase::ready;
        m.owner = 0;
        m.initialized = ++next_initialized_;
        m.ready_after = first_ready_;
        if (first_ready_)
            first_ready_->ready_before = &m;
        first_ready_ = &m;
        return true;
    }

    // Mark from all permanent, referenced, TLS-pinned or transitioning roots.
    Mark reachable() {
        auto live = new_mark();
        for (auto* item : modules_)
            if (item->phase != Phase::empty &&
                (item->permanent || item->nodelete || item->references || item->tls_destructors ||
                 item->phase != Phase::ready))
                mark(live, item->slot);
        expand(live, false);
        return live;
    }

    // Detach a complete cohort in reverse initialization order before invoking
    // callbacks. A reentrant operation may reclaim other ready modules.
    Module* begin_retirement(uint64_t owner, bool exit = false) {
        const auto live = exit ? Mark{} : reachable();
        Module* result = nullptr;
        auto** next = &result;
        for (auto* item = first_ready_; item;) {
            auto* candidate = item;
            item = item->ready_after;
            if (exit ? candidate->permanent : contains(live, candidate->slot))
                continue;
            finalize(*candidate, owner);
            *next = candidate;
            next = &candidate->retiring;
        }
        return result;
    }

    int begin_finalize(uint64_t owner) {
        const auto live = reachable();
        for (auto* item = first_ready_; item; item = item->ready_after)
            if (!contains(live, item->slot)) {
                finalize(*item, owner);
                return int(item->slot);
            }
        return -1;
    }

    bool retire(unsigned slot, uint64_t identity) {
        if (slot >= size())
            return false;
        auto& m = module(slot);
        if (m.identity != identity || (m.phase != Phase::staging && m.phase != Phase::finalizing) ||
            m.references || m.tls_destructors || m.permanent)
            return false;
        identities_.remove(m.index);
        m.dependencies.clear();
        m = {};
        m.slot = slot;
        free_slots_.insert(m.index, m.slot, &m);
        return true;
    }

    // Test/explicit quiescent disposal. The production registry lives until
    // process teardown and cannot be destroyed while sibling threads run.
    void dispose() {
        for (auto* item : modules_) {
            item->dependencies.clear();
            free(item);
        }
        modules_.clear();
        free(handles_);
    }

private:
    static constexpr size_t initial_buckets = 16;
    Storage<Module*> modules_;
    tunix::internal::ObjectIndex identities_, free_slots_;
    Module* first_ready_ = nullptr;
    uint64_t mark_ = 0;

    void finalize(Module& m, uint64_t owner) {
        if (m.ready_before)
            m.ready_before->ready_after = m.ready_after;
        else
            first_ready_ = m.ready_after;
        if (m.ready_after)
            m.ready_after->ready_before = m.ready_before;
        m.ready_before = m.ready_after = nullptr;
        m.phase = Phase::finalizing;
        m.owner = owner;
    }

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
