#pragma once
#include "split_queue.hpp"
#include <string.h>

namespace raw_nic::virtio {
/** One owner-confined modern virtio RX/TX pair. Kernel setup negotiates the
 * software-checksum profile and programs queue addresses/MSI-X; this class owns
 * descriptors, private DMA buffers and notify writes only. Each pair consumes
 * a disjoint 72-KiB portion of the protected arena. Caller retains that arena
 * through confirmed device retirement, including after a corrupt completion.
 * No application or network-service pages are used as device DMA targets.
 */
class Pair {
public:
    using Queue = SplitQueue<16>;
    static constexpr unsigned depth = 16, header_bytes = 12, buffer_bytes = 2048;
    static constexpr unsigned max_frame = 1514;
    static constexpr unsigned rx_ring = 0, tx_ring = 4096;
    static constexpr unsigned rx_data = 8192, tx_data = rx_data + depth * buffer_bytes;
    static constexpr unsigned arena_bytes = tx_data + depth * buffer_bytes;
    static_assert(sizeof(Queue::Memory) <= 4096);

    struct Result {
        uint64_t request;
        unsigned length;
    };
    enum class Receive { empty, frame, malformed, corrupt };

private:
    Queue receive_, transmit_;
    uint8_t* arena_{};
    uint64_t iova_{};
    volatile uint16_t* notify_[2]{};
    uint16_t queue_[2]{}, kicked_[2]{};
    unsigned lengths_[depth]{};
    bool failed_{};

    bool post(unsigned slot) {
        auto* buffer = arena_ + rx_data + slot * buffer_bytes;
        memset(buffer, 0, header_bytes);
        return receive_.submit(slot, iova_ + rx_data + slot * buffer_bytes,
                               header_bytes + max_frame, true, slot + 1);
    }

public:
    /** Call once on fresh, kernel-configured queue backing. The provider must
     * have admitted both notify offsets and the complete IOVA/CPU extents.
     * Returning false retains all already published descriptors; it is never
     * permission for the caller to free or reinitialize this arena. */
    bool initialize(void* arena, size_t bytes, uint64_t iova, unsigned pair,
                    volatile uint16_t* rx_notify, volatile uint16_t* tx_notify) {
        if (arena_ || !arena || (uintptr_t(arena) & 4095) || bytes < arena_bytes ||
            iova > UINT64_MAX - arena_bytes || (iova & 4095) || pair >= 16 || !rx_notify ||
            !tx_notify || (uintptr_t(rx_notify) & 1) || (uintptr_t(tx_notify) & 1))
            return false;
        arena_ = static_cast<uint8_t*>(arena);
        iova_ = iova;
        notify_[0] = rx_notify;
        notify_[1] = tx_notify;
        queue_[0] = uint16_t(pair * 2);
        queue_[1] = uint16_t(pair * 2 + 1);
        if (!receive_.initialize(*reinterpret_cast<Queue::Memory*>(arena_ + rx_ring), iova,
                                 bytes) ||
            !transmit_.initialize(*reinterpret_cast<Queue::Memory*>(arena_ + tx_ring), iova,
                                  bytes)) {
            failed_ = true;
            return false;
        }
        for (unsigned i = 0; i < depth; ++i)
            if (!post(i)) {
                failed_ = true;
                return false;
            }
        flush();
        return true;
    }

    bool submit(uint64_t request, const void* bytes, unsigned size) {
        if (!arena_ || failed_ || !request || !bytes || size < 14 || size > max_frame)
            return false;
        for (unsigned slot = 0; slot < depth; ++slot) {
            if (lengths_[slot])
                continue;
            auto* buffer = arena_ + tx_data + slot * buffer_bytes;
            memset(buffer, 0, header_bytes); // No checksum/GSO/mergeable-buffer features.
            memcpy(buffer + header_bytes, bytes, size);
            if (!transmit_.submit(slot, iova_ + tx_data + slot * buffer_bytes, header_bytes + size,
                                  false, request)) {
                failed_ = true;
                return false;
            }
            lengths_[slot] = size;
            return true;
        }
        return false; // Local backpressure, no published effect.
    }

    Queue::Result reap(Result& output) {
        if (!arena_ || failed_)
            return Queue::Result::corrupt;
        Queue::Completion done;
        const auto result = transmit_.collect(done);
        if (result == Queue::Result::corrupt)
            failed_ = true;
        if (result == Queue::Result::completed) {
            output = {done.cookie, lengths_[done.slot]};
            lengths_[done.slot] = 0;
        }
        return result;
    }

    /** Snapshot DMA bytes before validating metadata or handing a frame to the
     * shared transport. Repost only after the copy; no device-owned pointer
     * escapes. Malformed framing drops one packet, corrupt queue state stops it. */
    Receive receive(void* output, unsigned capacity, unsigned& length) {
        if (!arena_ || failed_ || !output || capacity < max_frame)
            return Receive::corrupt;
        Queue::Completion done;
        const auto result = receive_.collect(done);
        if (result == Queue::Result::empty)
            return Receive::empty;
        if (result == Queue::Result::corrupt) {
            failed_ = true;
            return Receive::corrupt;
        }
        uint8_t snapshot[header_bytes + max_frame];
        memcpy(snapshot, arena_ + rx_data + done.slot * buffer_bytes, done.length);
        // No MRG_RXBUF: one private descriptor is the entire packet. Some
        // QEMU versions leave num_buffers unwritten on this path despite the
        // modern spec's required value of one. Ignore that field here; never
        // use it to consume another completion or to enlarge the checked lease.
        const bool valid = done.length >= header_bytes + 14 && !snapshot[0] && !snapshot[1];
        if (!post(done.slot)) {
            failed_ = true;
            return Receive::corrupt;
        }
        if (!valid)
            return Receive::malformed;
        length = done.length - header_bytes;
        memcpy(output, snapshot + header_bytes, length);
        // Virtual backends may omit Ethernet's minimum-frame padding (notably
        // Linux TAP ARP replies). Normalize here to the common NIC contract;
        // never expose stale DMA bytes as padding or reject a valid short frame.
        if (length < 60) {
            memset(static_cast<uint8_t*>(output) + length, 0, 60 - length);
            length = 60;
        }
        return Receive::frame;
    }

    /// Batched doorbells after submissions/reposts. Each queue has its own
    /// device suppression word; a shared notify address still receives queue ID.
    void flush() {
        if (!arena_ || failed_)
            return;
        Queue* queues[]{&receive_, &transmit_};
        for (unsigned i = 0; i < 2; ++i) {
            if (queues[i]->needs_kick(kicked_[i]))
                *notify_[i] = queue_[i];
            kicked_[i] = queues[i]->published();
        }
    }

    void suppress_interrupts() {
        receive_.suppress_interrupts();
        transmit_.suppress_interrupts();
    }

    /// Arm both queues, then rescan if either already contains a completion.
    bool arm_interrupts() {
        const bool rx = receive_.arm_interrupts();
        const bool tx = transmit_.arm_interrupts();
        return !failed_ && rx && tx;
    }

    unsigned pending_tx() const {
        return transmit_.live();
    }

    bool failed() const {
        return failed_;
    }
};
}
