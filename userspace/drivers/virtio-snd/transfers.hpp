// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "protocol.hpp"
#include "split.hpp"
#include <stdlib.h>

namespace sound {
struct Stream : tunix::audio::driver::Port {
    uint32_t id{}, pending{}, reordered{};
    bool prepared{}, playing{};
    uint64_t idle_after{};
    uint64_t deadline{}, submitted{}, completed{};
};

/// One submission pool per DMA direction. Slots can complete in any order.
/// A period remains owned until that stream's earlier periods have retired.
class Transfers {
    struct Slot {
        Stream* stream;
        uint64_t order, run;
        uint32_t latency;
        unsigned next;
        bool done;
    };

    Ring* ring_{};
    Slot* slots_{};
    unsigned free_{}, count_{};
    bool dirty_{};

    bool retire(unsigned index) {
        auto& s = *slots_[index].stream;
        for (;;) {
            auto& slot = slots_[index];
            if (!slot.done || slot.order != s.completed)
                return true;
            auto* p = ring_->payload + size_t(index) * wire::packet_bytes;
            if (!s.complete(p + 4, slot.latency, slot.run))
                return false;
            --s.pending;
            ++s.completed;
            s.deadline = tunix::audio::now() + 2000000000;
            slot.stream = nullptr;
            slot.next = free_;
            free_ = index;
            if (!s.pending)
                return true;
            // Subsequent completions are usually still with the device.
            if (!s.reordered)
                return true;
            for (index = 0; index < count_; ++index)
                if (slots_[index].stream == &s && slots_[index].order == s.completed)
                    break;
            if (index == count_)
                return false;
            if (slots_[index].done)
                --s.reordered;
        }
    }

public:
    ~Transfers() {
        free(slots_);
    }

    bool init(Ring& ring) {
        ring_ = &ring;
        count_ = ring.depth / 2;
        slots_ = static_cast<Slot*>(calloc(count_, sizeof(Slot)));
        if (!slots_)
            return false;
        for (unsigned i = 0; i < count_; ++i)
            slots_[i].next = i + 1;
        return true;
    }

    bool room() const {
        return free_ < count_;
    }

    bool post(Stream& s) {
        if (!room())
            return false;
        const auto n = free_;
        auto& slot = slots_[n];
        auto* p = ring_->payload + size_t(n) * wire::packet_bytes;
        if (s.output() && !s.fetch(p + 4, s.pending * s.config.period))
            return false;
        free_ = slot.next;
        slot = {&s, s.submitted++, s.run, 0, 0, false};
        if (!s.pending)
            s.deadline = tunix::audio::now() + 2000000000;
        ++s.pending;
        const auto len = s.period_bytes();
        memcpy(p, &s.id, 4);
        memset(p + 4 + len, 0, sizeof(Completion));
        ring_->pair(n * 2, size_t(n) * wire::packet_bytes, 4 + (s.output() ? len : 0),
                    (s.output() ? 0 : len) + sizeof(Completion));
        dirty_ = true;
        return true;
    }

    void notify() {
        if (dirty_) {
            dirty_ = false;
            ring_->kick();
        }
    }

    bool collect() {
        uint32_t head, bytes;
        for (;;) {
            const int result = ring_->pop(head, bytes);
            if (result <= 0)
                return !result;
            if (head & 1)
                return false;
            const unsigned n = head / 2;
            auto& slot = slots_[n];
            if (!slot.stream || slot.done)
                return false;
            auto& s = *slot.stream;
            const auto len = s.period_bytes();
            if (bytes != sizeof(Completion) + (s.output() ? 0 : len))
                return false;
            Completion status;
            memcpy(&status, ring_->payload + size_t(n) * wire::packet_bytes + 4 + len,
                   sizeof(status));
            if (status.status != success)
                return false;
            slot.done = true;
            slot.latency = status.latency / s.link.queue.stride();
            if (slot.order != s.completed)
                ++s.reordered;
            else if (!retire(n))
                return false;
        }
    }
};
} // namespace sound
