#pragma once
#include <stddef.h>
#include <stdint.h>

namespace raw_nic::virtio {

/** Modern split virtqueue metadata. The granted DMA window is supplied by the
 * protected provider; this helper never maps memory, programs MSI-X, resets the
 * device or decides that DMA has retired. One driver worker owns each instance.
 * No indirect, packed, in-order or event-index features are negotiated here.
 * See docs/network-scaling-work.md for the provider integration still required.
 */
template <unsigned Size> class SplitQueue {
    static_assert(Size >= 2 && Size <= 32768 && !(Size & (Size - 1)));

public:
    struct Descriptor {
        uint64_t address;
        uint32_t length;
        uint16_t flags, next;
    };

    struct Used {
        uint32_t id, length;
    };

    struct alignas(16) Memory {
        Descriptor descriptors[Size];
        uint16_t available_flags, available_index, available[Size], used_event;
        alignas(4) uint16_t used_flags;
        uint16_t used_index;
        Used used[Size];
        uint16_t available_event;
    };

    static_assert(sizeof(Descriptor) == 16 && sizeof(Used) == 8);
    static_assert(offsetof(Memory, used) == offsetof(Memory, used_flags) + 4);

    struct Completion {
        uint64_t cookie;
        unsigned slot, length;
    };
    enum class Result { empty, completed, corrupt };

private:
    volatile Memory* memory_{};
    uint64_t begin_{}, end_{};
    uint16_t published_{}, collected_{};
    unsigned live_{};
    bool corrupt_{};

    struct Lease {
        uint64_t cookie{};
        unsigned writable{};
        bool live{};
    } leases_[Size]{};

    bool poison() {
        corrupt_ = true;
        return false;
    }

public:
    /** Fresh zeroed queue memory, before queue_enable/DRIVER_OK. origin exists
     * only for rollover tests: real device setup must pass zero. The caller must
     * prove the whole old queue retired before constructing/reinitializing it. */
    bool initialize(volatile Memory& memory, uint64_t begin, uint64_t bytes, uint16_t origin = 0) {
        if (memory_ || !bytes || begin > UINT64_MAX - bytes ||
            (uintptr_t(&memory) & (alignof(Memory) - 1)))
            return false;
        memory_ = &memory;
        begin_ = begin;
        end_ = begin + bytes;
        published_ = collected_ = origin;
        memory.available_flags = 0;
        memory.used_flags = 0;
        memory.available_index = origin;
        memory.used_index = origin;
        memory.used_event = 0;
        memory.available_event = 0;
        return true;
    }

    /** One contiguous buffer per request; cookie belongs to private metadata,
     * never to DMA. Failure publishes nothing. Device-write buffers are RX or
     * control replies; TX completions must report zero device-written bytes. */
    bool submit(unsigned slot, uint64_t address, unsigned bytes, bool writable, uint64_t cookie) {
        if (!memory_ || corrupt_ || slot >= Size || leases_[slot].live || !cookie || !bytes ||
            address < begin_ || address >= end_ || bytes > end_ - address)
            return false;
        auto& d = memory_->descriptors[slot];
        d.address = address;
        d.length = bytes;
        d.flags = writable ? 2 : 0;
        d.next = 0;
        leases_[slot] = {cookie, writable ? bytes : 0, true};
        ++live_;
        memory_->available[published_ % Size] = uint16_t(slot);
        // DMA uses coherent RAM on x86; publish descriptors before the index.
        // No cache flushing or host-physical address inference is appropriate.
        __atomic_thread_fence(__ATOMIC_RELEASE);
        memory_->available_index = ++published_;
        return true;
    }

    /** Consume only validated device-owned used records. An impossible cursor,
     * ID, duplicate or length poisons the queue and retains every remaining
     * lease; the outer grant must establish whole-device retirement. */
    Result collect(Completion& output) {
        if (!memory_ || corrupt_)
            return Result::corrupt;
        const uint16_t seen = memory_->used_index;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        const unsigned distance = uint16_t(seen - collected_);
        if (distance > live_ || distance > Size) {
            poison();
            return Result::corrupt;
        }
        if (!distance)
            return Result::empty;
        const auto& record = memory_->used[collected_ % Size];
        const uint32_t id = record.id, length = record.length;
        if (id >= Size || !leases_[id].live || length > leases_[id].writable) {
            poison();
            return Result::corrupt;
        }
        output = {leases_[id].cookie, id, length};
        leases_[id] = {};
        --live_;
        ++collected_;
        return Result::completed;
    }

    /** Coalesced kick decision, after one or more publications. Full ordering
     * precedes reading the device's suppression flag; ignoring suppression is
     * legal, but suppressing a required kick can strand the entire queue. */
    bool needs_kick(uint16_t before) const {
        if (!memory_ || corrupt_ || before == published_)
            return false;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        return !(memory_->used_flags & 1);
    }

    void suppress_interrupts() {
        if (memory_)
            memory_->available_flags = 1;
    }

    /** Arm before checking used again. A completion racing enrollment either
     * causes an interrupt or makes this return false, requiring another scan. */
    bool arm_interrupts() {
        if (!memory_ || corrupt_)
            return false;
        memory_->available_flags = 0;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        return memory_->used_index == collected_;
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
