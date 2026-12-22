// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <kernel/workload_resources.hpp>
#include <stddef.h>

namespace kernel::vm::compressed {
struct Handle;
}

namespace kernel::memory {
class Folio;
}

namespace kernel::cache {
class FramePin;
}

namespace kernel::user {
struct Space;
}

namespace kernel::user::owned {
/** Residency admission is serialized by the descriptor's short lock. Waiters
 * own logical references and release VM/backend locks before parking. */
enum class State : uint8_t { resident, isolating, compressed, restoring };
enum class Kind : uint8_t { unclassified, anonymous, shared, wired };

/** Typed nonpresent backing locator. Permission and COW decisions come from
 * retained VM/page ownership, never from the payload's apparent physical bits.
 * Distinct from zero-fill (0) and clean-image markers (bit 52). */
struct Entry {
    static constexpr uint64_t maximum_locator = (uint64_t(1) << 51) - 1;
    static constexpr uint64_t payload = maximum_locator << 1;
    static constexpr uint64_t compressed = uint64_t(1) << 53;
    static constexpr uint64_t transition = uint64_t(1) << 54;

    static constexpr uint64_t encode(uint64_t identity, bool busy = false) {
        return identity && identity <= maximum_locator
                   ? (identity << 1) | (busy ? transition : compressed)
                   : 0;
    }

    static constexpr uint64_t locator(uint64_t value) {
        const auto tag = value & ~payload;
        return (tag == compressed || tag == transition) && (value & payload)
                   ? (value & payload) >> 1
                   : 0;
    }
};

/** Observational state, not a lifetime lease. Mapping count excludes transient
 * pins and object ownership. Identity remains unchanged across COW-free sharing. */
struct Info {
    uint64_t identity = 0;
    unsigned references = 0, mappings = 0, pins = 0;
    Kind kind = Kind::unclassified;
    State state = State::resident;
};

/** Stable descriptor. A nonpresent PTE owns a logical reference to this object;
 * its internal opaque token is never an application handle or mutation right. */
struct Page;

/// Adopt a zeroed owned physical page on success; caller retains it on failure.
bool create(uint64_t physical, workload::Controller* owner = nullptr,
            unsigned kind = workload::ordinary);
/// Zero and adopt the entire run or leave it owned by the caller. The output
/// array needs run.size() entries. Each success transfers one reference per
/// entry, in physical order. Thread context, before taking the topology lock.
bool create_folio(memory::Folio& run, Page** pages, workload::Controller*, unsigned kind);
/// Transfer a single exclusive anonymous page's charge during PMD collapse.
void migrate_charge(uint64_t from, uint64_t to);
/// Settle a prepaid private hole immediately before infallible publication.
void fund(uint64_t physical, workload::Controller*);
/// Transfer a canonical cache loan; returns zero without transfer on failure.
uint64_t adopt_cache(cache::FramePin&&);
bool cached(uint64_t physical);
bool exclusive(uint64_t physical);
void retain(uint64_t physical);
/// Drop an ownership reference; final release requires no published aliases/pins.
void release(uint64_t physical);
bool seal_shadow(uint64_t physical);
/// Acquire resident backing through an existing PTE/object lease; unpin() drops it.
bool pin(uint64_t physical);
/// Account one mlocked PTE. Caller stabilizes the resident PTE and VMA.
void lock_mapping(uint64_t physical, bool acquire);
bool pinned(uint64_t physical);
/** Reserve/publish an owned alias before its PTE. Caller owns the space topology
 * and a frame reference. Failure has no effects; this does not add a frame ref.
 * Cache-backed aliases use their cache object's existing reverse-map registry. */
bool map(uint64_t physical, Space&, uintptr_t address, bool pageable, bool* blocked = nullptr);
/// Withdraw an alias after the PTE/shootdown; drops no ownership reference.
void unmap(uint64_t physical, Space&, uintptr_t address);
/// Capture descriptor before alias removal; drop its PTE ref without a stale-PFN lookup.
void unmap_and_release(uint64_t physical, Space&, uintptr_t address);
/// Drop a resident physical pin and its reference through one captured descriptor.
void unpin(uint64_t physical);
bool inspect(uint64_t physical, Info&);
bool mapped(uint64_t physical, const Space&, uintptr_t address);

/// Classify unpublished ordinary shared backing; transport defaults remain wired.
void shared(Page&, bool pageable);
void retain(Page&);
void release(Page&);

/** Movable owning descriptor lease, independent of residency. Call pin() before
 * accessing resident bytes; observing resident() alone is not a physical pin. */
class Ref {
    Page* page_ = nullptr;

public:
    Ref() = default;

    explicit Ref(Page* adopted) : page_(adopted) {}

    Ref(const Ref&) = delete;
    Ref& operator=(const Ref&) = delete;

    Ref(Ref&& other) : page_(other.page_) {
        other.page_ = nullptr;
    }

    Ref& operator=(Ref&& other) {
        if (this != &other) {
            if (page_)
                release(*page_);
            page_ = other.page_;
            other.page_ = nullptr;
        }
        return *this;
    }

    ~Ref() {
        if (page_)
            release(*page_);
    }

    Page* get() const {
        return page_;
    }

    Page& operator*() const {
        return *page_;
    }

    explicit operator bool() const {
        return page_ != nullptr;
    }
};

Ref reference(uint64_t physical);
/// Requires the protected PTE's existing reference, normally under VM topology.
Page* entry_page(uint64_t entry);
uint64_t entry(Page&);
uint64_t resident(Page&);
State state(Page&);
void wait(Page&); ///< Owning lease required; no VM/backend locks on entry.
bool pin(Page&, bool acquire);
bool map(Page&, Space&, uintptr_t address, bool pageable, bool* blocked = nullptr);
void unmap(Page&, Space&, uintptr_t address);

/** Borrowed PTE lease under exclusive topology. Block alias isolation during
 * relocation, including a token restored by a different address space.
 * Pair successful prepare with finish, using from == to on rollback. */
bool prepare_move(Page* token, uint64_t physical);
void finish_move(Page* token, uint64_t physical, Space&, uintptr_t from, uintptr_t to);
Info inspect(Page&);

/** Scoped resident backing, separate from a logical Ref. Acquisition may fail
 * while an operation has closed residency admission; wait only after VM unlock. */
class Pin {
    Page* page_ = nullptr;

public:
    Pin() = default;

    explicit Pin(Page& page) {
        if (pin(page, true))
            page_ = &page;
    }

    Pin(const Pin&) = delete;
    Pin& operator=(const Pin&) = delete;

    Pin(Pin&& other) : page_(other.page_) {
        other.page_ = nullptr;
    }

    Pin& operator=(Pin&& other) {
        if (this != &other) {
            if (page_) {
                pin(*page_, false);
                release(*page_);
            }
            page_ = other.page_;
            other.page_ = nullptr;
        }
        return *this;
    }

    ~Pin() {
        if (page_) {
            pin(*page_, false);
            release(*page_);
        }
    }

    explicit operator bool() const {
        return page_ != nullptr;
    }

    uint64_t physical() const {
        return page_ ? resident(*page_) : 0;
    }
};

struct Scan {
    unsigned bucket = 0;
    uint64_t physical = 0;
};

/// Visit owned frames for compression, excluding cache loans. Work per
/// call is bounded. The caller resets a scan after exhausting its shards.
Ref next(Scan&);
Ref next(workload::ResidentSet&);
bool protected_from_reclaim(Page&);

struct Alias {
    Space* space;
    uintptr_t address;
};

struct Cursor {
    void* next = nullptr;
    bool started = false;
};

/** Close new aliases/pins and retain existing storage. Caller owns an operation lease beyond logical mapping references. No VM locks on entry. */
bool isolate(Page&, uint64_t* physical = nullptr);
/// Pressure aging only; force sweeps may bypass time, never pin/ownership checks.
bool cold(Page&, uint64_t now, uint64_t interval);
void young(Page&, uint64_t now);
void backoff(Page&, uint64_t until);
/// Up to capacity retained spaces. Caller releases them after VM work, outside locks.
unsigned snapshot(Page&, Cursor&, Alias*, unsigned capacity, bool& stale);
void abandon(Page&); ///< Reopen residency; already withdrawn tokens can refault old RAM.
/// Replace an isolated private page's frame after withdrawing its only PTE
/// and acknowledging translations. Consumes a filled frame. Still isolated
/// until the caller publishes the new PTE and calls abandon().
void relocate(Page&, uint64_t destination);
/// Consume encoded backing only on success; all accessible aliases must be withdrawn.
bool compressed(Page&, vm::compressed::Handle*);
/// Begin one restore operation; returned encoded handle is additionally retained.
vm::compressed::Handle* begin_restore(Page&);
/// Reserve the difference between the compressed and restored resident page.
bool fund_restore(Page&);
workload::Controller* owner(Page&);
void finish_restore(Page&, uint64_t physical); ///< Adopt a raw frame into the same descriptor.
void abandon_restore(Page&);

#if TUNIX_SELF_TESTS
/// Bootstrap only. Exercise partial descriptor allocation and independent retirement.
bool test_folio_batch();
/// Bootstrap tests only. SIZE_MAX restores ordinary allocation; only alias overflow uses it.
void test_alias_budget(size_t);
#endif
}
