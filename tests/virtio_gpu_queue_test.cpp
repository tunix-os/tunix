// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/services/display/virtio/queue.hpp"
#include <cassert>

using namespace tunix::display::virtio;
using Ring = tunix::virtio::SplitQueue::Ring;

static bool refuse_allocation;
extern "C" void* __real_malloc(size_t);

extern "C" void* __wrap_malloc(size_t bytes) {
    return refuse_allocation ? nullptr : __real_malloc(bytes);
}

int main() {
    constexpr unsigned depth = 4;
    constexpr uint64_t iova = 0x140000000;
    alignas(16) uint8_t arena[ControlQueue::arena_bytes(depth)]{};
    ControlQueue queue;
    assert(queue.initialize(arena, iova, sizeof(arena), depth));
    Ring ring(arena, tunix::virtio::RingLayout::for_depth(depth));
    auto monitor = [&](const volatile uint32_t* word, uint32_t expected) {
        assert(reinterpret_cast<const volatile void*>(word) == ring.used);
        return uint16_t(expected) == ring.used[0] && uint16_t(expected >> 16) == ring.used[1];
    };
    assert(!queue.monitor_used(monitor));
    auto submit = [&](uint64_t fence) {
        return queue.submit(detach(3, fence), fence, 0x1100, sizeof(Header));
    };
    // A delayed first fetch after reset can require another notification.
    // The available index and descriptor identity must stay unchanged.
    const auto before = queue.published();
    assert(submit(1) && queue.needs_kick(before));
    const auto first = ring.available[2];
    ring.used[0] = 1; // VIRTQ_USED_F_NO_NOTIFY
    assert(queue.monitor_used(monitor));
    assert(!queue.needs_kick(before));
    ring.used[0] = 0;
    assert(queue.needs_kick(before) && queue.published() == 1 && ring.available[1] == 1 &&
           ring.available[2] == first);
    assert(submit(2) && !submit(3) && queue.needs_kick(0));
    auto finish = [&](unsigned position, unsigned head, uint64_t fence, uint32_t type) {
        auto reply = request(type, fence);
        memcpy(arena + (ring.descriptors[head + 1].address - iova), &reply, sizeof(reply));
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
    assert(!queue.monitor_used(monitor));
    assert(queue.collect(consume) == ControlQueue::Result::rejected && last == 2);
    assert(queue.monitor_used(monitor));
    assert(submit(3));
    finish(1, 0, 1, 0x1100);
    assert(queue.collect(consume) == ControlQueue::Result::done && last == 1);
    finish(2, 2, 2, 0x1100); // Old reply in a reused slot.
    assert(queue.collect(consume) == ControlQueue::Result::uncertain && last == 1);
    assert(!submit(4) && !queue.arm_interrupts() && !queue.monitor_used(monitor));

    // Membership is a control acknowledgement. It cannot retire a draw
    // or authorize guest memory reuse. Only the private cookie identifies it.
    alignas(16) uint8_t control[ControlQueue::arena_bytes(depth)]{};
    ControlQueue bindings;
    assert(bindings.initialize(control, iova, sizeof(control), depth));
    Ring resources(control, tunix::virtio::RingLayout::for_depth(depth));
    auto bind = [&](uint32_t op, uint32_t context, uint64_t cookie) {
        const Resource cmd{{op, 0, 0, context, 0, {}}, 8, 0};
        return bindings.submit(cmd, cookie, gpu_reply::ok, sizeof(Header));
    };
    assert(!bind(gpu_cmd::detach_backing, 0, 1));
    assert(!bind(gpu_cmd::attach_resource, 0, 1));
    assert(!bind(gpu_cmd::unmap_blob, 1, 1));
    assert(!bind(gpu_cmd::unref, 1, 1));
    assert(bind(gpu_cmd::detach_resource, 1, 1));
    assert(bind(gpu_cmd::attach_resource, 2, 2));
    Header ack{gpu_reply::ok, 0, 0, 0, 0, {}};
    auto acknowledge = [&](unsigned pos, unsigned head) {
        memcpy(control + (resources.descriptors[head + 1].address - iova), &ack, sizeof(ack));
        resources.completed()[pos].id = head;
        resources.completed()[pos].length = sizeof(ack);
        resources.used[1] = pos + 1;
    };
    acknowledge(0, 2);
    assert(bindings.collect(consume) == ControlQueue::Result::done && last == 2);
    acknowledge(1, 0);
    assert(bindings.collect(consume) == ControlQueue::Result::done && last == 1);
    assert(!bind(gpu_cmd::detach_resource, 2, 2));
    assert(bind(gpu_cmd::detach_resource, 2, 3));
    acknowledge(2, 0);
    assert(bindings.collect(consume) == ControlQueue::Result::done && last == 3);
    assert(bind(gpu_cmd::unref, 0, 4));
    // Return the descriptor without writing a new response.
    resources.completed()[3].id = 0;
    resources.completed()[3].length = sizeof(ack);
    resources.used[1] = 4;
    assert(bindings.collect(consume) == ControlQueue::Result::uncertain && last == 3);

    constexpr size_t offset = ControlQueue::arena_bytes(depth);
    alignas(16) uint8_t extended[offset + 4096]{};
    ControlQueue staged;
    assert(staged.initialize(extended, iova, sizeof(extended), depth, 4096));
    Ring extended_ring(extended, tunix::virtio::RingLayout::for_depth(depth));

    struct Command {
        Header header;
        uint8_t payload[160];
    };

    Command command{request(0x0207, 1), {}};
    command.header.context = 7;
    constexpr unsigned length = sizeof(Header) + 1408;
    refuse_allocation = true;
    assert(!staged.submit_staged(offset, &command, sizeof(command), length, 0x1103));
    assert(staged.published() == 0);
    refuse_allocation = false;
    assert(staged.submit_staged(offset, &command, sizeof(command), length, 0x1103));
    command.header.fence = 2;
    assert(!staged.submit_staged(offset + 8, &command, sizeof(command), length, 0x1103));
    assert(staged.submit_staged(offset + 2048, &command, sizeof(command), length, 0x1103));
    Header response = request(0x1103, 2);
    response.context = 7;
    auto* payload = extended + (extended_ring.descriptors[3].address - iova);
    memcpy(payload, &response, sizeof(response));
    payload[length - 1] = 42;
    extended_ring.completed()[0].id = 2;
    extended_ring.completed()[0].length = length;
    extended_ring.used[1] = 1;
    auto check = [&](uint64_t fence, const uint8_t* copy, size_t size) {
        assert(fence == 2 && size == length && copy != payload && copy[length - 1] == 42);
    };
    assert(staged.collect(check) == ControlQueue::Result::done);

    // One slot remains live. Replacing its grant is forbidden until retirement.
    alignas(16) uint8_t grant[12288]{};
    constexpr uint64_t grant_iova = iova + 0x200000;
    assert(!staged.staging_extent(grant, grant_iova, sizeof(grant)));
    response.fence = 1;
    memcpy(extended + (extended_ring.descriptors[1].address - iova), &response, sizeof(response));
    extended_ring.completed()[1].id = 0;
    extended_ring.completed()[1].length = length;
    extended_ring.used[1] = 2;
    assert(staged.collect([](auto...) {}) == ControlQueue::Result::done);
    assert(staged.staging_extent(grant, grant_iova, sizeof(grant)));
    command.header.fence = 3;
    constexpr unsigned large_reply = 8193;
    assert(staged.submit_staged(0, &command, sizeof(command), large_reply, 0x1103));
    assert(!staged.staging_extent(nullptr, 0, 0));
    const auto head = extended_ring.available[2 + 2];
    const auto& desc = extended_ring.descriptors[head + 1];
    assert(desc.address == grant_iova + sizeof(command) && desc.length == large_reply);
    response.fence = 3;
    memcpy(grant + sizeof(command), &response, sizeof(response));
    grant[sizeof(command) + large_reply - 1] = 0xa5;
    extended_ring.completed()[2].id = head;
    extended_ring.completed()[2].length = large_reply;
    extended_ring.used[1] = 3;
    assert(staged.collect([](uint64_t fence, const uint8_t* data, size_t size) {
        assert(fence == 3 && size == large_reply && data[size - 1] == 0xa5);
    }) == ControlQueue::Result::done);
    assert(staged.staging_extent(nullptr, 0, 0));

    // A staged request owns both its command and reply. Complete the middle
    // slice first, then fit a new request exactly between its live neighbors.
    constexpr unsigned wide_depth = 16;
    constexpr size_t start = ControlQueue::arena_bytes(wide_depth);
    constexpr size_t stride = sizeof(command) + sizeof(Header);
    alignas(16) uint8_t pool[start + 5 * stride]{};
    ControlQueue wide;
    assert(wide.initialize(pool, iova, sizeof(pool), wide_depth, 5 * stride));
    Ring layout(pool, tunix::virtio::RingLayout::for_depth(wide_depth));
    auto post = [&](size_t pos, uint64_t fence) {
        command.header.fence = fence;
        return wide.submit_staged(start + pos, &command, sizeof(command), sizeof(Header), 0x1103);
    };
    assert(post(2 * stride, 1));
    assert(!post(stride + 1, 2) && !post(3 * stride - 1, 2));
    assert(post(stride, 2) && post(3 * stride, 3));
    response.fence = 1;
    memcpy(pool + start + 2 * stride + sizeof(command), &response, sizeof(response));
    layout.completed()[0].id = 0;
    layout.completed()[0].length = sizeof(Header);
    layout.used[1] = 1;
    assert(wide.collect([](auto...) {}) == ControlQueue::Result::done);
    assert(!post(2 * stride - 1, 4) && !post(2 * stride + 1, 4));
    assert(post(2 * stride, 4));
}
