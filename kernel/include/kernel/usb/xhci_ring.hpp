// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>

namespace kernel::usb::xhci {
struct alignas(16) Trb {
    uint64_t parameter;
    uint32_t status, control;
};

static_assert(sizeof(Trb) == 16);

/// Single segment command ring. Caller owns a coherent, zeroed DMA allocation
/// and serializes submit/complete. No dynamic allocation and no implicit reuse
/// on timeout. This type must not be used to assemble multi-TRB transfer TDs.
class CommandRing {
public:
    CommandRing() = default;
    CommandRing(const CommandRing&) = delete;
    CommandRing& operator=(const CommandRing&) = delete;
    bool initialize(Trb*, uint64_t iova, unsigned entries);
    bool submit(Trb, uint64_t& pointer);
    /// Command completions are ordered. Unknown/out-of-order pointers refuse
    /// retirement; the adapter must contain the controller on that condition.
    bool complete(uint64_t pointer);

    unsigned pending() const {
        return pending_;
    }

private:
    Trb* ring_ = nullptr;
    uint64_t base_ = 0;
    unsigned entries_ = 0, head_ = 0, tail_ = 0, pending_ = 0;
    uint32_t cycle_ = 1;
};

// Bounded endpoint ring with one in-flight transfer batch. The complete batch is
// published before its first cycle bit, so a running endpoint cannot observe a
// half-written control transfer (whose stages are separate TDs). Callers serialize
// operations and keep backing
// pinned until the terminal event, or explicit controller/endpoint retirement.
class TransferRing {
public:
    TransferRing() = default;
    TransferRing(const TransferRing&) = delete;
    TransferRing& operator=(const TransferRing&) = delete;
    bool initialize(Trb*, uint64_t iova, unsigned entries);
    bool submit(const Trb*, unsigned count, uint64_t& terminal);
    bool owns(uint64_t pointer) const;
    uint64_t pointer(unsigned index) const;
    bool complete(uint64_t terminal);

    // Valid after a halt: the owner must issue Set TR Dequeue Pointer before
    // reusing the ring. The low bit is the dequeue cycle state.
    uint64_t next_dequeue() const {
        return (base_ + tail_ * sizeof(Trb)) | cycle_;
    }

    bool pending() const {
        return pending_ != 0;
    }

private:
    Trb* ring_ = nullptr;
    uint64_t base_ = 0, terminal_ = 0;
    unsigned entries_ = 0, tail_ = 0, first_ = 0, pending_ = 0;
    uint32_t cycle_ = 1;
};

// Event consumer over equal-sized, contiguous segments described by the ERST.
// Caller updates ERDP/EHB after processing a batch.
// Consumer never modifies hardware-owned TRBs. Controller stop and DMA drain
// are required before destroying the supplied backing or reinitializing it.
class EventRing {
public:
    EventRing() = default;
    EventRing(const EventRing&) = delete;
    EventRing& operator=(const EventRing&) = delete;
    bool initialize(Trb*, uint64_t iova, unsigned segment_entries, unsigned segments = 1);
    bool pop(Trb&);

    uint64_t dequeue() const {
        return base_ + head_ * sizeof(Trb);
    }

    unsigned dequeue_segment() const {
        return (head_ / segment_entries_) & 7; // ERDP's three-bit DESI hint.
    }

private:
    Trb* ring_ = nullptr;
    uint64_t base_ = 0;
    unsigned entries_ = 0, head_ = 0, segment_entries_ = 0;
    uint32_t cycle_ = 1;
};
}
