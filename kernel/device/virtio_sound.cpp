// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/audio_policy.hpp>
#include <kernel/device_provider.hpp>
#include <kernel/virtio_pci.hpp>
#include <tunix/audio_device.h>
#include "virtio_modern.hpp"
#include <new>

namespace kernel::device {
namespace {
using namespace virtio::modern_pci;
namespace sound = tunix::virtio::sound;

struct Geometry {
    uint64_t depths{}, doors{};
    uint32_t jacks{}, streams{}, maps{};
    sound::Layout dma{};
};

struct Transport {
    virtio::Layout config;
    Geometry geometry;
};

bool validate(const uint8_t (&config)[256], const virtio::Bar (&bars)[6], unsigned msix_cap,
              const DevicePolicy& policy, void* storage) {
    virtio::Layout layout{};
    if (!virtio::parse(config, bars, layout, virtio::Function::sound) ||
        !virtio::reviewed_modern_layout(layout) ||
        !virtio::delegated_notify(layout, msix_cap, policy))
        return false;
    if (storage)
        (new (storage) Transport{})->config = layout;
    return true;
}

// VirtIO 1.3, sections 4.1 and 5.14. Do not negotiate shared-memory,
// event-index or optional controls. Driver DMA is always translated.
bool snapshot(volatile uint32_t* r, const virtio::Layout& layout, Geometry& g) {
    constexpr uint64_t required = virtio::modern | virtio::platform;
    byte(r, 20) = 1;
    byte(r, 20) = 3;
    if ((offered_features(r) & required) != required)
        return false;
    r[2] = 0;
    r[3] = uint32_t(required);
    r[2] = 1;
    r[3] = uint32_t(required >> 32);
    byte(r, 20) = 11;
    if (byte(r, 20) != 11 || half(r, 18) < sound::queue_count)
        return false;
    const auto generation = byte(r, 21);
    auto* config = r + layout.device.offset / 4;
    g.jacks = config[0];
    g.streams = config[1];
    g.maps = config[2];
    if (generation != byte(r, 21) || !g.streams)
        return false;
    for (unsigned i = 0; i < sound::queue_count; ++i) {
        half(r, 22) = i;
        uint32_t offset;
        if (half(r, 28) || !virtio::notify_offset(layout, half(r, 30), offset) ||
            offset > UINT16_MAX)
            return false;
        g.depths |= uint64_t(half(r, 24)) << (16 * i);
        g.doors |= uint64_t(offset) << (16 * i);
    }
    return g.dma.build(g.depths, g.doors, layout.notify.bytes);
}

bool discover(volatile uint32_t* r, QueueGeometry& queues) {
    auto& t = *static_cast<Transport*>(queues.transport);
    if (!drain(r) || !snapshot(r, t.config, t.geometry))
        return false;
    queues.queue_bytes = t.geometry.dma.bytes;
    return drain(r);
}

bool sanitize(volatile uint32_t* r, uint64_t frame, const QueueGeometry& queues) {
    if (!drain(r))
        return false;
    if (!frame)
        return true;
    const auto& transport = *static_cast<const Transport*>(queues.transport);
    auto& saved = transport.geometry;
    Geometry g{};
    if (!snapshot(r, transport.config, g) || g.depths != saved.depths || g.doors != saved.doors ||
        g.streams != saved.streams || g.maps != saved.maps || g.jacks != saved.jacks ||
        g.dma.bytes != queues.queue_bytes || !transport.config.vectors)
        return false;
    // Only queue completions on the single routed vector. Configuration
    // events are carried on eventq, never a userspace-selected MSI address.
    half(r, 16) = UINT16_MAX;
    for (unsigned i = 0; i < sound::queue_count; ++i) {
        const auto& q = g.dma.queues[i];
        const auto offsets = tunix::virtio::RingLayout::for_depth(q.depth);
        const auto base = audio::virtio_policy.limits.iova.begin + q.ring;
        half(r, 22) = i;
        half(r, 24) = q.depth;
        half(r, 26) = 0;
        if (half(r, 24) != q.depth || half(r, 26) != 0)
            return false;
        address(r, 32, base);
        address(r, 40, base + offsets.available);
        address(r, 48, base + offsets.used);
        half(r, 28) = 1;
        if (half(r, 28) != 1)
            return false;
    }
    return true;
}

bool start(volatile uint32_t* r, uint64_t, const QueueGeometry&) {
    if (byte(r, 20) != 11)
        return false;
    asm volatile("mfence" ::: "memory");
    byte(r, 20) = 15;
    return byte(r, 20) == 15;
}

void describe(const QueueGeometry& queues, tunix_device_request& reply) {
    const auto& g = static_cast<const Transport*>(queues.transport)->geometry;
    reply.argument = g.depths;
    reply.sequence = g.doors;
    reply.bytes = g.streams;
    reply.mapping[0] = g.jacks;
    reply.mapping[1] = g.maps;
}

const Provider provider{
    .driver_class = DriverClass::audio,
    .driver_path = "/usr/libexec/drivers/virtio-snd-drv",
    .policy = &audio::virtio_policy,
    .register_bytes = 16384,
    .kernel_pages = 4,
    .quiescent = quiescent,
    .readback = readback,
    .drain = drain,
    .sanitize = sanitize,
    .mask = noop,
    .arm = noop,
    .ack = ack,
    .pending = pending,
    .clear = ack,
    .start_io = start,
    .nic_info = nullptr,
    .register_bar = 4,
    .register_wide = true,
    .register_prefetch = true,
    .message_msix = true,
    .discover_queues = discover,
    .drain_clears_configuration = true,
    .validate_transport = validate,
    .transport_bytes = sizeof(Transport),
    .transport_align = alignof(Transport),
    .emulator_bars = virtio_emulator_bars,
    .audio_info = describe,
};
}

const Provider& virtio_sound_provider() {
    return provider;
}
} // namespace kernel::device
