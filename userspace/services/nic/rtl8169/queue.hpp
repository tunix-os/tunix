// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/hardware/rtl8169.hpp>
#include <string.h>

namespace raw_nic::rtl8169 {
/** Single-worker RTL8168H ring owner. The trusted grant/provider owns backing
 * lifetime; this helper never resets, frees or remaps it. Descriptor OWN release
 * follows packet/metadata publication, and OWN acquire precedes CPU consumption.
 * Traffic uses private device DMA buffers, separate from hostile peer rings.
 */
class Queue {
    using Descriptor = tunix::rtl8169::Descriptor;
    volatile Descriptor* rx_ = nullptr;
    volatile Descriptor* tx_ = nullptr;
    uint8_t* arena_ = nullptr;
    volatile uint8_t* registers_ = nullptr;
    uint64_t requests_[tunix::rtl8169::tx_descriptors]{};
    unsigned lengths_[tunix::rtl8169::tx_descriptors]{};
    unsigned rx_head_ = 0, tx_head_ = 0, tx_tail_ = 0, pending_ = 0;
    bool kick_ = false, failed_ = false;
    uint64_t dropped_ = 0;

    static constexpr uint32_t end(unsigned slot, unsigned count) {
        return slot == count - 1 ? tunix::rtl8169::ring_end : 0;
    }

public:
    static constexpr unsigned capacity = tunix::rtl8169::tx_descriptors;

    struct Result {
        uint64_t request;
        unsigned length;
        bool error;
    };
    enum class Receive { empty, frame, malformed };

    /// DMA completes descriptors in order. Inspect ownership only, without
    /// consuming a frame. The slot preceding head completes last in a full lap.
    bool rx_ready(bool last = false) const {
        using namespace tunix::rtl8169;
        const unsigned index = last ? (rx_head_ + rx_descriptors - 1) % rx_descriptors : rx_head_;
        return rx_ && !(rx_[index].command & own);
    }

    /// Fresh stopped grant only; program descriptor bases separately before START_IO.
    bool initialize(void* registers, void* arena, size_t bytes) {
        using namespace tunix::rtl8169;
        if (arena_ || !registers || !arena || bytes != arena_bytes ||
            (reinterpret_cast<uintptr_t>(arena) & 4095))
            return false;
        arena_ = static_cast<uint8_t*>(arena);
        registers_ = static_cast<volatile uint8_t*>(registers);
        rx_ = reinterpret_cast<volatile Descriptor*>(arena_ + rx_ring);
        tx_ = reinterpret_cast<volatile Descriptor*>(arena_ + tx_ring);
        for (unsigned i = 0; i < rx_descriptors; ++i) {
            rx_[i].address = iova + rx_buffers + i * buffer_bytes;
            rx_[i].options = 0;
            __atomic_thread_fence(__ATOMIC_RELEASE);
            rx_[i].command = own | end(i, rx_descriptors) | buffer_bytes;
        }
        for (unsigned i = 0; i < tx_descriptors; ++i) {
            tx_[i].address = iova + tx_buffers + i * buffer_bytes;
            tx_[i].options = 0;
            tx_[i].command = end(i, tx_descriptors);
        }
        return true;
    }

    unsigned pending() const {
        return pending_;
    }

    uint64_t dropped() const {
        return dropped_;
    }

    bool failed() const {
        return failed_;
    }

    /// Return submission ownership only; a slot stays occupied until reap().
    bool submit(uint64_t request, const void* bytes, unsigned length) {
        using namespace tunix::rtl8169;
        if (!arena_ || failed_ || !request || !bytes || length < 60 || length > max_frame ||
            pending_ == capacity)
            return false;
        auto& d = tx_[tx_tail_];
        if (d.command & own) {
            failed_ = true;
            return false;
        }
        memcpy(arena_ + tx_buffers + tx_tail_ * buffer_bytes, bytes, length);
        requests_[tx_tail_] = request;
        lengths_[tx_tail_] = length;
        d.address = iova + tx_buffers + tx_tail_ * buffer_bytes;
        d.options = 0;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        d.command = own | end(tx_tail_, tx_descriptors) | first_fragment | last_fragment | length;
        ++pending_;
        tx_tail_ = (tx_tail_ + 1) % capacity;
        kick_ = true;
        return true;
    }

    /// One doorbell for every accumulated submission batch; no kernel transition.
    void flush() {
        if (!kick_ || failed_)
            return;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        registers_[0x38] = 0x40;
        kick_ = false;
    }

    bool reap(Result& result) {
        using namespace tunix::rtl8169;
        if (!pending_ || failed_ || (tx_[tx_head_].command & own))
            return false;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (tx_[tx_head_].address != iova + tx_buffers + tx_head_ * buffer_bytes) {
            failed_ = true;
            return false;
        }
        result = {requests_[tx_head_], lengths_[tx_head_], false};
        requests_[tx_head_] = 0;
        --pending_;
        tx_head_ = (tx_head_ + 1) % capacity;
        return true;
    }

    /// Bad wire frames are bounded drops; impossible ring state retains backing
    /// for whole-device retirement instead of trusting a device-written address.
    Receive receive(void* out, unsigned& length) {
        using namespace tunix::rtl8169;
        if (!arena_ || failed_ || !out)
            return Receive::malformed;
        for (unsigned scanned = 0; scanned < rx_descriptors; ++scanned) {
            auto& d = rx_[rx_head_];
            const auto status = d.command;
            if (status & own)
                return Receive::empty;
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            if (d.address != iova + rx_buffers + rx_head_ * buffer_bytes ||
                (status & ring_end) != end(rx_head_, rx_descriptors)) {
                failed_ = true;
                return Receive::malformed;
            }
            const auto size = status & length_mask;
            // This descriptor format includes the four FCS bytes. No checksum,
            // VLAN stripping or jumbo offload is enabled by the initial driver.
            const bool valid =
                !(status & (1u << 21)) && size >= 64 && size <= max_frame + 4 &&
                (status & (first_fragment | last_fragment)) == (first_fragment | last_fragment);
            if (valid)
                memcpy(out, arena_ + rx_buffers + rx_head_ * buffer_bytes, size - 4);
            d.options = 0;
            __atomic_thread_fence(__ATOMIC_RELEASE);
            d.command = own | end(rx_head_, rx_descriptors) | buffer_bytes;
            rx_head_ = (rx_head_ + 1) % rx_descriptors;
            if (!valid)
                ++dropped_;
            if (valid) {
                length = size - 4;
                return Receive::frame;
            }
        }
        return Receive::empty;
    }
};
}
