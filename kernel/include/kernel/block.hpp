#pragma once
#include <stddef.h>
#include <stdint.h>

namespace kernel::block {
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

/** Device-published bounds used before any request reaches DMA preparation. */
struct Geometry {
    uint64_t sectors; ///< Addressable logical sectors, not bytes.
    uint32_t sector_bytes; ///< Supported logical block size: 512 or 4096 bytes.
    uint32_t max_sectors; ///< Maximum sectors in one admitted request.
    bool writable; ///< Whether mutation is admitted for this device.
    bool flush; ///< Whether the transport implements an explicit flush.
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
 * Bounded per-device FIFO for the initial non-NCQ transport. The adapter holds
 * its own lock around calls and owns every request buffer separately until
 * release succeeds. No callbacks or hardware waits occur under that lock.
 * One active command makes flush a fence for all earlier submitted requests.
 *
 * Bounded transport ledger for one active command and FIFO flush ordering.
 * Keep request buffers alive separately from tickets. Inspect errors using the
 * exact ticket generation; a stale slot number cannot identify a new request.
 * @see [Subsystem contract](storage.md)
 */
class Queue {
public:
    static constexpr unsigned ordinary_capacity = 32, reserve = 2;
    static constexpr unsigned capacity = ordinary_capacity + reserve;
    static constexpr size_t reserve_bytes = 4096;

    explicit constexpr Queue(Geometry geometry) : geometry_(geometry) {}

    Queue(const Queue&) = delete;
    Queue& operator=(const Queue&) = delete;

    /// Reserve a queue slot; success does not imply hardware publication.
    bool submit(const Request&, Ticket&);
    /// Select the next FIFO request when no command is active.
    bool start(Ticket&, Request&);
    bool cancel(Ticket);
    bool finish(Ticket, Error);
    bool quarantine(Ticket);
    bool retire(Ticket);
    bool release(Ticket);
    bool inspect(Ticket, Lifecycle::State&, Error&) const;

private:
    struct Slot {
        Lifecycle life;
        Request request{};
        uint64_t generation = 0, order = 0;
    };

    Slot* get(Ticket);
    Geometry geometry_;
    Slot slots_[capacity]{};
    uint64_t order_ = 0;
    bool stopped_ = false;
};
}
