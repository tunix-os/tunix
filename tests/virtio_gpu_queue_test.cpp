#include "userspace/services/display/virtio/queue.hpp"
#include <cassert>

using namespace tunix::display::virtio;
using Ring = tunix::virtio::SplitQueue::Ring;

int main() {
    constexpr unsigned depth = 4;
    constexpr uint64_t iova = 0x140000000;
    alignas(16) uint8_t arena[ControlQueue::arena_bytes(depth)]{};
    ControlQueue queue;
    assert(queue.initialize(arena, iova, sizeof(arena), depth));
    Ring ring(arena, tunix::virtio::RingLayout::for_depth(depth));
    auto submit = [&](uint64_t fence) {
        return queue.submit(detach(3, fence), fence, 0x1100, sizeof(Header));
    };
    assert(submit(1) && submit(2) && !submit(3) && queue.needs_kick(0));
    auto finish = [&](unsigned position, unsigned head, uint64_t fence, uint32_t type) {
        auto reply = request(type, fence);
        memcpy(arena + (ring.descriptors[head+1].address - iova), &reply, sizeof(reply));
        ring.completed()[position].id = head;
        ring.completed()[position].length = sizeof(reply);
        ring.used[1] = position + 1;
    };
    uint64_t last = 0;
    auto consume = [&](uint64_t fence, const uint8_t*, size_t bytes) {
        assert(bytes == sizeof(Header));
        last = fence;
    };
    finish(0, 2, 2, 0x1203);
    assert(queue.collect(consume) == ControlQueue::Result::rejected && last == 2);
    assert(submit(3));
    finish(1, 0, 1, 0x1100);
    assert(queue.collect(consume) == ControlQueue::Result::done && last == 1);
    finish(2, 2, 2, 0x1100); // Old reply in a reused slot.
    assert(queue.collect(consume) == ControlQueue::Result::uncertain && last == 1);
    assert(!submit(4) && !queue.arm_interrupts());
}
