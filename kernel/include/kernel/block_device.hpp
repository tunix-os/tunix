// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/block.hpp>

namespace kernel::block {

/** Descriptive attachment type; it grants no disk or DMA authority. */
enum class Transport : uint8_t { unknown, ahci, nvme, usb };

/**
 * Immutable, copied device description. PCI location and unit identify an
 * attachment within a boot, not persistent media. Serial/model strings are
 * descriptive only; neither is guaranteed unique or suitable as authority.
 * Empty fields mean unknown. No driver-owned pointers escape registration.
 */
struct Metadata {
    Transport transport = Transport::unknown;
    bool pci_valid = false;
    uint16_t segment = 0;
    uint8_t bus = 0, slot = 0, function = 0;
    uint32_t unit = 0;       ///< AHCI port or NVMe namespace ID, interpreted by transport.
    char model[41]{};        ///< NUL-terminated, sanitized printable ASCII.
    char serial[21]{};       ///< NUL-terminated, sanitized printable ASCII.
    uint64_t usb_parent = 0; ///< Device-tree identity, independent of controller/slot reuse.
};

/** Immutable kernel write image, never DMA memory. The producer seals the
 * entire range before first submit and drops its reference after the last
 * possible submission. A borrowing driver may read an admitted slice until
 * ticket release. Refused submissions take no reference. Uncertain release
 * retains the image, independently of cache, process and mount lifetime.
 * The last drop calls retire in sleepable context, outside the device lock.
 */
class WriteSnapshot {
public:
    using Retire = void (*)(WriteSnapshot*);

    WriteSnapshot(const void* data, size_t bytes, Retire retire)
        : base_(uintptr_t(data)), bytes_(bytes), retire_(retire) {}

    WriteSnapshot(const WriteSnapshot&) = delete;
    WriteSnapshot& operator=(const WriteSnapshot&) = delete;

    bool contains(const void* pointer, size_t length) const {
        const auto address = uintptr_t(pointer);
        return base_ && retire_ && address >= base_ && length <= bytes_ &&
               address - base_ <= bytes_ - length;
    }

    void retain() {
        __atomic_add_fetch(&references_, 1, __ATOMIC_RELAXED);
    }

    void put() {
        if (!__atomic_sub_fetch(&references_, 1, __ATOMIC_ACQ_REL))
            retire_(this);
    }

private:
    uintptr_t base_;
    size_t bytes_;
    Retire retire_;
    uint64_t references_ = 1;
};

// Permanent disk identities with no raw userspace authority. Backends own staging
// and DMA pins; a submitted write is a snapshot of the kernel source buffer.
// Tickets cannot be released while a backend still needs their backing. A wait
// returning uncertain is deliberately not proof that release will succeed.
struct Operations {
    Error (*submit)(void*, const Request&, const void*, Ticket&);
    bool (*cancel)(void*, Ticket);
    Error (*wait)(void*, Ticket, void*, size_t);
    bool (*release)(void*, Ticket);
    /// No I/O wait or copying; busy means serialization contention, not pending I/O.
    Error (*poll)(void*, Ticket, Lifecycle::State&, Error&) = nullptr;
    uint64_t (*observe)(void*) = nullptr;
    /// Absolute monotonic deadline; true means activity (possibly spurious).
    bool (*wait_activity)(void*, uint64_t, uint64_t) = nullptr;
    bool (*online)(void*) = nullptr; ///< Nonblocking media presence for new lookups.
    /// Optional ordinary write. The block layer retains immutable source bytes
    /// through successful ticket release. The driver still owns all DMA storage.
    Error (*submit_snapshot)(void*, const Request&, const void*, Ticket&) = nullptr;
    /** Optional, nonblocking namespace-wide proof of a completed fence.
     * True only while online with no outstanding requests or volatile data
     * from any queue. False or absent requires an ordinary flush. */
    bool (*persistent)(void*) = nullptr;
};

struct Device {
    Geometry geometry;
    void* context;
    Operations operations;
    Metadata metadata;
    unsigned index = 0; ///< Boot-local ordinal, verified against the permanent registry.
};

/** Explicit attachment selection; an ambiguous match never chooses by order. */
struct Selector {
    Transport transport = Transport::unknown;
    uint32_t unit = 0;
    bool pci = false;
    uint16_t segment = 0;
    uint8_t bus = 0, slot = 0, function = 0;
};

const Device* select(const Selector&);

class WriteOwner;

struct Io {
    const Device* device = nullptr;
    Ticket ticket{};

private:
    WriteSnapshot* snapshot_ = nullptr;
    bool mutation_ = false;
    uint64_t owner_epoch_ = 0;
    friend Error submit(const Device&, const Request&, const void*, Io&, const WriteOwner*,
                        WriteSnapshot*);
    friend bool release(Io);
};

// Append-only registration, serialized by the publisher. Fixed transports
// publish during boot before USB begins. The USB adapter serializes its controllers.
// Device identities are never reused, even after failure.
// Registered objects are immutable; backend state has its own synchronization.
const Device* register_device(Geometry, void*, Operations, const Metadata& = {});
size_t device_count();
const Device* device(size_t);
bool online(const Device&);

// Owner is trusted kernel authority, never a userspace token. Hold it through
// final request/cache retirement. Close failure retains the original owner.
class WriteOwner {
public:
    constexpr WriteOwner() = default;
    WriteOwner(const WriteOwner&) = delete;
    WriteOwner& operator=(const WriteOwner&) = delete;

    uint64_t epoch() const {
        return epoch_;
    }

private:
    const Device* device_ = nullptr;
    uint64_t epoch_ = 0;
    friend bool acquire_write(const Device&, WriteOwner&);
    friend bool release_write(WriteOwner&);
    friend Error submit(const Device&, const Request&, const void*, Io&, const WriteOwner*,
                        WriteSnapshot*);
};

bool acquire_write(const Device&, WriteOwner&);
bool release_write(WriteOwner&);
/// An optional sealed snapshot must cover all submitted write bytes. Devices
/// without the optimization synchronously capture the same bytes as usual.
Error submit(const Device&, const Request&, const void* write_data, Io&,
             const WriteOwner* = nullptr, WriteSnapshot* = nullptr);
bool cancel(Io);
Error wait(Io, void* read_data = nullptr, size_t capacity = 0);
bool release(Io);

/** A bounded batch admits an exact prefix, stopping at the first error. */
constexpr size_t max_batch = 32;

struct Submission {
    Request request;
    const void* write_data = nullptr;
};

struct BatchResult {
    size_t accepted;
    Error error; ///< none only when the entire batch was accepted.
};

BatchResult submit_batch(const Device&, const Submission*, Io*, size_t,
                         const WriteOwner* = nullptr);

/**
 * Poll one exact ticket without waiting for hardware or copying read data.
 * On success, state/result describe the request; pending is not an error.
 * On busy, retry instead of parking on a completion event: lock release is not
 * necessarily I/O activity. Outputs change only on success. No call consumes
 * completion or releases backing. Use wait() on a completed read to copy data.
 */
Error poll(Io, Lifecycle::State&, Error&);
/** Capture before polling the owned request set; never after the scan. */
Error observe(const Device&, uint64_t& sequence);
/**
 * Wait for activity since observe(), outside all client locks. Deadline is an
 * absolute monotonic time. A true changed value may be spurious; rescan tickets.
 * False means deadline expired. Caller must not release tickets concurrently.
 * This initial primitive watches one device, not an arbitrary multi-device set.
 */
Error wait_activity(const Device&, uint64_t sequence, uint64_t deadline, bool& changed);

/** Kernel-owned read destinations, retained until read_scattered returns. Drivers
 * retain their own DMA staging; completion copies into these canonical buffers.
 * Offset/bytes are sector aligned. The helper validates the entire plan first. */
struct ReadSpan {
    uint64_t offset;
    void* data;
    size_t bytes;
};

/** A single writable allocation held by the reader through completion.
 * Adjacent virtual addresses alone cannot establish common ownership. */
struct ReadDestination {
    void* base = nullptr;
    size_t bytes = 0;

    /** Try to combine sector-aligned slices into one read of at most limit
     * bytes. Return an empty span on a gap, overflow or missing proof.
     * Pure preflight. The block pipeline still checks geometry and authority. */
    ReadSpan linear(const ReadSpan*, unsigned count, unsigned sector, size_t limit) const;
};

// One VM writeback snapshot can map each 4 KiB page as eight independent
// sector-aligned runs. A larger transfer continues with the next window.
constexpr unsigned read_span_limit = 128 * (4096 / 512);
constexpr size_t range_scratch_limit = 256 * 1024;
/** Merge adjacent physical spans, submit up to depth requests before waiting,
 * and drain every accepted ticket even after partial admission/error. Depth
 * zero uses the device queue and the merged run count. Scratch is
 * caller-owned, at most 256 KiB, and never DMA backing. Uncertain retirement must
 * poison/retain the caller's media owner; returning does not prove DMA stopped. */
Error read_scattered(const Device&, const ReadSpan*, unsigned count, void* scratch,
                     size_t scratch_bytes, unsigned depth, const WriteOwner* = nullptr,
                     void (*copy)(void*, const void*, size_t) = nullptr,
                     Service service = Service::ordinary);

/** Kernel-owned immutable write slices; drivers snapshot accepted submissions.
 * The caller retains all spans until the helper drains every accepted ticket. */
struct WriteSpan {
    uint64_t offset;
    const void* data;
    size_t bytes;
};

/** Validate the complete plan, gather adjacent slices, and keep up to depth
 * requests in flight (zero selects the device queue and merged run count).
 * Refill after each completion. Bulk uses ordinary credits;
 * a wholly refused window can borrow a prepaid progress slot. Retry only the
 * unsubmitted suffix. An error after any accepted write never reports busy. */
Error write_scattered(const Device&, const WriteSpan*, unsigned count, void* scratch,
                      size_t scratch_bytes, unsigned depth, const WriteOwner*,
                      void (*copy)(void*, const void*, size_t));

// Trusted cache/filesystem admission. These leases pin the entire medium against
// writes/flushes; they do not acquire a DMA grant or partition ownership. Balance
// only successful acquisitions. Mutation charges survive until request release.
bool acquire_read(const Device&);
bool release_read(const Device&);
}
