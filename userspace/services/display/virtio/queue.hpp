#pragma once
#include "../../virtio/split_queue.hpp"
#include "control.hpp"
#include <string.h>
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
        uint32_t reply_type;
    };
    Queue queue_;
    Slot* slots_{};
    Pending* pending_{};
    unsigned free_{}, count_{};
    uint64_t slots_iova_{}, last_fence_{};
    bool failed_{};

public:
    enum class Result { empty, done, rejected, uncertain };

    /** Hardware queue depth counts descriptors. Each command consumes a pair. */
    static constexpr size_t arena_bytes(unsigned depth) {
        static_assert(sizeof(Transfer) == virtio_gpu::command_bytes &&
                      sizeof(Edid) == virtio_gpu::response_bytes);
        return virtio_gpu::queue_bytes(depth);
    }

    ~ControlQueue() { free(pending_); }

    bool initialize(void* memory, uint64_t iova, size_t extent, unsigned depth) {
        const size_t bytes = arena_bytes(depth);
        if (pending_ || !bytes || bytes > extent || (iova & 15))
            return false;
        auto* pending = static_cast<Pending*>(calloc(depth / 2, sizeof(Pending)));
        if (!pending)
            return false;
        if (!queue_.initialize(memory, extent, depth, iova, bytes)) {
            free(pending);
            return false;
        }
        count_ = depth / 2;
        pending_ = pending;
        for (unsigned i = 0; i < count_; ++i)
            pending_[i].next = i + 1;
        const size_t offset = bytes - count_ * sizeof(Slot);
        slots_ = reinterpret_cast<Slot*>(static_cast<uint8_t*>(memory) + offset);
        slots_iova_ = iova + offset;
        return true;
    }

    /** Call with the owner's strictly increasing fence. A full queue consumes
     * neither the fence nor the request. Kick once after a batch. */
    template<class Command>
    bool submit(const Command& cmd, uint64_t fence, uint32_t reply_type, unsigned reply_bytes) {
        static_assert(sizeof(Command) >= sizeof(Header) && sizeof(Command) <= sizeof(Slot::command));
        if (failed_ || free_ == count_ || fence <= last_fence_ ||
            reply_bytes < sizeof(Header) || reply_bytes > sizeof(Slot::reply))
            return false;
        Header header;
        memcpy(&header, &cmd, sizeof(header));
        if (header.flags != 1 || header.fence != fence || header.context)
            return false;
        const auto index = free_;
        const auto addr = slots_iova_ + index * sizeof(Slot);
        memcpy(slots_[index].command, &cmd, sizeof(cmd));
        if (!queue_.submit_command(index * 2, index * 2 + 1, addr, sizeof(cmd),
                                   addr + offsetof(Slot, reply), reply_bytes, fence))
            return false;
        free_ = pending_[index].next;
        pending_[index].reply_type = reply_type;
        last_fence_ = fence;
        return true;
    }

    /** Callback sees the private, aligned reply snapshot only during this
     * invocation. A malformed response or timeout freezes all slot reuse
     * until the outer owner has confirmed whole-device DMA retirement. */
    template<class Consumer> Result collect(Consumer consume) {
        if (failed_)
            return Result::uncertain;
        Queue::Completion c;
        const auto result = queue_.collect(c);
        if (result == Queue::Result::empty)
            return Result::empty;
        if (result == Queue::Result::corrupt || c.length < sizeof(Header))
            return abandon();
        const auto index = c.slot / 2;
        alignas(8) uint8_t snapshot[sizeof(Edid)];
        memcpy(snapshot, slots_[index].reply, c.length);
        Header h;
        memcpy(&h, snapshot, sizeof(h));
        if (!completed(h, h.type, c.cookie))
            return abandon();
        const bool rejected = h.type >= 0x1200 && h.type <= 0x1205;
        if ((rejected && c.length != sizeof(Header)) ||
            (!rejected && (h.type != pending_[index].reply_type || c.length != c.submitted)))
            return abandon();
        pending_[index].next = free_;
        free_ = index;
        consume(c.cookie, snapshot, c.length);
        return rejected ? Result::rejected : Result::done;
    }

    Result abandon() {
        failed_ = true;
        return Result::uncertain;
    }

    unsigned capacity() const { return count_; }
    uint16_t published() const { return queue_.published(); }
    bool needs_kick(uint16_t before) const { return !failed_ && queue_.needs_kick(before); }
    bool arm_interrupts() { return !failed_ && queue_.arm_interrupts(); }
};
}
