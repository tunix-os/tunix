#pragma once
#include <stddef.h>
#include <stdint.h>

namespace raw_nic {
/** 82574L legacy descriptor engine for the reviewed 32-KiB DMA grant.
 * One driver worker owns all methods. The kernel retains reset/IRQ control and
 * device retirement; this class cannot unmap or free DMA backing. No method waits.
 * Four independent TX buffers permit overlap within the existing arena budget.
 * Physical hardware and larger/offloaded queue formats require separate review.
 */
class E1000Queue {
public:
    struct Rx {
        uint64_t address;
        uint16_t length, checksum;
        uint8_t status, errors;
        uint16_t special;
    };

    struct Tx {
        uint64_t address;
        uint16_t length;
        uint8_t cso, command, status, css;
        uint16_t special;
    };

    static_assert(sizeof(Rx) == 16 && sizeof(Tx) == 16);
    static constexpr unsigned descriptors = 8, tx_capacity = 4, buffer_bytes = 2048;
    static constexpr unsigned max_frame = 1514;
    enum class Receive { empty, frame, malformed };

    struct Result {
        uint64_t request;
        unsigned length;
        bool error;
    };

    /// Call once on a fresh, inactive grant, before TUNIX_DEVICE_START_IO.
    void initialize(volatile uint32_t* registers, volatile uint8_t* arena) {
        registers_ = registers;
        arena_ = arena;
        rx_ = reinterpret_cast<volatile Rx*>(arena);
        tx_ = reinterpret_cast<volatile Tx*>(arena + 0x100);
        for (unsigned i = 0; i < descriptors; ++i) {
            rx_[i].address = 0x1000 + 0x2000 + i * buffer_bytes;
            tx_[i].address = 0x1000 + 0x6000 + (i % tx_capacity) * buffer_bytes;
            tx_[i].status = 1;
        }
        registers_[0x800 / 4] = 0x1000;
        registers_[0x804 / 4] = 0;
        registers_[0x808 / 4] = descriptors * sizeof(Rx);
        registers_[0x810 / 4] = 0;
        registers_[0x1800 / 4] = 0x1100;
        registers_[0x1804 / 4] = 0;
        registers_[0x1808 / 4] = descriptors * sizeof(Tx);
        registers_[0x1810 / 4] = 0;
        registers_[0x1818 / 4] = 0;
        registers_[0x1828 / 4] = 0x01010000;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        registers_[0x818 / 4] = descriptors - 1;
    }

    /// Copies into a dedicated DMA slot, then commits its doorbell. Success is
    /// submission only; the request stays live until reap or device retirement.
    bool submit(uint64_t request, const uint8_t* bytes, unsigned size) {
        if (!request || !bytes || size < 60 || size > max_frame || pending_ == tx_capacity)
            return false;
        auto& descriptor = tx_[tx_tail_];
        if (!(descriptor.status & 1))
            return false;
        const unsigned offset = 0x6000 + (tx_tail_ % tx_capacity) * buffer_bytes;
        for (unsigned i = 0; i < size; ++i)
            arena_[offset + i] = bytes[i];
        requests_[tx_tail_] = request;
        lengths_[tx_tail_] = size;
        descriptor.length = uint16_t(size);
        descriptor.command = 1 | 2 | 8; // EOP, insert FCS, report status.
        descriptor.status = 0;
        ++pending_;
        tx_tail_ = (tx_tail_ + 1) % descriptors;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        registers_[0x1818 / 4] = tx_tail_;
        return true;
    }

    /// 82574 legacy TX processes this ring in order. DD proves the slot reusable;
    /// status errors are terminal errors, never successful delivery indications.
    bool reap(Result& result) {
        if (!pending_)
            return false;
        const auto status = tx_[tx_head_].status;
        if (!(status & 1))
            return false;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        result = {requests_[tx_head_], lengths_[tx_head_], bool(status & 14)};
        requests_[tx_head_] = 0;
        tx_head_ = (tx_head_ + 1) % descriptors;
        --pending_;
        return true;
    }

    /// Caller supplies room for max_frame. A malformed descriptor is retained for
    /// whole-device retirement; no partial frame or uncertain buffer is returned.
    Receive receive(uint8_t* bytes, unsigned& size) {
        auto& descriptor = rx_[rx_head_];
        if (!(descriptor.status & 1))
            return Receive::empty;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        const auto length = descriptor.length;
        if (!(descriptor.status & 2) || descriptor.errors || length < 60 || length > max_frame)
            return Receive::malformed;
        for (unsigned i = 0; i < length; ++i)
            bytes[i] = arena_[0x2000 + rx_head_ * buffer_bytes + i];
        size = length;
        descriptor.status = 0;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        registers_[0x818 / 4] = rx_head_;
        rx_head_ = (rx_head_ + 1) % descriptors;
        return Receive::frame;
    }

    unsigned pending() const {
        return pending_;
    }

private:
    volatile uint32_t* registers_{};
    volatile uint8_t* arena_{};
    volatile Rx* rx_{};
    volatile Tx* tx_{};
    uint64_t requests_[descriptors]{};
    unsigned lengths_[descriptors]{};
    unsigned rx_head_{}, tx_head_{}, tx_tail_{}, pending_{};
};
}
