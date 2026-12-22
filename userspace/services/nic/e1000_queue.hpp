// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <tunix/e1000_queue_layout.hpp>

namespace raw_nic {
namespace layout = tunix::e1000;

/** 82574L legacy descriptor engine for the reviewed DMA grant.
 * One driver worker owns all methods. The kernel retains reset/IRQ control and
 * device retirement; this class cannot unmap or free DMA backing. No method waits.
 * One TX descriptor remains empty to distinguish a full ring from head == tail.
 * IPv4 TCP segmentation uses a context plus a data descriptor per train.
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
    static constexpr unsigned descriptors = layout::descriptors, tx_capacity = descriptors - 1,
                              buffer_bytes = layout::buffer_bytes;
    static constexpr unsigned max_frame = 1514;
    enum class Receive { empty, frame, malformed };

    struct Result {
        uint64_t request;
        unsigned length;
        bool error;
    };

    /// Call once on a fresh, inactive grant, before TUNIX_DEVICE_START_IO.
    void initialize(volatile uint32_t* registers, uint8_t* arena) {
        registers_ = registers;
        arena_ = arena;
        rx_ = reinterpret_cast<volatile Rx*>(arena);
        tx_ = reinterpret_cast<volatile Tx*>(arena + layout::tx_table);
        for (unsigned i = 0; i < descriptors; ++i) {
            rx_[i].address = layout::iova + layout::rx_buffers + i * buffer_bytes;
            tx_[i].address = layout::iova + layout::tx_buffers + i * buffer_bytes;
            tx_[i].status = 1;
        }
        registers_[0x800 / 4] = 0x1000;
        registers_[0x804 / 4] = 0;
        registers_[0x808 / 4] = descriptors * sizeof(Rx);
        registers_[0x810 / 4] = 0;
        registers_[0x1800 / 4] = layout::iova + layout::tx_table;
        registers_[0x1804 / 4] = 0;
        registers_[0x1808 / 4] = descriptors * sizeof(Tx);
        registers_[0x1810 / 4] = 0;
        registers_[0x1818 / 4] = 0;
        registers_[0x1828 / 4] = 0x01010000;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        registers_[0x818 / 4] = descriptors - 1;
    }

    // Allocate contiguous DMA bytes in ring order; unused slots at wrap
    // belong to this request until DD. Legacy frames use one slot/descriptor.
    bool room(unsigned size, unsigned mss) const {
        const unsigned slots = (size + buffer_bytes - 1) / buffer_bytes;
        const unsigned padding = data_tail_ + slots > descriptors ? descriptors - data_tail_ : 0;
        return slots && used_slots_ + padding + slots <= descriptors &&
               used_desc_ + (mss ? 2 : 1) < descriptors;
    }

    bool submit(uint64_t request, const uint8_t* bytes, unsigned size, unsigned mss = 0) {
        if (!request || !bytes || size < 60 || size > (mss ? 16384u : max_frame) ||
            !room(size, mss))
            return false;
        const unsigned slots = (size + buffer_bytes - 1) / buffer_bytes;
        const unsigned padding = data_tail_ + slots > descriptors ? descriptors - data_tail_ : 0;
        const unsigned start = padding ? 0 : data_tail_;
        const unsigned offset = layout::tx_buffers + start * buffer_bytes;
        auto* packet = arena_ + offset;
        memcpy(packet, bytes, size);
        unsigned header = 0;
        if (mss) {
            // Validate the private copy before deriving hardware offsets. Only
            // Ethernet/IPv4 DF and ordinary established TCP data are eligible.
            const unsigned th = (packet[46] >> 4) * 4;
            header = 34 + th;
            if (packet[12] != 8 || packet[13] || packet[14] != 0x45 || packet[23] != 6 ||
                packet[20] != 0x40 || packet[21] || packet[47] != 0x18 || th < 20 ||
                header >= size || size - header <= mss || header + mss > max_frame)
                return false;
            // Intel's context describes the wire segments. The TCP checksum
            // starts at the pseudoheader sum without a length; hardware supplies
            // each segment's length. The IP header is checksummed per segment.
            unsigned sum = 6;
            for (unsigned i = 26; i < 34; i += 2)
                sum += (packet[i] << 8) | packet[i + 1];
            sum = (sum & 65535) + (sum >> 16);
            sum = (sum & 65535) + (sum >> 16);
            packet[16] = packet[17] = packet[24] = packet[25] = 0;
            packet[50] = uint8_t(sum >> 8);
            packet[51] = uint8_t(sum);
            // Context descriptor fields (IP/TCP start, checksum, end offsets).
            auto* ctx = reinterpret_cast<volatile uint32_t*>(arena_ + layout::tx_table +
                                                             tx_tail_ * sizeof(Tx));
            ctx[0] = 14 | (24u << 8) | (33u << 16);
            ctx[1] = 34 | (50u << 8);
            ctx[2] = 0x27000000u | (size - header); // DEXT | TSE | IP | TCP
            ctx[3] = (mss << 16) | (header << 8);
            tx_tail_ = (tx_tail_ + 1) % descriptors;
        }
        auto& descriptor = tx_[tx_tail_];
        descriptor.address = layout::iova + offset;
        descriptor.length = uint16_t(size);
        descriptor.cso = mss ? 0x10 : 0;        // Extended data descriptor type.
        descriptor.command = mss ? 0x2f : 0x0b; // DEXT/TSE for aggregate; EOP/IFCS/RS for both.
        descriptor.css = mss ? 3 : 0;           // IXSM | TXSM
        descriptor.special = 0;
        descriptor.status = 0;
        const unsigned q = (request_head_ + pending_) % descriptors;
        requests_[q] = request;
        lengths_[q] = size;
        ownership_[q] = {tx_tail_, slots + padding, mss ? 2u : 1u};
        ++pending_;
        used_desc_ += ownership_[q].descs;
        used_slots_ += ownership_[q].slots;
        data_tail_ = (start + slots) % descriptors;
        tx_tail_ = (tx_tail_ + 1) % descriptors;
        tx_dirty_ = true;
        return true;
    }

    bool reap(Result& result) {
        if (!pending_)
            return false;
        const auto entry = ownership_[request_head_];
        const auto status = tx_[entry.last].status;
        if (!(status & 1))
            return false;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        result = {requests_[request_head_], lengths_[request_head_], bool(status & 0x0e)};
        request_head_ = (request_head_ + 1) % descriptors;
        --pending_;
        used_desc_ -= entry.descs;
        used_slots_ -= entry.slots;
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
        memcpy(bytes, arena_ + layout::rx_buffers + rx_head_ * buffer_bytes, length);
        size = length;
        descriptor.status = 0;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        rx_dirty_ = true;
        rx_head_ = (rx_head_ + 1) % descriptors;
        return Receive::frame;
    }

    // Descriptors and DMA payloads precede the device doorbells. The caller
    // flushes at the end of each bounded turn and before waiting for progress.
    void flush() {
        __atomic_thread_fence(__ATOMIC_RELEASE);
        if (tx_dirty_)
            registers_[0x1818 / 4] = tx_tail_;
        if (rx_dirty_)
            registers_[0x818 / 4] = (rx_head_ + descriptors - 1) % descriptors;
        tx_dirty_ = rx_dirty_ = false;
    }

    unsigned pending() const {
        return pending_;
    }

private:
    volatile uint32_t* registers_{};
    uint8_t* arena_{};
    volatile Rx* rx_{};
    volatile Tx* tx_{};
    uint64_t requests_[descriptors]{};
    unsigned lengths_[descriptors]{};
    bool tx_dirty_{}, rx_dirty_{};

    struct Ownership {
        unsigned last, slots, descs;
    } ownership_[descriptors]{};

    unsigned rx_head_{}, request_head_{}, tx_tail_{}, pending_{};
    unsigned data_tail_{}, used_slots_{}, used_desc_{};
};
}
