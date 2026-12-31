// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "../../virtio/split_queue.hpp"
#include "control.hpp"
#include <string.h>
#include <tunix/internal/object_index.hpp>
#include <tunix/virtio_gpu_layout.hpp>

namespace tunix::display::virtio {
/** One control queue worker. The provider owns DMA mapping and reset. The
 * command, reply and ring occupy disjoint parts of one granted IOVA window.
 * Device-visible memory never contains free-list links or expected fences. */
class ControlQueue {
    using Queue = tunix::virtio::SplitQueue;

    struct Slot {
        alignas(8) uint8_t command[sizeof(Transfer)];
        alignas(8) uint8_t reply[sizeof(Edid)];
    };

    struct Pending {
        unsigned next;
        uint32_t reply_type, context;
        internal::ObjectNode staging;
        size_t staging_end;
        uint8_t* snapshot;
        const uint8_t* reply;
        bool unfenced{};
    };

    Queue queue_;
    Slot* slots_{};
    Pending* pending_{};
    internal::ObjectIndex staged_;
    unsigned free_{}, count_{};
    uint64_t slots_iova_{}, last_fence_{};
    uint8_t* extra_{};
    uint64_t extra_iova_{};
    size_t extra_bytes_{};
    uint8_t* arena_{};
    size_t extent_{}, staging_start_{};
    uint64_t base_{};
    bool failed_{};

public:
    enum class Result { empty, done, rejected, uncertain };

    /** Hardware queue depth counts descriptors. Each command consumes a pair. */
    static constexpr size_t arena_bytes(unsigned depth) {
        static_assert(sizeof(Transfer) == virtio_gpu::command_bytes &&
                      sizeof(Edid) == virtio_gpu::response_bytes);
        return virtio_gpu::queue_bytes(depth);
    }

    ~ControlQueue() {
        for (unsigned i = 0; i < count_; ++i)
            free(pending_[i].snapshot);
        free(pending_);
    }

    bool initialize(void* memory, uint64_t iova, size_t extent, unsigned depth,
                    size_t private_staging_bytes = 0) {
        const size_t bytes = arena_bytes(depth);
        if (pending_ || !bytes || bytes > extent || private_staging_bytes > extent - bytes ||
            (iova & 15))
            return false;
        auto* pending = static_cast<Pending*>(calloc(depth / 2, sizeof(Pending)));
        if (!pending)
            return false;
        if (!queue_.initialize(memory, extent, depth, iova, bytes + private_staging_bytes)) {
            free(pending);
            return false;
        }
        arena_ = static_cast<uint8_t*>(memory);
        base_ = iova;
        extent_ = bytes + private_staging_bytes;
        staging_start_ = bytes;
        count_ = depth / 2;
        pending_ = pending;
        for (unsigned i = 0; i < count_; ++i)
            pending_[i].next = i + 1;
        const size_t offset = bytes - count_ * sizeof(Slot);
        slots_ = reinterpret_cast<Slot*>(static_cast<uint8_t*>(memory) + offset);
        slots_iova_ = iova + offset;
        return true;
    }

    /** The monotonically increasing cookie also identifies fenced commands
     * on the wire. Host-only resource bookkeeping needs an acknowledgement
     * but publishes no GPU completion. A full queue consumes neither. */
    template <class Command>
    bool submit(const Command& cmd, uint64_t fence, uint32_t reply_type, unsigned reply_bytes) {
        static_assert(sizeof(Command) >= sizeof(Header) &&
                      sizeof(Command) <= sizeof(Slot::command));
        if (failed_ || free_ == count_ || fence <= last_fence_ || reply_bytes < sizeof(Header) ||
            reply_bytes > sizeof(Slot::reply))
            return false;
        Header header;
        memcpy(&header, &cmd, sizeof(header));
        const bool unfenced = !header.flags;
        if (unfenced) {
            // Never accept a backing, scanout or draw operation here. The
            // device can return an unfenced request before GPU retirement.
            const bool binding =
                header.type == gpu_cmd::attach_resource || header.type == gpu_cmd::detach_resource;
            if ((!binding && header.type != gpu_cmd::unmap_blob && header.type != gpu_cmd::unref) ||
                binding != bool(header.context) || header.fence ||
                sizeof(Command) != sizeof(Resource) || reply_type != gpu_reply::ok ||
                reply_bytes != sizeof(Header))
                return false;
        } else if (header.context || header.flags != 1 || header.fence != fence)
            return false;
        const auto index = free_;
        const auto addr = slots_iova_ + index * sizeof(Slot);
        memcpy(slots_[index].command, &cmd, sizeof(cmd));
        // Without an echoed fence number, an untouched reply must not
        // look like a successful control acknowledgement from a prior use.
        if (unfenced)
            memset(slots_[index].reply, 0, sizeof(Header));
        if (!queue_.submit_command(index * 2, index * 2 + 1, addr, sizeof(cmd),
                                   addr + offsetof(Slot, reply), reply_bytes, fence))
            return false;
        free_ = pending_[index].next;
        pending_[index].reply_type = reply_type;
        pending_[index].reply = slots_[index].reply;
        pending_[index].context = 0;
        pending_[index].unfenced = unfenced;
        last_fence_ = fence;
        return true;
    }

    bool staging_extent(void* mapping, uint64_t iova, size_t bytes) {
        if (failed_ || bool(mapping) != bool(bytes) || !queue_.staging_extent(iova, bytes))
            return false;
        extra_ = static_cast<uint8_t*>(mapping);
        extra_iova_ = iova;
        extra_bytes_ = bytes;
        return true;
    }

    /** Submit from an exclusively leased slice of the driver's private DMA
     * arena. Keep the slice live through completion or confirmed device reset.
     * Reserve the private completion snapshot before publication. */
    bool submit_staged(size_t offset, const void* command, unsigned bytes, unsigned reply_bytes,
                       uint32_t reply_type) {
        const auto limit = extra_ ? extra_bytes_ : extent_;
        auto* memory = extra_ ? extra_ : arena_;
        const auto iova = extra_ ? extra_iova_ : base_;
        if (failed_ || free_ == count_ || !command || bytes < sizeof(Header) ||
            reply_bytes < sizeof(Header) || (!extra_ && offset < staging_start_) ||
            offset > limit || bytes > limit - offset || reply_bytes > limit - offset - bytes)
            return false;
        Header header;
        memcpy(&header, command, sizeof(header));
        if (header.flags != 1 || header.fence <= last_fence_)
            return false;
        const size_t end = offset + bytes + reply_bytes;
        // Live intervals never overlap. The last start before end is the
        // only predecessor we need to check, regardless of queue capacity.
        const auto* prior = staged_.floor(end - 1);
        if (prior && static_cast<Pending*>(prior->object)->staging_end > offset)
            return false;
        // collect() has inline storage for ordinary fence replies. Only a
        // larger capability payload needs a separately reserved snapshot.
        auto* snapshot =
            reply_bytes > sizeof(Edid) ? static_cast<uint8_t*>(malloc(reply_bytes)) : nullptr;
        if (reply_bytes > sizeof(Edid) && !snapshot)
            return false;
        const auto index = free_;
        auto& record = pending_[index];
        if (!staged_.insert(record.staging, offset, &record)) {
            free(snapshot);
            return false;
        }
        if (command != memory + offset)
            memcpy(memory + offset, command, bytes);
        if (!queue_.submit_command(index * 2, index * 2 + 1, iova + offset, bytes,
                                   iova + offset + bytes, reply_bytes, header.fence)) {
            staged_.remove(record.staging);
            free(snapshot);
            return false;
        }
        free_ = record.next;
        record.reply_type = reply_type;
        record.context = header.context;
        record.staging_end = end;
        record.snapshot = snapshot;
        record.reply = memory + offset + bytes;
        last_fence_ = header.fence;
        return true;
    }

    /** Callback sees the private, aligned reply snapshot only during this
     * invocation. A malformed response or timeout freezes all slot reuse
     * until the outer owner has confirmed whole-device DMA retirement. */
    template <class Consumer> Result collect(Consumer consume) {
        if (failed_)
            return Result::uncertain;
        Queue::Completion c;
        const auto result = queue_.collect(c);
        if (result == Queue::Result::empty)
            return Result::empty;
        if (result == Queue::Result::corrupt || c.length < sizeof(Header))
            return abandon();
        const auto index = c.slot / 2;
        alignas(8) uint8_t local[sizeof(Edid)];
        auto& record = pending_[index];
        auto* snapshot = record.snapshot ? record.snapshot : local;
        memcpy(snapshot, record.reply, c.length);
        Header h;
        memcpy(&h, snapshot, sizeof(h));
        // A response without FENCE need not echo a context or fence ID.
        // The used descriptor identifies the exact private request slot.
        if (record.unfenced ? h.flags != 0
                            : h.context != record.context || h.flags != 1 || h.fence != c.cookie)
            return abandon();
        const bool rejected = h.type >= gpu_reply::error && h.type <= gpu_reply::invalid_parameter;
        if ((rejected && c.length != sizeof(Header)) ||
            (!rejected && (h.type != record.reply_type || c.length != c.submitted)))
            return abandon();
        if (record.staging_end && !staged_.remove(record.staging))
            return abandon();
        auto* allocation = record.snapshot;
        record = {};
        pending_[index].next = free_;
        free_ = index;
        consume(c.cookie, snapshot, c.length);
        free(allocation);
        return rejected ? Result::rejected : Result::done;
    }

    Result abandon() {
        failed_ = true;
        return Result::uncertain;
    }

    unsigned capacity() const {
        return count_;
    }

    uint16_t published() const {
        return queue_.published();
    }

    bool needs_kick(uint16_t before) const {
        return !failed_ && queue_.needs_kick(before);
    }

    void suppress_interrupts() {
        queue_.suppress_interrupts();
    }

    template <class Monitor> bool monitor_used(Monitor monitor) const {
        return !failed_ && queue_.monitor_used(monitor);
    }

    bool arm_interrupts() {
        return !failed_ && queue_.arm_interrupts();
    }
};
}
