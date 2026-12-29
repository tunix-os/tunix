// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/usb/xhci_ring.hpp>

namespace kernel::usb::xhci {
namespace {
bool valid(Trb* ring, uint64_t base, unsigned count) {
    // xHCI segments are 64-byte aligned and cannot cross a 64-KiB boundary.
    return ring && !(uintptr_t(ring) & 63) && base && !(base & 63) && count >= 16 &&
           count <= 4096 && count * sizeof(Trb) <= 65536 - (base & 65535) &&
           base <= UINT64_MAX - count * sizeof(Trb);
}

void clear(Trb* ring, unsigned count) {
    for (unsigned i = 0; i < count; ++i)
        ring[i] = {};
}

void publish(Trb& to, Trb value, uint32_t cycle) {
    // Coherent WB DMA memory on x86. Publish the cycle last, before any MMIO
    // doorbell. This does not replace IOMMU registration or cache policy checks.
    to.parameter = value.parameter;
    to.status = value.status;
    __atomic_store_n(&to.control, (value.control & ~1u) | cycle, __ATOMIC_RELEASE);
}
}

bool CommandRing::initialize(Trb* ring, uint64_t base, unsigned count) {
    if (ring_ || !valid(ring, base, count))
        return false;
    clear(ring, count);
    ring_ = ring;
    base_ = base;
    entries_ = count;
    return true;
}

bool CommandRing::submit(Trb value, uint64_t& pointer) {
    pointer = 0;
    const auto type = (value.control >> 10) & 63;
    // Standard command types only; Link and transfer/event TRBs are forbidden.
    if (!ring_ || type < 9 || type > 23 || pending_ == entries_ - 2)
        return false;
    pointer = base_ + tail_ * sizeof(Trb);
    publish(ring_[tail_], value, cycle_);
    ++pending_;
    if (++tail_ == entries_ - 1) {
        publish(ring_[tail_], {base_, 0, (6u << 10) | 2u}, cycle_);
        tail_ = 0;
        cycle_ ^= 1;
    }
    return true;
}

bool CommandRing::complete(uint64_t pointer) {
    if (!ring_ || !pending_ || pointer != base_ + head_ * sizeof(Trb))
        return false;
    if (++head_ == entries_ - 1)
        head_ = 0;
    --pending_;
    return true;
}

bool TransferRing::initialize(Trb* ring, uint64_t base, unsigned count) {
    if (ring_ || !valid(ring, base, count))
        return false;
    clear(ring, count);
    ring_ = ring;
    base_ = base;
    entries_ = count;
    return true;
}

bool TransferRing::submit(const Trb* values, unsigned count, uint64_t& terminal) {
    terminal = 0;
    if (!ring_ || pending_ || !values || !count || count > entries_ - 2)
        return false;
    for (unsigned i = 0; i < count; ++i) {
        const unsigned type = (values[i].control >> 10) & 63;
        // Normal, Setup, Data and Status only. No caller-controlled Link,
        // Event Data, streams, isochronous or controller commands.
        if (type < 1 || type > 4)
            return false;
    }
    first_ = tail_;
    const auto first_cycle = cycle_;
    for (unsigned i = 0; i < count; ++i) {
        terminal_ = base_ + tail_ * sizeof(Trb);
        // Hold the first TRB invalid while all following TRBs and the optional
        // wrap Link are written. A short packet still needs its terminal event.
        publish(ring_[tail_], values[i], i ? cycle_ : cycle_ ^ 1);
        if (++tail_ == entries_ - 1) {
            publish(ring_[tail_], {base_, 0, (6u << 10) | 2u | (values[i].control & (1u << 4))},
                    cycle_);
            tail_ = 0;
            cycle_ ^= 1;
        }
    }
    pending_ = count;
    terminal = terminal_;
    __atomic_store_n(&ring_[first_].control, (values[0].control & ~1u) | first_cycle,
                     __ATOMIC_RELEASE);
    return true;
}

uint64_t TransferRing::pointer(unsigned index) const {
    return index < pending_ ? base_ + ((first_ + index) % (entries_ - 1)) * sizeof(Trb) : 0;
}

bool TransferRing::owns(uint64_t pointer) const {
    if (!pending_ || pointer < base_ || (pointer - base_) % sizeof(Trb))
        return false;
    const auto index = (pointer - base_) / sizeof(Trb);
    if (index >= entries_ - 1)
        return false;
    const auto distance = (index + entries_ - 1 - first_) % (entries_ - 1);
    return distance < pending_;
}

bool TransferRing::complete(uint64_t terminal) {
    if (!pending_ || terminal != terminal_)
        return false;
    pending_ = 0;
    terminal_ = 0;
    return true;
}

bool IsoRing::initialize(Trb* ring, uint64_t base) {
    if (ring_ || !valid(ring, base, entries))
        return false;
    ring_ = ring;
    base_ = base;
    clear(ring, entries);
    return true;
}

bool IsoRing::issue(uint64_t data, unsigned stride, const uint16_t* sizes, unsigned count,
                    unsigned packet, bool input) {
    if (!ring_ || !data || !packet || !sizes || !stride || (stride & (stride - 1)) ||
        stride > 4096 || (data & (stride - 1)) || !count || count > capacity - pending_ ||
        data > UINT64_MAX - count * stride)
        return false;
    for (unsigned i = 0; i < count; ++i)
        if (sizes[i] > stride || sizes[i] > 3 * packet)
            return false;

    // Under a running endpoint the controller may prefetch at any time.
    // Commit the first cycle bit only after all TDs, including a wrap link.
    const auto first = tail_, cycle = cycle_;
    for (unsigned i = 0; i < count; ++i) {
        const auto last_burst = sizes[i] ? (sizes[i] - 1u) / packet : 0u;
        const auto ioc = i + 1 == count ? 1u << 5 : 0u;
        const auto isp = input ? 1u << 2 : 0u;
        Trb td{data + i * stride, sizes[i],
               (1u << 31) | (last_burst << 16) | (5u << 10) | ioc | isp};
        publish(ring_[tail_], td, cycle_ ^ (i == 0));
        if (++tail_ == entries - 1) {
            publish(ring_[tail_], {base_, 0, (6u << 10) | 2u}, cycle_);
            cycle_ ^= 1;
            tail_ = 0;
        }
    }
    pending_ += count;
    auto& start = ring_[first].control;
    __atomic_store_n(&start, (start & ~1u) | cycle, __ATOMIC_RELEASE);
    return true;
}

unsigned IsoRing::complete(uint64_t pointer) {
    if (!ring_ || !contains(pointer))
        return 0;
    const unsigned slot = (pointer - base_) / sizeof(Trb);
    if (slot >= entries - 1)
        return 0;
    const auto distance = (slot + entries - 1 - head_) % (entries - 1) + 1;
    if (distance > pending_)
        return 0;
    pending_ -= distance;
    head_ = (slot + 1) % (entries - 1);
    return distance;
}

bool EventRing::initialize(Trb* ring, uint64_t base, unsigned count, unsigned segments) {
    if (ring_ || !ring || !segments || segments > 32768 || count < 16 || count > 4096)
        return false;
    const auto bytes = uint64_t(count) * segments * sizeof(Trb);
    if (base > UINT64_MAX - bytes || uintptr_t(ring) > UINTPTR_MAX - bytes)
        return false;
    for (unsigned i = 0; i < segments; ++i)
        if (!valid(ring + i * count, base + uint64_t(i) * count * sizeof(Trb), count))
            return false;
    clear(ring, count * segments);
    ring_ = ring;
    base_ = base;
    entries_ = count * segments;
    segment_entries_ = count;
    return true;
}

bool EventRing::pop(Trb& output) {
    output = {};
    if (!ring_)
        return false;
    const auto control = __atomic_load_n(&ring_[head_].control, __ATOMIC_ACQUIRE);
    if ((control & 1) != cycle_)
        return false;
    output = {ring_[head_].parameter, ring_[head_].status, control};
    if (++head_ == entries_) {
        head_ = 0;
        cycle_ ^= 1;
    }
    return true;
}
}
