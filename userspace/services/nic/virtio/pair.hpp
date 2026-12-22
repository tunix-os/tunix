// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "../../virtio/split_queue.hpp"
#include <tunix/virtio_net_layout.hpp>
#include <string.h>

namespace raw_nic::virtio {
namespace wire = tunix::virtio_net;

/** One owner-confined modern virtio RX/TX pair. Kernel setup negotiates the
 * software-checksum profile and programs queue addresses/MSI-X; this class owns
 * descriptors, private DMA buffers and notify writes only. Each pair consumes
 * a disjoint, depth-sized portion of the protected arena. Caller retains that arena
 * through confirmed device retirement, including after a corrupt completion.
 * No application or network-service pages are used as device DMA targets.
 */
class Pair {
public:
    using Queue = tunix::virtio::SplitQueue;
    static constexpr unsigned header_bytes = 12, max_frame = 1514;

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
    wire::PairLayout layout_{};
    uint16_t* tx_free_{};
    unsigned tx_depth_{}, tx_free_count_{};
    bool failed_{};

    bool post(unsigned slot) {
        auto* buffer = arena_ + layout_.rx_data + slot * wire::buffer_bytes;
        memset(buffer, 0, header_bytes);
        return receive_.submit(slot, iova_ + layout_.rx_data + slot * wire::buffer_bytes,
                               header_bytes + max_frame, true, slot + 1);
    }

public:
    Pair() = default;
    Pair(const Pair&) = delete;
    Pair& operator=(const Pair&) = delete;

    ~Pair() {
        free(tx_free_);
    }

    /** Call once on fresh kernel-configured backing. The provider admitted
     * the notify offsets and complete CPU and IOVA extents. On failure, reset
     * and prove DMA retirement before releasing the arena.
     */
    bool initialize(void* arena, size_t bytes, uint64_t iova, unsigned pair, unsigned rx_depth,
                    unsigned tx_depth, volatile uint16_t* rx_notify, volatile uint16_t* tx_notify) {
        const auto layout = wire::PairLayout::for_depths(rx_depth, tx_depth);
        if (arena_ || !arena || (uintptr_t(arena) & (wire::page_bytes - 1)) || !layout.bytes ||
            bytes != layout.bytes || iova > UINT64_MAX - bytes || (iova & (wire::page_bytes - 1)) ||
            pair >= wire::maximum_pairs || !rx_notify || !tx_notify || (uintptr_t(rx_notify) & 1) ||
            (uintptr_t(tx_notify) & 1))
            return false;
        arena_ = static_cast<uint8_t*>(arena);
        iova_ = iova;
        layout_ = layout;
        tx_depth_ = tx_depth;
        tx_free_ = static_cast<uint16_t*>(malloc(tx_depth * sizeof(*tx_free_)));
        if (!tx_free_ ||
            !receive_.initialize(arena_, layout.receive.bytes, rx_depth, iova, bytes) ||
            !transmit_.initialize(arena_ + layout.tx_ring, layout.transmit.bytes, tx_depth, iova,
                                  bytes)) {
            failed_ = true;
            return false;
        }
        for (unsigned i = 0; i < tx_depth; ++i)
            tx_free_[i] = uint16_t(tx_depth - 1 - i);
        tx_free_count_ = tx_depth;
        notify_[0] = rx_notify;
        notify_[1] = tx_notify;
        queue_[0] = uint16_t(pair * 2);
        queue_[1] = uint16_t(pair * 2 + 1);
        for (unsigned i = 0; i < rx_depth; ++i)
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
        if (!tx_free_count_)
            return false;
        const unsigned slot = tx_free_[tx_free_count_ - 1];
        const auto offset = layout_.tx_data + slot * wire::buffer_bytes;
        auto* buffer = arena_ + offset;
        memset(buffer, 0, header_bytes); // No checksum/GSO/mergeable-buffer features.
        memcpy(buffer + header_bytes, bytes, size);
        if (!transmit_.submit(slot, iova_ + offset, header_bytes + size, false, request)) {
            failed_ = true;
            return false;
        }
        --tx_free_count_;
        return true;
    }

    Queue::Result reap(Result& output) {
        if (!arena_ || failed_)
            return Queue::Result::corrupt;
        Queue::Completion done;
        const auto result = transmit_.collect(done);
        if (result == Queue::Result::corrupt)
            failed_ = true;
        if (result == Queue::Result::completed) {
            output = {done.cookie, done.submitted - header_bytes};
            tx_free_[tx_free_count_++] = uint16_t(done.slot);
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
        memcpy(snapshot, arena_ + layout_.rx_data + done.slot * wire::buffer_bytes, done.length);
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

    unsigned capacity() const {
        return tx_depth_;
    }

    unsigned pending_tx() const {
        return transmit_.live();
    }

    bool failed() const {
        return failed_;
    }
};
}
