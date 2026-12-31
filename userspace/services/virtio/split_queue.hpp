// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <tunix/virtio_ring_layout.hpp>

namespace tunix::virtio {

/** Modern split virtqueue metadata. The granted DMA window is supplied by the
 * protected provider; this helper never maps memory, programs MSI-X, resets the
 * device or decides that DMA has retired. One driver worker owns each instance.
 * No indirect, packed, in-order or event-index features are negotiated here.
 * See docs/nic.md for protected provider setup and retirement.
 */
class SplitQueue {

public:
    struct Descriptor {
        uint64_t address;
        uint32_t length;
        uint16_t flags, next;
    };

    struct Used {
        uint32_t id, length;
    };

    static_assert(sizeof(Descriptor) == 16 && sizeof(Used) == 8);

    struct Ring {
        volatile Descriptor* descriptors = nullptr;
        volatile uint16_t* available = nullptr;
        volatile uint16_t* used = nullptr;

        Ring() = default;

        Ring(void* memory, RingLayout layout) {
            auto* bytes = static_cast<uint8_t*>(memory);
            descriptors = reinterpret_cast<volatile Descriptor*>(bytes);
            available = reinterpret_cast<volatile uint16_t*>(bytes + layout.available);
            used = reinterpret_cast<volatile uint16_t*>(bytes + layout.used);
        }

        volatile Used* completed() const {
            return reinterpret_cast<volatile Used*>(used + 2);
        }
    };

    struct Completion {
        uint64_t cookie;
        unsigned slot, length, submitted;
    };
    enum class Result { empty, completed, corrupt };

private:
    Ring ring_;
    unsigned depth_{};
    uint64_t begin_{}, end_{}, extra_begin_{}, extra_end_{};
    uint16_t published_{}, collected_{};
    unsigned live_{};
    bool corrupt_{};

    struct Lease {
        uint64_t cookie{};
        unsigned bytes{};
        bool writable{};
        // Head stores tail index + 1. A tail cannot complete independently.
        uint16_t chain{};
    }* leases_{};

    bool poison() {
        corrupt_ = true;
        return false;
    }

    void publish(unsigned slot) {
        ++live_;
        ring_.available[2 + (published_ & (depth_ - 1))] = uint16_t(slot);
        // DMA uses coherent RAM on x86; publish descriptors before the index.
        // No cache flushing or host-physical address inference is appropriate.
        __atomic_thread_fence(__ATOMIC_RELEASE);
        ring_.available[1] = ++published_;
    }

    bool contains(uint64_t address, unsigned bytes) const {
        return bytes &&
               ((address >= begin_ && address < end_ && bytes <= end_ - address) ||
                (address >= extra_begin_ && address < extra_end_ && bytes <= extra_end_ - address));
    }

public:
    /** Bind one additional owner-private DMA mapping while the queue is drained. */
    bool staging_extent(uint64_t base, size_t bytes) {
        if (!leases_ || corrupt_ || live_ || base > UINT64_MAX - bytes ||
            (bytes && base < end_ && begin_ < base + bytes))
            return false;
        extra_begin_ = base;
        extra_end_ = base + bytes;
        return true;
    }

    SplitQueue() = default;
    SplitQueue(const SplitQueue&) = delete;
    SplitQueue& operator=(const SplitQueue&) = delete;

    ~SplitQueue() {
        free(leases_);
    }

    /** Fresh zeroed queue memory before DRIVER_OK. The origin parameter is
     * for rollover tests. The grant owner must retire DMA before backing reuse.
     */
    bool initialize(void* memory, size_t extent, unsigned depth, uint64_t begin, uint64_t bytes,
                    uint16_t origin = 0) {
        const auto layout = RingLayout::for_depth(depth);
        if (leases_ || !memory || !layout.bytes || extent < layout.bytes ||
            (uintptr_t(memory) & 15) || !bytes || begin > UINT64_MAX - bytes)
            return false;
        leases_ = static_cast<Lease*>(calloc(depth, sizeof(Lease)));
        if (!leases_)
            return false;
        ring_ = Ring(memory, layout);
        depth_ = depth;
        begin_ = begin;
        end_ = begin + bytes;
        published_ = collected_ = origin;
        ring_.available[0] = 0;
        ring_.used[0] = 0;
        ring_.available[1] = origin;
        ring_.used[1] = origin;
        ring_.available[2 + depth_] = 0;
        ring_.used[2 + 4 * depth_] = 0;
        return true;
    }

    /** One contiguous buffer per request; cookie belongs to private metadata,
     * never to DMA. Failure publishes nothing. Device-write buffers are RX or
     * control replies; TX completions must report zero device-written bytes. */
    bool submit(unsigned slot, uint64_t address, unsigned bytes, bool writable, uint64_t cookie) {
        if (!leases_ || corrupt_ || slot >= depth_ || leases_[slot].cookie || !cookie || !bytes ||
            !contains(address, bytes))
            return false;
        auto& d = ring_.descriptors[slot];
        d.address = address;
        d.length = bytes;
        d.flags = writable ? 2 : 0;
        d.next = 0;
        leases_[slot] = {cookie, bytes, writable};
        publish(slot);
        return true;
    }

    /** Device reads the request and writes a separate reply. Both descriptors
     * remain leased until a used entry names the head. No hot-path allocation. */
    bool submit_command(unsigned head, unsigned tail, uint64_t request, unsigned request_bytes,
                        uint64_t reply, unsigned reply_bytes, uint64_t cookie) {
        if (!leases_ || corrupt_ || !cookie || head >= depth_ || tail >= depth_ || head == tail ||
            leases_[head].cookie || leases_[tail].cookie || !contains(request, request_bytes) ||
            !contains(reply, reply_bytes) ||
            (request < reply + reply_bytes && reply < request + request_bytes))
            return false;
        auto& first = ring_.descriptors[head];
        auto& last = ring_.descriptors[tail];
        first.address = request;
        first.length = request_bytes;
        first.flags = 1;
        first.next = uint16_t(tail);
        last.address = reply;
        last.length = reply_bytes;
        last.flags = 2;
        last.next = 0;
        leases_[head] = {cookie, reply_bytes, true, uint16_t(tail + 1)};
        leases_[tail] = {cookie, 0, false, UINT16_MAX};
        publish(head);
        return true;
    }

    /** Consume only validated device-owned used records. An impossible cursor,
     * ID, duplicate or length poisons the queue and retains every remaining
     * lease; the outer grant must establish whole-device retirement. */
    Result collect(Completion& output) {
        if (!leases_ || corrupt_)
            return Result::corrupt;
        const uint16_t seen = ring_.used[1];
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        const unsigned distance = uint16_t(seen - collected_);
        if (distance > live_ || distance > depth_) {
            poison();
            return Result::corrupt;
        }
        if (!distance)
            return Result::empty;
        const auto& record = ring_.completed()[collected_ & (depth_ - 1)];
        const uint32_t id = record.id, length = record.length;
        if (id >= depth_ || !leases_[id].cookie || leases_[id].chain == UINT16_MAX ||
            length > (leases_[id].writable ? leases_[id].bytes : 0)) {
            poison();
            return Result::corrupt;
        }
        output = {leases_[id].cookie, id, length, leases_[id].bytes};
        if (leases_[id].chain)
            leases_[leases_[id].chain - 1] = {};
        leases_[id] = {};
        --live_;
        ++collected_;
        return Result::completed;
    }

    /** Coalesced kick decision, after one or more publications. Full ordering
     * precedes reading the device's suppression flag; ignoring suppression is
     * legal, but suppressing a required kick can strand the entire queue. */
    bool needs_kick(uint16_t before) const {
        if (!leases_ || corrupt_ || before == published_)
            return false;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        return !(ring_.used[0] & 1);
    }

    void suppress_interrupts() {
        if (leases_)
            ring_.available[0] = 1;
    }

    /** Offer one bounded wait on the coherent used-ring header. On x86
     * the little-endian flags and index share an aligned 32-bit word.
     * Match the last collected index so a racing completion prevents sleep.
     * A wake (including a flag change) proves nothing about DMA retirement.
     * The queue owner must collect again and arm interrupts before blocking. */
    template <class Monitor> bool monitor_used(Monitor monitor) const {
        if (!live_ || corrupt_)
            return false;
        const auto expected = uint32_t(collected_) << 16 | ring_.used[0];
        return monitor(reinterpret_cast<const volatile uint32_t*>(ring_.used), expected);
    }

    /** Arm before checking used again. A completion racing enrollment either
     * causes an interrupt or makes this return false, requiring another scan. */
    bool arm_interrupts() {
        if (!leases_ || corrupt_)
            return false;
        ring_.available[0] = 0;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        return ring_.used[1] == collected_;
    }

    uint16_t published() const {
        return published_;
    }

    unsigned live() const {
        return live_;
    }

    bool corrupt() const {
        return corrupt_;
    }
};
}
