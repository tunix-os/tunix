// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "e1000_queue.hpp"
#include "rtl8169/queue.hpp"
#include "rtl8169/device.hpp"
#include "virtio/pair.hpp"
#include <tunix/virtio_net_layout.hpp>
#ifndef TUNIX_NIC_BATCH
#define TUNIX_NIC_BATCH 0
#endif

namespace raw_nic {
/** Owner-confined facade; selection comes from the kernel's PREPARE result,
 * never a peer's wire request. The Realtek policy grants complete controller
 * registers; virtual policies expose queue/doorbell pages only. The trusted
 * grant runtime owns final hardware retirement. Queue corruption revokes the
 * complete grant; no uncertain descriptor or DMA page is recycled. */
class HardwareQueue {
    E1000Queue intel_;
    virtio::Pair virtio_;
    rtl8169::Queue realtek_;
    bool realtek_active_{}, modern_{}, failed_{};

public:
    using Result = E1000Queue::Result;
    using Receive = E1000Queue::Receive;

    // Each image implements one policy. Driver::initialize verifies the
    // live grant before calling us. Select the backend at instantiation so
    // other drivers never need to link Realtek firmware, even under PGO.
    template <uint64_t policy>
    bool initialize(void* registers, void* arena, size_t bytes, unsigned pair = 0,
                    unsigned rx_depth = 0, unsigned tx_depth = 0) {
        if constexpr (policy == 4) {
            if (pair || bytes != tunix::rtl8169::arena_bytes)
                return false;
            rtl8169::Device device(registers);
            if (!device.initialize() || !realtek_.initialize(registers, arena, bytes))
                return false;
            realtek_active_ = true;
            return true;
        }
        if (policy == 2 && bytes == layout::arena_bytes && !pair) {
            intel_.initialize(static_cast<volatile uint32_t*>(registers),
                              static_cast<uint8_t*>(arena));
            return true;
        }
        namespace wire = tunix::virtio_net;
        const auto layout = wire::PairLayout::for_depths(rx_depth, tx_depth);
        if (policy != 3 || !layout.bytes || pair >= wire::maximum_pairs || bytes % layout.bytes ||
            pair >= bytes / layout.bytes)
            return false;
        modern_ = true;
        auto* notify = static_cast<volatile uint16_t*>(registers);
        const auto offset = pair * layout.bytes;
        return virtio_.initialize(static_cast<uint8_t*>(arena) + offset, layout.bytes,
                                  0x1000 + offset, pair, rx_depth, tx_depth, notify + pair * 4,
                                  notify + pair * 4 + 2);
    }

    void flush() {
        if (realtek_active_)
            realtek_.flush();
        else if (modern_)
            virtio_.flush();
        else
            intel_.flush();
    }

    unsigned capacity() const {
        if (realtek_active_)
            return rtl8169::Queue::capacity;
        return modern_ ? virtio_.capacity() : E1000Queue::tx_capacity;
    }

    bool rx_ready(bool last = false) const {
        return realtek_active_ && realtek_.rx_ready(last);
    }

    uint64_t wire_drops() const {
        return realtek_active_ ? realtek_.dropped() : 0;
    }

    unsigned pending() const {
        if (realtek_active_)
            return realtek_.pending();
        return modern_ ? virtio_.pending_tx() : intel_.pending();
    }

    bool failed() const {
        if (realtek_active_)
            return realtek_.failed();
        return failed_ || (modern_ && virtio_.failed());
    }

    bool room(unsigned size, unsigned mss) const {
        if (realtek_active_ || modern_)
            return !mss && pending() < capacity();
        return intel_.room(size, mss);
    }

    bool submit(uint64_t request, const void* bytes, unsigned size, unsigned mss = 0) {
        if (mss && (realtek_active_ || modern_))
            return false;
        if (realtek_active_) {
            return realtek_.submit(request, bytes, size);
        }
        if (!modern_)
            return intel_.submit(request, static_cast<const uint8_t*>(bytes), size, mss);
        const bool okay = virtio_.submit(request, bytes, size);
        if (!TUNIX_NIC_BATCH)
            virtio_.flush();
        return okay;
    }

    bool reap(Result& result) {
        if (realtek_active_) {
            rtl8169::Queue::Result value{};
            if (!realtek_.reap(value))
                return false;
            result = {value.request, value.length, value.error};
            return true;
        }
        if (!modern_)
            return intel_.reap(result);
        virtio::Pair::Result done{};
        const auto state = virtio_.reap(done);
        if (state == virtio::Pair::Queue::Result::corrupt)
            failed_ = true;
        if (state != virtio::Pair::Queue::Result::completed)
            return false;
        result = {done.request, done.length, false};
        return true;
    }

    Receive receive(void* bytes, unsigned& size) {
        if (realtek_active_) {
            const auto state = realtek_.receive(bytes, size);
            return state == rtl8169::Queue::Receive::frame   ? Receive::frame
                   : state == rtl8169::Queue::Receive::empty ? Receive::empty
                                                             : Receive::malformed;
        }
        if (!modern_)
            return intel_.receive(static_cast<uint8_t*>(bytes), size);
        const auto state = virtio_.receive(bytes, virtio::Pair::max_frame, size);
        if (!TUNIX_NIC_BATCH)
            virtio_.flush();
        if (state == virtio::Pair::Receive::corrupt)
            failed_ = true;
        if (state == virtio::Pair::Receive::empty)
            return Receive::empty;
        return state == virtio::Pair::Receive::frame ? Receive::frame : Receive::malformed;
    }
};
}
