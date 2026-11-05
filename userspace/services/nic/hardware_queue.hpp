#pragma once
#include "e1000_queue.hpp"
#include "virtio/pair.hpp"
#ifndef TUNIX_NIC_BATCH
#define TUNIX_NIC_BATCH 0
#endif

namespace raw_nic {
/** Owner-confined facade; selection comes from the kernel's PREPARE result,
 * never a peer's wire request. Reset, configuration and retirement stay with
 * the grant runtime. Queue corruption poisons the connection and revokes the
 * complete grant; no uncertain descriptor or DMA page is recycled. */
class HardwareQueue {
    E1000Queue intel_;
    virtio::Pair virtio_;
    bool modern_{}, failed_{};
public:
    using Result = E1000Queue::Result;
    using Receive = E1000Queue::Receive;

    bool initialize(uint64_t policy, void* registers, void* arena, size_t bytes, unsigned pair = 0) {
        if (policy == 2 && bytes == 32768 && !pair) {
            intel_.initialize(static_cast<volatile uint32_t*>(registers),
                              static_cast<volatile uint8_t*>(arena));
            return true;
        }
        if (policy != 3 || pair >= 16 || bytes < (pair + 1) * virtio::Pair::arena_bytes) return false;
        modern_ = true;
        using Memory = virtio::Pair::Queue::Memory;
        static_assert(offsetof(Memory, available_flags) == 256);
        static_assert(offsetof(Memory, used_flags) == 296);
        auto* notify = static_cast<volatile uint16_t*>(registers);
        const auto offset = pair * virtio::Pair::arena_bytes;
        return virtio_.initialize(static_cast<uint8_t*>(arena) + offset,
                                 virtio::Pair::arena_bytes, 0x1000 + offset, pair,
                                 notify + pair * 4, notify + pair * 4 + 2);
    }

    void flush() { if (modern_) virtio_.flush(); }

    unsigned capacity() const { return modern_ ? virtio::Pair::depth : E1000Queue::tx_capacity; }
    unsigned pending() const { return modern_ ? virtio_.pending_tx() : intel_.pending(); }
    bool failed() const { return failed_ || (modern_ && virtio_.failed()); }
    bool submit(uint64_t request, const void* bytes, unsigned size) {
        if (!modern_) return intel_.submit(request, static_cast<const uint8_t*>(bytes), size);
        const bool okay = virtio_.submit(request, bytes, size);
        if (!TUNIX_NIC_BATCH) virtio_.flush();
        return okay;
    }
    bool reap(Result& result) {
        if (!modern_) return intel_.reap(result);
        virtio::Pair::Result done{};
        const auto state = virtio_.reap(done);
        if (state == virtio::Pair::Queue::Result::corrupt) failed_ = true;
        if (state != virtio::Pair::Queue::Result::completed) return false;
        result = {done.request, done.length, false};
        return true;
    }
    Receive receive(void* bytes, unsigned& size) {
        if (!modern_) return intel_.receive(static_cast<uint8_t*>(bytes), size);
        const auto state = virtio_.receive(bytes, virtio::Pair::max_frame, size);
        if (!TUNIX_NIC_BATCH) virtio_.flush();
        if (state == virtio::Pair::Receive::corrupt) failed_ = true;
        if (state == virtio::Pair::Receive::empty) return Receive::empty;
        return state == virtio::Pair::Receive::frame ? Receive::frame : Receive::malformed;
    }
};
}
