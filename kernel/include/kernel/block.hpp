// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>

namespace kernel::block {
/// Cache and partition I/O require whole logical sectors within a 4-KiB page.
constexpr bool supported_sector_bytes(uint64_t bytes) {
    return bytes >= 512 && bytes <= 4096 && !(bytes & (bytes - 1));
}

enum class Operation : uint8_t { read, write, flush };
/**
 * Kernel-only progress class; no priority reordering or userspace authority.
 */
enum class Service : uint8_t { ordinary, writeback };
enum class Error : uint8_t {
    none,
    invalid,
    range,
    read_only,
    unsupported,
    io,
    cancelled,
    uncertain,
    busy,
    no_memory
};

/** How a single completed write can become persistent. Flush is the
 * conservative default. FUA orders only the named write on its own media.
 * An explicit fence is still required for earlier writes. */
enum class WritePersistence : uint8_t { flush, fua, nonvolatile };

/** Device-published bounds used before any request reaches DMA preparation. */
struct Geometry {
    uint64_t sectors; ///< Addressable logical sectors, not bytes.
    uint32_t
        sector_bytes; ///< Supported logical block size: power of two from 512 through 4096 bytes.
    uint32_t max_sectors; ///< Maximum sectors in one admitted request.
    bool writable;        ///< Whether mutation is admitted for this device.
    bool flush;           ///< Whether the transport implements an explicit flush.
    WritePersistence persistence = WritePersistence::flush;
    /// Ordinary tickets per hardware submission queue. Zero lets a serial
    /// transport overlap staging and completion using the small inline list.
    unsigned queue_depth = 0;
};

/**
 * Byte count is checked against sectors before a driver maps any kernel buffer.
 * This is policy only: it does not pin memory or authorize DMA addresses.
 */
struct Request {
    Operation operation;
    uint64_t lba;
    uint32_t sectors;
    uint64_t bytes;
    Service service = Service::ordinary;
    bool fua = false; ///< Force Unit Access on a supported write, never an ordering fence.
    // Stamped at block admission. Dispatch needs no pointer into a possibly
    // departed submitter. The ordinary path uses the original FIFO.
    uint16_t weight = 100;
    uint64_t workload = 0;
};

/** Check geometry, size, range and policy without acquiring memory or DMA pins. */
Error validate(const Geometry&, const Request&);

/**
 * One atomic admission word per physical medium. Read leases exclude mutating
 * requests, including their software submission and retained completion windows.
 * Counters are bounded; neither admission waits for I/O or implies DMA retirement.
 *
 * Per-medium ownership admission before requests enter a transport queue.
 * Frozen readers exclude mutation; exclusive epochs identify one writer owner.
 * Pair successful admissions with their matching releases after request retirement.
 * @see [Subsystem contract](storage.md)
 */
class MediaGate {
public:
    constexpr MediaGate() = default;
    MediaGate(const MediaGate&) = delete;
    MediaGate& operator=(const MediaGate&) = delete;
    bool acquire_read();
    bool release_read();
    bool begin_mutation();
    bool end_mutation();
    bool begin_read_io();
    bool end_read_io();
    /// Exclusive owners exclude every external request and frozen read epoch.
    /// Epochs never repeat; release requires all owned requests to be reclaimed.
    bool acquire_write(uint64_t& epoch);
    bool release_write(uint64_t epoch);
    bool begin_owned(uint64_t epoch);
    bool end_owned(uint64_t epoch);

private:
    // Shared: 16-bit mutation, read-I/O and frozen-reader counters.
    // Exclusive: bit 63, 47-bit epoch, 16-bit owned-I/O counter.
    uint64_t state_ = 0;
    uint64_t generation_ = 0;
};

/**
 * Caller serializes this object. No IRQ callback, allocation or hardware access.
 * Publication is irreversible until the driver supplies completion/containment
 * proof. A software timeout is not such proof, and uncertain writes are not retried.
 *
 * Generation-checked request state machine independent of hardware transport.
 * Enqueue before publish; cancel only unpublished work. After quarantine, retain
 * buffers until the driver proves retirement. Releasing a slot is a separate step.
 * @see [Subsystem contract](storage.md)
 */
class Lifecycle {
public:
    constexpr Lifecycle() = default;
    Lifecycle(const Lifecycle&) = delete;
    Lifecycle& operator=(const Lifecycle&) = delete;
    enum class State : uint8_t { idle, queued, active, quarantined, complete };
    bool enqueue(uint64_t& generation);
    bool publish(uint64_t generation);
    bool cancel(uint64_t generation);
    bool quarantine(uint64_t generation);
    bool finish(uint64_t generation, Error result);
    /// Only after device DMA and pending completion delivery have been retired.
    bool retire(uint64_t generation);
    bool release(uint64_t generation);

    State state() const {
        return state_;
    }

    Error result() const {
        return result_;
    }

private:
    friend class Queue;

    // Only the ledger may relocate this state while excluding ticket operations.
    void relocate_to(Lifecycle& other) {
        other.state_ = state_;
        other.generation_ = generation_;
        other.result_ = result_;
        state_ = State::idle;
    }

    bool live(uint64_t generation) const;
    uint64_t generation_ = 0;
    State state_ = State::idle;
    Error result_ = Error::none;
};

/** Slot plus nonrecycled incarnation; a reused slot alone cannot name a request. */
struct Ticket {
    uint32_t slot = 0;
    uint64_t generation = 0;
};

/**
 * Per-device request ledger with optional weighted dispatch and explicit flush
 * barriers. The caller serializes it and owns buffers until release succeeds.
 * No callbacks, allocation or hardware waits occur under its lock.
 *
 * AHCI retains depth one. An explicitly selected larger depth allows ordinary
 * commands to complete out of order; a flush drains earlier commands and blocks
 * all later publication until completion. Cross-queue devices must either share
 * this ledger or supply a namespace-wide ordering predicate (see block::Order).
 * A queue-local FIFO alone cannot enforce a device-wide fence.
 * @see [Subsystem contract](storage.md)
 */
class Queue {
public:
    static constexpr unsigned reserve = 2;
    static constexpr size_t reserve_bytes = 64 * 1024;

    struct Slot {
        Lifecycle life;
        Request request{};
        uint64_t generation = 0;
        unsigned previous = UINT32_MAX, next = UINT32_MAX;
        uint64_t finish = 0;
        bool tagged = false;
    };

    /// Slot storage belongs to the transport and outlives all its tickets.
    constexpr Queue(Geometry geometry, unsigned depth, Slot* slots, unsigned count)
        : geometry_(geometry), depth_(depth), slots_(slots), count_(count),
          reserved_base_(count >= reserve ? count - reserve : 0) {}

    unsigned slots() const {
        return count_;
    }

    unsigned ordinary_slots() const {
        return count_ >= reserve ? count_ - reserve : 0;
    }

    unsigned reserve_index(unsigned slot) const {
        return slot - reserved_base_;
    }

    bool reserved(unsigned slot) const {
        return reserve_index(slot) < reserve;
    }

    /// Caller serializes relocation. Existing slot numbers, generations and FIFO links survive.
    bool grow(Slot* replacement, unsigned count);

    /// Called by a retired transport after the final ticket release.
    void detach_storage() {
        stopped_ = true;
        slots_ = nullptr;
        count_ = 0;
    }

    bool needs_ordinary_slot() const {
        return !stopped_ && recycled_[0] == UINT32_MAX && fresh_[0] == ordinary_slots();
    }

    Queue(const Queue&) = delete;
    Queue& operator=(const Queue&) = delete;

    /// Reserve a queue slot; success does not imply hardware publication.
    bool submit(const Request&, Ticket&);
    /// Publish one request if depth, ordering and the optional predicate permit.
    /// The predicate must be side-effect free. A rejected weighted choice may
    /// be retried with the FIFO head to advance a namespace-wide barrier.
    bool start(Ticket&, Request&, bool (*admit)(void*, Ticket) = nullptr, void* context = nullptr);
    bool cancel(Ticket);
    bool finish(Ticket, Error);
    bool quarantine(Ticket);
    bool retire(Ticket);
    bool release(Ticket);
    bool inspect(Ticket, Lifecycle::State&, Error&) const;

private:
    Slot* get(Ticket);
    Geometry geometry_;
    unsigned depth_;
    Slot* slots_;
    unsigned count_, reserved_base_;
    void unlink(unsigned index);
    unsigned select_weighted();
    unsigned weighted_ = 0;
    uint64_t virtual_time_ = 0;
    unsigned head_ = UINT32_MAX, tail_ = UINT32_MAX, active_ = 0;
    // Free lists are separate so ordinary requests cannot spend writeback credit.
    unsigned recycled_[2]{UINT32_MAX, UINT32_MAX}, fresh_[2]{};
    bool flush_active_ = false;
    bool stopped_ = false;
};

/// Embedded storage for serial transports and freestanding queue fixtures.
class InlineQueue : public Queue {
public:
    static constexpr unsigned ordinary_capacity = 32, capacity = ordinary_capacity + reserve;

    explicit constexpr InlineQueue(Geometry geometry, unsigned depth = 1)
        : Queue(geometry, depth, storage_, capacity) {}

private:
    Slot storage_[capacity]{};
};
}
